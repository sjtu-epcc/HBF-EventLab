"""Estimate ordinary GPU memory demand for one trace replay, before simulation."""
import argparse
import json
import lzma
from decimal import Decimal
from pathlib import Path
import re

PAGE = 4096


def trace_files(listing):
    for row in listing.read_text().splitlines():
        if row.strip().startswith("kernel"):
            yield listing.parent / row.strip()


def page_footprint(listing, base, size):
    pages, weights = set(), set()
    files = list(dict.fromkeys(trace_files(listing)))
    if not files:
        raise ValueError("empty trace list")
    for path in files:
        with (lzma.open if path.suffix == ".xz" else open)(path, "rt") as f:
            for row in f:
                if not re.match(r"^[0-9a-fA-F]+\s", row):
                    continue
                a = row.split()
                op = 3 + int(a[2])
                name = a[op].split(".")[0]
                w = op + 2 + int(a[op+1])
                width, lanes = int(a[w]), int(a[1], 16).bit_count()
                if not width or not lanes or name in {"LDS", "STS", "LDSM", "LDC", "ATOMS"}:
                    continue
                mode = int(a[w+1])
                start = w+2
                first = int(a[start], 16)
                if mode == 0:
                    values = [int(a[j],16) for j in range(start,start+lanes)]
                elif mode == 1:
                    stride = int(a[start+1])
                    values = [first + i*stride for i in range(lanes)]
                elif mode == 2:
                    values = [first]
                    for j in range(start+1,start+lanes):
                        values.append(values[-1]+int(a[j]))
                else:
                    raise ValueError(f"unsupported address encoding {mode} in {path}")
                for address in values:
                    end = address + width
                    if address < 0 or end > 2**64:
                        raise ValueError(f"invalid address in {path}")
                    if base <= address and end <= base + size:
                        if name not in {"LDG", "LDGSTS", "LD"}:
                            raise ValueError(f"non-read {name} accesses HBF in {path}")
                        weights.update(range((address-base)//PAGE,(end-1-base)//PAGE+1))
                    elif end <= base or address >= base+size:
                        pages.update(range(address//PAGE,(end-1)//PAGE+1))
                    else:
                        raise ValueError(f"access straddles HBF aperture in {path}")
    return pages, weights


def allocation_peak(records, pages, base, size):
    # Complete ordinary allocation lifetimes in replay-relative ticks [begin,end).
    events, covered = [], set()
    for i, r in enumerate(records):
        addr, n, begin, end = (r[k] for k in ("address", "bytes", "begin", "end"))
        if not (0 <= addr < addr+n <= 2**64 and 0 <= begin < end):
            raise ValueError("invalid allocation range or lifetime")
        if addr < base+size and addr+n > base:
            raise ValueError("ordinary allocation overlaps HBF")
        lo, hi = addr//PAGE, (addr+n-1)//PAGE+1
        covered.update(p for p in pages if lo <= p < hi)
        events += [(begin,1,i,lo,hi), (end,-1,i,lo,hi)]
    if not pages <= covered:
        raise ValueError("allocation records do not cover all observed ordinary pages")
    peak, active = 0, {}
    for _, direction, i, lo, hi in sorted(events):
        if direction < 0:
            del active[i]
            continue
        active[i] = lo, hi
        used = last = 0
        for left, right in sorted(active.values()):
            used += max(0, right-max(last,left))
            last = max(last,right)
        peak = max(peak,used*PAGE)
    return peak


def estimate(gpu, listing, config, declared=None, allocations=None):
    text = gpu.read_text()
    def setting(name):
        return int(re.search(r"(?m)^-gpgpu_hbf_"+name+r"\s+(\S+)",text)[1],0)
    base, size = setting("base_addr"), setting("size")
    pages, weights = page_footprint(listing,base,size)
    settings = {}
    for row in config.read_text().splitlines():
        row = row.partition("#")[0].strip()
        if row:
            key, value = row.split("=",1)
            settings[key.strip()] = value.strip()
    ratio = Decimal(settings.get("hbm_cache_ratio","0"))
    total = int(settings.get("total_bytes",80<<30))
    if not 0 <= ratio <= 1 or not 0 < total <= 2**64-1:
        raise ValueError("invalid physical capacity or ratio")
    available = total-int(ratio*total)
    observed = len(pages)*PAGE
    if allocations is not None:
        need = allocation_peak(json.loads(allocations.read_text()),pages,base,size)
        source = "allocation_peak"
        if declared is not None and declared < need:
            raise ValueError(f"declaration {declared} below recorded peak {need}")
    elif declared is not None:
        need, source = declared, "user_declared"
        if need < observed:
            raise ValueError(f"declaration {need} below observed page footprint {observed}")
    else:
        need, source = observed, "trace_page_lower_bound"
    return dict(source=source, observed_page_bytes=observed, weight_pages=len(weights),
                scope="selected traces only", required=need, available=available,
                total_bytes=total, hbm_cache_ratio=str(ratio), declared=declared,
                max_ratio=str(Decimal(total-need)/total) if need<=total else None,
                status="PASS" if need<=available else "FAIL")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for key in ("gpu", "listing", "config", "output"):
        parser.add_argument(key, type=Path)
    parser.add_argument("--declared", type=int)
    parser.add_argument("--allocations", type=Path)
    a = parser.parse_args()
    report = estimate(a.gpu,a.listing,a.config,a.declared,a.allocations)
    a.output.write_text(json.dumps(report,indent=2)+"\n")
    if report["status"] != "PASS":
        raise SystemExit(f"insufficient ordinary HBM: {report}")
    print(report["required"])
