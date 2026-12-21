"""Derived, read-only reuse probes. Capture files are opened for reading only."""
import json
import lzma
from pathlib import Path
import re
import sys

from quick import HERE, check, sha

sys.path.insert(0, str(HERE.parent/"latency_validation"))
from prepare_replay import HBF_BASE, instruction, addresses

CAPTURES = HERE.parent/"latency_validation/results"


def derive(out, mode, group, pattern, stores=False, mixed=False):
    src = CAPTURES/group/mode/"replay"
    manifest = json.loads((src/"manifest.json").read_text())
    source = src/(src/"kernelslist.g").read_text().strip()
    for f, key in [(source,"output_sha256"), (src/"kernelslist.g","kernel_list_sha256"),
                   (src/"image-pages.txt","image_pages_sha256")]:
        check(sha(f) == manifest[key], f"capture mismatch {f}")
    check(manifest["capture"]["steps"] == 16, "expected 16 reads")
    out.mkdir(parents=True)
    target = out/source.name
    counts = []
    image = set()
    # With 16 channels x 64 banks per channel, the nth resident page of
    # channel 0 maps to bank n%64. Include the intervening channel-0 pages.
    if pattern in ("bank", "conflict"):
        image.update(range(0, 15*1024+1, 16))
    removed = 0
    lines = []
    with lzma.open(source, "rt") as f:
        for row in f:
            if row.startswith("insts = "):
                header = len(lines)
                remaining = int(row.split("=")[1])
            if re.match(r"^[\da-fA-F]+\s", row):
                a = row.split()
                ins = instruction(a)
                if ins["opcode"].startswith("STG") and not stores:
                    remaining -= 1
                    removed += 1
                    lines[header] = f"insts = {remaining}\n"
                    continue
                if mixed and ins["pc"]=="0120" and ins["opcode"]=="IMAD.IADD":
                    # Inject a dependent ordinary read only in the synthetic
                    # competition probe. Its issue follows the forwarded reply.
                    base=128*(len(counts)-1)
                    lines.append(f"0118 ffffffff 1 R2 LDG.E.STRONG.GPU 1 R2 4 1 {hex(base)} 4 0\n")
                    remaining+=1
                    lines[header]=f"insts = {remaining}\n"
                if ins["opcode"].startswith("LDG"):
                    w = ins["width_index"]
                    check(ins["mask"] == 0xffffffff and ins["width"] == 4, "unexpected LDG")
                    values, end = addresses(a, w, 32)
                    page = (values[0]-HBF_BASE)//4096
                    check(values == [HBF_BASE + 4096*page + i*4 for i in range(32)], "lane offsets")
                    counts.append(page)
                    if pattern == "spread":
                        new, offset = page*16+page, 0
                    elif pattern in ("conflict", "bank"):
                        new = page*1024
                        offset = 0 if pattern=="conflict" else page*128
                    else:
                        raise ValueError(pattern)
                    image.update(range(new//16*16, new//16*16+16))
                    base = HBF_BASE + new*4096+offset
                    row = " ".join(a[:w+1]+["0"]+[hex(base+4*i) for i in range(32)]+a[end:])+"\n"
            lines.append(row)
    check(sorted(counts)==list(range(16)) and removed==(0 if stores else 4), "unexpected probe")
    with lzma.open(target,"wt",preset=1) as f:
        f.writelines(lines)
    (out/"kernelslist.g").write_text((target.name+"\n")*2)
    (out/"image-pages.txt").write_text("".join(f"{p}\n" for p in sorted(image)))
    (out/"origin.json").write_text(json.dumps(dict(source=str(source),sha256=sha(source),
        derived=sha(target),pattern=pattern,mode=mode,group=group,removed_stores=removed,mixed=mixed,
        pages=len(image),logical_order=counts),indent=2)+"\n")
