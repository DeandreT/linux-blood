#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check both consumers and two isolated type errors in a one-case suite."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import kunit_gen

ROOT = Path(__file__).resolve().parents[2]


FIXTURE = b'{"version":1,"suite":"bkt_types","cases":[{"case":"test_value","input":5}]}'
VALID = "assert_eq(input.to_i32(), 5i32)"
ERRORS = (("expectation", "assert_eq(input.to_i32(), true)", "i32"),
          ("return", "input == 5u16", "u64"))


def require_diagnostic(text, expected):
    text = re.sub(r"\x1b\[[0-9;]*m", "", text)
    errors = re.findall(r"\brejected ([a-z_]+)\b", text)
    if (errors != ["type_mismatch"] or
            not re.search(r"(?:^|[/\s])cases\.blood:3:\d+\b", text, re.M) or
            f"expected `{expected}`, found `bool`" not in text):
        raise RuntimeError(f"expected cases.blood:3 type_mismatch ({expected} vs bool)")


def reject(adapter, args, work, expected):
    # The adapter forwards failed stdout to stderr; the compiler also inherits fd 2.
    with tempfile.TemporaryFile(mode="w+b", dir=work) as log:
        sys.stderr.flush()
        saved = os.dup(2)
        try:
            os.dup2(log.fileno(), 2)
            try:
                adapter.build(args, work)
            except subprocess.CalledProcessError as exc:
                if (exc.cmd != [args.blood, "check"] or exc.returncode != 1
                        or args.output.exists()):
                    raise
            else:
                raise RuntimeError("ill-typed case accepted")
        finally:
            sys.stderr.flush()
            os.dup2(saved, 2)
            os.close(saved)
            log.seek(0)
            text = log.read().decode("utf-8", errors="replace")
            sys.stderr.write(text)
    require_diagnostic(text, expected)


def check(opts, name):
    import compile as adapter

    with tempfile.TemporaryDirectory(dir=opts.work) as tmp:
        out = Path(tmp)
        src = ROOT / "samples/blood" / name
        if name == "bkt_types":
            src = out / "input"
            src.mkdir()
            (src / "suite.json").write_bytes(FIXTURE)
            (src / "cases.blood").write_text(
                kunit_gen.LICENSE + "namespace bkt_types\n"
                f"pub fn test_value(input: u16) -> u64 {{ {VALID} }}\n")
        kunit_gen.generate(name, src, out, False)
        package = out / "suite-src"
        symbol = name + "_step_v1"
        args = argparse.Namespace(blood=opts.blood, config=opts.config, clang=opts.clang,
                                  kernel_api=ROOT / "blood/kernel", package=package,
                                  symbol=symbol, entry=f"{name}.{symbol}", output=out / "ok.o")
        good = out / "positive"
        good.mkdir()
        adapter.build(args, good)
        if not args.output.stat().st_size:
            raise RuntimeError("missing verified object")
        print(f"{name}: verified object")
        if name == "bkt_types":
            source = package / "cases.blood"
            original = source.read_text()
            for kind, expression, expected in ERRORS:
                source.write_text(original.replace(VALID, expression))
                args.output = out / f"{kind}.o"
                work = out / kind
                work.mkdir()
                reject(adapter, args, work, expected)
                print(f"{name}: {kind} rejected with {expected}/bool type_mismatch")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("blood", "config", "work"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--clang", default="clang")
    options = parser.parse_args()
    if not all(p.is_absolute() for p in (options.blood, options.config, options.work)):
        parser.error("use absolute paths")
    for suite in ("bkt_bias", "bkt_flags", "bkt_types"):
        check(options, suite)
