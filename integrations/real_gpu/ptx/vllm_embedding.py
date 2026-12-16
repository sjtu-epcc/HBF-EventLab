"""Build and attest paired CUDA runtime modules from one compiler-emitted PTX."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from compile_cuda import identity, nvcc_tail
from rewrite_ptx import ENTRY, LOAD
from tile_site import PARAM, REGISTER, ready_only

CAPABILITY = "vllm.embedding_f16_i64_serial_tile.v1"
SITE = 4 * 32768
KERNEL = "vllm_embedding_f16_i64"


def rewrite_embedding(ptx):
    """Recognize the unique indexed weight load and its bit-preserving output store."""
    lines = ptx.splitlines(keepends=True)
    facts, indices, weights, stores = {}, [], [], []
    active = False
    for number, raw in enumerate(lines):
        entry = ENTRY.search(raw)
        if entry:
            active = entry[1] == KERNEL
            facts = {}
        if not active:
            continue
        line = raw.strip()
        if line == "}":
            active = False
            continue
        if line.startswith(("st.global", "@")) and "st.global" in line:
            regs = REGISTER.findall(line)
            if not re.match(r"st\.global\.(?:b|u)16\s", line) or len(regs) != 2:
                raise ValueError("Unexpected store in the embedding kernel")
            stores.append((facts.get(regs[0], set()), facts.get(regs[1], set())))
            continue
        ins = re.match(r"([\w.]+)\s+(%[A-Za-z]+\d+),\s*([^;]+);", line)
        if not ins:
            if re.search(r"\b(ld|st)\.global", line):
                raise ValueError(f"Unclassified memory instruction at line {number+1}")
            continue
        op, dst, operands = ins.groups()
        roles = set().union(*(facts.get(reg, set()) for reg in REGISTER.findall(operands)))
        if op.startswith("ld.param"):
            param = PARAM.search(operands)
            roles = {int(param[1])} if param else set()
        elif op.startswith("ld.global"):
            address_roles = roles & {0, 1, 2}
            if op.endswith((".u64", ".s64", ".b64")) and address_roles == {1}:
                indices.append(number)
                roles = {"token"}
            elif op.endswith((".u16", ".b16")) and address_roles == {0} and "token" in roles:
                match = LOAD.match(raw)
                if not match or match[1] or match[4]:
                    raise ValueError("Unsupported conditional or displaced embedding load")
                weights.append((number, dst, match[3]))
                roles = {"weight bits"}
            else:
                raise ValueError(f"Unclassified GPU load in {KERNEL} at line {number+1}")
        facts[dst] = roles
    if len(indices) != 1 or len(weights) != 1 or len(stores) != 1:
        raise ValueError("Expected one I64 index, one F16 weight load and one F16 store")
    addr, value = stores[0]
    if addr & {0,1,2} != {2} or value != {"weight bits"}:
        raise ValueError("Output must store the loaded 16-bit weight unchanged")
    n, dest, address = weights[0]
    label = "VLLM_TILE"
    lines[n] = (
        "{\n.reg .b64 %tg,%tb,%tsize,%toff,%tpage,%tepoch,%tgen,%tticket,%tlane,%ti;\n"
        ".reg .b32 %tidx,%tst;\n.reg .pred %f_test,%f_owns;\n"
        ".reg .b64 %f_actual,%f_work,%f_started,%f_timer,%f_elapsed;\n"
        f"mov.u64 %f_actual,{address};\n" + ready_only(label, SITE, dest)
        + f"mov.b16 {dest},0;\nbra {label}_after;\n{label}_load:\n"
        + lines[n] + f"{label}_after:\n}}\n"
    )
    return "".join(lines), {"entry":KERNEL,"source_line":n+1,"source_site":str(SITE),
                             "source_argument":"0","indices_argument":"1","output_argument":"2",
                             "index_bytes":"8","element_bytes":"2"}


def build(nvcc, source, out, *, rewriter=rewrite_embedding, capability=CAPABILITY, stem="vllm_embed", flags=(), pass_file=None):
    out.mkdir(parents=True, exist_ok=False)
    scratch = out / "intermediates"
    scratch.mkdir()
    windows = os.name == "nt"
    arch = "sm_120a" if windows else "sm_89"
    obj = scratch / ("embed.obj" if windows else "embed.o")
    host_flags = ["-Xcompiler=/MD", "--cudart", "shared"] if windows else ["-Xcompiler=-fPIC"]
    arch_flag = "-gencode=arch=compute_120a,code=sm_120a" if windows else "-arch=" + arch
    cmd = [str(nvcc), arch_flag, "-O3", *flags, *host_flags, "--keep", "--keep-dir", str(scratch),
           "-c", str(source), "-o", str(obj)]
    def execute(argv, **kw):
        commands.append(list(map(str,argv)))
        return subprocess.run(argv, check=True, **kw)
    commands = []
    dry = execute([*cmd,"--dryrun"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    env, tail = nvcc_tail(os.fsdecode(dry.stdout))
    execute(cmd)
    ptx, = [Path(a) for a in tail[0][1:] if a.endswith(".ptx")]
    if ptx.resolve().parent != scratch:
        raise ValueError("NVCC returned an unexpected PTX location")
    original = out / "native.ptx"
    shutil.copyfile(ptx, original)
    rewritten, site = rewriter(original.read_text())
    gated = out / "rewritten.ptx"
    gated.write_text(rewritten)
    artifacts = {}
    for variant in ("native","ptx"):
        if variant == "ptx":
            shutil.copyfile(gated, ptx)
            for step in tail:
                execute(step, env=env)
        name = f"gpu_ra_{stem}_{variant}"
        target = out / (name + ".dll" if windows else "lib" + name + ".so")
        if windows:
            linker = shutil.which("link.exe")
            if not linker:
                raise ValueError("Run the Windows build from the MSVC x64 developer shell")
            libdir = nvcc.parent.parent / "lib/x64"
            execute([linker,"/NOLOGO","/DLL","/Brepro","/OUT:"+str(target),str(obj),
                     "/LIBPATH:"+str(libdir),str(libdir/"cudart.lib")])
        else:
            execute([str(nvcc),"-shared","--cudart","shared",str(obj),"-o",str(target)])
        fatbin = next(scratch.glob("*.fatbin"))
        if fatbin.stat().st_size == 0 or fatbin.read_bytes() not in target.read_bytes():
            raise ValueError("Linked CUDA runtime module lacks its expected fatbin")
        saved_fatbin = out / (variant + ".fatbin")
        shutil.copyfile(fatbin, saved_fatbin)
        artifacts[variant] = {"module":identity(target),"fatbin":identity(saved_fatbin)}
    manifest = {"capability":capability,"architecture":arch,"compiler":identity(nvcc),"ptxas":identity(Path(tail[0][0])),
                "source":identity(source),"pass":identity(pass_file or Path(__file__)),"gate":identity(Path(__file__).with_name("tile_site.py")),
                "input_ptx":identity(original),"rewritten_ptx":identity(gated),"site":site,"commands":commands,"modules":artifacts}
    (out/"module-pair.json").write_text(json.dumps(manifest,indent=2)+"\n")
    print(json.dumps({"capability":capability,"module_pair":str(out/"module-pair.json")}))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--nvcc",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    opts = parser.parse_args()
    source = Path(__file__).resolve().parents[1]/"src/adapters/vllm/kernels/embedding_f16_i64.cu"
    build(opts.nvcc.resolve(),source,opts.output.resolve())
