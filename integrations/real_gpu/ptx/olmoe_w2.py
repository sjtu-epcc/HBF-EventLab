"""Build the SM89 W2 module pair and prove the selected source address in compiler PTX."""
import argparse
from pathlib import Path
import re
from vllm_embedding import build
from tile_site import PARAM, REGISTER, ready_only

CAP = "vllm.olmoe_w2_f16_rowblock_serial.v1"
SITE = 5 * 32768

def rewrite(ptx):
    lines=ptx.splitlines(keepends=True)
    if ptx.count("OLMOE_W2_SOURCE_BEGIN")!=1 or ptx.count("OLMOE_W2_SOURCE_END")!=1:
        raise ValueError("Missing unique W2 source annotation")
    origins={}
    inside=False
    source_sites=[]
    seen={}
    for i,line in enumerate(lines):
        if "OLMOE_W2_SOURCE_BEGIN" in line:inside=True
        if "OLMOE_W2_SOURCE_END" in line:inside=False
        ins=re.search(r"(?:^|\s)([\w.]+)\s+(%[a-zA-Z]+\d+),\s*([^;]+);",line)
        if not ins:continue
        op,dst,args=ins.groups()
        regs=REGISTER.findall(args)
        roots=set().union(*(origins.get(r,set()) for r in regs)) & set(range(6))
        if op.startswith("ld.param"):
            m=PARAM.search(args); origins[dst]=({int(m[1])} if m and int(m[1])<6 else set());continue
        if op.startswith("ld.") and "global" in op:
            if roots:seen.setdefault(str(sorted(roots)),[]).append(i+1)
            if 0 in roots or inside:
                if not inside or roots!={0} or op!="ld.global.u16" or len(regs)!=1:
                    raise ValueError(f"Unclassified W2 read at {i+1}: {line.strip()} {roots}")
                source_sites.append((i,dst,regs[0]))
            roots=set()
        origins[dst]=roots
    if len(source_sites)!=1:raise ValueError("W2 must have exactly one selected 2-byte load")
    i,dest,address=source_sites[0]
    label="OLMOE_GATE"
    lines[i]=("{\n.reg .b64 %tg,%tb,%tsize,%toff,%tpage,%tepoch,%tgen,%tticket,%tlane,%ti;\n"
              ".reg .b32 %tidx,%tst;\n.reg .pred %f_test,%f_owns;\n"
              ".reg .b64 %f_actual,%f_work,%f_started,%f_timer,%f_elapsed;\n"
              +f"mov.u64 %f_actual,{address};\n"+ready_only(label,SITE,dest)
              +f"mov.b16 {dest},0;\nbra {label}_after;\n{label}_load:\n"+lines[i]+f"{label}_after:\n}}\n")
    for instruction in ("fma.rn.f32","shfl.sync","add.rn.f32","mul.rn.f32","cvt.rn.f16.f32"):
        if instruction not in ptx:raise ValueError("Missing frozen arithmetic: "+instruction)
    return "".join(lines),dict(entry="olmoe_w2_f16",source_site=str(SITE),source_line=i+1,source_argument="0",
                                activation_argument="1",route_ids_argument="2",route_weight_argument="3",
                                partial_argument="4",output_argument="5",element_bytes="2",classified_reads=seen)

if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--nvcc",type=Path,required=True);p.add_argument("--output",type=Path,required=True)
    a=p.parse_args()
    build(a.nvcc.resolve(),Path(__file__).resolve().parents[1]/"src/adapters/vllm/kernels/olmoe_w2.cu",a.output.resolve(),
          rewriter=rewrite, capability=CAP, stem="olmoe_w2", flags=["--ftz=false","--fmad=true"],pass_file=Path(__file__))
