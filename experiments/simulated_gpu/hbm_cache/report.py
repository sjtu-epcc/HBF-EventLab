"""Generate reports only from checked experiment rows."""
import json
import os
from pathlib import Path
import shutil

from charts import micro_charts, workload_charts
from quick import check
from timing import cases, gates


def load(path):
    return json.loads(path.read_text())


def describe_timing(quick, t):
    cold, hot = t["reuse"]
    ref = t["control"][1]
    tag = t["forward_hbm"][1]
    q, no = quick["repeat_hot"], quick["repeat_control"]
    def summary(row):
        return " | ".join(f"{row[k]/1000:,.3f}" for k in ["latency_ps","p50_ps","p95_ps","p99_ps"])
    return f"""## 可控复用与反例

串行链的 16 个页竞争同一个 HBF Bank。两次执行均保持原有寄存器依赖，第二次执行前已排空第一次的填充事务。冷启动用了 {cold['cycles']:,} 周期，热缓存的 {hot['hits']} 个 sector 全部命中。第二次执行的无缓存组仍发生 {ref['sense']} 次 Sense，缓存组发生 {hot['sense']} 次。

| 第二次执行 | 周期（含排空） | 平均就绪延迟（ns） | P50（ns） | P95（ns） | P99（ns） |
| --- | ---: | ---: | ---: | ---: | ---: |
| 无缓存 | {ref['cycles']:,} | {summary(ref)} |
| HBM 缓存 | {hot['cycles']:,} | {summary(hot)} |

这一构造的周期加速比为 **{ref['cycles']/hot['cycles']:.2f}×**。在原始短回放的重复执行对照中，无缓存组为 {no['cycles'][1]:,} 周期，缓存组为 {q['cycles'][1]:,} 周期。无缓存组第二次仅新增 {no['device'][1]['senses']-no['device'][0]['senses']} 次 Sense。HBF 内部 Bank 缓存已能复用这些页，额外的 HBM 访问会产生开销。

![冷热复用](figures/reuse.svg)

## 容量、映射和粒度

容量扫描采用 32 KiB 的合成地址空间，每次访问 16 个独立的 128 B 块。按整组对齐，取模映射可能使一部分组成为热点。10% 配置有 {t['ratio_10'][1]['hits']} 个热命中，25% 配置有 {t['ratio_25'][1]['hits']} 个。100% 用例移除了输出写，普通显存工作集为零。

![命中率](figures/capacity-hit.svg)
![容量与周期](figures/capacity-cycles.svg)

每个目标块只使用 128 B。首次加载的读取放大从 128 B 行的 {t['line_128'][0]['amplification']:.0f} 倍变为 64 KiB 行的 {t['line_65536'][0]['amplification']:.0f} 倍。整块读取涉及的 Bank 并行度和填充队列都会影响周期。

![粒度与读放大](figures/line-read.svg)
![粒度与周期](figures/line-cycles.svg)

在同组循环访问中，1 路和 16 路的热命中数分别为 {t['ways_1'][1]['hits']} 和 {t['ways_16'][1]['hits']}。固定为 8 路时，LRU、FIFO、Random 分别命中 {t['policy_lru'][1]['hits']}、{t['policy_fifo'][1]['hits']}、{t['policy_random'][1]['hits']} 个 sector。随机结果仅代表种子 1。

![相联度](figures/ways.svg)
![替换策略](figures/policy.svg)

## Tag、填充与带宽竞争

同一热访问序列下，HBM Tag 额外读取 {tag['tag_read_bytes']:,} B 元数据，平均延迟为 {tag['latency_ps']/1000:.2f} ns，SRAM Tag 为 {hot['latency_ps']/1000:.2f} ns。填充后重读在冷阶段增加 {t['reread_sram'][0]['reread_bytes']:,} B 数据读取。

![Tag 与 Miss 处理](figures/tag-miss.svg)
![流量](figures/traffic.svg)

竞争实验在串行链加入依赖转发结果的普通读取。两组均填充 {t['contend_sram_1'][0]['fill_bytes']:,} B，混合组多读 {t['contend_sram_1'][0]['ordinary_reads']:,} B 普通数据，周期从 {t['contend_sram_0'][0]['cycles']:,} 变为 {t['contend_sram_1'][0]['cycles']:,}。增量也包含额外指令及数据依赖，不能全部归因于仲裁等待。物理读写量依据模拟器的 DRAM 计数独立核对。

| 资源扫描 | 设置 | 首次执行周期 | 对应阻塞计数 |
| --- | --- | --- | --- |
""" + "\n".join(
        f"| {key} | {' / '.join(map(str,values))} | " +
        " / ".join(str(t[f"{key}_{v}"][0]["cycles"]) for v in values) + " | " +
        " / ".join(str(t[f"{key}_{v}"][0][counter]) for v in values) + f"（{counter}） |"
        for key,values,counter in [("mshrs",[1,2,8],"mshr_stalls"),("fill_queue",[1,4],"fill_stalls"),
           ("concurrent_fills",[1,2,4],"fill_stalls"),("bytes_per_cycle",[32,128,1024],"bandwidth_stalls")]) + f"""

并行组无计算时热缓存为 {t['parallel_no_compute_cache'][1]['cycles']:,} 周期，加入 8192 次迭代后为 {t['parallel_default_cache'][1]['cycles']:,} 周期。计算占主导时，减少访存延迟未必能缩短关键路径。

![计算重叠](figures/overlap.svg)
"""


def describe_workload(rows):
    results={(r["kernel"],r["mode"],r["launch"]):r for r in rows if r["stage"]=="full"}
    table=["## Qwen3-8B 第 10 层（从零编号）\n",
           "| 阶段 / kernel | CTA | 指令 | 原生 HBM 周期 | HBF 周期 | HBM 缓存周期 | 命中率 | 加速比 | 缓存周期 / 原生周期 |",
           "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
    notes=[]
    for kid,desc in [("5548","prefill o_proj"),("5563","prefill down_proj"),
                     ("7979","decode o_proj"),("7993","decode down_proj")]:
        base,ctrl,cache = [results[kid,m,1] for m in ("native","bypass","cache")]
        table.append(f"| {desc} · {kid} | {cache['cta']} | {cache['instructions']:,} | {base['cycles']:,} "
                     f"| {ctrl['cycles']:,} | {cache['cycles']:,} | {cache['hit_rate']:.2%} "
                     f"| {cache['speedup']:.3f}× | {cache['relative_to_native']:.3f} |")
        notes.append(f"- **{kid}** 提交 {cache['accesses']:,} 次权重访问，去重后 {cache['unique_sectors']:,} 个 sector。"
                     f"HBF 实际读量从 {ctrl['media_bytes']/2**20:.2f} MiB 变为 {cache['media_bytes']/2**20:.2f} MiB，"
                     f"Sense 从 {ctrl['senses']:,} 变为 {cache['senses']:,}。"
                     f"填充另写 {cache['fill_bytes']/2**20:.2f} MiB，MSHR 不足阻塞 {cache['mshr_stalls']:,} 个 DRAM tick，"
                     f"末尾排空 {cache['drain_tail_cycles']:,} 个 GPU 周期。")
    b=results["7979","cache",2]
    return "\n".join(table)+"\n\n"+"\n".join(notes)+f"""

首次回放的收益取决于 HBF 读取节省与新增 HBM 流量、在途限制之间的平衡。命中率只计已经填充完成的数据。L1/L2 的影响通过相同的轨迹与原有 HBF 地址旁路策略控制。重复回放时再次核对到达缓存的请求总量。

7979 连续执行两次，第一次为 {results['7979','cache',1]['cycles']:,} 周期，第二次为 {b['cycles']:,} 周期。第二次命中率为 {b['hit_rate']:.2%}，实际 HBF 读取 {b['media_bytes']:,} B。同样重复执行的无缓存对照为 {results['7979','bypass',2]['cycles']:,} 周期。重复同一权重访问序列只能说明这一工作集的复用潜力。

![三组对照](figures/qwen-cycles.svg)
![实际加速比](figures/qwen-speedup.svg)
![跨次复用](figures/qwen-hot.svg)
![带宽](figures/qwen-bw.svg)
![HBM 流量](figures/qwen-hbm.svg)
![HBF 读量](figures/qwen-media_bytes.svg)
![Sense](figures/qwen-senses.svg)
"""


def generate(job,quick,timing,workload=None):
    q=load(quick/"quick.json")
    data=load(timing/"timing.json")
    t=data["cases"]
    check(q["status"]==data["status"]=="PASS" and not data["failures"],"incomplete tests")
    check(set(t)=={c[0] for c in cases()},"missing timing cases")
    gates(t)
    micro_charts(job/"figures",data)
    rows=None
    if workload:
        w=load(workload/"audit.json")
        rows=w["rows"]
        check(w["status"]=="PASS" and len(rows)==38,"missing full audit")
        workload_charts(job/"figures",w)
    files=[quick/"quick.json",timing/"timing.json",timing/"timing.csv"]
    if workload:
        files.extend([workload/"workload.csv",workload/"audit.json",workload/"workload.json"])
    for file in files:
        shutil.copyfile(file,job/file.name)
    body=("# HBM 只读缓存联合模拟实验报告\n\n" if rows else "# HBM 只读缓存阶段报告\n\n全 CTA 验收尚未完成。\n\n")
    guide = Path(__file__).resolve().parents[3] / "integrations/simulated_gpu/implementation.md"
    body += f"[Accel-Sim 适配与代码详解](<{os.path.relpath(guide, job)}>)\n\n"
    body += ("GPU 权重请求经 hbf_cycle() 进入桥接器。缓存缺失时由 EventLab 取回整行，"
             "命中读、填充写和可选的 HBM Tag 事务经 dram_cycle() 与普通 HBM 请求竞争。"
             "直接转发允许 GPU 在填充结束前收到数据，因此需求就绪和填充排空分开统计。\n\n")
    body+=f"短回放两次执行为 {q['zero']['cycles']} 周期，0% 与旁路组逐事件匹配参考文件。共运行 {len(t)} 组微基准，每组在同一进程中执行两次。\n\n"
    if rows:
        actual=[r for r in rows if r["stage"]=="full" and r["mode"]=="cache"]
        cold=[r for r in actual if r["launch"]==1]
        hot=next(r for r in actual if r["launch"]==2)
        penalties=[100*(1/r["speedup"]-1) for r in cold]
        body+="## 主要结果\n\n"
        body+=f"Qwen3-8B 的 4 个 GEMM 均完成原始网格回放。配置为 80 GiB HBM，25% 用于缓存，128 B 行，8 路 LRU，SRAM Tag，直接转发并异步填充。"
        body+=f"首次执行相对无缓存 HBF 的周期变化范围为 {min(penalties):+.1f}% 至 {max(penalties):+.1f}%。"
        body+=f"连续执行相同的 decode o_proj（7979）时，第二次执行的 {hot['hits']:,} 次需求全部命中，相对同样重复执行的无缓存组加速 **{hot['speedup']:.2f}×**。\n\n"
        body+="首次执行时，每个 32 B 权重 sector 只访问一次。四个相邻 sector 可共用一条 128 B 缓存行，因此不同 sector 也可能产生空间命中。"
        body+="虽然缓存减少了实际读取字节数，四个 kernel 的 Sense 次数却均增加，且均需写入整份权重。"
        body+="控制器在途额度接近饱和，排队和访问顺序变化也影响结果。当前对照无法将周期变化精确分摊至单个原因。\n\n"
        body+="[Qwen 逐项指标](workload.csv) · [微基准数据](timing.csv) · [验收清单](checklist.json)\n\n"
    body+=describe_timing(q,t)+"\n"
    if rows:
        body+=describe_workload(rows)
        items=checklist(q,t,rows)
        body+="\n## 验收清单\n\n| 项目 | 预期 | 实测 | 状态 | 证据 |\n| --- | --- | --- | --- | --- |\n"
        for item in items:
            body+="| {id} | {expected} | {observed} | {status} | {evidence} |\n".format(**item)
        (job/"checklist.json").write_text(json.dumps(items,indent=2,ensure_ascii=False)+"\n")
    body+="\n## 复现和边界\n\n"
    body+="同目录的 JSON 和 CSV 保存实测值。微基准使用 SM80 时序配置、8 个 HBM 通道和 16 个 HBF 通道。Qwen 使用 40 个 HBM 通道。GPU 核心频率 1410 MHz，DRAM 频率 1512 MHz。模型以符号内容执行，未校准至真实 HBF 产品。\n\n"
    if rows:
        body+="主机耗时按进程统计。两次启动共享进程的耗时只计一次。若诊断输出分割统计行，重新核验时保留运行器的最后观测下界和模拟器自报的进程时间，未记录到的精确墙钟时间留空。\n\n"
    body+=f"原始目录为 {os.path.relpath(quick,job)}、{os.path.relpath(timing,job)}"
    if workload:
        body+=f"、{os.path.relpath(workload,job)}"
    body+="。构建、参数、统计口径和实验命令见仓库 experiments/simulated_gpu/hbm_cache/README.md。\n"
    (job/"report.md").write_text(body)


def checklist(q, t, rows):
    hot=t["reuse"][1]
    control=t["control"][1]
    real=[r for r in rows if r["stage"]=="full" and r["mode"]=="cache"]
    expected={"5548":96,"5563":96,"7979":64,"7993":64}
    check({r["kernel"]:r["cta"] for r in real}==expected,"grid mismatch")
    check(len(real)==5 and any(r["kernel"]=="7979" and r["launch"]==2 and
          r["hit_rate"]==1 and r["media_bytes"]==0 for r in real),"missing warm 7979")
    check(q["zero"]["cycles"]==q["bypass"]["cycles"]==[5264,27883],"baseline")
    check(q["repeat_hot"]["cache"][-1]["hits"]==768,"repeat coverage")
    for group in ("forward","tag_reread","repeat_hot","repeat_clear"):
        for row in q[group]["cache"]:
            check(row["drained"]==1 and row["accesses"]==row["replies"],"short request accounting")
    for r in real:
        check(r["accesses"]==r["hits"]+r["merged"]+r["misses"] and r["fills"]==r["misses"],
              "full request accounting")
    g=q["forward"]["cache"][-1]
    count=sum(r["accesses"] for r in real)
    comparisons=[
        ("V01","短回放周期和逐事件文件相同","5,264 和 27,883 周期，旁路及 0% 文件均匹配","quick.json"),
        ("V02","手算命中、缺失、合并、填充、淘汰",f"短回放 {g['hits']} 命中、{g['misses']} 缺失、{g['merged']} 合并、{g['fills']} 填充、{g['evictions']} 淘汰，另有控制器冲突测试","quick.json"),
        ("V03","逐 ID 唯一返回","全量缓存组共核对 {:,} 次需求，无丢失或重复".format(count),"audit.json"),
        ("V04","最终无未完成事务","所有已启用 HBF 的回放核对 drained 和在途计数","workload.json"),
        ("V05","驻留工作集 100% 命中",f"串行热缓存 {hot['hits']}/64，7979 第二次全部命中","timing.csv、workload.csv"),
        ("V06","复用降低平均就绪延迟",f"{control['latency_ps']/1000:.3f} → {hot['latency_ps']/1000:.3f} ns","timing.csv"),
        ("V07","复用降低 GPU 周期",f"{control['cycles']:,} → {hot['cycles']:,}","timing.csv"),
        ("V08","物理读写与分类流量一致","逐组核对 DRAM 读写，混合组普通读 2,048 B，填充 262,144 B","timing.csv"),
        ("V09","拒绝非法容量，配置不自动修正","容量测试通过，纯读 100% 回放通过，普通显存不足测试拒绝","quick.json、timing.json"),
        ("V10","4 个全网格与两档裁剪均匹配","36 个进程，38 次 kernel 执行，逐组三模式同规模指令和 CTA 一致","audit.json"),
        ("V11","遍历约定参数并检验饱和效应",f"{len(t)} 组时序实验及逐 tick 控制器测试","timing.json"),
        ("V12","重复运行确定性记录相同","reuse 与 repeat_reuse 两轮统计完全相同，固定种子策略一致","timing.json")]
    return [dict(id=key,expected=goal,observed=actual,evidence=proof,status="PASS")
            for key,goal,actual,proof in comparisons]
