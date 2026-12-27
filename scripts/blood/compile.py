#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build one x86-64 Blood scalar entry. No host runtime is linked."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


TRIPLE = "x86_64-unknown-linux-gnu"
IDENT = r"[A-Za-z_][A-Za-z_0-9]*"
REQUIRED = {"BLOOD", "X86_64", "CC_IS_CLANG", "AS_IS_LLVM", "LD_IS_LLD"}
UNSUPPORTED = {"LTO", "CFI", "X86_KERNEL_IBT", "CALL_PADDING", "MITIGATION_RETHUNK",
               "MITIGATION_SLS", "KASAN", "KMSAN", "KCSAN", "UBSAN", "KCOV"}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def check_config(text):
    built_in = set(re.findall(r"^CONFIG_(\w+)=y$", text, re.M))
    modules = set(re.findall(r"^CONFIG_(\w+)=m$", text, re.M))
    bad = (REQUIRED - built_in) | ((built_in | modules) & UNSUPPORTED)
    require(not bad, "unsupported configuration: " + ", ".join(sorted(bad)))


def stage_package(package, dest, name, symbol=None, workspace=False):
    """Accept flat, local packages only. Do not import workspace or link settings."""
    require(package.is_absolute() and not package.is_symlink(), "need absolute package path")
    dest.mkdir()
    for source in package.glob("*.blood"):
        require(source.is_file() and not source.is_symlink() and source.name != "workspace.blood",
                f"invalid source {source}")
        shutil.copyfile(source, dest / source.name)
    # Restrict the manifests before invoking Blood, including before `check`.
    manifest = (dest / "package.blood").read_text()
    compact = re.sub(r"//[^\n]*|\s+", "", manifest)
    fields = [f'name:"{name}"', 'src:"."', 'caps:[]']
    if symbol:
        fields.append('ffi:Ffi{symbols:["' + symbol + '"]}')
        fields.append('deps:[Dep{name:"bk",caps:[]}]' if workspace else 'toolchain:"0.0.23"')
    require(compact.startswith("Package{") and compact.endswith("}"), "invalid package manifest")
    rest = compact[8:-1]
    while fields:
        field = next((s for s in fields if rest.startswith(s)), None)
        require(field, f"expected only local package fields for {name}")
        fields.remove(field)
        rest = rest[len(field):]
    require(not rest, "unexpected package settings")


def stage(args, work):
    name = args.entry.split(".")[0]
    # Blood rejects a cache inside the checkout, including workspace roots.
    src = work / "src"
    if args.kernel_api:
        src.mkdir()
        stage_package(args.kernel_api, src / "kernel", "bk")
        stage_package(args.package, src / "driver", name, args.symbol, True)
        (src / "workspace.blood").write_text(
            'Workspace {\n    toolchain: "0.0.23"\n    members: ["kernel", "driver"]\n}\n')
    else:
        stage_package(args.package, src, name, args.symbol)
    return src


def constant_scale(op):
    """Restrict products and quotients to scalar, literal right operands."""
    # LLVM prints integer literals in signed decimal. A positive divisor
    # above one excludes both zero and signed MIN / -1. Do not admit exact
    # division: a nonzero remainder would produce poison. The object check
    # independently requires LLVM to eliminate every hardware divide.
    match = re.fullmatch(r"(mul (?:nuw |nsw )*|[su]div )i(32|64) %[-\w.]+, (-?\d+)", op)
    if not match:
        return False
    limit = 1 << (int(match[2]) - 1)
    value = int(match[3])
    return -limit <= value < limit and (op.startswith("mul ") or value > 1)


def check_ir(text, symbol, bits=32):
    """Accept only a single integer C entry after dead code elimination."""
    heads = re.findall(r"^define .*", text, re.M)
    result = rf"(?:noundef |range\(i{bits} -?\d+, -?\d+\) )*i{bits}"
    arg = rf"i{bits} (?:noundef )?%[-\w.]+"
    require(len(heads) == 1 and re.match(
        rf"define (?:dso_local )?hidden {result} @{symbol}\({arg}, {arg}\)", heads[0]),
        f"expected hidden C u{bits}(u{bits}, u{bits}) entry: {heads[:2]}")
    group = re.search(r"#(\d+)", heads[0])
    attrs = group and re.search(rf"^attributes #{group[1]} = .*", text, re.M)
    require(attrs and "noredzone" in attrs[0] and "nounwind" in attrs[0] and
            all(cpu == "x86-64" for cpu in re.findall(r'"target-cpu"="([^"]*)"', text)),
            "unsupported function attributes")
    # "probe-stack"="inline-asm" is a backend preference, not an instruction.
    # Reject module asm here and inline asm in the instruction list below.
    unsafe = re.search(r"^@|^module asm|target-features|thread_local|personality|uwtable|"
                       r"\b(?:poison|undef|unreachable|invoke|alloca|load|store)\b", text, re.M)
    if unsafe:
        raise ValueError("unsafe IR or runtime state: " + unsafe[0])
    prefix, body = text.split(heads[0], 1)
    body, suffix = body.split("\n}", 1)
    for line in body.splitlines():
        line = line.split(";", 1)[0].strip()
        if not line or line.endswith(":"):
            continue
        op = re.sub(r"^%[-\w.]+ = ", "", line)
        if constant_scale(op):
            continue
        require(op.split()[0] in {"icmp", "select", "zext", "sext", "trunc", "and",
                                  "or", "xor", "add", "sub", "phi", "br", "ret",
                                  "lshr", "ashr", "shl", "freeze"}
                and not re.search(r"\b(?:ptr|float|double|asm)\b|[<@]", op),
                "unsupported IR: " + op[:160])
    return prefix + heads[0] + order_blocks(body) + "\n}" + suffix


def order_blocks(body):
    """Layout the named blocks of a verified, acyclic integer function forward."""
    # The LLVM switch lowering pass can place predecessors after their
    # successors. All labels and SSA values are named by instnamer, so
    # changing only basic block order keeps the exact branch and phi edges.
    label = r'(?:"[^"\n]+"|[-.$\w]+)'
    labels = list(re.finditer(rf"^({label}):", body, re.M))
    if not labels:
        require("br " not in body, "expected named blocks")
        return body
    require(not body[:labels[0].start()].strip(), "expected named entry block")
    blocks = {}
    for i, match in enumerate(labels):
        end = labels[i + 1].start() if i + 1 < len(labels) else len(body)
        blocks[match[1]] = body[match.start():end].rstrip()
    require(len(blocks) == len(labels), "duplicate block")
    # Reverse postorder keeps each decision tree together. Reject cycles
    # before instruction selection and check machine branch targets again.
    pending = [labels[0][1]]
    active, done, ordered = set(), set(), []
    while pending:
        name = pending[-1]
        require(name in blocks, "invalid branch target")
        if name in active:
            active.remove(name)
            done.add(name)
            ordered.append(blocks[name])
            pending.pop()
        elif name in done:
            pending.pop()
        else:
            active.add(name)
            targets = re.findall(rf"label %({label})", blocks[name])
            require(active.isdisjoint(targets), "cyclic policy control flow")
            pending.extend(targets)
    require(len(done) == len(blocks), "unreachable basic block")
    return "\n" + "\n\n".join(reversed(ordered))


def check_asm(asm):
    # No memory accesses, spills, calls, indirect branches or backwards edges.
    rows = re.findall(r"^\s*([0-9a-f]+):\s+(\S+)([^\n]*)", asm, re.M)
    addresses = {int(addr, 16) for addr, _, _ in rows}
    cc = r"(?:a|ae|b|be|g|ge|l|le|e|ne|z|nz|s|ns)"
    reg64 = r"%r(?:ax|cx|dx|si|di|8|9|10|11)"
    for i, (addr, insn, args) in enumerate(rows):
        if insn == "btq":
            # BT imm8,r64 reads one bit into CF. Reject wrapped indices and
            # require the five-byte instruction's immediate carry consumer.
            bit = re.fullmatch(rf"[ \t]*\$(0x[0-9a-f]{{1,2}}|[0-9]{{1,2}}),[ \t]*{reg64}[ \t]*", args)
            require(bit and int(bit[1], 16 if bit[1].startswith("0x") else 10) < 64,
                    f"unsafe bit test at {addr}: {args}")
            require(i + 1 < len(rows) and rows[i + 1][1] == "jb" and
                    int(rows[i + 1][0], 16) == int(addr, 16) + 5,
                    f"missing carry branch after {addr}")
            continue
        if insn == "cmovnoq":
            # Only the observed inverse select, in AT&T source,destination order.
            require(re.fullmatch(r"[ \t]*%rcx,[ \t]*%rax[ \t]*", args),
                    f"unsafe inverse overflow move at {addr}: {args}")
            continue
        if insn == "cmovoq":
            # Only a 64-bit select between caller-saved GPRs. Check the
            # complete operand field before stripping any annotations.
            require(re.fullmatch(rf"[ \t]*{reg64},[ \t]*{reg64}[ \t]*", args),
                    f"unsafe overflow move at {addr}: {args}")
            continue
        carry = i > 0 and rows[i - 1][1] == "btq"
        args = args.strip() if carry else args.split("#", 1)[0].strip()
        if re.fullmatch("j" + cc + "|jmp|jo|jno", insn):
            if carry or insn in ("jo", "jno"):
                # Carry and overflow jumps must stay within this function.
                target = re.fullmatch(r"0x([0-9a-f]+)(?: <(\w+)\+0x([0-9a-f]+)>)?", args)
                if target and target[2]:
                    require(re.search(rf"^0+ <{target[2]}>:$", asm, re.M) and
                            int(target[1], 16) == int(target[3], 16),
                            f"nonlocal branch at {addr}: {insn} {args}")
            else:
                target = re.match(r"\s*0x([0-9a-f]+)", args)
            require(target and int(target[1], 16) in addresses and
                    int(target[1], 16) > int(addr, 16), f"unsafe branch at {addr}: {insn} {args}")
            continue
        if insn in ("imull", "imulq"):
            reg = r"%(?:[er](?:[abcd]x|[sd]i)|r(?:[89]|1[01])d?)"
            require(re.fullmatch(rf"(?:\$-?(?:0x[0-9a-f]+|\d+),\s*)?{reg},\s*{reg}", args),
                    f"expected register-only scaling: {args}")
            continue
        if insn in ("leal", "leaq"):
            # LEA performs integer arithmetic; it never dereferences its operand.
            args = args.replace("(", "").replace(")", "")
        elif insn in ("ret", "retq"):
            require(not args, "unexpected stack adjustment")
        else:
            require(all(arg.strip().startswith(("%", "$")) for arg in args.split(",")),
                    "unexpected memory operand")
        require(re.fullmatch(rf"(?:(?:mov|movabs|lea|cmp|test|xor|or|and|add|sub|neg|not|"
                             rf"inc|dec|shr|shl|sar|cmov{cc})[bwlq]|mov[zs][bwl][wlq]|"
                             rf"set{cc}|retq?)", insn)
                and not re.search(r"[():*]|%[er]?(?:sp|bp|ip)|%[xyz]?mm", args),
                f"unsupported instruction: {insn} {args}")
    require(rows and rows[-1][1] in ("ret", "retq"), "missing terminal return")


def check_relocations(relocs):
    require(re.search(r"Relocations \[\s*\]\s*\Z", relocs), "unexpected ELF relocation")


def check_object(run, obj, symbol):
    syms = run("llvm-nm", obj).strip()
    require(re.fullmatch(rf"[0-9a-f]+ T {symbol}", syms), f"unexpected symbols: {syms[:200]}")
    info = run("llvm-readobj", "--sections", "--file-headers", "--symbols", obj)
    require("EM_X86_64" in info and "Relocatable" in info and "STV_HIDDEN" in info and
            not re.search("SHF_TLS|eh_frame|init_array|fini_array|gcc_except_table", info),
            "unexpected ELF type, visibility or runtime sections")
    # llc records the machine frame size in a private sidecar. No orphan
    # .stack_sizes section or associated relocation reaches the linker.
    stack = obj.with_suffix(".su").read_text()
    require(re.fullmatch(rf"[^\n]*:{symbol}\t0\tstatic\n", stack),
            "nonzero or unknown stack: " + stack[:256])
    check_relocations(run("llvm-readobj", "--relocations", obj))
    check_asm(run("llvm-objdump", "-dz", "--no-show-raw-insn", obj))


def align_metadata(shards, work):
    """Supply the peer layout only to Blood's layout-less diagnostic string table."""
    # 0.0.23 unit_library_metadata_linkage emits the target triple followed
    # by blame strings. Keep every definition and leave source IR untouched.
    layouts = set()
    for path in shards:
        with path.open() as stream:
            for line in stream:
                if line.startswith("target datalayout = "):
                    layouts.add(line.strip())
                    break
    require(len(layouts) == 1, "missing or conflicting LLVM data layouts")
    layout = layouts.pop()
    require(re.fullmatch(r'target datalayout = "e-m:e-[\w:-]+"', layout), "unexpected ELF layout")
    for i, path in enumerate(shards):
        if not re.fullmatch(r"\d+-library_metadata\.ll", path.name):
            continue
        text = path.read_text()
        lines = [line.strip() for line in text.splitlines() if line.strip()]
        if not lines or lines[0] != f'target triple = "{TRIPLE}"':
            continue
        if not all(re.fullmatch(r'@(?:"[^"]+"|[-.$\w]+) = hidden unnamed_addr '
                                r'constant \[\d+ x i8\] c"[^"]*"(?:, section "[-.$\w]+")?, align 1', line)
                   for line in lines[1:]):
            continue
        shards[i] = work / "metadata.ll"
        shards[i].write_text(layout + "\n" + text)


def scalar_helpers(text, symbol):
    """Admit only a shallow graph of small, pure integer leaves."""
    heads = re.findall(r"^define .*", text, re.M)
    if not 2 <= len(heads) <= 8 or re.search(
            r"^declare |^@|^module asm|\sasm\s|target-features|"
            r"\b(?:noinline|optnone|naked|convergent|returns_twice|strictfp|personality|"
            r"ptr|invoke|alloca|load|store|float|double|unreachable|poison|undef)\b", text, re.M):
        return []
    attrs = dict(re.findall(r"^attributes #(\d+) = \{ (.*) \}$", text, re.M))
    entry = [h for h in heads if re.match(rf"define (?:dso_local )?hidden .* @{symbol}\(", h)]
    if len(entry) != 1:
        return []
    common, helpers = set(), []
    for head in heads:
        group = re.search(r" #(\d+)(?: align \d+)? \{$", head)
        flags = attrs.get(group[1], "") if group else ""
        if not all(f in flags.split() for f in ("norecurse", "nounwind", "willreturn", "memory(none)")):
            return []
        common.add(tuple(f for f in flags.split() if f not in ("noredzone", "inlinehint")))
        if head == entry[0]:
            continue
        match = re.match(r'define hidden fastcc (?:noundef |range\([^)]+\) )*i\d+ '
                         r'@"([a-zA-Z_.$][\w.$]*)"\(', head)
        if not match or re.search(r"[<>{}*]|\.\.\.|\b(?:half|bfloat|x86_fp80|fp128)\b", head[:-1]):
            return []
        body = text.split(head, 1)[1].split("\n}", 1)[0]
        ops = re.findall(r"^  (?:%[-\w.]+ = )?(\w+)", body, re.M)
        if (not 1 <= len(ops) <= 64 or re.search(r"[@<>]", body) or
                set(ops) - {"icmp", "select", "zext", "sext", "trunc", "and", "or", "xor",
                            "add", "sub", "phi", "br", "ret", "lshr", "ashr", "shl", "freeze"}):
            return []
        helpers.append(match[1])
    if len(common) != 1 or not 1 <= len(re.findall(r"\bcall\b", text)) <= 8:
        return []
    return helpers


def emit(run, blood, entry, symbol, work):
    run(blood, "check")
    ir = work / "ir"
    run(blood, "build", entry, "--staticlib", "--emit-ir", "--target", TRIPLE, "-o", ir)
    shards = sorted(ir.glob("*.ll"))
    require(shards and (ir / "MANIFEST.txt").is_file(), "missing LLVM IR")
    align_metadata(shards, work)
    linked, optimized, leaf = work / "linked.bc", work / "optimized.bc", work / "leaf.ll"
    run("llvm-link", *shards, "-o", linked)
    # Blood emits the whole library including its userspace runtime. Inline
    # local helpers, then retain the entry and its complete direct call graph.
    run("opt", "-mcpu=x86-64", "-switch-to-lookup=false",
        "-passes=internalize,globaldce,default<O2>,globaldce,"
        "function(lower-switch,instnamer),forceattrs,verify",
        "-internalize-public-api-list=" + symbol,
        "-force-attribute=" + symbol + ":noredzone",
        "-force-remove-attribute=" + symbol + ":uwtable", linked, "-o", optimized)
    run("llvm-extract", "--recursive", "--func=" + symbol, "-S", optimized, "-o", leaf)
    # Normalize the kernel ABI before inlining. Keep the entire result for check_ir.
    if leaf.stat().st_size <= 65536:
        helpers = scalar_helpers(leaf.read_text(), symbol)
        if helpers:
            compact = work / "compact.ll"
            run("opt", "-mcpu=x86-64", "-switch-to-lookup=false",
                "-passes=verify,internalize,globaldce,forceattrs,default<O2>,globaldce,"
                "function(lower-switch,instnamer),verify",
                "-internalize-public-api-list=" + symbol,
                *(f"-force-attribute={h}:{a}" for h in helpers for a in ("noredzone", "alwaysinline")),
                "-S", leaf, "-o", compact)
            require(compact.stat().st_size <= 131072, "expanded scalar policy too large")
            return compact
    return leaf


def lower(run, leaf, obj):
    run("llc", "-O2", "-filetype=obj", "-mtriple=" + TRIPLE, "-code-model=kernel",
        "-relocation-model=static", "-mcpu=x86-64", "-mattr=-mmx,-sse,-sse2,-avx,-x87",
        "-enable-tail-merge=false", "-disable-block-placement", "-branch-folder-reorder-blocks=false",
        "-stack-usage-file=" + str(obj.with_suffix(".su")), leaf, "-o", obj)


def build(args, work):
    check_config(args.config.read_text())
    require(re.fullmatch(IDENT, args.symbol) and
            re.fullmatch(IDENT + r"\." + args.symbol, args.entry), "invalid entry or symbol")
    clang = shutil.which(args.clang)
    require(clang and args.blood.is_absolute(), "need clang and an absolute BLOODC")
    clang = Path(clang).absolute()
    suffix = re.fullmatch(r"clang(-\d+)?", clang.name)
    require(suffix, "expected clang or clang-N")
    env = {"PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "HOME": str(work), "TMPDIR": str(work), "BLOOD_CACHE_DIR": str(work / "cache"),
           "BLOOD_OFFLINE": "1", "BLOOD_TOOLCHAIN_AUTO": "0", "BLOOD_CPU": "-march=x86-64",
           "CC": str(clang), "LC_ALL": "C"}
    src = stage(args, work)

    def run(tool, *argv):
        if isinstance(tool, str):
            tool = clang.parent / (tool + (suffix[1] or ""))
        result = subprocess.run([tool, *argv], cwd=src, env=env, text=True, stdout=subprocess.PIPE)
        if result.returncode:
            sys.stderr.write(result.stdout)
            result.check_returncode()
        return result.stdout

    version = subprocess.check_output([args.blood, "--version"], cwd=src, env=env,
                                      text=True, stderr=subprocess.STDOUT)
    require("0.0.23" in version and "304e45c1" in version and "ce5d0f30" in version,
            "expected official Blood 0.0.23")
    leaf = emit(run, args.blood, args.entry, args.symbol, work)
    ordered = work / "ordered.ll"
    ordered.write_text(check_ir(leaf.read_text(), args.symbol, 64 if args.kernel_api else 32))
    run("opt", "-passes=verify", "-disable-output", ordered)
    obj = work / "leaf.o"
    lower(run, ordered, obj)
    check_object(run, obj, args.symbol)
    os.replace(obj, args.output)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("blood", "package", "output", "config"):
        p.add_argument("--" + name, required=True, type=Path)
    for name in ("clang", "entry", "symbol"):
        p.add_argument("--" + name, required=True)
    p.add_argument("--kernel-api", type=Path)
    args = p.parse_args()
    args.output = args.output.absolute()
    with tempfile.TemporaryDirectory(dir=args.output.absolute().parent) as tmp:
        build(args, Path(tmp))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"blood: {error}")
