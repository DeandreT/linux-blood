# SPDX-License-Identifier: GPL-2.0-only
"""Checks specific to the closed x86-64 direct resource sample."""

import re
import struct


ENTRY = "bk_resource_policy_v2"
WRAPPER = "bk_resource_invoke_v2"
SIZE = "bk_resource_size_v2"
READ = "bk_resource_read32_v2"
SHIMS = (SIZE, READ)
NAMES = (ENTRY, SIZE, READ, WRAPPER)
LABEL = r'(?:"[^"]+"|[-\w.$]+)'
VAR = r"%[-\w.$]+"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def config(path):
    enabled = set(re.findall(r"^CONFIG_(\w+)=y$", path.read_text(), re.M))
    required = set(("SAMPLES SAMPLE_BLOOD_DIRECT_RESOURCE BLOOD KUNIT X86_64 CC_IS_CLANG "
                    "AS_IS_LLVM LD_IS_LLD FRAME_POINTER UNWINDER_FRAME_POINTER "
                    "STACK_VALIDATION OBJTOOL OBJTOOL_WERROR").split())
    forbidden = set(("LTO CFI X86_KERNEL_IBT CALL_PADDING MITIGATION_RETHUNK "
                     "MITIGATION_SLS MITIGATION_CALL_DEPTH_TRACKING KASAN KMSAN KCSAN "
                     "UBSAN KCOV GCOV_KERNEL KLP_BUILD FUNCTION_TRACER DEBUG_INFO_SPLIT "
                     "DEBUG_INFO_REDUCED SHADOW_CALL_STACK AUTOFDO_CLANG PROPELLER_CLANG").split())
    bad = (required - enabled) | (enabled & forbidden)
    require(not bad, "unsupported direct profile settings: " + ", ".join(sorted(bad)))


def policy_ir(text, hidden):
    heads = re.findall(r"^define .*", text, re.M)
    decls = re.findall(r"^declare .*", text, re.M)
    require(len(heads) == 1 and len(decls) == 2, "unexpected policy closure")
    head = re.fullmatch(r"define (?:dso_local )?hidden "
                        r"(?:range\(i64 -9223372036854775808, 65536\) )?"
                        rf"(?:noundef )?i64 @{ENTRY}\(i64 ({VAR})\)"
                        r"(?: local_unnamed_addr)? #(\d+) \{", heads[0])
    require(head, "unexpected policy ABI")
    token = head[1]
    attrs = dict(re.findall(r"^attributes #(\d+) = \{ (.*) \}$", text, re.M))
    require("noredzone" in attrs.get(head[2], "").split(), "red zone enabled")
    scope = r"(?:dso_local )?hidden " if hidden else ""
    for name, params in ((SIZE, "i64"), (READ, "i64, i32")):
        matches = [d for d in decls if re.fullmatch(
            rf"declare {scope}i64 @{name}\({params}\)(?: local_unnamed_addr)? #\d+", d)]
        require(len(matches) == 1, "unexpected declaration: " + name)
    for line in heads + decls:
        group = re.search(r"#(\d+)", line)
        require(group and "nounwind" in attrs.get(group[1], "").split(), "missing nounwind")
    require(all(cpu == "x86-64" for cpu in re.findall(r'"target-cpu"="([^"]+)"', text)),
            "unexpected policy CPU")
    require(not re.search(r"^@|^module asm|thread_local|personality|uwtable|target-features|"
                          r"\b(?:poison|undef|unreachable|ptr|invoke|alloca|load|store|musttail)\b",
                          text, re.M), "unexpected policy state")
    body = text.split(heads[0], 1)[1].split("\n}", 1)[0]
    lines = [raw.split(";", 1)[0].strip() for raw in body.splitlines()]
    blocks = {}
    calls = []
    for line in filter(None, lines):
        if line.endswith(":"):
            label = line[:-1]
            require(label not in blocks and re.fullmatch(LABEL, label), "invalid block")
            blocks[label] = ([], [])
            continue
        require(blocks, "unnamed block")
        effects, targets = blocks[label]
        op = re.sub(rf"^{VAR} = ", "", line)
        if "call " in op:
            name = SIZE if "@" + SIZE + "(" in op else READ
            offset = ", i32 4" if name == READ else ""
            require(re.fullmatch(rf"(?:tail )?call i64 @{name}\(i64 {re.escape(token)}"
                                 + offset + r"\)(?: #\d+)?", op), "unexpected call or token")
            calls.append(name)
            effects.append(name)
        else:
            require(token not in re.findall(VAR, op) and not re.search(r"[@<>]|\basm\b", op)
                    and op.split()[0] in ("icmp", "br", "select", "and", "phi", "ret",
                                         "zext", "trunc", "sext"), "unexpected scalar operation")
            if op.startswith("br "):
                targets.extend(re.findall(rf"label %({LABEL})", op))
                require(len(targets) in (1, 2), "unrecognized branch")
    require(sorted(calls) == sorted(SHIMS), "unexpected operation count")
    todo = [(next(iter(blocks)), (), ())]
    visited, outcomes = set(), set()
    while todo:
        name, path, trace = todo.pop()
        require(name in blocks and name not in path and len(path) < 24, "invalid or cyclic CFG")
        visited.add(name)
        effects, targets = blocks[name]
        trace += tuple(effects)
        require(trace == SHIMS[:len(trace)], "invalid call order")
        if not targets:
            outcomes.add(trace)
        todo.extend((t, path + (name,), trace) for t in targets)
    require(visited == blocks.keys() and outcomes == {(SIZE,), SHIMS}, "missing policy path")
    return decls, tuple(filter(None, lines))


def localize(text):
    decls, original = policy_ir(text, False)
    # Both exact declarations have strong, hidden, same-image definitions.
    # Never apply the visibility change to an arbitrary foreign declaration.
    for decl in decls:
        text = text.replace(decl, "declare dso_local hidden " + decl[len("declare "):], 1)
    require("override-stack-alignment" not in text, "conflicting stack ABI")
    ids = [int(x) for x in re.findall(r"!(\d+) =", text)]
    ref = "!" + str(max(ids, default=-1) + 1)
    flags = "!llvm.module.flags = !{"
    if flags in text:
        text = text.replace(flags, flags + ref + ", ", 1)
    else:
        text += "\n" + flags + ref + "}\n"
    return text + '\n' + ref + ' = !{i32 1, !"override-stack-alignment", i32 8}\n', original


def symbols(run, obj):
    result = {}
    for line in run("llvm-readelf", "-Ws", obj).splitlines():
        fields = line.split()
        if len(fields) == 8 and fields[-1] in NAMES:
            name = fields[-1]
            require(name not in result, "duplicate symbol: " + name)
            result[name] = fields[1:-1]
    return result


def defined(table, name, final=False):
    row = table.get(name)
    require(row and row[2] == "FUNC" and row[-1].isdigit() and int(row[1]) > 0,
            "missing definition: " + name)
    require(row[3] == "GLOBAL" or (final and row[3] == "LOCAL"), "unexpected binding")
    require(row[4] == "HIDDEN", "symbol is preemptible: " + name)
    return int(row[0], 16), int(row[1])


def frames(path):
    result = {}
    for line in path.read_text().splitlines():
        source, size, kind = line.split("\t")
        name = source.rsplit(":", 1)[1]
        require(kind == "static" and name not in result, "dynamic or duplicate frame")
        result[name] = int(size)
    return result


def dwarf_types(run, obj):
    """Resolve typedef chains on the definitions in runtime.o, not on a second build."""
    dump = run("llvm-dwarfdump", "--debug-info", obj)
    dies, stack = {}, []
    for line in dump.splitlines():
        m = re.match(r"^(0x[0-9a-f]+):(\s+)(DW_TAG_\w+|NULL)", line)
        if m:
            depth = len(m[2])
            while stack and stack[-1][0] >= depth:
                stack.pop()
            if m[3] == "NULL":
                continue
            key = int(m[1], 16)
            node = {"tag": m[3], "children": []}
            dies[key] = node
            if stack:
                stack[-1][1]["children"].append(node)
            stack.append((depth, node))
        elif stack:
            field = re.match(r"\s+DW_AT_(\w+)\s+\((.*)\)", line)
            if field:
                stack[-1][1][field[1]] = field[2]

    def scalar(die):
        for _ in range(12):
            ref = re.match(r"0x[0-9a-f]+", die.get("type", ""))
            require(ref and int(ref[0], 16) in dies, "unresolved DWARF type")
            die = dies[int(ref[0], 16)]
            if die["tag"] == "DW_TAG_base_type":
                return die["encoding"], int(die["byte_size"], 0)
            require(die["tag"] == "DW_TAG_typedef", "non-scalar ABI type")
        raise ValueError("type chain too deep")

    for name in SHIMS:
        defs = [d for d in dies.values() if d["tag"] == "DW_TAG_subprogram"
                and d.get("name") == '"' + name + '"' and "low_pc" in d and "declaration" not in d]
        require(len(defs) == 1, "missing unambiguous runtime DWARF: " + name)
        die = defs[0]
        args = [child for child in die["children"] if child["tag"] == "DW_TAG_formal_parameter"]
        require(not any(c["tag"] == "DW_TAG_unspecified_parameters" for c in die["children"]),
                "variadic runtime function")
        widths = [8] if name == SIZE else [8, 4]
        require(scalar(die) == ("DW_ATE_signed", 8) and
                [scalar(arg) for arg in args] == [("DW_ATE_unsigned", n) for n in widths],
                "incorrect runtime ABI: " + name)


def decode(asm, base, size):
    rows = {}
    end = base
    for line in asm.splitlines():
        m = re.fullmatch(r"\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s+)+)(\S+)(.*)", line)
        if m and base <= int(m[1], 16) < base + size:
            require(int(m[1], 16) == end, "gap in disassembly")
            raw = bytes.fromhex(m[2])
            rows[end - base] = raw, m[3], m[4].split("#")[0].strip()
            end += len(raw)
    require(end == base + size and rows, "incomplete function disassembly")
    return rows


def machine(rows, fixups, reported):
    cc = r"(?:a|ae|b|be|g|ge|l|le|e|ne|z|nz|s|ns)"
    pending = [(0, (), (), False)]
    visited, exits = {}, set()
    peak = 0
    while pending:
        pc, frame, calls, fp = pending.pop()
        require(pc in rows, "invalid instruction boundary")
        if pc in visited:
            require(visited[pc] == (frame, fp), "inconsistent stack at join")
        visited[pc] = (frame, fp)
        raw, op, args = rows[pc]
        after = pc + len(raw)
        if op == "retq":
            require(raw == b"\xc3" and not frame and not fp, "unbalanced return")
            exits.add(calls)
            continue
        if op == "callq":
            require(fp and pc in fixups and raw == b"\xe8\0\0\0\0", "unapproved call")
            calls += (fixups[pc],)
            require(calls == SHIMS[:len(calls)], "wrong machine call order")
        elif re.fullmatch("j" + cc + "|jmp", op):
            target = re.match(r"0x([0-9a-f]+)", args)
            require(target and int(target[1], 16) > pc, "indirect or backward branch")
            pending.append((int(target[1], 16), frame, calls, fp))
            if op == "jmp":
                continue
        elif op in ("pushq", "popq"):
            require(args in ("%rbp", "%rbx", "%r12", "%r13", "%r14", "%r15"), "bad stack access")
            if op == "pushq":
                require(args not in frame, "duplicate save")
                frame += (args,)
            else:
                require(frame and frame[-1] == args, "wrong restore order")
                frame = frame[:-1]
                if args == "%rbp":
                    fp = False
        elif op == "movq" and args == "%rsp, %rbp":
            require(frame == ("%rbp",) and not fp, "unexpected frame setup")
            fp = True
        else:
            require(re.fullmatch(rf"(?:mov|cmp|test|xor|or|and|neg|cmov{cc})[bwlq]|"
                                 rf"mov[zs][bwl][wlq]|set{cc}", op)
                    and not re.search(r"[():*]|%[er]?(?:sp|bp|ip)|%[xyz]?mm", args)
                    and all(arg.strip().startswith(("%", "$")) for arg in args.split(",")),
                    "unexpected machine operation: " + op)
        peak = max(peak, 8 * len(frame))
        pending.append((after, frame, calls, fp))
    require(visited.keys() == rows.keys() and exits == {(SIZE,), SHIMS}, "unexpected policy path")
    require(peak <= 64 and peak == reported, "static stack proof failed")


def direct_target(addr, raw):
    require(len(raw) == 5 and raw[0] == 0xe8, "expected direct E8")
    return addr + 5 + struct.unpack("<i", raw[1:])[0]
