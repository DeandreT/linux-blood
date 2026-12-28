# SPDX-License-Identifier: GPL-2.0-only
"""Offline scoped-value lowering. Never link or execute a host substitute."""
from hashlib import sha256
import os
from pathlib import Path
import re

from profile import stage, require, OPERATIONS, PROPOSE
from verify import alignment, reachable_ir, inspect, runtime_contract
from controls import policy_controls
from flow import prove

TRIPLE = "x86_64-unknown-linux-gnu"
# Exact generated sources and pre-localization closures from the IR-only receipt.
PINS = {
    "alarm": ("85ddfe5a7bb18e3285de212f29a38f55a8fd05cf1e0893eed6b41ff4c0b197c8",
              "7a58b86d4e131eade2bdf91a8732c559f4f4fd5f1e0ddaac4e44c7b39c1e260f",
              "367c954a724bfab4c66228fc547e92540c7b3d8b98eeaa2ddcc88a84358dcb45"),
    "budget": ("6ba8c7496d0d207e6afcfe8aba05b655cad4d79162f6c8a695574cdb2421595a",
               "22104a76c1ae9d5953e04e27dcb7c593720a691b5c9a9bc1b869d52d76b11812",
               "0b824e2819871807df8c2517c551eea4a5dd05b636042dc20ad3cccb1b51a59d"),
}


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def localize(run, binding, directory):
    leaf = directory / "extracted.ll"
    require(tuple(digest(p) for p in (directory / "package/package.blood",
                                     directory / "package/policy.blood", leaf)) == PINS[binding.key],
            "reviewed package or extracted IR changed")
    before = leaf.read_text()
    body = reachable_ir(binding.key, before)
    localized = before
    for name in OPERATIONS:
        needle = "declare i64 @" + name + "("
        require(localized.count(needle) == 1, "unexpected declaration")
        localized = localized.replace(needle, "declare dso_local hidden i64 @" + name + "(")
    alignment(localized, False)
    ref = "!" + str(1 + max(map(int, re.findall(r"^!(\d+) =", localized, re.M)), default=-1))
    flags = "!llvm.module.flags = !{"
    if flags in localized:
        localized = localized.replace(flags, flags + ref + ", ", 1)
    else:
        localized += "\n" + flags + ref + "}\n"
    localized += f'\n{ref} = !{{i32 1, !"override-stack-alignment", i32 8}}\n'
    alignment(localized, True)
    require(before.split(" {\n", 1)[1].split("\n}", 1)[0] ==
            localized.split(" {\n", 1)[1].split("\n}", 1)[0], "modified function body")
    source, output = directory / "local.ll", directory / "abi.ll"
    source.write_text(localized)
    run("opt", "-passes=verify,forceattrs,verify",
        *["-force-remove-attribute=" + op + ":nonlazybind" for op in OPERATIONS],
        "-S", source, "-o", output)
    after = output.read_text()
    require(reachable_ir(binding.key, after, True) == body, "changed policy instructions")
    return before, after, output


def build(args, work, run):
    key = args.key
    binding, package = stage(key, work)
    entry = binding.entry
    triple = TRIPLE
    pins = {p: digest(p) for p in package.iterdir()}
    require(set(p.name for p in pins) == {"package.blood", "policy.blood"}, "package membership")
    require(tuple(pins[package / n] for n in ("package.blood", "policy.blood")) == PINS[key][:2],
            "unreviewed consumer")
    ir = work / "ir"
    run(args.blood, "check")
    run(args.blood, "build", binding.package + "." + entry, "--staticlib", "--emit-ir",
        "--target", triple, "-o", ir)
    require({p: digest(p) for p in package.iterdir() if p.is_file()} == pins, "changed package")
    shards = sorted(ir.glob("*.ll"))
    require(shards and (ir / "MANIFEST.txt").is_file() and set(shards) == set(ir.rglob("*.ll")),
            "missing or nested IR")
    print(key, len(shards), "shards; manifest", digest(ir / "MANIFEST.txt"), flush=True)
    layouts = {s.strip() for path in shards for s in path.read_text().splitlines()
               if s.startswith("target datalayout = ")}
    require(len(layouts) == 1, "conflicting layouts")
    layout = layouts.pop()
    require(re.fullmatch(r'target datalayout = "e-m:e-[\w:-]+"', layout), "unknown layout")
    for i, path in enumerate(shards):
        if not re.fullmatch(r"\d+-library_metadata\.ll", path.name):
            continue
        text = path.read_text()
        lines = [s.strip() for s in text.splitlines() if s.strip()]
        require(lines and lines[0] == f'target triple = "{triple}"' and all(
            re.fullmatch(r'@(?:"[^"]+"|[-.$\w]+) = hidden unnamed_addr constant '
                         r'\[\d+ x i8\] c"[^"]*"(?:, section "[-.$\w]+")?, align 1', line)
            for line in lines[1:]), "unknown library metadata")
        shards[i] = work / path.name
        shards[i].write_text(layout + "\n" + text)
    run("llvm-link", *shards, "-o", work / "all.bc")
    run("opt", "-mcpu=x86-64",
        "-passes=internalize,globaldce,default<O2>,globaldce,function(instnamer),forceattrs,verify",
        "-internalize-public-api-list=" + entry, "-force-attribute=" + entry + ":noredzone",
        "-force-remove-attribute=" + entry + ":uwtable", work / "all.bc", "-o", work / "closed.bc")
    leaf = work / "extracted.ll"
    run("llvm-extract", "--recursive", "--func=" + entry, "-S", work / "closed.bc", "-o", leaf)
    run("opt", "-passes=verify", "-disable-output", leaf)
    text = leaf.read_text()
    reachable_ir(key, text)
    require(re.search(rf"call i64 @{PROPOSE}\(i64 %[-.$\w]+, i32 %[-.$\w]+\)", text),
            "expected dynamic proposal")
    runtime_contract(run, args.object.parent / "scope.o", args.config)
    before, after, ll = localize(run, binding, work)
    obj, su = work / (key + ".o"), work / (key + ".su")
    run("llc", "-O2", "-mtriple=" + TRIPLE, "-filetype=obj", "-code-model=kernel",
        "-relocation-model=static", "-mcpu=x86-64", "-mattr=-mmx,-sse,-sse2,-avx,-x87",
        "-frame-pointer=all", "-disable-tail-calls", "-enable-tail-merge=false",
        "-stack-usage-file=" + str(su), ll, "-o", obj)
    rows, rel = inspect(run, key, obj, su)
    prove(key, rows, rel)
    record, = [s.split() for s in run("llvm-readelf", "-Ws", obj).splitlines()
               if s.split() and s.split()[-1] == entry]
    policy_controls(run, key, obj, su, before, after, rows, rel,
                    int(su.read_text().split("\t")[1]), int(record[6]), int(record[2]))
    os.replace(su, args.object.with_suffix(".su"))
    os.replace(obj, args.object)
