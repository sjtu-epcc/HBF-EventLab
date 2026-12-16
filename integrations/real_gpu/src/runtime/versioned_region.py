"""Explicit host-buffer API. A single owner pumps asynchronous submissions."""
import ctypes as c
import json

U,P=c.c_uint64,c.c_void_p
def checked(rc):
    if rc:raise RuntimeError(f"versioned_region_v2 returned {rc}")

class VersionedRegion:
    def __init__(self,library,config,image,base=0):
        self.api=c.CDLL(str(library))
        self.context=P()
        self.sizes={}
        self.events20=[] if config.get("audit20") else None
        self.config20=config
        self.object=1
        settings={"contract":"versioned_region_v2","media":config,"pages":config.get("pages",512)}
        checked(self.api.gpu_ra_open_v2(json.dumps(settings).encode(),c.byref(self.context)))
        checked(self.api.gpu_ra_add_v2(self.context,U(self.object),U(base),U(len(image))))
        self.replace(image)
    def state(self):
        v,t=U(),U()
        checked(self.api.gpu_ra_state_v2(self.context,U(self.object),c.byref(v),c.byref(t)))
        return v.value,t.value
    def submit(self,offset,n,payload=None,expected=None,delay=0):
        if payload is not None and len(payload)!=n:raise ValueError("size mismatch")
        v,now=self.state()
        ticket=U()
        checked(self.api.gpu_ra_submit_v2(self.context,U(self.object),U(offset),U(n),
            U(v if expected is None else expected),U(now+delay),payload,c.byref(ticket)))
        if self.events20 is not None:
            self.events20.append(["submit",ticket.value,self.object,offset,n,int(payload is not None),v if expected is None else expected,now+delay])
        self.sizes[ticket.value]=0 if payload is not None else n
        return ticket.value
    def cancel(self,ticket):
        checked(self.api.gpu_ra_cancel_v2(self.context,U(ticket)))
        if self.events20 is not None:self.events20.append(["cancel",ticket])
    def progress(self):
        checked(self.api.gpu_ra_progress_v2(self.context))
    def collect(self,ticket):
        n=self.sizes[ticket]
        result=c.create_string_buffer(n)
        t=U()
        status=self.api.gpu_ra_collect_v2(self.context,U(ticket),result,U(n),c.byref(t))
        if status==1:return None
        if status not in (0,2):checked(status)
        if self.events20 is not None:
            import hashlib
            self.events20.append(["complete",ticket,status,t.value,len(result.raw),hashlib.sha256(result.raw).hexdigest() if n and not status else None])
        del self.sizes[ticket]
        return t.value,status==0,result.raw if status==0 else b""
    def resolve(self,ticket,n):
        if self.sizes[ticket]!=n:raise ValueError("unexpected output size")
        while True:
            r=self.collect(ticket)
            if r is not None:return r
            self.progress()
    def replace(self,data,offset=0):
        ticket=self.submit(offset,len(data),data)
        if not self.resolve(ticket,0)[1]:raise RuntimeError("write failed")
    def stats(self):
        v,t=self.state()
        if self.events20 is not None:
            from pathlib import Path
            Path(str(self.config20["store_path"])+".api.json").write_text(json.dumps(dict(config=self.config20,tickets=self.events20)))
        counts=(U*8)()
        checked(self.api.gpu_ra_counters_v2(self.context,counts))
        return {"version":v,"now":t,"semantics":"versioned_region_v2","pending_parents":counts[7],
            "failed":counts[4]+counts[5],"media_statistics":{},"data":dict(zip(
            ("programs","erases","nand_selections","cache_selections","failed_programs","missing","delivered"),counts))}
    def __enter__(self):return self
    def __exit__(self,*args):
        checked(self.api.gpu_ra_close_v2(c.byref(self.context)))
