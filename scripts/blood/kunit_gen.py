#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Render a closed Blood case list into a built-in KUnit suite."""

import argparse
import json
import os
from pathlib import Path
import re
import tempfile

LICENSE = "// SPDX-License-Identifier: GPL-2.0-only\n"


def require(ok, why):
    if not ok:
        raise ValueError(why)


def unique(items):
    require(len(dict(items)) == len(items), "duplicate field")
    return dict(items)


def render(name, data, source):
    require(re.fullmatch(r"bkt_[a-z][a-z0-9_]{0,19}", name), "invalid suite")
    doc = json.loads(data, object_pairs_hook=unique)
    require(type(doc) is dict and doc.keys() == {"version", "suite", "cases"}
            and type(doc["version"]) is int and doc["version"] == 1
            and doc["suite"] == name, "invalid suite descriptor")
    cases = doc["cases"]
    require(type(cases) is list and 1 <= len(cases) <= 8, "need 1..8 cases")
    text = source.decode("utf-8")
    require(re.match(rf"(?:\s|//[^\n]*\n)*namespace {name}\r?\n", text),
            "wrong namespace")
    symbol = name + "_step_v1"
    manifest = LICENSE + f'''Package {{
    name: "{name}"
    src: "."
    caps: []
    deps: [Dep {{ name: "bk", caps: [] }}]
    ffi: Ffi {{ symbols: ["{symbol}"] }}
}}
'''
    blood = LICENSE + f'''namespace {name}

pub fn assert_eq(actual: i32, expected: i32) -> u64 {{
    if actual < -8388608i32 || actual > 8388607i32 ||
        expected < -32768i32 || expected > 32767i32 {{ return 0u64 }}
    bk.request(0xf0u8, 16u8, 1u8, expected.to_u16(), actual.to_u32() & 0xffffffu32)
}}

@c_fn("{symbol}", signal_safe: true)
pub fn {symbol}(event: u64, reply: u64) -> u64 {{
    if bk.version(event) != 1u8 || bk.entry(event) != 0x90u8 ||
        bk.bus(event) != 0x90u8 || bk.flags(event) != 0u8 ||
        bk.channel(event) == 0u8 || bk.channel(event) > {len(cases)}u8 {{ return 0u64 }}
    if bk.pc(event) == 1u8 && reply == 0xf010000000000000u64 {{ return bk.finish(0i32) }}
    if bk.pc(event) != 0u8 || reply != 0u64 {{ return 0u64 }}
'''
    native = LICENSE + f'''#include <linux/blood/kunit.h>
#include <linux/module.h>

extern u64 {symbol}(u64 event, u64 reply);
'''
    seen = set()
    entries = []
    specs = []
    wrappers = []
    for i, item in enumerate(cases, 1):
        require(type(item) is dict and item.keys() == {"case", "input"}, "bad case fields")
        case, value = item["case"], item["input"]
        require(type(case) is str and re.fullmatch(r"test_[a-z][a-z0-9_]{0,26}", case)
                and case not in seen, "invalid or repeated case")
        seen.add(case)
        require(type(value) is int and 0 <= value <= 65535, "need u16 input")
        matches = list(re.finditer(rf"^pub fn {case}\(input: u16\) -> u64 \{{", text, re.M))
        require(len(matches) == 1, f"need one public {case}(input: u16) -> u64")
        line = text.count("\n", 0, matches[0].start()) + 1
        blood += f"    if bk.channel(event) == {i}u8 {{ return {case}(bk.saved(event)) }}\n"
        specs.append(f'''	{{
		.location = "{name}.{case} ({name}/cases.blood:{line})",
		.step = {symbol}, .channel = {i}, .input = {value},
	}},''')
        wrappers.append(f'''
static void bkt_run_{i}(struct kunit *test)
{{
	bkt_run(test, &{name}_cases[{i - 1}], NULL);
}}
''')
        entries.append(f'\t{{ .run_case = bkt_run_{i}, .name = "{case}", '
                       '.module_name = KBUILD_MODNAME },')
    native += f"\nstatic const struct bkt_case {name}_cases[] = {{\n" + "\n".join(specs)
    native += "\n};\n" + "".join(wrappers)
    native += "\nstatic struct kunit_case cases[] = {\n" + "\n".join(entries)
    native += f'''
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
            "suite-src/entry.blood": (blood + "    0u64\n}\n").encode(),
            "suite-src/cases.blood": source}


def generate(name, src, out, verify):
    desc, author = src / "suite.json", src / "cases.blood"
    for path in (desc, author):
        require(path.is_file() and not path.is_symlink(), f"invalid input {path}")
    files = render(name, desc.read_bytes(), author.read_bytes())
    package = out / "suite-src"
    require(not package.is_symlink(), "linked package")
    if not verify:
        package.mkdir(exist_ok=True)
    require(package.is_dir() and all(f"suite-src/{p.name}" in files for p in package.iterdir()),
            "missing package or unexpected generated source")
    for key, content in files.items():
        path = out / key
        require(not path.is_symlink(), f"linked output {key}")
        if path.is_file() and path.read_bytes() == content:
            continue
        require(not verify, f"missing or stale {key}")
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
            tmp.write(content)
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
