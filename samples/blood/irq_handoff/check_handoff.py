# SPDX-License-Identifier: GPL-2.0-only
"""Closed author grammar for the two simulated interrupt bindings."""
from pathlib import Path
import re
import sys


def check(path, name):
    if name not in ("irq_lanes", "irq_bucket") or path.name != name:
        raise ValueError("unexpected binding")
    if path.is_symlink() or any(p.is_symlink() for p in path.glob("*.blood")):
        raise ValueError("indirect driver source")
    if {p.name for p in path.glob("*.blood")} != {"package.blood", "policy.blood"}:
        raise ValueError("unexpected driver source")
    manifest = """// SPDX-License-Identifier: GPL-2.0-only
Package {
    name: "NAME"
    src: "."
    caps: []
    deps: [Dep { name: "bk", caps: [] }]
    ffi: Ffi { symbols: ["bk_NAME_v1"] }
}
"""
    if (path / "package.blood").read_bytes() != manifest.replace("NAME", name).encode():
        raise ValueError("unexpected package or export")
    text = (path / "policy.blood").read_bytes().decode("ascii")
    # Whitelist the whole translation unit, including the context split.
    # No aliases, additional declarations, raw words or user-defined calls.
    template = """// SPDX-License-Identifier: GPL-2.0-only
namespace NAME

priv fn hard(sample: u8) -> u64 {
    bk.handoff_capture(EXPRESSION)
}

priv fn deferred() -> u64 {
    bk.handoff_settle(DELAY)
}

@c_fn("bk_NAME_v1", signal_safe: true)
pub fn bk_NAME_v1(event: u64, reply: u64) -> u64 {
    if !bk.handoff_event(event) { return 0u64 }
    if bk.failed(reply) { return bk.propagate(reply) }
    if bk.pc(event) == 0u8 && reply == 0u64 {
        if bk.handoff_worker(event) { return deferred() }
        return hard(bk.channel(event))
    }
    bk.handoff_finish(event, reply)
}
"""
    pattern = re.escape(template.replace("NAME", name))
    pattern = pattern.replace("EXPRESSION", r"sample (?:& (?:[1-9]|[1-5][0-9]|6[0-3])|>> [1-5])u8")
    if not re.fullmatch(pattern.replace("DELAY", "[12]u8"), text):
        raise ValueError("expected hard six-bit capture and deferred settle only")


if __name__ == "__main__":
    check(Path(sys.argv[1]), sys.argv[2])
