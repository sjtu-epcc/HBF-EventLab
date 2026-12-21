"""Verify Qwen captures and produce independent full and limited-CTA replay directories."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import lzma
import math
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile

from quick import HERE, SHORT, check, sha

PACKAGE = SHORT.parent
CAPTURE = PACKAGE/"capture"
PREFIX = "four-8KDZwZHP"
EXPECTED = {"prefill-o_proj":5548, "prefill-down_proj":5563,
            "decode-o_proj":7979, "decode-down_proj":7993}


def limited(src, directory, count):
    directory.mkdir()
    target = directory/src.name
    blocks = 0
    with lzma.open(src,"rt") as f, lzma.open(target,"wt",preset=1) as out:
        for row in f:
            if row.startswith("-grid dim"):
                row=f"-grid dim = ({count},1,1)\n"
            if row.startswith("#BEGIN_TB"):
                blocks += 1
            if row.startswith("thread block ="):
                check(row.strip()==f"thread block = {blocks-1},0,0", "unexpected CTA coordinates")
            out.write(row)
            if row.startswith("#END_TB") and blocks==count:
                break
        else:
            raise ValueError("incomplete CTA selection")
    (directory/"kernelslist.g").write_text(src.name+"\n")
    shutil.copyfile(src.parent/"image-pages.txt",directory/"image-pages.txt")
    return sha(target)


def remap(item):
    root, segment, number = item
    if number==7979:
        shutil.copytree(PACKAGE/"qwen/mapped",root/"full")
    else:
        subprocess.run([sys.executable,HERE.parent/"gpt2/prepare_replay.py",
                        "--capture",root,"--output",root/"full"],check=True)
    full=root/"full"
    manifest=json.loads((full/"manifest.json").read_text())
    check(manifest["kernel_count"]==1 and manifest["mapped_lane_accesses"]>0, "no weight accesses")
    k=manifest["kernels"][0]
    trace=full/k["file"]
    check(sha(trace)==k["output_sha256"] and sha(root/"traces"/k["file"])==k["input_sha256"],
          "mapping input or output mismatch")
    with lzma.open(trace,"rt") as f:
        check("gemm" in next(f) and int(next(f).split("=")[1])==number, "wrong kernel")
        grid = list(map(int,re.findall(r"\d+",next(f))))
        blocks=sum(row.startswith("#BEGIN_TB") for row in f)
    check(blocks==math.prod(grid) and blocks==(96 if number<7000 else 64),"invalid grid")
    records={"segment":segment,"id":number,"grid":grid,"ctas":blocks,"full":sha(trace),
             "logical_lanes":manifest["mapped_lane_accesses"],"weight_bytes":manifest["weights"][0]["bytes"]}
    for count in (1,4):
        records[str(count)]=limited(trace,root/str(count),count)
    repeated=root/"repeat"
    repeated.mkdir()
    (repeated/trace.name).symlink_to(Path("../full")/trace.name)
    (repeated/"kernelslist.g").write_text((trace.name+"\n")*2)
    shutil.copyfile(full/"image-pages.txt",repeated/"image-pages.txt")
    (root/"selection.json").write_text(json.dumps(records,indent=2)+"\n")
    print("prepared",segment,number,blocks,flush=True)
    return records


def prepare(out):
    out.mkdir(parents=True)
    checks={line.split()[1]:line.split()[0] for line in (CAPTURE/(PREFIX+".sha256")).read_text().splitlines()}
    with tarfile.open(CAPTURE/(PREFIX+".tar")) as archive:
        def read(name,path):
            member=archive.getmember(name)
            check(member.isfile(), "expected regular file")
            with archive.extractfile(member) as src, path.open("xb") as dst:
                shutil.copyfileobj(src,dst)
            check(sha(path)==checks[name],f"capture digest mismatch: {name}")
        read(PREFIX+"/trace/run.json",out/"run.json")
        info=json.loads((out/"run.json").read_text())["segments"]
        jobs=[]
        for segment,number in EXPECTED.items():
            item=info[segment]
            root=out/str(number)
            (root/"traces").mkdir(parents=True)
            (root/"metadata").mkdir()
            name=next(x for x in item["kernels"] if x.startswith(f"kernel-{number}-"))
            name=name.replace(".trace.xz",".traceg.xz")
            check(Path(name).name==name,"invalid name")
            read(f"{PREFIX}/trace/{segment}/traces/{name}",root/"traces"/name)
            (root/"traces/kernelslist.g").write_text(name+"\n")
            weight=dict(name="L10."+segment.split("-")[1],address=int(item["weight_base"],16),
                        bytes=item["weight_bytes"])
            (root/"metadata/weights.json").write_text(json.dumps([weight])+"\n")
            jobs.append((root,segment,number))
    with ThreadPoolExecutor(max_workers=4) as pool:
        result=list(pool.map(remap,jobs))
    (out/"selection.json").write_text(json.dumps(result,indent=2)+"\n")


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("out",type=Path)
    prepare(parser.parse_args().out.resolve())
