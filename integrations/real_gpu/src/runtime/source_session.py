"""Python binding for the model-selected read-only RuntimeSession."""
import ctypes as C
import hashlib
import json
from pathlib import Path

TIME = {"contract": "hbf_target_v1", "arrival_source": "logical_dependencies",
        "da_transport_role": "execution_only", "target_ready_boundary": "eventlab_host_completion"}
U = C.c_uint64
P = C.c_void_p
I = C.c_int


def sha(data):
    return hashlib.sha256(data).hexdigest()


def identity(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def put(path, value):
    Path(path).write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def js_hash(value):
    return sha(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())


def resolved_config(library, config, directory=None):
    """Expand native media, workload and admission settings without opening a byte store."""
    if isinstance(config, (str, Path)):
        path = Path(config)
        directory, config = path.parent, json.loads(path.read_text(encoding="utf-8"))
    lib = C.CDLL(str(Path(library).resolve()))
    lib.ra_source_resolve_config.argtypes = [C.c_char_p, C.c_char_p]
    lib.ra_source_resolve_config.restype = C.c_char_p
    lib.ra_source_error.restype = C.c_char_p
    result = lib.ra_source_resolve_config(json.dumps(config).encode(), str(Path(directory or ".").resolve()).encode())
    if result is None:
        raise ValueError(lib.ra_source_error().decode())
    return json.loads(result)


class Session:
    def __init__(self, library, config, image):
        self.lib = C.CDLL(str(Path(library).resolve()))
        signatures = {
            "open": ([C.c_char_p, P, U, C.POINTER(P)], I), "close": ([P], None),
            "now": ([P, C.POINTER(U)], I), "advance": ([P, U], I),
            "submit": ([P, U, U, U, I, C.POINTER(U)], I), "cancel": ([P, U], I),
            "resolve": ([P, U, P, U, C.POINTER(U), C.POINTER(U), C.POINTER(I)], I),
            "stats": ([P], C.c_char_p), "error": ([], C.c_char_p)}
        for name, (args, result) in signatures.items():
            fn = getattr(self.lib, "ra_source_" + name)
            fn.argtypes, fn.restype = args, result
        self.handle = P()
        self.check(self.lib.ra_source_open(str(config).encode(), image, len(image), C.byref(self.handle)))

    def check(self, status):
        if status:
            raise RuntimeError(self.lib.ra_source_error().decode())

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.lib.ra_source_close(self.handle)
        self.handle = P()

    @property
    def now(self):
        value = U()
        self.check(self.lib.ra_source_now(self.handle, C.byref(value)))
        return value.value

    def advance(self, tick):
        self.check(self.lib.ra_source_advance(self.handle, tick))

    def submit(self, address, size, at=None, mismatch=False):
        t = U()
        self.check(self.lib.ra_source_submit(self.handle, address, size, self.now if at is None else at,
                                              int(mismatch), C.byref(t)))
        return t.value

    def replace(self, image):
        function = self.lib.ra_source_replace
        function.argtypes, function.restype = [P, P, U], I
        self.check(function(self.handle, image, len(image)))

    def cancel(self, ticket):
        self.check(self.lib.ra_source_cancel(self.handle, ticket))

    def resolve(self, ticket, size):
        buffer = C.create_string_buffer(size)
        tick, count, success = U(), U(), I()
        self.check(self.lib.ra_source_resolve(self.handle, ticket, buffer, size, C.byref(tick),
                                               C.byref(count), C.byref(success)))
        return tick.value, bool(success.value), buffer.raw[:count.value]

    def stats(self):
        result = self.lib.ra_source_stats(self.handle)
        if result is None:
            raise RuntimeError(self.lib.ra_source_error().decode())
        return json.loads(result)


def run_schedule(session, steps, consume=None):
    """Issue each cohort at its predecessor's target completion plus its matched compute cost."""
    origin = session.now
    rows = []
    for step in steps:
        arrival = session.now + step["compute_ps"]
        session.advance(arrival)
        requests = step["reads"]
        tickets = [session.submit(address, size, arrival) for address, size in requests]
        if not all(tickets):
            raise RuntimeError("configured workload exceeds the declared input reservation")
        for ticket, (address, size) in zip(tickets, requests):
            at, ok, payload = session.resolve(ticket, size)
            if not ok:
                raise RuntimeError("Host rejected a scheduled read")
            if consume:
                consume(ticket, address, size, payload, at)
            rows.append([ticket, address, size, arrival, at, at])
    stats = session.stats()
    return {"origin_ps": origin, "target_elapsed_ps": session.now-origin,
            "parents": rows, "selections": stats.get("selections", []),
            "per_channel_reads": stats["per_channel_reads"], "backend_read_bytes": stats["backend_read_bytes"],
            "unique_sensed_page_versions": stats["unique_sensed_page_versions"], "cache_hits": stats["cache_hits"],
            "pending_parents": stats["pending_parents"], "pending_dlus": stats["pending_dlus"]}
