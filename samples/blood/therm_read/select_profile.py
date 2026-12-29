# SPDX-License-Identifier: GPL-2.0-only
"""Bind one immutable Blood package to a private read-only scalar runner."""
import hashlib
import json
import os
from pathlib import Path
import sys

HERE = Path(__file__).absolute().parent
TOOLS = HERE.parents[2] / "scripts/blood"
sys.path.insert(0, str(TOOLS))
from register import read_source, reconcile, replace, require, unique_object

# Directory, command, approved package and policy SHA-256. No author text
# enters C, a path, a shell command or an export name.
PROFILES = {
    "signed_10mc": ("spi_gpio", 1,
                    "bf2a5cb634d1de173a83e9a3f3f9817d6e150e2e02a874cb65d0e04b88139206",
                    "d6e2364dc4e1ea39b3aa87e8188440f0608560eec9ffb45db39be4d20594e1d0"),
    "status_125mc": ("spi_status", 2,
                     "0a53f841580d639e1b120cd934f52d4491fcffe661a630b14d4c38b37f1d2e50",
                     "4b26f8f5817d44dec1343f94fe0be43675ae80f150355539813dfd20b2a7af39"),
}


def profile(data):
    require(len(data) <= 1024, "oversized profile")
    spec = json.loads(data.decode("ascii"), object_pairs_hook=unique_object)
    require(type(spec) is dict and spec.keys() == {"version", "profile"}, "profile fields")
    require(type(spec["version"]) is int and spec["version"] == 1, "profile version")
    key = spec["profile"]
    require(type(key) is str and key in PROFILES, "unknown profile")
    return PROFILES[key]


def approved(package, manifest, policy):
    require(not package.is_symlink(), "indirect package")
    files = {"package.blood": manifest, "policy.blood": policy}
    require({p.name for p in package.glob("*.blood")} == files.keys(), "package membership")
    for name, digest in files.items():
        require(hashlib.sha256(read_source(package / name)).hexdigest() == digest,
                f"unapproved {name}")


def header(symbol, command):
    return (f"/* SPDX-License-Identifier: GPL-2.0-only */\n"
            f"#define THERM_COMMAND {command}\n"
            f"extern u64 {symbol}(u64, u64);\n"
            f"BK_DEFINE_RUNNER(therm_steps, {symbol}, therm_dispatch, struct therm)\n"
            ).encode("ascii")


def check_output(dest, data, generate):
    require(not dest.is_symlink(), "indirect generated directory")
    if generate:
        dest.mkdir(exist_ok=True)
    expected = {"selected.h": data}
    actual = {}
    for p in dest.iterdir():
        require(p.name in expected, "unexpected generated input")
        actual[p.name] = read_source(p)
    for name, content in reconcile(expected, actual, not generate).items():
        replace(dest / name, content)
    reconcile(expected, {p.name: read_source(p) for p in dest.iterdir()}, True)


def main():
    dest, mode, *args = sys.argv[1:]
    require(mode in ("generate", "verify", "compile"), "invalid mode")
    require(not HERE.is_symlink(), "indirect fixture")
    name, command, manifest, policy = profile(read_source(HERE / "profile.json"))
    package = HERE.parent / name
    approved(package, manifest, policy)
    symbol = f"bk_{name}_step_v1"
    check_output(Path(dest), header(symbol, command), mode == "generate")
    if mode == "compile":
        os.execv(sys.executable, [sys.executable, "-B", str(TOOLS / "compile.py"), *args,
                                  "--package", str(package), "--symbol", symbol,
                                  "--entry", f"blood_{name}.{symbol}"])


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f"therm_read: {error}")
