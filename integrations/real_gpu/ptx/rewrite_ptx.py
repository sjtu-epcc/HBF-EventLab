"""Compiler-independent PTX pass for first-touch reads of registered immutable ranges."""
import re

UNITS = ("convert", "mmvf", "binbcast", "getrows")
SITES_PER_UNIT = 32768
LOAD = re.compile(
    r"^\s*(?:(@!?%\w+)\s+)?(ld(?:\.volatile)?\.global(?:\.[\w:]+)+)\s+"
    r"[^;]+?,\s*\[\s*(%[\w$]+)(?:\s*([+-])\s*(-?(?:0[xX][\da-fA-F]+|\d+)))?\s*\]\s*;\s*(?://.*)?$"
)
GLOBAL_LOAD = re.compile(r"^\s*(?:@!?%\w+\s+)?ld(?:\.[\w:]+)*?\.global\b")
TYPE = re.compile(r"\.(?:[sufb](8|16|32|64|128)|f16x2)$")
VECTOR = re.compile(r"\.v(2|4|8)(?:\.|$)")
ENTRY = re.compile(r"(?<!\w)\.entry\s+([\w$]+)\s*\(")
FUNCTION = re.compile(r"(?<!\w)\.func(?:\s+\([^)]*\))?\s+([\w$]+)\s*\(")


def find_range(label: str, width: int) -> str:
    # Upper bound on sorted bases. Check the immediate successor for a load
    # starting outside the ranges, and recover the logical ordinal from the
    # matched record. Page/bitmap offsets and native load readiness stay intact.
    return f"""    mov.u64 %f_offset, 0;
    mov.u64 %f_end, %f_count;
{label}_lookup:
    setp.ge.u64 %f_test, %f_offset, %f_end;
    @%f_test bra {label}_bound;
    add.u64 %f_index, %f_offset, %f_end;
    shr.u64 %f_index, %f_index, 1;
    shl.b64 %f_pos, %f_index, 6;
    add.u64 %f_entry, %f_ranges, %f_pos;
    ld.global.u64 %f_base, [%f_entry];
    setp.lt.u64 %f_test, %f_actual, %f_base;
    @%f_test mov.u64 %f_end, %f_index;
    @!%f_test add.u64 %f_offset, %f_index, 1;
    bra {label}_lookup;
{label}_bound:
    setp.eq.u64 %f_test, %f_offset, %f_count;
    @%f_test bra {label}_candidate;
    shl.b64 %f_pos, %f_offset, 6;
    add.u64 %f_entry, %f_ranges, %f_pos;
    ld.global.u64 %f_base, [%f_entry];
    add.u64 %f_work, %f_actual, {width};
    setp.gt.u64 %f_test, %f_work, %f_base;
    @%f_test bra {label}_fault;
{label}_candidate:
    setp.eq.u64 %f_test, %f_offset, 0;
    @%f_test bra {label}_load;
    sub.u64 %f_index, %f_offset, 1;
    shl.b64 %f_pos, %f_index, 6;
    add.u64 %f_entry, %f_ranges, %f_pos;
    ld.global.u64 %f_base, [%f_entry];
    ld.global.u64 %f_size, [%f_entry+8];
    sub.u64 %f_offset, %f_actual, %f_base;
    setp.ge.u64 %f_test, %f_offset, %f_size;
    @%f_test bra {label}_load;
    ld.global.u64 %f_index, [%f_entry+32];
"""


def instrument_load(line: str, unit: str, site: int, match, width: int, detailed: bool, target_dest=None) -> str:
    label = f"GPU_RA_WEIGHT_{unit}_{site}"
    target_check = target_registers = ""
    if target_dest:
        from tile_site import ready_only
        target_check = ready_only(label, site, target_dest)
        target_registers = ".reg .b64 %tg,%tb,%tsize,%toff,%tpage,%tepoch,%tgen,%tticket,%tlane,%ti; .reg .b32 %tidx,%tst;"
    offset = match[5] or "0"
    delta = int(offset, 16 if offset.lstrip("-").lower().startswith("0x") else 10)
    if match[4] == "-":
        delta = -delta
    native_start = line.rfind("[", 0, match.start(3))
    native_end = line.index("]", match.end(3))
    native = line[:native_start] + "[%f_actual]" + line[native_end + 1:].rstrip()
    predicate = match[1]
    inverse = ("@" + predicate[2:] if predicate.startswith("@!") else "@!" + predicate[1:]) if predicate else ""
    check_predicate = f"{inverse} bra {label}_load;" if inverse else ""
    site_offset = (UNITS.index(unit) * SITES_PER_UNIT + site) * 8
    count_words = width // 2
    word_updates = "\n".join(f"    red.global.add.u32 [%f_ptr+{i * 4}], 1;" for i in range(count_words))
    observation = f"""
    shl.b64 %f_pos, %f_page_index, 6;
    ld.global.u64 %f_audit, [%f_root+24];
    add.u64 %f_audit, %f_audit, %f_pos;
    mov.u64 %f_timer, %globaltimer;
    red.global.max.u64 [%f_audit], %f_released;
    red.global.min.u64 [%f_audit+8], %f_timer;
    red.global.max.u64 [%f_audit+16], %f_timer;
    red.global.add.u64 [%f_audit+24], 1;
    red.global.add.u64 [%f_audit+32], {width};
    ld.global.u64 %f_ptr, [%f_root+32];
    shl.b64 %f_pos, %f_page_index, 8;
    add.u64 %f_ptr, %f_ptr, %f_pos;
    shr.u64 %f_pos, %f_in_page, 6;
    shl.b64 %f_pos, %f_pos, 2;
    add.u64 %f_ptr, %f_ptr, %f_pos;
    cvt.u32.u64 %f_bit, %f_in_page;
    shr.u32 %f_bit, %f_bit, 1;
    and.b32 %f_bit, %f_bit, 31;
    shl.b64 %f_mask, {(1 << count_words)-1}, %f_bit;
    mov.b64 {{%f_lo, %f_hi}}, %f_mask;
    red.global.or.b32 [%f_ptr], %f_lo;
    setp.ne.u32 %f_test, %f_hi, 0;
    @%f_test red.global.or.b32 [%f_ptr+4], %f_hi;
    ld.global.u64 %f_words, [%f_entry+24];
    setp.eq.u64 %f_test, %f_words, 0;
    @%f_test bra {label}_site;
    shl.b64 %f_pos, %f_offset, 1;
    add.u64 %f_ptr, %f_words, %f_pos;
{word_updates}
{label}_site:
    ld.global.u64 %f_ptr, [%f_root+40];
    shl.b64 %f_pos, %f_index, 20;
    add.u64 %f_ptr, %f_ptr, %f_pos;
    red.global.add.u64 [%f_ptr+{site_offset}], 1;
""" if detailed else ""
    return f"""
{{
    .reg .b64 %f_root, %f_ranges, %f_count, %f_index, %f_entry, %f_base, %f_size, %f_end;
    .reg .b64 %f_actual, %f_offset, %f_work, %f_page_index, %f_in_page, %f_pos, %f_ptr;
    .reg .b64 %f_header, %f_timer, %f_started, %f_request, %f_delay, %f_elapsed, %f_released;
    .reg .b64 %f_state;
    .reg .b64 %f_mask, %f_audit, %f_words;
    .reg .b32 %f_old, %f_status, %f_ticket, %f_queue, %f_bit, %f_lo, %f_hi;
    .reg .b64 %f_reason;
    .reg .pred %f_test, %f_owns;
    {target_registers}
    {check_predicate}
    add.u64 %f_actual, {match[3]}, {delta};
{target_check}
    ld.volatile.global.u64 %f_root, [gpu_ra_page_state_{unit}];
    setp.eq.u64 %f_test, %f_root, 0;
    @%f_test bra {label}_load;
    mov.u64 %f_reason, 1;
    mov.u64 %f_page_index, 0xffffffffffffffff;
    ld.global.u64 %f_ranges, [%f_root];
    ld.global.u64 %f_count, [%f_root+8];
{find_range(label, width)}{label}_match:
    mov.u64 %f_reason, 2;
    {f"bra {label}_fault;" if width % 2 or width > 64 else ""}
    setp.lt.u64 %f_test, %f_size, {width};
    @%f_test bra {label}_fault;
    sub.u64 %f_end, %f_size, {width};
    setp.gt.u64 %f_test, %f_offset, %f_end;
    @%f_test bra {label}_fault;
    ld.global.u64 %f_work, [%f_root+88];
    and.b64 %f_in_page, %f_offset, %f_work;
    setp.lt.u64 %f_test, %f_work, {width-1};
    @%f_test bra {label}_fault;
    sub.u64 %f_work, %f_work, {width-1};
    setp.gt.u64 %f_test, %f_in_page, %f_work;
    @%f_test bra {label}_fault;
    and.b64 %f_work, %f_offset, 1;
    setp.ne.u64 %f_test, %f_work, 0;
    @%f_test bra {label}_fault;
    ld.global.u64 %f_page_index, [%f_entry+16];
    ld.global.u32 %f_bit, [%f_root+96];
    shr.u64 %f_pos, %f_offset, %f_bit;
    add.u64 %f_page_index, %f_page_index, %f_pos;
    shl.b64 %f_pos, %f_page_index, 6;
    ld.global.u64 %f_state, [%f_root+80];
    shl.b64 %f_work, %f_page_index, 4;
    add.u64 %f_state, %f_state, %f_work;
    ld.acquire.gpu.global.u64 %f_released, [%f_state];
    setp.ne.u64 %f_test, %f_released, 0;
    @%f_test bra {label}_consume;

    ld.global.u64 %f_header, [%f_root+16];
    add.u64 %f_header, %f_header, %f_pos;
    mov.u64 %f_started, %globaltimer;
    ld.acquire.gpu.global.u32 %f_old, [%f_state+8];
    setp.eq.u32 %f_test, %f_old, 0;
    @%f_test atom.global.cas.b32 %f_old, [%f_state+8], 0, 1;
    setp.eq.u32 %f_owns, %f_old, 0;
    @%f_owns st.global.u64 [%f_header], %f_started;
    @%f_owns st.release.sys.global.u32 [%f_header+16], 1;
    @%f_owns ld.global.u64 %f_ptr, [%f_root+56];
    @%f_owns atom.global.add.u32 %f_ticket, [%f_ptr], 1;
    @%f_owns mul.wide.u32 %f_work, %f_ticket, 4;
    @%f_owns ld.global.u64 %f_ptr, [%f_root+48];
    @%f_owns add.u64 %f_ptr, %f_ptr, %f_work;
    @%f_owns cvt.u32.u64 %f_queue, %f_page_index;
    @%f_owns add.u32 %f_queue, %f_queue, 1;
    @%f_owns st.release.sys.global.u32 [%f_ptr], %f_queue;
{label}_poll:
    ld.acquire.sys.global.u32 %f_status, [%f_header+16];
    setp.eq.u32 %f_test, %f_status, 2;
    @%f_test bra {label}_host_done;
    mov.u64 %f_reason, 3;
    setp.eq.u32 %f_test, %f_status, 3;
    @%f_test bra {label}_fault;
    mov.u64 %f_timer, %globaltimer;
    sub.u64 %f_elapsed, %f_timer, %f_started;
    mov.u64 %f_reason, 4;
    setp.ge.u64 %f_test, %f_elapsed, 1000000000;
    @%f_test bra {label}_fault;
    nanosleep.u32 256;
    bra {label}_poll;
{label}_host_done:
    ld.global.u64 %f_request, [%f_header];
    ld.global.u64 %f_delay, [%f_header+8];
    mov.u64 %f_reason, 5;
    setp.gt.u64 %f_test, %f_delay, 1000000000;
    @%f_test bra {label}_fault;
{label}_deadline:
    mov.u64 %f_timer, %globaltimer;
    sub.u64 %f_elapsed, %f_timer, %f_request;
    setp.ge.u64 %f_test, %f_elapsed, %f_delay;
    @!%f_test bra {label}_deadline;
    ld.global.u64 %f_released, [%f_header+24];
    mov.u64 %f_reason, 6;
    sub.u64 %f_work, %f_actual, %f_in_page;
    setp.ne.u64 %f_test, %f_released, %f_work;
    @%f_test bra {label}_fault;
    st.release.gpu.global.u64 [%f_state], %f_released;
{label}_consume:
    add.u64 %f_actual, %f_released, %f_in_page;
{observation}    bra {label}_load;
{label}_fault:
    ld.global.u64 %f_ptr, [%f_root+64];
    atom.global.add.u64 %f_work, [%f_ptr], 1;
    setp.eq.u64 %f_owns, %f_work, 0;
    ld.global.u64 %f_ptr, [%f_root+72];
    mov.u64 %f_started, %globaltimer;
    @%f_owns st.global.u64 [%f_ptr+8], %f_actual;
    @%f_owns st.global.u64 [%f_ptr+16], %f_page_index;
    @%f_owns st.global.u64 [%f_ptr+24], %f_started;
    @%f_owns st.release.sys.global.u64 [%f_ptr], %f_reason;
{label}_fault_notice:
    mov.u64 %f_timer, %globaltimer;
    sub.u64 %f_elapsed, %f_timer, %f_started;
    setp.ge.u64 %f_test, %f_elapsed, 5000000;
    @%f_test bra {label}_trap;
    nanosleep.u32 100000;
    bra {label}_fault_notice;
{label}_trap:
    trap;
{label}_load:
{native}
{label}_after:
}}
"""


# Non-load operations may use ordinary CUDA memory. Guard their actual global
# operand. A new instruction spelling that cannot be classified fails at build.
MEMORY = re.compile(r"^\s*(?:(@!?%\w+)\s+)?((?:st|atom|red|cp\.async|ld)(?:\.[\w:]+)*)\s+(.*?)\s*;(?:\s*//.*)?\s*$")
ADDRESS = re.compile(r"\[\s*(%[\w$]+)\s*(?:([+-])\s*(-?(?:0[xX][0-9A-Fa-f]+|\d+)))?\s*\]")

def guard_immutable(line, unit, number, operation):
    predicate, opcode, operands = operation.groups()
    pieces = opcode.split(".")
    for space in ("param", "shared", "local", "const"):
        if space in pieces and "global" not in pieces:
            return line
    if opcode.startswith("cp.async.") and "global" not in pieces:
        # commit/wait instructions take no memory operand.
        if "[" not in operands:
            return line
    addresses = list(ADDRESS.finditer(operands))
    dtype = TYPE.search(opcode)
    vector = VECTOR.search(opcode)
    if opcode.startswith("cp.async.") and "global" in pieces and len(addresses) == 2:
        match = addresses[1]
        size = operands[match.end():].lstrip().lstrip(",").split(",")[0].strip()
        if size not in ("4", "8", "16"):
            raise ValueError(f"unsupported async copy size at {unit}:{number}")
        width = int(size)
    elif len(addresses) == 1 and dtype and "global" in pieces:
        match = addresses[0]
        width = (int(dtype[1])//8 if dtype[1] else 4) * (int(vector[1]) if vector else 1)
    else:
        raise ValueError(f"unclassified memory access at {unit}:{number}: {line.strip()}")
    label = f"GPU_RA_GUARD_{unit}_{number}"
    native = line.rstrip()
    inverse = ("@" + predicate[2:] if predicate.startswith("@!") else "@!" + predicate[1:]) if predicate else ""
    skip = f"{inverse} bra {label}_load;" if inverse else ""
    delta = int(match[3], 0) if match[3] else 0
    if match[2] == "-":
        delta = -delta
    return f"""
{{
    .reg .b64 %f_root, %f_ranges, %f_count, %f_index, %f_entry, %f_base, %f_size, %f_end;
    .reg .b64 %f_actual, %f_offset, %f_work, %f_pos, %f_ptr;
    .reg .pred %f_test;
    {skip}
    ld.volatile.global.u64 %f_root, [gpu_ra_page_state_{unit}];
    setp.eq.u64 %f_test, %f_root, 0;
    @%f_test bra {label}_load;
    add.u64 %f_actual, {match[1]}, {delta};
    ld.global.u64 %f_ranges, [%f_root];
    ld.global.u64 %f_count, [%f_root+8];
{find_range(label, width)}{label}_fault:
    ld.global.u64 %f_ptr, [%f_root+64];
    atom.global.add.u64 %f_work, [%f_ptr], 1;
    setp.eq.u64 %f_test, %f_work, 0;
    ld.global.u64 %f_ptr, [%f_root+72];
    @%f_test st.global.u64 [%f_ptr+8], %f_actual;
    @%f_test st.release.sys.global.u64 [%f_ptr], 7;
    trap;
{label}_load:
{native}
}}
"""

def rewrite(source: str, unit: str, variant: str = 'result') -> tuple[str, list[dict]]:
    if variant not in ("result", "detail"):
        raise ValueError(f"unknown PTX variant {variant}")
    if unit not in UNITS or not re.search(r"\.global\b[^;\n]*\bgpu_ra_page_state_" + re.escape(unit) + r"\b", source):
        raise ValueError(f"Missing device symbol in {unit}")
    output, sites = [], []
    target_site = None
    if unit == "getrows" and re.search(r"\.global\b[^;\n]*\bgpu_ra_target_tile_gate\b", source):
        from tile_site import source_load
        target_site = source_load(source, ENTRY, LOAD)
    entry = None
    for number, line in enumerate(source.splitlines(keepends=True), 1):
        function = ENTRY.search(line) or FUNCTION.search(line)
        if function:
            entry = function[1]
        if not GLOBAL_LOAD.match(line):
            op = MEMORY.match(line)
            output.append(guard_immutable(line, unit, number, op) if op else line)
            continue
        match = LOAD.match(line)
        type_width = TYPE.search(match[2]) if match else None
        if not type_width or not entry:
            raise ValueError(f"Cannot instrument {unit}:{number}: {line.strip()}")
        vector = VECTOR.search(match[2])
        width = (int(vector[1]) if vector else 1) * (int(type_width[1]) // 8 if type_width[1] else 4)
        site = len(sites)
        if site >= SITES_PER_UNIT:
            raise ValueError(f"Too many global load sites in {unit}")
        sites.append(dict(site=site, entry=entry, line=number, opcode=match[2], width=width,
                          instruction=line.strip()))
        target_dest = target_site[2] if target_site and number == target_site[0] else None
        if target_dest:
            sites[-1]["tile_gate"] = {"policy": "ready_only_v1", "source_parameter": 0, "index_parameter": 1,
                                      "output_parameter": 2, "address_check": "before_range_lookup_and_ready"}
        output.append(instrument_load(line, unit, site, match, width, variant == "detail", target_dest))
    if not sites:
        raise ValueError(f"No instrumentation sites in {unit}")
    return "".join(output), sites
