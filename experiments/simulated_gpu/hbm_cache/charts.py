"""Paired SVG and vector PDF charts generated from audited experiment rows."""
from html import escape
from pathlib import Path
import json
from io import BytesIO
from math import pi
from xml.etree import ElementTree as ET


def pdf_backend():
    try:
        import cairo
    except ImportError as exc:
        raise RuntimeError("PDF charts require pycairo (python3-cairo) and fonts-noto-cjk") from exc
    ctx = cairo.Context(cairo.ImageSurface(cairo.FORMAT_A8, 1, 1))
    ctx.select_font_face("Noto Sans CJK SC")
    if any(g.index == 0 for g in ctx.get_scaled_font().text_to_glyphs(0, 0, "缓存", False)):
        raise RuntimeError("Install fonts-noto-cjk for Chinese PDF labels")
    return cairo


def write_pdf(svg):
    """Render only the rectangles and text produced by bars(), keeping text searchable."""
    cairo = pdf_backend()
    root = ET.parse(svg).getroot()
    w, h = float(root.get("width")), float(root.get("height"))
    stream = BytesIO()
    # SVG CSS pixels at 96 dpi to PDF points at 72 dpi.
    surface = cairo.PDFSurface(stream, w * .75, h * .75)
    ctx = cairo.Context(surface)
    ctx.scale(.75, .75)
    for element in root.iter():
        kind = element.tag.split("}")[-1]
        if kind in ("svg", "g", "title"):
            continue
        a = element.attrib
        color = a["fill"].lstrip("#")
        if len(color) == 3:
            color = "".join(ch * 2 for ch in color)
        ctx.set_source_rgb(*(v / 255 for v in bytes.fromhex(color)))
        x, y = float(a.get("x", 0)), float(a.get("y", 0))
        if kind == "rect":
            width = w if a["width"] == "100%" else float(a["width"])
            height = h if a["height"] == "100%" else float(a["height"])
            if not width or not height:
                continue
            r = min(float(a.get("rx", 0)), width / 2, height / 2)
            if r:
                ctx.new_sub_path()
                ctx.arc(x + width - r, y + r, r, -pi / 2, 0)
                ctx.arc(x + width - r, y + height - r, r, 0, pi / 2)
                ctx.arc(x + r, y + height - r, r, pi / 2, pi)
                ctx.arc(x + r, y + r, r, pi, 3 * pi / 2)
                ctx.close_path()
            else:
                ctx.rectangle(x, y, width, height)
            ctx.fill()
        elif kind == "text":
            weight = cairo.FONT_WEIGHT_BOLD if a["font-weight"] == "700" else cairo.FONT_WEIGHT_NORMAL
            ctx.select_font_face("Noto Sans CJK SC", cairo.FONT_SLANT_NORMAL, weight)
            ctx.set_font_size(float(a["font-size"]))
            label = element.text
            if a["text-anchor"] == "end":
                x -= ctx.text_extents(label).x_advance
            ctx.move_to(x, y)
            ctx.show_text(label)
        else:
            raise ValueError(f"Unsupported chart element: {kind}")
    surface.finish()
    svg.with_suffix(".pdf").write_bytes(stream.getvalue())


def bars(out, title, unit, labels, series, note):
    colors=["#006d77","#bf581f","#365a96"]
    stride=30*len(series)+22
    top=122
    height=top+stride*len(labels)+55
    def text(x,y,s,size=16,fill="#153245",weight=400,anchor="start"):
        return (f'<text x="{x}" y="{y}" font-size="{size}" fill="{fill}" font-weight="{weight}" '
                f'text-anchor="{anchor}">{escape(str(s))}</text>')
    items=[f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1040 {height}" width="1040" height="{height}">',
           f'<title>{escape(title)}</title>', '<rect width="100%" height="100%" fill="#fff"/>',
           '<g font-family="Noto Sans CJK SC, sans-serif">',
           text(30,40,title,25,weight=700),text(1010,40,unit,16,anchor="end")]
    for i,name in enumerate(series):
        x=30+310*i
        items += [f'<rect x="{x}" y="69" width="16" height="16" rx="3" fill="{colors[i]}"/>',
                  text(x+25,83,name)]
    largest=max(max(values) for values in series.values()) or 1
    for j,label in enumerate(labels):
        origin=top+j*stride
        items.append(text(178,origin+15*len(series)+6,label,anchor="end"))
        for i,values in enumerate(series.values()):
            n=values[j]
            width=655*n/largest
            value=f"{n:,.0f}" if isinstance(n,int) else f"{n:,.3f}".rstrip("0").rstrip(".")
            y=origin+30*i
            items += [f'<rect x="200" y="{y+4}" width="{width:.2f}" height="21" rx="2" fill="{colors[i]}"/>',
                      text(211+width,y+21,value,15)]
    items.extend([text(30,height-23,note,14,"#546777"),"</g></svg>"])
    out.write_text("\n".join(items)+"\n")
    write_pdf(out)


def micro_charts(out,data):
    out.mkdir(exist_ok=True,parents=True)
    r=data["cases"]
    def chart(name,title,unit,keys,labels,fields,note):
        bars(out/(name+".svg"),title,unit,labels,
             {label:[fn(r[k]) for k in keys] for label,fn in fields.items()},note)
    periods={"首次执行":lambda x:x[0]["cycles"],"重复执行":lambda x:x[1]["cycles"]}
    hit={"重复执行":lambda x:x[1]["hit_rate"]*100}
    ratios=[0,1,5,10,25,50,75,100]
    keys=[f"ratio_{n}" for n in ratios]
    labels=[f"{n}%" for n in ratios]
    note="32 KiB 合成容量，128 B 缓存行，2 路组相联。0% 旁路，命中率按零计。"
    chart("capacity-hit","缓存占比与命中率","%",keys,labels,hit,note)
    chart("capacity-cycles","缓存占比与执行周期","GPU 周期，含排空",keys,labels,periods,note)
    keys=[f"line_{n}" for n in [128,256,512,1024,4096,16384,65536]]
    labels=["128 B","256 B","512 B","1 KiB","4 KiB","16 KiB","64 KiB"]
    note="每次加载访问 128 B，每次执行共 16 个不同块。读取放大为后端实际读字节数与请求字节数之比。"
    chart("line-read","缓存粒度与读取放大","倍",keys,labels,{"首次执行":lambda x:x[0]["amplification"]},note)
    chart("line-cycles","缓存粒度与执行周期","GPU 周期，含排空",keys,labels,periods,note)
    for prefix,names,title in [("ways",[1,2,4,8,16],"相联度"),("policy",["lru","fifo","random"],"替换策略")]:
        chart(prefix,title+"对冲突访问的影响","GPU 周期，含排空",[f"{prefix}_{n}" for n in names],
              [str(n).upper() for n in names],periods,"16 个块映射到同一组。策略对比固定 8 路，随机种子为 1。")
    keys=["forward_sram","forward_hbm","reread_sram","reread_hbm"]
    labels=["转发 · SRAM","转发 · HBM","重读 · SRAM","重读 · HBM"]
    chart("tag-miss","Tag 位置与缺失处理","GPU 周期，含排空",keys,labels,periods,
          "16 路组相联，每次 HBM Tag 查询读 256 B。重读模式在写入完成后访问 HBM。")
    chart("traffic","HBM 读取和填充流量","字节",keys,labels,
          {"首次数据写入":lambda x:x[0]["fill_bytes"],"首次元数据读写":lambda x:x[0]["tag_read_bytes"]+x[0]["tag_write_bytes"],
           "首次填充后重读":lambda x:x[0]["reread_bytes"]},"只读串行微基准。每组的 DRAM 事务计数均与缓存控制器交叉核对。")
    chart("reuse","同 Bank 重复访问","GPU 周期，含排空",["control","reuse"],["无缓存","128 B 缓存行"],periods,
          "16 个页竞争同一 Bank 的内部缓存。第二次执行开始时已完成第一次的全部填充。")
    chart("overlap","计算与访存重叠","GPU 周期，含排空",
          [f"{mode}_{group}_cache" for group in ("no_compute","default") for mode in ("serial","parallel")],
          ["串行 · 无计算","并行 · 无计算","串行 · 有计算","并行 · 有计算"],periods,
          "目标页分散到不同通道。计算组每个计算线程执行 8192 次迭代。")


def workload_charts(out,data):
    out.mkdir(exist_ok=True,parents=True)
    checkrows={(r["kernel"],r["mode"],r["launch"]):r for r in data["rows"] if r["stage"]=="full"}
    labels=["5548","5563","7979","7993"]
    modes={"原生 HBM":"native","无缓存 HBF":"bypass","HBM 缓存":"cache"}
    def field(m,k):
        return [checkrows[n,m,1][k] for n in labels]
    note="依次为 prefill 的 o_proj、down_proj 和 decode 的 o_proj、down_proj。各组取首次全 CTA 执行。"
    def draw(name,title,unit,series):
        bars(out/(name+".svg"),title,unit,labels,series,note)
    draw("qwen-cycles","Qwen3-8B 执行周期","GPU 周期，含排空",{k:field(m,"cycles") for k,m in modes.items()})
    draw("qwen-speedup","相对无缓存 HBF 的加速比","倍，低于 1 表示变慢",{"HBM 缓存":field("cache","speedup")})
    for key,title,unit in [("media_bytes","HBF 后端读取量","字节"),("senses","HBF Sense 次数","次")]:
        draw("qwen-"+key,title,unit,{k:field(m,key) for k,m in modes.items() if m!="native"})
    draw("qwen-hbm","HBM 数据流量组成","字节",{
        "普通显存":[x+y for x,y in zip(field("cache","ordinary_reads"),field("cache","ordinary_writes"))],
        "命中读取":field("cache","hit_bytes"),"缓存填充":field("cache","fill_bytes")})
    draw("qwen-bw","平均 HBM 带宽利用率","%",{k:[100*x for x in field(m,"hbm_util")] for k,m in modes.items()})
    bars(out/"qwen-hot.svg","7979 跨 kernel 复用","GPU 周期，含排空",["首次执行","重复执行"],
         {k:[checkrows["7979",m,i]["cycles"] for i in (1,2)] for k,m in modes.items() if m!="native"},
         "两组均在本组进程内连续回放两次相同轨迹，HBF 权重访问绕过原有 L2。")


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path, help="Directory containing timing.json and/or audit.json")
    parser.add_argument("--out", type=Path, help="Figure directory (default: RESULTS/figures)")
    args = parser.parse_args()
    out = args.out or args.results / "figures"
    sources = [(args.results / "timing.json", micro_charts), (args.results / "audit.json", workload_charts)]
    if not any(path.is_file() for path, _ in sources):
        parser.error("Expected timing.json or audit.json")
    for path, draw in sources:
        if path.is_file():
            data = json.loads(path.read_text())
            if data.get("status") != "PASS":
                parser.error(f"Results did not pass validation: {path}")
            draw(out, data)
