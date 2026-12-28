#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and qualify the one built-in direct resource policy."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import sys
import tempfile

from direct_check import (ENTRY, READ, SHIMS, SIZE, WRAPPER, config, decode,
                          defined, direct_target, dwarf_types, frames, localize,
                          machine, policy_ir, require, symbols)


TRIPLE = "x86_64-unknown-linux-gnu"
# The opt-in prototype binds the reviewed policy and manifest, including
# signedness which LLVM's integer types cannot represent. No user imports.
SOURCES = {
    "package.blood": "009c94e10cbf1509a6304007717346c3f3678ea80239ad518b19e05b4397f755",
    "policy.blood": "49c72a4cd827bafaa939c74e60125a8aa04ea06b0cf1b356d7d27d2df207bfa3",
}


def toolchain(clang, work, subdir="src"):
    cc = shutil.which(clang)
    require(cc and Path(cc).name == "clang", "expected clang with adjacent LLVM tools")
    bindir = Path(cc).absolute().parent
    env = {"PATH": str(bindir) + os.pathsep + os.environ["PATH"], "LC_ALL": "C",
           "CC": str(bindir / "clang"), "BLOOD_CPU": "-march=x86-64",
           "BLOOD_OFFLINE": "1", "BLOOD_TOOLCHAIN_AUTO": "0"}
    if work:
        env.update(HOME=str(work), TMPDIR=str(work), BLOOD_CACHE_DIR=str(work / "cache"))

    def run(tool, *args):
        result = subprocess.run([bindir / tool, *args], cwd=work / subdir if work else None,
                                env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                text=True, timeout=180)
        if result.returncode:
            sys.stderr.write(result.stdout)
            result.check_returncode()
        return result.stdout

    def lines(*args):
        # One bounded spool. Never materialize a kernel disassembly as a
        # Python string plus a second list of millions of strings.
        def limit():
            cap = 512 << 20
            hard = resource.getrlimit(resource.RLIMIT_FSIZE)[1]
            if hard != resource.RLIM_INFINITY:
                cap = min(cap, hard)
            resource.setrlimit(resource.RLIMIT_FSIZE, (cap, cap))

        with tempfile.TemporaryFile(dir=Path.cwd()) as output:
            subprocess.run([bindir / "llvm-objdump", *args], env=env, stdin=subprocess.DEVNULL,
                           stdout=output, timeout=120, check=True, preexec_fn=limit)
            output.seek(0)
            while line := output.readline(16385):
                require(len(line) <= 16384 and line.endswith(b"\n"), "incomplete disassembly line")
                yield line.decode("utf-8").rstrip("\n")
    run.lines = lines
    return run


def link_ir(run, work):
    ir = work / "ir"
    shards = sorted(ir.glob("*.ll"))
    require(shards and (ir / "MANIFEST.txt").is_file(), "missing IR")
    layouts = {line.strip() for p in shards for line in p.read_text().splitlines()
               if line.startswith("target datalayout = ")}
    require(len(layouts) == 1, "conflicting shard layouts")
    layout = layouts.pop()
    require(re.fullmatch(r'target datalayout = "e-m:e-[\w:-]+"', layout), "unexpected layout")
    for i, path in enumerate(shards):
        if not re.fullmatch(r"\d+-library_metadata\.ll", path.name):
            continue
        text = path.read_text()
        lines = [s.strip() for s in text.splitlines() if s.strip()]
        require(lines and lines[0] == f'target triple = "{TRIPLE}"' and all(
            re.fullmatch(r'@(?:"[^"]+"|[-.$\w]+) = hidden unnamed_addr constant '
                         r'\[\d+ x i8\] c"[^"]*"(?:, section "[-.$\w]+")?, align 1', line)
            for line in lines[1:]), "unknown library metadata")
        shards[i] = work / "metadata.ll"
        shards[i].write_text(layout + "\n" + text)
    run("llvm-link", *shards, "-o", work / "all.bc")
    run("opt", "-mcpu=x86-64",
        "-passes=internalize,globaldce,default<O2>,globaldce,function(instnamer),forceattrs,verify",
        "-internalize-public-api-list=" + ENTRY, "-force-attribute=" + ENTRY + ":noredzone",
        "-force-remove-attribute=" + ENTRY + ":uwtable", work / "all.bc", "-o", work / "closed.bc")
    run("llvm-extract", "--recursive", "--func=" + ENTRY, "-S", work / "closed.bc",
        "-o", work / "direct.ll")
    original = (work / "direct.ll").read_text()
    run("opt", "-passes=verify", "-disable-output", work / "direct.ll")
    local, body = localize(original)
    require(original.split(" {\n", 1)[1].split("\n}", 1)[0] ==
            local.split(" {\n", 1)[1].split("\n}", 1)[0], "policy body changed")
    (work / "local.ll").write_text(local)
    run("opt", "-passes=verify,forceattrs,verify",
        *["-force-remove-attribute=" + n + ":nonlazybind" for n in SHIMS],
        "-S", work / "local.ll", "-o", work / "kernel.ll")
    kernel = (work / "kernel.ll").read_text()
    require(policy_ir(kernel, True)[1] == body and "nonlazybind" not in kernel
            and '!"override-stack-alignment", i32 8' in kernel, "unexpected localized IR")


def elf(run, obj, image=False):
    info = run("llvm-readelf", "-WhS", obj)
    kind = "EXEC" if image else "REL"
    require("ELF64" in info and "X86-64" in info and re.search(r"Type:\s+" + kind + r"\b", info),
            "expected x86-64 ELF " + kind)
    return info


def section_relocs(run, obj):
    section = None
    for line in run("llvm-readelf", "-Wr", obj).splitlines():
        if line.startswith("Relocation section"):
            section = line.split("'")[1]
        elif "R_X86_64_" in line:
            yield section, line.split()


def instructions(run, obj, name, location):
    base, size = location
    asm = run("llvm-objdump", "-dz", "--disassemble-symbols=" + name, obj)
    return decode(asm, base, size)


def runtime(run, directory):
    obj = directory / "runtime.o"
    tests = directory / "tests.o"
    elf(run, obj)
    elf(run, tests)
    table = symbols(run, obj)
    for name in SHIMS:
        defined(table, name)
    require(ENTRY in table and table[ENTRY][-1] == "UND" and table[ENTRY][4] == "HIDDEN",
            "expected hidden policy reference in runtime.o")
    require(not set(symbols(run, tests)).intersection((ENTRY, *SHIMS)),
            "tests must call the trusted wrapper")
    dwarf_types(run, obj)
    usage = frames(directory / "runtime.su")
    for name in (*SHIMS, WRAPPER):
        require(name in usage and 0 <= usage[name] <= 512, "runtime frame: " + name)
    addr, size = defined(table, WRAPPER)
    rows = instructions(run, obj, WRAPPER, (addr, size))
    sites = []
    for section, fields in section_relocs(run, obj):
        if fields[4] not in (ENTRY, *SHIMS):
            continue
        if section.startswith(".rela.debug"):
            continue
        require(section == ".rela.text" and fields[2] in ("R_X86_64_PLT32", "R_X86_64_PC32")
                and fields[4:] == [ENTRY, "-", "4"], "unexpected runtime reference")
        sites.append(int(fields[0], 16) - addr - 1)
    require(len(sites) == 1 and sites[0] in rows and rows[sites[0]][0] == b"\xe8\0\0\0\0",
            "policy must have exactly one direct wrapper call")
    return sites[0]


def policy(run, obj, frame):
    info = elf(run, obj)
    require(not re.search(r"\.(?:got|plt|eh_frame|tdata|tbss|init_array|fini_array|"
                          r"gcc_except_table|dynamic|data|bss|rodata|stack_sizes)\b", info),
            "unexpected policy section")
    table = symbols(run, obj)
    addr, size = defined(table, ENTRY)
    require(addr == 0 and set(table) == {ENTRY, *SHIMS}, "unexpected policy symbol")
    names = []
    for line in run("llvm-readelf", "-Ws", obj).splitlines():
        fields = line.split()
        if (len(fields) >= 8 and fields[3] not in ("FILE", "SECTION")
                and re.fullmatch(r"\d+:", fields[0])):
            names.append(fields[7])
    require(sorted(names) == sorted([ENTRY, *SHIMS]), "extra import or definition")
    for name in SHIMS:
        require(table[name][3:] == ["GLOBAL", "HIDDEN", "UND"], "unexpected shim binding")
    fixups = {}
    for section, fields in section_relocs(run, obj):
        require(section == ".rela.text" and fields[2] in ("R_X86_64_PLT32", "R_X86_64_PC32")
                and fields[4] in SHIMS and fields[5:] == ["-", "4"], "unapproved policy relocation")
        offset = int(fields[0], 16) - 1
        require(offset not in fixups, "duplicate fixup")
        fixups[offset] = fields[4]
    require(sorted(fixups.values()) == sorted(SHIMS), "expected both shim calls")
    rows = instructions(run, obj, ENTRY, (addr, size))
    machine(rows, fixups, frame)
    return rows, fixups


def build(args, work):
    src = work / "src"
    src.mkdir()
    run = toolchain(args.clang, work)
    runtime(run, args.object.parent)
    require(args.blood.is_absolute() and args.package.is_absolute(), "absolute paths required")
    require(set(p.name for p in args.package.glob("*.blood")) == SOURCES.keys(), "package membership")
    for name, digest in SOURCES.items():
        path = args.package / name
        require(path.is_file() and not path.is_symlink(), "unexpected package source")
        data = path.read_bytes()
        require(hashlib.sha256(data).hexdigest() == digest, "unreviewed direct policy: " + name)
        (src / name).write_bytes(data)
    version = run(args.blood, "--version")
    require(all(item in version for item in ("0.0.23", "304e45c1", "ce5d0f30")), "Blood version")
    run(args.blood, "check")
    run(args.blood, "build", "blood_resource." + ENTRY, "--staticlib", "--emit-ir",
        "--target", TRIPLE, "-o", work / "ir")
    link_ir(run, work)
    obj = work / "policy.o"
    run("llc", "-O2", "-mtriple=" + TRIPLE, "-filetype=obj", "-code-model=kernel",
        "-relocation-model=static", "-mcpu=x86-64", "-mattr=-mmx,-sse,-sse2,-avx,-x87",
        "-frame-pointer=all", "-disable-tail-calls", "-enable-tail-merge=false",
        "-stack-usage-file=" + str(work / "policy.su"), work / "kernel.ll", "-o", obj)
    usage = frames(work / "policy.su")
    require(usage == {ENTRY: 16}, "unexpected policy stack usage")
    policy(run, obj, usage[ENTRY])
    os.replace(work / "policy.su", args.object.with_suffix(".su"))
    os.replace(obj, args.object)


def final(args):
    run = toolchain(args.clang, None)
    site = runtime(run, args.object.parent)
    usage = frames(args.object.with_suffix(".su"))
    require(usage == {ENTRY: 16}, "unexpected policy stack usage")
    original, fixups = policy(run, args.object, usage[ENTRY])
    elf(run, args.image, True)
    table = symbols(run, args.image)
    locations = {name: defined(table, name, True) for name in (ENTRY, *SHIMS, WRAPPER)}
    require(len({addr for addr, _ in locations.values()}) == 4, "folded direct symbols")
    entry, size = locations[ENTRY]
    require(entry >= 0xffffffff80000000, "unexpected kernel load address")
    rows = instructions(run, args.image, ENTRY, (entry, size))
    require(rows.keys() == original.keys(), "policy layout changed at link")
    for offset, (before, _, _) in original.items():
        raw = rows[offset][0]
        if offset in fixups:
            require(direct_target(entry + offset, raw) == locations[fixups[offset]][0],
                    "call missed hidden definition")
        else:
            require(raw == before, "linked policy instruction changed")
    wrapper = instructions(run, args.image, WRAPPER, locations[WRAPPER])
    require(site in wrapper and direct_target(locations[WRAPPER][0] + site, wrapper[site][0]) == entry,
            "wrapper does not call the verified policy")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    stages = parser.add_subparsers(dest="stage", required=True)
    for stage in ("build", "final"):
        p = stages.add_parser(stage)
        p.add_argument("--clang", required=True)
        for field in ("object", "config", *(("blood", "package") if stage == "build" else ("image",))):
            p.add_argument("--" + field, type=Path, required=True)
    args = parser.parse_args()
    config(args.config)
    args.object = args.object.absolute()
    require(args.object.name == "policy.o", "unexpected policy output")
    if args.stage == "final":
        final(args)
    else:
        with tempfile.TemporaryDirectory(dir=args.object.parent) as tmp:
            build(args, Path(tmp))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        sys.exit(f"Blood direct: {exc}")
