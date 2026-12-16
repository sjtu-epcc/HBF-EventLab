"""Fixed-width bindings for the Linux host coordinator and CUPTI collector."""
import ctypes as C
import hashlib
import json
from pathlib import Path

U = C.c_uint64
I = C.c_uint32
P = C.c_void_p
S = C.c_char_p


class Binding(C.Structure):
    _fields_ = [("abi_version", I), ("struct_size", I), ("binding_id", U), ("generation", U),
                ("storage_id_utf8", S), ("storage_id_bytes", U), ("device_ordinal", U),
                ("context_token", U), ("device_base", U), ("valid_bytes", U), ("flags", I), ("reserved", I)]


class Window(C.Structure):
    _fields_ = [("abi_version", I), ("struct_size", I), ("kernels", U), ("copies", U), ("sets", U), ("duration", U),
                ("dropped", U), ("invalid", U), ("foreign", U), ("path", C.c_char * 65)]


def canonical(value):
    if isinstance(value, str):
        return '"' + ''.join(f'\\u{ord(c):04x}' if ord(c) < 32 else '\\'+c if c in ('"', '\\') else c for c in value) + '"'
    if value is True or value is False or value is None:
        return json.dumps(value)
    if isinstance(value, list):
        return '[' + ','.join(map(canonical, value)) + ']'
    if isinstance(value, dict):
        return '{' + ','.join(canonical(k)+':'+canonical(value[k]) for k in sorted(value)) + '}'
    raise ValueError("NONCANONICAL_OR_INVALID_FIELD")


def digest(value):
    return hashlib.sha256(canonical(value).encode()).hexdigest()


def payload(value):
    data = canonical(value).encode()
    return data, len(data)


def library(path):
    resolved = Path(path).resolve(strict=True)
    return C.CDLL(str(resolved))


def symbols(lib, prefix, defs):
    result = {}
    for name, types in defs.items():
        fn = getattr(lib, prefix + name + '_v1')
        fn.argtypes = types
        fn.restype = C.c_int
        result[name] = fn
    return result


class Session:
    def __init__(self, path):
        self.lib = library(path)
        self.h = P()
        self.api = symbols(self.lib, 'gpu_ra_', {
            'open': [S, U, C.POINTER(P)], 'load_plan': [P, S, U], 'bind_storage': [P, C.POINTER(Binding)],
            'initialize': [P, C.POINTER(U)], 'begin_epoch': [P, S, U], 'before_consumer': [P, S, U, C.POINTER(U)],
            'before_tile': [P, U, S, U, C.POINTER(U)], 'after_tile': [P, U, S, U],
            'observe_tile': [P, U, S, U],
            'register_derived': [P, S, U], 'consume_compute': [P, S, U], 'after_consumer': [P, U, S, U],
            'end_epoch': [P, U], 'finish': [P], 'read_result': [P, P, U, C.POINTER(U)],
            'abort': [P], 'close': [C.POINTER(P)]})

    def snapshot(self):
        count = U()
        if self.api['read_result'](self.h, None, 0, C.byref(count)) or not count.value:
            raise RuntimeError("Cannot query session result")
        buf = C.create_string_buffer(count.value)
        if self.api['read_result'](self.h, buf, len(buf), C.byref(count)):
            raise RuntimeError("Cannot read session result")
        return json.loads(buf.value)

    def checked(self, rc):
        if rc:
            raise RuntimeError(json.dumps(self.snapshot()))
        return rc

    def open(self, config):
        self.checked(self.api['open'](*payload(config), C.byref(self.h)))

    def call(self, name, *args):
        return self.checked(self.api[name](self.h, *args))

    def close(self):
        if self.api['close'](C.byref(self.h)):
            raise RuntimeError("Cannot close session")


class Collector:
    def __init__(self, path, cupti, sha, api, context):
        self.lib = library(path)
        self.h = P()
        self.api = symbols(self.lib, 'gpu_ra_activity_', {
            'open': [S, U, S, U, I, I, U, C.POINTER(P)], 'flush_idle': [P], 'begin': [P, S, U],
            'end': [P, S, U, C.POINTER(Window)], 'error': [P, P, U, C.POINTER(U)], 'close': [C.POINTER(P)]})
        full = str(Path(cupti).resolve(strict=True)).encode()
        self.check(self.api['open'](full, len(full), sha.encode(), len(sha), api, 0, context, C.byref(self.h)))

    def check(self, rc):
        if rc:
            n = U()
            self.api['error'](self.h, None, 0, C.byref(n))
            buf = C.create_string_buffer(max(1, n.value))
            self.api['error'](self.h, buf, len(buf), C.byref(n))
            raise RuntimeError(buf.value.decode())

    def begin(self, boundary):
        label = boundary.encode()
        self.check(self.api['flush_idle'](self.h))
        self.check(self.api['begin'](self.h, label, len(label)))

    def end(self, boundary):
        label = boundary.encode()
        w = Window(1, C.sizeof(Window))
        self.check(self.api['end'](self.h, label, len(label), C.byref(w)))
        return w

    def close(self):
        self.check(self.api['close'](C.byref(self.h)))


def current_context():
    driver = C.CDLL('libcuda.so.1')
    get = driver.cuCtxGetCurrent
    get.argtypes = [C.POINTER(P)]
    get.restype = C.c_int
    handle = P()
    if get(C.byref(handle)) or not handle.value:
        raise RuntimeError("Framework has no current CUDA driver context")
    return handle.value
