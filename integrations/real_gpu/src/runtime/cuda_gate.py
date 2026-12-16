import ctypes as C
from pathlib import Path
from source_session import I, P, U


class Gate:
    def __init__(self, lib, size, width):
        self.lib=C.CDLL(str(Path(lib).resolve()))
        self.size,self.rows=size,size//(2*width)
        u=C.c_uint
        signatures={"open":([u,u,C.POINTER(P)],I),"close":([P],None),"error":([],C.c_char_p),
            "begin":([P,U,P],I),"model":([P,U,I],I),"target":([P,U],I),"copy":([P,U,P,u],I),
            "copy_done":([P,U],I),"publish":([P,U,C.POINTER(I)],I),"waiting":([P,U,C.POINTER(I)],I),
            "take":([P,U,P,P,C.POINTER(U),C.POINTER(U),C.POINTER(u)],I)}
        for k,(args,res) in signatures.items():
            func=getattr(self.lib,"ra_gate_"+k);func.argtypes,func.restype=args,res
        self.handle=P()
        self.check(self.lib.ra_gate_open(size,width,C.byref(self.handle)))

    def check(self, status):
        if status: raise RuntimeError(self.lib.ra_gate_error().decode())

    def __enter__(self): return self
    def __exit__(self,*exc): self.lib.ra_gate_close(self.handle)
    def act(self,name,*args): self.check(getattr(self.lib,"ra_gate_"+name)(self.handle,*args))

    def query(self,name,ticket):
        result=I()
        self.act(name,ticket,C.byref(result))
        return bool(result.value)

    def take(self,ticket):
        out=C.create_string_buffer(self.size)
        projection=(C.c_float*self.rows)()
        begin,end,next_address=U(),U(),C.c_uint()
        self.act("take",ticket,out,projection,C.byref(begin),C.byref(end),C.byref(next_address))
        return out.raw,bytes(projection),begin.value,end.value,next_address.value
