"""Synchronous binding for one controlled GPU window. No background driver."""
import ctypes as C
import json
from pathlib import Path


class Probe:
    def __init__(self, library, image):
        self.image=image
        self.library=C.CDLL(str(Path(library).resolve()))
        fn=self.library.ra_warp_read
        fn.argtypes=(C.c_char_p,C.c_size_t,C.c_char_p,C.c_void_p)
        fn.restype=C.c_char_p

    def run(self, cfg, address=None):
        raw=self.library.ra_warp_read(self.image,len(self.image),json.dumps(cfg).encode(),address)
        result=json.loads(raw)
        if "error" in result:
            raise RuntimeError(result["error"])
        if not result["verified_bytes"] or result["dropped"]:
            raise RuntimeError("incomplete concurrent handoff")
        return result


class WarpSession:
    """The selected short request has exactly one hit phase. Fail on a second call."""
    def __init__(self,library,cfg,image):
        self.probe=Probe(library,image)
        self.config=cfg
        self.result=None

    def deliver(self,destination):
        if self.result is not None or not destination:
            raise RuntimeError("expected one routed W2 delivery")
        self.result=self.probe.run(self.config,destination)
        return [dict(ticket=r["ticket"],target_data_ready_ps=r["complete_ps"],
                     h2d_bytes=r["bytes"],copy_complete=bool(r["host_ns"][3]))
                for r in self.result["requests"]]

    def stats(self):
        if self.result is None:
            raise RuntimeError("no live expert selection")
        return self.result

    def __exit__(self,*exc):
        self.probe=None
