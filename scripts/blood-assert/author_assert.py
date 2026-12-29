# SPDX-License-Identifier: GPL-2.0-only
"""Generate one built-in lifecycle case and one scalar leaf per package."""
import argparse
import json
import os
from pathlib import Path
import re
import tempfile

LICENSE = "// SPDX-License-Identifier: GPL-2.0-only\n"


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def unique(pairs):
    require(len(dict(pairs)) == len(pairs), "duplicate field")
    return dict(pairs)


def render(name, descriptor, source, helpers):
    require(re.fullmatch(r"bkt_[a-z][a-z0-9_]{0,19}", name), "invalid suite")
    doc = json.loads(descriptor, object_pairs_hook=unique)
    require(type(doc) is dict and set(doc) == {"version", "suite", "case", "owner", "steps"}
            and type(doc["version"]) is int and doc["version"] == 1
            and doc["suite"] == name and doc["owner"] in ("bytes", "index"), "bad descriptor")
    case, steps = doc["case"], doc["steps"]
    require(type(case) is str and re.fullmatch(r"test_[a-z][a-z0-9_]{0,26}", case),
            "invalid case")
    require(type(steps) is list and 2 <= len(steps) <= 7 and
            all(type(s) is str and re.fullmatch(r"step_[a-z][a-z0-9_]{0,22}", s)
                for s in steps) and len(set(steps)) == len(steps), "invalid steps")
    control = name == "bkt_recovery"
    if control:
        require(case == "test_reactivate" and doc["owner"] == "bytes" and
                steps == ["step_open", "step_seed", "step_grow", "step_verify", "step_drop"],
                "reserved control")
    text = source.decode("utf-8")
    require(re.match(rf"(?:\s|//[^\n]*\n)*namespace {name}\r?\n", text), "wrong namespace")
    # Step sources are string-free. Only // comments may contain double quotes.
    require(all('"' not in line.partition("//")[0] for line in text.split("\n")),
            "unsupported string literal")
    symbol = name + "_step_v1"
    manifest = LICENSE + f'''Package {{
    name: "{name}"
    src: "."
    caps: []
    deps: [Dep {{ name: "bk", caps: [] }}]
    ffi: Ffi {{ symbols: ["{symbol}"] }}
}}
'''
    entry = LICENSE + f"namespace {name}\n\n" + helpers + f'''
@c_fn("{symbol}", signal_safe: true)
pub fn {symbol}(event: u64, reply: u64) -> u64 {{
    if bk.version(event) != 1u8 || bk.entry(event) != 0xb1u8 ||
        bk.bus(event) != 0xb1u8 || bk.flags(event) != 0u8 ||
        bk.channel(event) == 0u8 || bk.channel(event) > {2 if control else 1}u8 {{ return 0u64 }}
    let pc = bk.pc(event)
    if pc == 0u8 {{
        if reply != 0u64 || bk.saved(event) != 0u16 {{ return 0u64 }}
    }} else {{
        if bk.previous_role(reply) != 49u8 || bk.previous_op(reply) < 0xf0u8 ||
            bk.previous_op(reply) > 0xf8u8 || (reply & 0xffffffffffffu64) != 0u64 {{ return 0u64 }}
    }}
'''
    for i, label in enumerate(steps):
        special = control and label == "step_verify"
        param = ", wrong: bool" if special else ""
        arg = ", bk.channel(event) == 1u8" if special else ""
        header = f"pub fn {label}(resume: u8{param}) -> u64 {{"
        require(len(re.findall("^" + re.escape(header), text, re.M)) == 1, "bad header: " + label)
        entry += f"    if pc == {i}u8 {{ return {label}({i + 1}u8{arg}) }}\n"
    entry += f'''    if pc == {len(steps)}u8 && bk.previous_op(reply) == 0xf8u8 &&
        bk.saved(event) == 1u16 {{ return bk.finish(0i32) }}
    0u64
}}
'''
    labels = ", ".join(f'"{s}"' for s in steps)
    native = LICENSE + f'''#include <linux/blood/author_assert.h>
#include <linux/module.h>

extern u64 {symbol}(u64 event, u64 reply);

static const struct bka_script script = {{
	.name = "{name}.{case}",
	.labels = {{ {labels} }},
	.step = {symbol},
	.count = {len(steps)},
	.indexed = {"true" if doc["owner"] == "index" else "false"},
}};

static void run_script(struct kunit *test)
{{
	{"bka_recovery" if control else "bka_run"}(test, &script);
}}

static struct kunit_case cases[] = {{
	{{ .run_case = run_script, .name = "{case}", .module_name = KBUILD_MODNAME }},
	{{}}
}};
static struct kunit_suite suite = {{
	.name = "{name}",
	.test_cases = cases,
}};
kunit_test_suite(suite);
MODULE_LICENSE("GPL");
'''
    return {"suite.c": native.encode(), "suite-src/package.blood": manifest.encode(),
            "suite-src/entry.blood": entry.encode(), "suite-src/cases.blood": source}


def generate(name, src, out, verify):
    inputs = [src / "suite.json", src / "cases.blood", Path(__file__).with_name("assertions.blood")]
    require(src.name == name and all(not p.is_symlink() and p.is_file() and
                                     p.stat().st_nlink == 1 for p in inputs), "bad suite inputs")
    files = render(name, inputs[0].read_bytes(), inputs[1].read_bytes(),
                   inputs[2].read_text(encoding="utf-8"))
    require(not any(p.is_symlink() for p in (*out.absolute().parents, out)), "linked output")
    package = out / "suite-src"
    require(not package.is_symlink(), "linked package")
    # Check every leaf before creating the package or accepting identical bytes.
    for key in files:
        path = out / key
        require(not path.is_symlink() and (not path.exists() or
                (path.is_file() and path.stat().st_nlink == 1)), "linked output")
    if not verify:
        package.mkdir(exist_ok=True)
    require(package.is_dir() and all("suite-src/" + p.name in files for p in package.iterdir()),
            "missing package or extra source")
    for key, body in files.items():
        path = out / key
        if path.is_file() and path.read_bytes() == body:
            continue
        require(not verify, "stale output: " + key)
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
            tmp.write(body)
        os.replace(tmp.name, path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("name")
    parser.add_argument("src", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    try:
        generate(args.name, args.src, args.out, args.verify)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
