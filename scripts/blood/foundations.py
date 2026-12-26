#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract only the literal ModuleSpec subset; compile the declaration as Blood too."""

import argparse
from pathlib import Path
import re
import sys

from register import LICENSE, manifest, read_source, reconcile, replace, require


def render(name, source):
    require(re.fullmatch(r"blood_[a-z0-9_]{1,25}", name), "invalid module name")
    declaration = read_source(source / "module.blood")
    policy = read_source(source / "policy.blood")
    prefix = rf"// SPDX-License-Identifier: GPL-2\.0-only\nnamespace {name}\n"
    match = re.fullmatch(
        prefix + r"\s*pub fn definition\(\) -> bk\.ModuleSpec \{\s*"
        r"bk\.ModuleSpec \{ seed: (0|[1-9][0-9]{0,4})u16, "
        r"capacity: ([1-9][0-9]?)u8, radix: (10|16)u8 \}\s*\}\s*",
        declaration.decode("ascii"))
    require(match, "expected a literal bk.ModuleSpec definition in module.blood")
    seed, capacity, radix = map(int, match.groups())
    require(seed <= 65535 and capacity <= 32, "invalid module defaults")
    require(re.match(prefix, policy.decode("utf-8")), "incorrect policy namespace or license")
    symbol = name + "_step_v1"
    packed = seed | (capacity << 16) | (int(radix == 16) << 22)
    native = LICENSE + f"""#define BK_F_POLICY {symbol}
#define BK_F_SEED {seed}
#define BK_F_CAPACITY {capacity}
#define BK_F_RADIX {radix}
#define BK_F_DECLARATION 0x{packed:06x}U
#include <linux/blood/foundation_module.h>
MODULE_DESCRIPTION("Blood pinned number module: {name}");
MODULE_LICENSE("GPL");
"""
    entry = LICENSE + f"""namespace {name}

@c_fn("{symbol}", signal_safe: true)
pub fn {symbol}(event: u64, reply: u64) -> u64 {{
    if bk.version(event) != 1u8 || bk.entry(event) != 0x96u8 ||
        bk.bus(event) != 0x96u8 || bk.channel(event) != 0u8 ||
        bk.saved(event) != 0u16 || bk.flags(event) != 0u8 {{ return 0u64 }}
    if bk.failed(reply) {{ return bk.propagate(reply) }}
    if bk.pc(event) == 0u8 {{ return bk.module_begin(definition()) }}
    decide(bk.pc(event), reply)
}}
"""
    return {
        "binding-src/package.blood": manifest(name).encode("ascii"),
        "binding-src/module.blood": declaration,
        "binding-src/policy.blood": policy,
        "binding-src/entry.blood": entry.encode("ascii"),
        "binding.c": native.encode("ascii"),
    }


def owned_output(path):
    require(not path.is_symlink() and path.is_file() and path.stat().st_nlink == 1,
            f"expected unlinked regular output: {path.name}")
    return read_source(path)


def generate(name, source, output, verify=False):
    expected = render(name, source)
    require(output.is_dir() and not output.is_symlink(), "invalid output directory")
    stamp = output / "binding.stamp"
    if stamp.exists() or stamp.is_symlink():
        owned_output(stamp)
    dest = output / "binding-src"
    require(not dest.is_symlink(), "invalid generated directory")
    if not verify:
        dest.mkdir(exist_ok=True)
    actual = {}
    for path in dest.iterdir():
        key = str(path.relative_to(output))
        require(key in expected, "unexpected generated package member")
        actual[key] = owned_output(path)
    target = output / "binding.c"
    if target.exists() or target.is_symlink():
        actual["binding.c"] = owned_output(target)
    for key, data in reconcile(expected, actual, verify).items():
        replace(output / key, data)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--name", required=True)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--verify", action="store_true")
    try:
        generate(**vars(parser.parse_args()))
    except (ValueError, OSError) as exc:
        sys.exit(f"blood foundations: {exc}")
