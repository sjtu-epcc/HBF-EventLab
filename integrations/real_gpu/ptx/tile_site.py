"""Identify the selected half load from the compiled scalar getrows argument and data flow."""
import re

REGISTER = re.compile(r"%[a-zA-Z]+[0-9]+\b")
PARAM = re.compile(r"_param_(\d+)\b")
SCALAR_F16_F32 = re.compile(r"^_Z\d+k_get_rows_floatI6__halffE")


def source_load(source, entry_re, load_re):
    entry = ""
    facts = {}
    found = []
    outputs = []
    for line_no, raw in enumerate(source.splitlines(), 1):
        decl = entry_re.search(raw)
        if decl:
            entry = decl[1]
            facts = {}
        if not SCALAR_F16_F32.match(entry):
            continue
        line = raw.strip().lstrip("{").strip()
        if line.startswith(("st.global.", "@")) and "st.global.f32" in line:
            regs = REGISTER.findall(line)
            if len(regs) >= 2:
                outputs.append((facts.get(regs[0], set()), facts.get(regs[1], set())))
        opcode = re.match(r"([\w.]+)\s+(%[a-zA-Z]+[0-9]+),\s*([^;]+);", line)
        if not opcode:
            continue
        op, dest, args = opcode.groups()
        terms = set().union(*(facts.get(reg, set()) for reg in REGISTER.findall(args)))
        if op.startswith("ld.param"):
            arg = PARAM.search(args)
            terms = {int(arg[1])} if arg else set()
        elif op.startswith("ld.global"):
            if op.endswith(".u32") and (terms & {0, 1, 2}) == {1}:
                terms = {"index-value"}
            elif op.endswith(".u16") and (terms & {0, 1, 2}) == {0} and "index-value" in terms and load_re.match(raw):
                found.append((line_no, entry, dest))
                terms = {"weight-value"}
            else:
                raise ValueError(f"Unclassified scalar getrows load at {entry}:{line_no}")
        facts[dest] = terms
    if len(found) != 1 or len(outputs) != 1 or (outputs[0][0] & {0, 1, 2}) != {2} or "weight-value" not in outputs[0][1]:
        raise ValueError("Cannot identify a unique F16 weight load and its separate F32 output")
    return found[0]


def ready_only(label, site, destination):
    # This block is reached with the compiler's actual address, before the legacy range lookup.
    return f"""
    ld.volatile.global.u64 %tg, [gpu_ra_target_tile_gate];
    setp.eq.u64 %f_test, %tg, 0;
    @%f_test bra {label}_live;
    ld.global.u64 %tb, [%tg];
    ld.global.u64 %tsize, [%tg+8];
    ld.global.u64 %toff, [%tg+16];
    ld.global.u64 %tpage, [%tg+24];
    ld.global.u64 %tepoch, [%tg+32];
    ld.global.u64 %tgen, [%tg+40];
    ld.global.u64 %tticket, [%tg+48];
    ld.global.u64 %tlane, [%tg+56];
    mov.u32 %tidx, %laneid;
    cvt.u64.u32 %ti, %tidx;
    setp.ge.u64 %f_test, %ti, %tlane;
    @%f_test bra {label}_target_fault;
    setp.eq.u64 %f_test, %tticket, 0;
    @%f_test bra {label}_target_fault;
    setp.eq.u64 %f_test, %tepoch, 0;
    @%f_test bra {label}_target_fault;
    setp.eq.u64 %f_test, %tgen, 0;
    @%f_test bra {label}_target_fault;
    shl.b64 %ti, %ti, 1;
    add.u64 %ti, %ti, %toff;
    add.u64 %f_work, %ti, 2;
    setp.gt.u64 %f_test, %f_work, %tsize;
    @%f_test bra {label}_target_fault;
    shr.u64 %f_work, %ti, 12;
    setp.ne.u64 %f_test, %f_work, %tpage;
    @%f_test bra {label}_target_fault;
    add.u64 %f_work, %tb, %ti;
    setp.ne.u64 %f_test, %f_actual, %f_work;
    @%f_test bra {label}_target_fault;
    ld.acquire.sys.global.u32 %tst, [%tg+64];
    setp.eq.u32 %f_test, %tst, 1;
    @%f_test atom.sys.global.cas.b32 %tst, [%tg+64], 1, 2;
    setp.eq.u32 %f_owns, %tst, 1;
    @%f_owns st.global.u64 [%tg+72], %tepoch;
    @%f_owns st.global.u64 [%tg+80], %tgen;
    @%f_owns st.global.u64 [%tg+88], %tticket;
    @%f_owns st.global.u64 [%tg+96], %tpage;
    mov.u64 %ti, {site};
    @%f_owns st.global.u64 [%tg+104], %ti;
    @%f_owns st.release.sys.global.u32 [%tg+64], 3;
    mov.u64 %f_started, %globaltimer;
{label}_target_poll:
    ld.acquire.sys.global.u32 %tst, [%tg+64];
    setp.eq.u32 %f_test, %tst, 4;
    @%f_test bra {label}_target_ready;
    setp.eq.u32 %f_test, %tst, 5;
    @%f_test bra {label}_target_fault;
    mov.u64 %f_timer, %globaltimer;
    sub.u64 %f_elapsed, %f_timer, %f_started;
    setp.ge.u64 %f_test, %f_elapsed, 1000000000;
    @%f_test bra {label}_target_timeout;
    nanosleep.u32 256;
    bra {label}_target_poll;
{label}_target_ready:
    ld.global.u64 %ti, [%tg+112];
    setp.ne.u64 %f_test, %ti, %tepoch;
    @%f_test bra {label}_target_fault;
    ld.global.u64 %ti, [%tg+120];
    setp.ne.u64 %f_test, %ti, %tgen;
    @%f_test bra {label}_target_fault;
    ld.global.u64 %ti, [%tg+128];
    setp.ne.u64 %f_test, %ti, %tticket;
    @%f_test bra {label}_target_fault;
    ld.global.u64 %ti, [%tg+136];
    setp.ne.u64 %f_test, %ti, %tpage;
    @%f_test bra {label}_target_fault;
    ld.global.u64 %ti, [%tg+144];
    shl.b64 %f_work, %tpage, 12;
    add.u64 %f_work, %f_work, %tb;
    setp.ne.u64 %f_test, %ti, %f_work;
    @%f_test bra {label}_target_fault;
    atom.sys.global.add.u32 %tst, [%tg+152], 1;
    bra {label}_load;
{label}_target_timeout:
    atom.sys.global.max.u32 %tst, [%tg+68], 2;
    bra {label}_target_suppress;
{label}_target_fault:
    atom.sys.global.max.u32 %tst, [%tg+68], 1;
{label}_target_suppress:
    mov.b16 {destination}, 0;
    bra {label}_after;
{label}_live:
"""
