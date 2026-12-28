# SPDX-License-Identifier: GPL-2.0-only
"""Prototype gates for the two registered services; no ELF or IR transformations."""
import re
import struct
from pathlib import Path

from profile import DOMAINS, OPERATIONS, PROPOSE, SNAPSHOT, admit, require


VAR = r"%[-.$\w]+"
LABEL = r'(?:"[^";]+"|[-.$\w]+)'
VALUE = rf"(?:{VAR}|\d+)"
COND = r"(?:a|ae|b|be|g|ge|l|le|e|ne|z|nz|s|ns)"


def alignment(text, localized):
    key = "override-stack-alignment"
    if not localized:
        require(key not in text, "pre-existing stack alignment")
        return
    lists = re.findall(r"^!llvm\.module\.flags = !\{([^}]*)\}$", text, re.M)
    definitions = re.findall(r'^(!\d+) = !\{i32 1, !"override-stack-alignment", i32 8\}$',
                             text, re.M)
    require(len(lists) == len(definitions) == text.count(key) == 1
            and lists[0].split(", ").count(definitions[0]) == 1, "missing unique active stack ABI")


def reachable_ir(key, text, localized=False):
    """Call only after LLVM verification. Unknown optimizer shapes fail closed."""
    b, _ = admit(key)
    heads = re.findall(r"^define .*", text, re.M)
    decls = re.findall(r"^declare .*", text, re.M)
    require(len(heads) == 1 and len(decls) == 2, "wrong reachable functions")
    header = re.fullmatch(rf"define (?:dso_local )?hidden (?:noundef )?i64 @{b.entry}"
                          rf"\(i64 ({VAR})\)(?: local_unnamed_addr)? #(\d+) \{{", heads[0])
    require(header, "unexpected entry ABI")
    token = header[1]
    visibility = r"(?:dso_local )?hidden " if localized else ""
    for op, args in ((SNAPSHOT, "i64"), (PROPOSE, "i64, i32")):
        require(sum(bool(re.fullmatch(rf"declare {visibility}i64 @{op}\({args}\)"
                                      r"(?: local_unnamed_addr)? #\d+", d)) for d in decls) == 1,
                "unexpected operation ABI")
    groups = dict(re.findall(r"^attributes #(\d+) = \{ (.*) \}$", text, re.M))
    for signature in heads + decls:
        flags = groups[re.search(r"#(\d+)", signature)[1]]
        require("nounwind" in flags.split(), "unwind enabled")
    require("noredzone" in groups[header[2]].split(), "red zone enabled")
    require(not re.search(r"^@|^module asm|target-features|thread_local|uwtable|personality|"
                          r"\b(?:poison|undef|unreachable|invoke|ptr|alloca|load|store|musttail)\b",
                          text, re.M), "stateful or undefined operation")
    require(all(cpu == "x86-64" for cpu in re.findall(r'"target-cpu"="([^"]*)"', text)), "CPU")
    alignment(text, localized)
    if localized:
        require("nonlazybind" not in text, "unqualified localization")
    lines = [s.split(";", 1)[0].strip() for s in text.split(heads[0], 1)[1].split("\n}", 1)[0].splitlines()]
    blocks, values, calls = {}, {}, []
    for line in filter(None, lines):
        if line.endswith(":"):
            label = line[:-1]
            require(re.fullmatch(LABEL, label) and label not in blocks, "bad label")
            blocks[label] = ([], [])
            continue
        require(blocks, "unnamed entry")
        effects, targets = blocks[label]
        lhs, _, op = line.rpartition(" = ")
        call = re.fullmatch(rf"(?:tail )?call i64 @({SNAPSHOT}|{PROPOSE})"
                            rf"\(i64 {re.escape(token)}(?:, i32 ({VALUE}))?\)(?: #\d+)?", op)
        if call:
            require(bool(call[2]) == (call[1] == PROPOSE), "call arity")
            calls.append((call[1], call[2]))
            effects.append(call[1])
            continue
        require(token not in re.findall(VAR, op) and not re.search(r"[@<>]|\basm\b", op)
                and op.split()[0] in ("icmp", "br", "phi", "select", "ret", "trunc", "zext", "sext"),
                "unreviewed operation or token escape")
        if op.startswith("br "):
            targets.extend(re.findall(rf"label %({LABEL})", op))
            require(len(targets) in (1, 2), "invalid branch")
        elif lhs:
            values[lhs] = op
    require(sorted(n for n, _ in calls) == sorted(OPERATIONS), "wrong imports")
    todo = [(next(iter(blocks)), (), ())]
    visited, exits = set(), set()
    while todo:
        label, path, trace = todo.pop()
        require(label in blocks and label not in path and len(path) < 16, "non-finite flow")
        visited.add(label)
        ops, targets = blocks[label]
        trace += tuple(ops)
        require(trace == OPERATIONS[:len(trace)], "out-of-order effects")
        if not targets:
            exits.add(trace)
        todo.extend((target, path + (label,), trace) for target in targets)
    require(exits == {(SNAPSHOT,), OPERATIONS} and visited == blocks.keys(), "wrong operation paths")

    def possible(value, seen):
        if value.isdecimal():
            return {int(value)}
        require(value not in seen and value in values, "unknown proposal source")
        op = values[value]
        select = re.fullmatch(rf"select i1 {VAR}, i32 ({VALUE}), i32 ({VALUE})", op)
        if select:
            incoming = select.groups()
        elif re.fullmatch(rf"zext i1 {VAR} to i32", op):
            return {0, 1}
        else:
            item = rf"\[ ({VALUE}), %{LABEL} \]"
            require(re.fullmatch(rf"phi i32 {item}(?:, {item})*", op), "unproven proposal range")
            incoming = re.findall(item, op)
        return set().union(*(possible(v, seen | {value}) for v in incoming))

    candidates = possible(dict(calls)[PROPOSE], set())
    require(candidates and candidates <= b.outcomes, "candidate outside authored choices")
    return tuple(filter(None, lines))


def c_types(run, runtime):
    """Read the actual compiled definitions, rejecting missing or ambiguous records."""
    dies, parents = {}, []
    for line in run("llvm-dwarfdump", "--debug-info", runtime).splitlines():
        m = re.match(r"^(0x[0-9a-f]+):(\s+)(DW_TAG_\w+|NULL)", line)
        if m:
            depth = len(m[2])
            while parents and parents[-1][0] >= depth:
                parents.pop()
            if m[3] == "NULL":
                continue
            node = {"tag": m[3], "children": []}
            dies[int(m[1], 16)] = node
            if parents:
                parents[-1][1]["children"].append(node)
            parents.append((depth, node))
        elif parents:
            field = re.match(r"\s+DW_AT_(\w+)\s+\((.*)\)", line)
            if field:
                parents[-1][1][field[1]] = field[2]

    def scalar(node):
        for _ in range(12):
            ref = re.match(r"0x[0-9a-f]+", node.get("type", ""))
            require(ref and int(ref[0], 16) in dies, "missing C type")
            node = dies[int(ref[0], 16)]
            if node["tag"] == "DW_TAG_base_type":
                return node["encoding"], int(node["byte_size"], 0)
            require(node["tag"] == "DW_TAG_typedef", "non-scalar C type")
        raise ValueError("type cycle")

    for name, widths in ((SNAPSHOT, (8,)), (PROPOSE, (8, 4))):
        defs = [node for node in dies.values() if node["tag"] == "DW_TAG_subprogram"
                and node.get("name") == f'"{name}"' and "low_pc" in node and "declaration" not in node]
        require(len(defs) == 1, "ambiguous C definition")
        args = [c for c in defs[0]["children"] if c["tag"] == "DW_TAG_formal_parameter"]
        require(not any(c["tag"] == "DW_TAG_unspecified_parameters" for c in defs[0]["children"])
                and scalar(defs[0]) == ("DW_ATE_signed", 8)
                and [scalar(arg) for arg in args] == [("DW_ATE_unsigned", n) for n in widths],
                "wrong C prototype")


def function(run, path, name, final=False):
    records = [line.split() for line in run("llvm-readelf", "-Ws", path).splitlines()
               if line.split() and line.split()[-1] == name]
    require(len(records) == 1, "ambiguous symbol " + name)
    row = records[0]
    require(len(row) == 8 and row[3] == "FUNC" and row[6].isdigit() and int(row[2]) > 0,
            "missing definition")
    require(row[5] == "HIDDEN" and (row[4] == "GLOBAL" or (final and row[4] == "LOCAL")),
            "weak or preemptible definition")
    return int(row[1], 16), int(row[2])


def disassemble(run, path, name, location):
    base, length = location
    pc, rows = base, {}
    for line in run("llvm-objdump", "-dz", "--disassemble-symbols=" + name, path).splitlines():
        m = re.fullmatch(r"\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s+)+)(\S+)(.*)", line)
        if m and base <= int(m[1], 16) < base + length:
            require(int(m[1], 16) == pc, "missing instruction")
            data = bytes.fromhex(m[2])
            rows[pc - base] = data, m[3], m[4].split("#")[0].strip()
            pc += len(data)
    require(rows and pc == base + length, "incomplete disassembly")
    return rows


def machine(rows, rel, reported):
    pending = [(0, (), (), False)]
    seen, outcomes = {}, set()
    peak = 0
    while pending:
        pc, saves, trace, fp = pending.pop()
        require(pc in rows, "bad instruction boundary")
        require(pc not in seen or seen[pc] == (saves, fp), "mismatched stack join")
        seen[pc] = saves, fp
        raw, ins, args = rows[pc]
        if ins == "retq":
            require(raw == b"\xc3" and not saves and not fp, "unbalanced return")
            outcomes.add(trace)
            continue
        if ins == "callq":
            require(fp and raw == b"\xe8\0\0\0\0" and pc in rel, "unapproved call")
            trace += (rel[pc],)
            require(trace == OPERATIONS[:len(trace)], "wrong operation sequence")
        elif re.fullmatch("j" + COND + "|jmp", ins):
            dest = re.match(r"0x([0-9a-f]+)", args)
            require(dest and int(dest[1], 16) > pc, "indirect or backward edge")
            pending.append((int(dest[1], 16), saves, trace, fp))
            if ins == "jmp":
                continue
        elif ins in ("pushq", "popq"):
            require(args in ("%rbx", "%rbp", "%r12", "%r13", "%r14", "%r15"), "unexpected spill")
            if ins == "pushq":
                require(args not in saves, "duplicate save")
                saves += (args,)
            else:
                require(saves and saves[-1] == args, "unbalanced restore")
                saves = saves[:-1]
                if args == "%rbp":
                    fp = False
        elif ins == "movq" and args == "%rsp, %rbp":
            require(saves == ("%rbp",) and not fp, "wrong frame")
            fp = True
        else:
            require(re.fullmatch(rf"(?:mov|cmp|test|xor|or|and|neg|cmov{COND})[bwlq]|"
                                 rf"mov[zs][bwl][wlq]|set{COND}", ins)
                    and not re.search(r"[():*]|%[er]?(?:sp|bp|ip)|%[xyz]?mm", args)
                    and all(a.strip().startswith(("%", "$")) for a in args.split(",")),
                    "unapproved machine instruction")
        peak = max(peak, len(saves) * 8)
        pending.append((pc + len(raw), saves, trace, fp))
    require(seen.keys() == rows.keys() and outcomes == {(SNAPSHOT,), OPERATIONS}, "unexpected paths")
    require(peak == reported and peak <= 64, "frame mismatch")


def allocated_sections(data, index, length):
    # Numeric ELF64 little-endian section headers. Reject extended numbering.
    require(len(data) >= 64 and data[:7] == b"\x7fELF\x02\x01\x01"
            and struct.unpack_from("<HH", data, 16) == (1, 62), "wrong ELF header")
    start = struct.unpack_from("<Q", data, 40)[0]
    stride, count, names = struct.unpack_from("<HHH", data, 58)
    require(stride == 64 and 64 <= start and start + stride * count <= len(data)
            and 0 < names < count < 0xff00 and 0 < index < count, "invalid section table")
    rows = list(struct.iter_unpack("<IIQQQQIIQQ", data[start:start + stride * count]))
    require(not any(rows[0]) and rows[names][1] == 3, "missing ELF string table")
    for row in rows:
        require(row[1] == 8 or row[4] + row[5] <= len(data), "truncated section")
    strings = data[rows[names][4]:rows[names][4] + rows[names][5]]
    text = rows[index]
    require([i for i, row in enumerate(rows) if row[2] & 2] == [index]
            and text[1:4] == (1, 6, 0) and text[5] == length
            and strings.startswith(b".text\0", text[0]), "unexpected allocated contents")


def inspect(run, key, obj, usage):
    """Use actual output files. run receives the trusted LLVM tool name and arguments."""
    b, _ = admit(key)
    info = run("llvm-readelf", "-WhS", obj)
    require("X86-64" in info and "ELF64" in info and re.search(r"Type:\s+REL\b", info)
            and not re.search(r"\.(?:got|plt|eh_frame|tdata|tbss|init_array|fini_array|"
                              r"gcc_except_table|dynamic|data|bss|rodata|stack_sizes)\b", info),
            "wrong policy ELF")
    symbols = [line.split() for line in run("llvm-readelf", "-Ws", obj).splitlines()]
    symbols = [r for r in symbols if len(r) >= 8 and re.fullmatch(r"\d+:", r[0])
               and r[3] not in ("SECTION", "FILE")]
    require(len(symbols) == 3 and {r[7] for r in symbols if r[4:7] == ["GLOBAL", "HIDDEN", "UND"]}
            == set(OPERATIONS), "foreign symbols")
    base, length = function(run, obj, b.entry)
    require(base == 0, "policy not at section start")
    index = next(row[6] for row in symbols if row[7] == b.entry)
    allocated_sections(Path(obj).read_bytes(), int(index), length)
    relocs = run("llvm-readelf", "-Wr", obj)
    require(re.findall(r"Relocation section '([^']+)'", relocs) == [".rela.text"], "unexpected relocations")
    rel = {}
    for line in relocs.splitlines():
        if "R_X86_64_" in line:
            fields = line.split()
            offset = int(fields[0], 16) - 1
            require(fields[2] in ("R_X86_64_PC32", "R_X86_64_PLT32") and fields[4] in OPERATIONS
                    and fields[5:] == ["-", "4"] and offset not in rel, "wrong fixup")
            rel[offset] = fields[4]
    require(sorted(rel.values()) == sorted(OPERATIONS), "wrong call set")
    rows = disassemble(run, obj, b.entry, (base, length))
    frame = re.fullmatch(rf"[^\n]*:{b.entry}\t(\d+)\tstatic\n", Path(usage).read_text())
    require(frame, "missing static frame report")
    machine(rows, rel, int(frame[1]))
    return rows, rel


def final(run, key, image, original, rel, site):
    """Compare a previously checked object against same-job vmlinux.unstripped."""
    b, _ = admit(key)
    targets = {n: function(run, image, n, True) for n in (b.entry, b.wrapper, *OPERATIONS)}
    require(len(set(v[0] for v in targets.values())) == 4, "folded symbols")
    entry = targets[b.entry][0]
    require(entry >= 0xffffffff80000000, "invalid kernel address")
    linked = disassemble(run, image, b.entry, targets[b.entry])
    require(linked.keys() == original.keys(), "changed linked layout")

    def destination(address, data):
        require(len(data) == 5 and data[0] == 0xe8, "not a direct call")
        return address + 5 + struct.unpack("<i", data[1:])[0]

    for pc, (raw, _, _) in linked.items():
        if pc in rel:
            require(destination(entry + pc, raw) == targets[rel[pc]][0], "wrong shim destination")
        else:
            require(raw == original[pc][0], "linked instruction changed")
    wrapper = disassemble(run, image, b.wrapper, targets[b.wrapper])
    sites = [pc for pc, (raw, ins, _) in wrapper.items() if ins == "callq"
             and destination(targets[b.wrapper][0] + pc, raw) == entry]
    require(sites == [site], "missing unique direct wrapper call")


def kernel_config(path):
    text = path.read_text()
    enabled = set(re.findall(r"^CONFIG_(\w+)=y$", text, re.M))
    active = set(re.findall(r"^CONFIG_(\w+)=[ym]$", text, re.M))
    required = set(("SAMPLES SAMPLE_BLOOD_SCOPED_VALUE BLOOD KUNIT X86_64 CC_IS_CLANG "
                    "AS_IS_LLVM LD_IS_LLD FRAME_POINTER UNWINDER_FRAME_POINTER "
                    "STACK_VALIDATION OBJTOOL OBJTOOL_WERROR").split())
    forbidden = set(("LTO CFI X86_KERNEL_IBT CALL_PADDING MITIGATION_RETHUNK MITIGATION_SLS "
                     "MITIGATION_CALL_DEPTH_TRACKING KASAN KMSAN KCSAN UBSAN KCOV GCOV_KERNEL "
                     "KLP_BUILD FUNCTION_TRACER DEBUG_INFO_SPLIT DEBUG_INFO_REDUCED "
                     "SHADOW_CALL_STACK AUTOFDO_CLANG PROPELLER_CLANG").split())
    bad = (required - enabled) | (active & forbidden)
    require(not bad, "unsupported configuration: " + ", ".join(sorted(bad)))


def runtime_contract(run, runtime, config):
    """Required before localizing either import, and again at final link."""
    kernel_config(config)
    tests = runtime.with_name("tests.o")
    test_info = run("llvm-readelf", "-WhS", tests)
    require("X86-64" in test_info and "ELF64" in test_info and re.search(r"Type:\s+REL\b", test_info)
            and ".symtab" in test_info, "missing test object evidence")
    protected = {*OPERATIONS, *(admit(key)[0].entry for key in DOMAINS)}
    for mode in ("-Ws", "-Wr"):
        require(not protected.intersection(run("llvm-readelf", mode, tests).split()),
                "test object bypasses the trusted wrappers")
    info = run("llvm-readelf", "-WhS", runtime)
    require("X86-64" in info and "ELF64" in info and re.search(r"Type:\s+REL\b", info),
            "wrong runtime object")
    c_types(run, runtime)
    bindings = [admit(key)[0] for key in DOMAINS]
    locations = {name: function(run, runtime, name)
                 for name in (*OPERATIONS, *(b.wrapper for b in bindings))}
    usage = {}
    for line in runtime.with_suffix(".su").read_text().splitlines():
        source, size, kind = line.split("\t")
        name = source.rsplit(":", 1)[-1]
        require(kind == "static" and name not in usage and 0 <= int(size) <= 512,
                "unqualified C frame")
        usage[name] = int(size)
    require(locations.keys() <= usage.keys(), "missing C frame")
    entries = {b.entry: b for b in bindings}
    table = run("llvm-readelf", "-Ws", runtime).splitlines()
    for name in entries:
        refs = [s.split() for s in table if s.split() and s.split()[-1] == name]
        require(len(refs) == 1 and refs[0][4:7] == ["GLOBAL", "HIDDEN", "UND"],
                "expected hidden policy import")
    sites = {}
    section = None
    for line in run("llvm-readelf", "-Wr", runtime).splitlines():
        if line.startswith("Relocation section"):
            section = line.split("'")[1]
        elif "R_X86_64_" in line:
            fields = line.split()
            name = fields[4]
            if name not in (*entries, *OPERATIONS) or section.startswith(".rela.debug"):
                continue
            require(section == ".rela.text" and name in entries and name not in sites
                    and fields[2] in ("R_X86_64_PC32", "R_X86_64_PLT32")
                    and fields[5:] == ["-", "4"], "unreviewed runtime edge")
            wrapper = entries[name].wrapper
            offset = int(fields[0], 16) - locations[wrapper][0] - 1
            rows = disassemble(run, runtime, wrapper, locations[wrapper])
            require(offset in rows and rows[offset][0] == b"\xe8\0\0\0\0", "wrong wrapper")
            sites[name] = offset
    require(sites.keys() == entries.keys(), "missing wrapper")
    return sites


def linked_pair(run, directory, image):
    """Fixed same-job artifact names; additional whole-image review is mandatory."""
    info = run("llvm-readelf", "-WhS", image)
    require(image.name == "vmlinux.unstripped" and "X86-64" in info and "ELF64" in info
            and re.search(r"Type:\s+EXEC\b", info), "wrong kernel image")
    sites = runtime_contract(run, directory / "scope.o", image.parent / "include/config/auto.conf")
    names = list(OPERATIONS)
    for key in DOMAINS:
        b, _ = admit(key)
        names.extend((b.entry, b.wrapper))
        rows, rel = inspect(run, key, directory / (key + ".o"), directory / (key + ".su"))
        final(run, key, image, rows, rel, sites[b.entry])
    require(len({function(run, image, n, True)[0] for n in names}) == len(names),
            "folded consumer or service")
