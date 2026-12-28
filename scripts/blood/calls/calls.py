# SPDX-License-Identifier: GPL-2.0-only
"""Built-in call policies only. The v1 compiler is deliberately not imported."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TREE = HERE.parents[2]
sys.path[:0] = [str(HERE / "scoped"), str(HERE)]
import direct
import direct_check as dc
import build as scoped
import verify
from flow import prove
from profile import DOMAINS, OPERATIONS, admit, require
from edges import check_edges

DIRECT = "SAMPLE_BLOOD_DIRECT_RESOURCE"
SCOPED = "SAMPLE_BLOOD_SCOPED_VALUE"
LAYOUT = {DIRECT: ("direct_resource", "runtime", ("policy",)),
          SCOPED: ("author_profile", "scope", tuple(DOMAINS))}
NEED = set("SAMPLES BLOOD KUNIT X86_64 CC_IS_CLANG AS_IS_LLVM LD_IS_LLD FRAME_POINTER "
           "UNWINDER_FRAME_POINTER STACK_VALIDATION OBJTOOL OBJTOOL_WERROR".split())
DENY = set("LTO LTO_CLANG CFI X86_KERNEL_IBT CALL_PADDING MITIGATION_RETHUNK MITIGATION_SLS "
           "MITIGATION_CALL_DEPTH_TRACKING KASAN KMSAN KCSAN UBSAN KCOV GCOV_KERNEL KLP_BUILD "
           "FUNCTION_TRACER DEBUG_INFO_SPLIT DEBUG_INFO_REDUCED SHADOW_CALL_STACK AUTOFDO_CLANG "
           "PROPELLER_CLANG DEBUG_TEST_DRIVER_REMOVE DEBUG_KOBJECT_RELEASE UNWINDER_ORC".split())
PEERS = "clang opt llvm-link llvm-extract llc llvm-readelf llvm-objdump llvm-dwarfdump ld.lld".split()
BLOOD = "94a976eface5c6d2aa6e47ecc67791e0efbd041c6cc01b56c430428855e3d654"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def selection(config):
    fields = re.findall(r"^CONFIG_(\w+)=(.*)$", config.read_text(), re.M)
    values = dict(fields)
    require(len(fields) == len(values), "duplicate configuration")
    enabled = {k for k, v in fields if v == "y"}
    bad = (NEED - enabled) | {k for k in DENY if values.get(k, "n") != "n"}
    bad.update(k for k in LAYOUT if values.get(k, "n") not in ("n", "y"))
    require(not bad, "incompatible config: " + " ".join(sorted(bad)))
    selected = [k for k in LAYOUT if k in enabled]
    require(selected, "no call profile")
    if DIRECT in selected:
        dc.config(config)
    if SCOPED in selected:
        verify.kernel_config(config)
    return selected


def tools(args, run):
    require(args.clang.is_absolute() and args.clang.name == "clang" and
            args.blood.is_absolute() and digest(args.blood) == BLOOD, "wrong compiler")
    version = run(args.blood, "--version")
    require(all(x in version for x in ("0.0.23", "304e45c1", "ce5d0f30")), "wrong Blood version")
    result = {str(args.blood): BLOOD, "objtool": digest(Path("tools/objtool/objtool"))}
    for name in PEERS:
        path = args.clang.parent / name
        require("23.1.7" in run(name, "--version"), "wrong LLVM peer " + name)
        result[str(path)] = digest(path)
    return result


def command(obj, policy=False):
    path = obj.with_name("." + obj.name + ".cmd")
    line = path.read_text().splitlines()[0]
    target = str(obj.relative_to(Path.cwd()))
    require(line.startswith("savedcmd_" + target + " :="), "wrong saved command")
    pieces = [s.strip() for s in line.split(";")]
    objtool, = [s for s in pieces if re.match(r"(?:\S*/)?tools/objtool/objtool ", s)]
    require(objtool.endswith(" " + target) and {"--stackval", "--werror"} <= set(objtool.split())
            and not {"--link", "--no-unreachable"}.intersection(objtool.split()), "objtool flags")
    if policy:
        require("calls.py build " in pieces[1] and "calls.py checked " in pieces[-2]
                and line.count("--key \"" + obj.stem + "\"") == 2, "wrong policy lineage")
    else:
        required = {"-fstack-usage"}
        if obj.name != "tests.o":
            required.update(("-g", "-gdwarf-4", "-fstandalone-debug"))
        require(required <= set(line.split()), "C reports not requested")
    return path


def proof(args, key, run, identities):
    mode = DIRECT if key == "policy" else SCOPED
    leaf, runtime, _ = LAYOUT[mode]
    directory = Path.cwd() / "samples/blood" / leaf
    package = TREE / "samples/blood" / leaf
    obj = directory / (key + ".o")
    files = [args.config, TREE / "scripts/Makefile.blood-calls", TREE / "scripts/Makefile.vmlinux",
             *(HERE / p for p in ("calls.py", "edges.py", "direct.py", "direct_check.py")),
             *(HERE / "scoped" / p for p in ("build.py", "flow.py", "profile.py", "profiles.json",
                                             "verify.py", "controls.py", "gate_controls.py"))]
    files.extend(p for p in package.iterdir() if p.suffix in (".c", ".h", ".blood") or p.name == "Makefile")
    if mode == SCOPED:
        files.append(HERE / "scoped/consumers" / (key + ".blood"))
    frames = {}
    for stem in (runtime, "tests"):
        c = directory / (stem + ".o")
        su = c.with_suffix(".su")
        files.extend((c, su, command(c)))
        frames[stem] = dc.frames(su)
        require(frames[stem] and all(n >= 0 for n in frames[stem].values()), "missing C frames")
    if mode == DIRECT:
        sites = {dc.ENTRY: direct.runtime(run, directory)}
    else:
        sites = verify.runtime_contract(run, directory / "scope.o", args.config)
    return obj, dict(key=key, tools=identities, inputs={str(p): digest(p) for p in sorted(files)},
                     frames=frames, sites=sites)


def inspect_policy(run, key, obj):
    su = obj.with_suffix(".su")
    if key == "policy":
        require(dc.frames(su) == {dc.ENTRY: 16}, "missing direct report")
        rows, rel = direct.policy(run, obj, 16)
        row, = [s.split() for s in run("llvm-readelf", "-Ws", obj).splitlines()
                if s.split() and s.split()[-1] == dc.ENTRY]
        verify.allocated_sections(obj.read_bytes(), int(row[6]), int(row[2]))
    else:
        rows, rel = verify.inspect(run, key, obj, su)
        prove(key, rows, rel)
    return dict(frames=dc.frames(su), fixups={str(k): v for k, v in rel.items()},
                text=b"".join(rows[i][0] for i in sorted(rows)).hex(), report=digest(su))


def save(path, record):
    with path.open("x") as f:
        json.dump(record, f, sort_keys=True)
        f.write("\n")


def generate(args):
    if args.key == "policy":
        with tempfile.TemporaryDirectory(dir=args.object.parent) as tmp:
            direct.build(args, Path(tmp))
        return
    # llvm-extract embeds the input pathname in its ModuleID. Use the original
    # absolute sandbox spelling, with one exclusive scratch directory per key.
    work = Path.cwd() / args.key
    require(work == Path("/work") / args.key, "scoped build requires isolated O=/work")
    work.mkdir(mode=0o700)
    try:
        scoped.build(args, work, direct.toolchain(args.clang, work, "package"))
    finally:
        shutil.rmtree(work)


def object_stage(args, selected, run, identities):
    require(args.contract == "0.0.23:304e45c1:ce5d0f30:23.1.7:x86-64:kernel:static:fp:O2"
            and args.members == "package.blood policy.blood", "wrong lowering contract")
    mode = DIRECT if args.key == "policy" else SCOPED
    require(mode in selected, "disabled profile")
    leaf = Path("samples/blood") / LAYOUT[mode][0]
    require(args.package == TREE / leaf and args.object == Path.cwd() / leaf / (args.key + ".o"),
            "wrong source or object")
    obj = args.object
    receipt = obj.with_suffix(".calls.json")
    pending = obj.with_suffix(".pending")
    original = obj.with_suffix(".pre-objtool")
    outputs = (obj, obj.with_suffix(".su"), receipt, pending, original)
    try:
        _, lineage = proof(args, args.key, run, identities)
        if args.stage == "build":
            for path in outputs:
                path.unlink(missing_ok=True)
            generate(args)
            shutil.copyfile(obj, original)
            require(digest(original) == digest(obj), "lost pre-objtool bytes")
            print("BLOOD pre-objtool", args.key, digest(original), flush=True)
            save(pending, dict(lineage=lineage, policy=inspect_policy(run, args.key, obj),
                               before=digest(obj)))
        else:
            record = json.loads(pending.read_bytes())
            require(digest(original) == record["before"] and lineage == record["lineage"]
                    and inspect_policy(run, args.key, obj) == record["policy"],
                    "policy or inputs changed across objtool")
            record["after"] = digest(obj)
            save(receipt, record)
            pending.unlink()
    except BaseException:
        for path in outputs:
            path.unlink(missing_ok=True)
        raise


def retained(obj, lineage, policy):
    record = json.loads(obj.with_suffix(".calls.json").read_bytes())
    require(not obj.with_suffix(".pending").exists() and
            set(record) == {"before", "after", "lineage", "policy"} and
            re.fullmatch("[a-f0-9]{64}", record["before"]) and
            digest(obj.with_suffix(".pre-objtool")) == record["before"] and
            lineage == record["lineage"] and policy == record["policy"] and
            digest(obj) == record["after"], "postlink lineage mismatch")
    return record


def final(args, selected, run, identities):
    require(args.image == Path.cwd() / "vmlinux.unstripped" and
            args.selectors == ":".join("y" if m in selected else "" for m in LAYOUT),
            "final image or selector mismatch")
    expected, units = {}, {}
    for mode in selected:
        leaf, runtime, keys = LAYOUT[mode]
        directory = Path.cwd() / "samples/blood" / leaf
        for key in keys:
            obj, lineage = proof(args, key, run, identities)
            policy = inspect_policy(run, key, obj)
            record = retained(obj, lineage, policy)
            require(inspect_policy(run, key, obj.with_suffix(".pre-objtool")) == policy,
                    "changed pre-objtool policy")
            command(obj, True)
            if mode == DIRECT:
                entry, wrapper = dc.ENTRY, dc.WRAPPER
                args.object = obj
                direct.final(args)
            else:
                binding, _ = admit(key)
                entry, wrapper = binding.entry, binding.wrapper
            units[entry] = obj
            units[wrapper] = directory / (runtime + ".o")
            expected[wrapper, lineage["sites"][entry]] = entry
            for pc, name in policy["fixups"].items():
                expected[entry, int(pc)] = name
                units[name] = units[wrapper]
            print("BLOOD verified", key, record["after"], policy, lineage["frames"], flush=True)
        if mode == SCOPED:
            verify.linked_pair(run, directory, args.image)
    require(len(expected) == sum(3 * len(LAYOUT[m][2]) for m in selected), "edge count")
    check_edges(args.image, units, expected, run)
    print("BLOOD postlink", args.selectors, digest(args.config), digest(Path("vmlinux.o")),
          digest(args.image), flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("stage", choices=("build", "checked", "final"))
    for field in ("config", "blood", "clang", "object", "package", "image"):
        parser.add_argument("--" + field, type=Path, required=field in ("config", "blood", "clang"))
    parser.add_argument("--key", choices=("policy", *DOMAINS))
    parser.add_argument("--selectors")
    parser.add_argument("--contract")
    parser.add_argument("--members")
    args = parser.parse_args()
    require(args.config == Path.cwd() / "include/config/auto.conf", "foreign configuration")
    selected = selection(args.config)
    run = direct.toolchain(args.clang, None)
    identities = tools(args, run)
    if args.stage == "final":
        final(args, selected, run, identities)
    else:
        object_stage(args, selected, run, identities)


if __name__ == "__main__":
    main()
