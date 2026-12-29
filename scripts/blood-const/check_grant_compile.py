# SPDX-License-Identifier: GPL-2.0-only
"""Host-only record grant control. Invoke explicitly, outside Kbuild."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
RECORD = ROOT / "samples/blood/files/record"
API = ROOT / "blood/kernel"
SYMBOL = "bk_record_step_v1"
ADAPTER = "7dcdecefeff0a7e9396744a3e65b46d4d7961fa92ba441df72ad99967caec43f"
MEMBERS = "b630fd1f97bf326672bd6bcd95512bb74a2be5c692719cbb7ea52ae1f49ab8b0"
PACKAGE = "39da93970d4d16e9deefeca6cd5678a1fd557ac0bcc6bba282d1b82e3d175165"
GOOD = "9e118721132018788ff7711439b7657452238054311238011b39250d5b72a19f"
BAD = "cde26bb12c3de224feb3cbe89d5c997f06a9c379f690dc71d3b3bd671bdadc8f"
INITIALIZER = b"pub const WRITE_LIMIT: u8 = checked_write_limit(128u8)\n"


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def members(directory):
    files = {}
    for path in sorted(directory.glob("*.blood")):
        require(path.is_file() and not path.is_symlink(), f"invalid member: {path}")
        files[path.name] = path.read_bytes()
    return files


def check_api(directory):
    rows = "".join(f"{digest(data)}  blood/kernel/{name}\n"
                   for name, data in members(directory).items())
    require(digest(rows.encode()) == MEMBERS, "unexpected bk membership or bytes")


def require_diagnostic(text):
    # Compact output only. Stop for review if the CLI renders the Bake fault differently.
    footer = "error: 1 definition(s) refused\n"
    require(text.endswith("\n" + footer), "missing terminal single-refusal footer")
    text = text.removesuffix(footer)
    text = re.sub(r"\x1b\[[0-9;]*m", "", text)
    require(re.findall(r"\[([a-z_]+)\]\s+", text) == ["expand"] and
            len(re.findall(r"\brejected\b", text)) == 1, "expected one expansion refusal")
    require(re.search(r"\[expand\]\s+rejected\s+invalid_const_expression\b"
                      r"[^\n]*\bassertion_failed\b", text), "wrong phase, code or reason")
    require(re.search(r"(?<![\w.])blood_record\.WRITE_LIMIT\b", text), "wrong constant")
    require(not re.search(r"(?im)^\s*(?:error\b|fatal\b|panic\b|traceback\b|unsupported\b)", text),
            "additional failure")


def reject(build, args, work):
    # As in check_kunit_compile.py, capture both inherited fd 2 and the
    # adapter's forwarding of the failed command's stdout.
    with tempfile.TemporaryFile(dir=work) as log:
        sys.stderr.flush()
        saved = os.dup(2)
        try:
            os.dup2(log.fileno(), 2)
            try:
                build(args, work)
            except subprocess.CalledProcessError as exc:
                if exc.cmd != [args.blood, "check"] or exc.returncode != 1:
                    raise
            else:
                raise RuntimeError("129-byte write grant accepted")
        finally:
            sys.stderr.flush()
            os.dup2(saved, 2)
            os.close(saved)
            log.seek(0)
            data = log.read()
            sys.stderr.buffer.write(data)
            sys.stderr.flush()
    for path in (args.output, work / "ir", work / "leaf.o"):
        require(not os.path.lexists(path), f"unexpected negative output: {path}")
    require_diagnostic(data.decode("utf-8"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("blood", "config", "work"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--clang", default="clang")
    opts = parser.parse_args()
    if not all(p.is_absolute() for p in (opts.blood, opts.config, opts.work)):
        parser.error("use absolute paths for --blood, --config and --work")

    adapter = ROOT / "scripts/blood/compile.py"
    require(digest(adapter.read_bytes()) == ADAPTER, "unexpected kernel adapter")
    build = runpy.run_path(str(adapter))["build"]
    check_api(API)
    original = members(RECORD)
    require(set(original) == {"package.blood", "policy.blood"} and
            digest(original["package.blood"]) == PACKAGE and
            digest(original["policy.blood"]) == GOOD, "unexpected record package")
    source = original["policy.blood"]
    require(source.count(INITIALIZER) == 1, "ambiguous grant")
    negative = source.replace(INITIALIZER, INITIALIZER.replace(b"128u8", b"129u8"))
    require(digest(negative) == BAD, "unexpected control")

    for label, policy in (("positive", source), ("negative", negative)):
        with tempfile.TemporaryDirectory(dir=opts.work) as tmp:
            work = Path(tmp)
            package = work / "input"
            package.mkdir()
            expected = {**original, "policy.blood": policy}
            for name, data in expected.items():
                (package / name).write_bytes(data)
            args = argparse.Namespace(blood=opts.blood, clang=opts.clang, config=opts.config,
                                      package=package, kernel_api=API, output=work / "policy.o",
                                      entry="blood_record." + SYMBOL, symbol=SYMBOL)
            if label == "positive":
                build(args, work)
                require(args.output.stat().st_size > 0, "missing verified policy.o")
            else:
                reject(build, args, work)
            require(members(work / "src/driver") == expected, "staged record changed")
            check_api(work / "src/kernel")
        print(f"record grant: {label} complete", flush=True)


if __name__ == "__main__":
    main()
