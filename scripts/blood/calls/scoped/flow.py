# SPDX-License-Identifier: GPL-2.0-only
"""Narrow x86-64 AT&T dataflow for the two inspected decisions only."""
import re
from profile import SNAPSHOT, PROPOSE, require

TOKEN = "entry-token"
RESULT = "proposal-result"
SAVED = {"rbp", "rbx", "r12", "r13", "r14", "r15"}
ALIASES = {}
for full, low in (("rax", "al"), ("rbx", "bl"), ("rcx", "cl"), ("rdx", "dl"),
                  ("rsi", "sil"), ("rdi", "dil"), ("rbp", "bpl"), ("rsp", "spl")):
    for name, width in zip((full, "e" + full[1:], full[1:], low), (64, 32, 16, 8)):
        ALIASES["%" + name] = full, width
for i in range(8, 16):
    for suffix, width in zip(("", "d", "w", "b"), (64, 32, 16, 8)):
        ALIASES[f"%r{i}{suffix}"] = f"r{i}", width


def condition(code, flags):
    require(flags is not None, "unknown flags")
    cf, zf, sf, of = flags
    table = {"a": not cf and not zf, "ae": not cf, "b": cf, "be": cf or zf,
             "g": not zf and sf == of, "ge": sf == of, "l": sf != of,
             "le": zf or sf != of, "e": zf, "z": zf, "ne": not zf,
             "nz": not zf, "s": sf, "ns": not sf}
    require(code in table, "unsupported condition")
    return table[code]


def path(key, rows, rel, sample):
    # Token and second result are opaque 64-bit values. Treat every volatile
    # register and flags as undefined after either call, except the fresh RAX.
    initial = {reg: "initial:" + reg for reg in SAVED}
    regs = {**initial, "rdi": TOKEN}
    stack, calls, seen = [], [], set()
    flags = None
    pc = 0

    def read(arg, width):
        mask = (1 << width) - 1
        if arg.startswith("$"):
            return int(arg[1:], 0) & mask
        require(arg in ALIASES and ALIASES[arg][1] == width, "bad register width")
        value = regs.get(ALIASES[arg][0])
        require(value is not None, "undefined register")
        if isinstance(value, tuple):
            require(width == 8, "partial register read")
            return value[0]
        if isinstance(value, int):
            return value & mask
        require(width == 64, "truncated opaque value")
        return value

    def write(arg, width, value):
        require(arg in ALIASES and ALIASES[arg][1] == width, "bad destination")
        reg = ALIASES[arg][0]
        require(reg not in ("rsp", "rbp"), "frame overwrite")
        require(reg not in SAVED or any(s == reg for s, _ in stack), "unsaved register")
        if width < 64:
            require(isinstance(value, int), "partial opaque write")
            mask = (1 << width) - 1
            value &= mask
            if width < 32:
                old = regs.get(reg)
                if isinstance(old, int):
                    value |= old & ~mask
                else:
                    require(width == 8, "unsupported partial write")
                    value = (value,)
        regs[reg] = value

    while True:
        require(pc in rows and pc not in seen, "bad machine path")
        seen.add(pc)
        raw, op, operands = rows[pc]
        args = [s.strip() for s in operands.split(",")]
        nxt = pc + len(raw)
        if op == "retq":
            require(raw == b"\xc3" and not stack and all(regs.get(k) == v for k, v in initial.items()),
                    "failed register restoration")
            require(calls == ([SNAPSHOT] if sample < 0 else [SNAPSHOT, PROPOSE]), "wrong bypass")
            require(regs.get("rax") == (sample & ((1 << 64) - 1) if sample < 0 else RESULT),
                    "wrong full-width return")
            return seen
        if op in ("pushq", "popq"):
            require(operands in ALIASES and ALIASES[operands][1] == 64, "non-register save")
            reg = ALIASES[operands][0]
            require(reg in SAVED, "unapproved stack operand")
            if op == "pushq":
                require(regs[reg] == initial[reg] and all(k != reg for k, _ in stack), "late save")
                stack.append((reg, regs[reg]))
            else:
                require(stack and stack[-1][0] == reg, "unmatched pop")
                regs[reg] = stack.pop()[1]
        elif op == "movq" and operands == "%rsp, %rbp":
            require(stack == [("rbp", initial["rbp"])], "unexpected frame pointer")
            regs["rbp"] = "frame"
        elif op == "callq":
            require(raw == b"\xe8\0\0\0\0" and pc in rel and regs["rbp"] == "frame", "call form")
            require(regs.get("rdi") == TOKEN, "token not preserved")
            if not calls:
                require(rel[pc] == SNAPSHOT, "first call")
                result = sample & ((1 << 64) - 1)
            else:
                require(calls == [SNAPSHOT] and rel[pc] == PROPOSE and sample >= 0, "invalid proposal")
                expected = int(sample >= 3000) if key == "alarm" else (
                    10 if sample < 512 else 40 if sample < 2048 else 90)
                require(read("%esi", 32) == expected, "wrong candidate")
                result = RESULT
            calls.append(rel[pc])
            regs = {r: regs[r] for r in SAVED}
            regs["rax"] = result
            flags = None
        elif op.startswith("j"):
            target = int(operands.split()[0], 16)
            require(target > pc and target in rows, "bad branch")
            if op == "jmp" or condition(op[1:], flags):
                nxt = target
        elif op.startswith("set"):
            write(operands, 8, int(condition(op[3:], flags)))
        elif op in ("movzbl", "movzbq"):
            write(args[1], 32 if op == "movzbl" else 64, read(args[0], 8))
        else:
            require(len(args) == 2 and op[-1] in "lq", "unsupported instruction: " + op)
            src, dst = args
            width = 64 if op[-1] == "q" else 32
            kind = op[:-1]
            if kind == "mov":
                write(dst, width, read(src, width))
            elif kind.startswith("cmov"):
                # A false 32-bit CMOV still clears the high half.
                take = condition(kind[4:], flags)
                write(dst, width, read(src if take else dst, width))
            elif kind == "xor" and src == dst:
                write(dst, width, 0)
                flags = (False, True, False, False)
            else:
                require(kind in ("test", "cmp"), "unmodeled arithmetic")
                a, b = read(dst, width), read(src, width)
                require(isinstance(a, int) and isinstance(b, int), "opaque comparison")
                sign = 1 << (width - 1)
                diff = kind == "cmp"
                result = ((a - b) if diff else (a & b)) & (2 * sign - 1)
                flags = (diff and a < b, result == 0, bool(result & sign),
                         diff and bool((a ^ b) & (a ^ result) & sign))
        pc = nxt


def prove(key, rows, rel):
    require(key in ("alarm", "budget"), "unknown oracle")
    covered = set()
    # Entire snapshot contract: Linux negative errno range and valid samples.
    for sample in range(-4095, 4096):
        covered.update(path(key, rows, rel, sample))
    require(covered == rows.keys(), "unproved instruction")
