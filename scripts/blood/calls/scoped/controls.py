# SPDX-License-Identifier: GPL-2.0-only
"""Negative observations only. No artifact is patched or executed here."""
import re

from gate_controls import controls
from profile import require, SNAPSHOT, PROPOSE
from verify import reachable_ir, machine, inspect
from flow import path


def reject(reason, check, *args):
    try:
        check(*args)
    except ValueError as exc:
        require(reason in str(exc), "unexpected refusal: " + str(exc))
        return
    raise ValueError("missed negative: " + reason)


def changed(run, command, option, pattern, replacement):
    def observe(tool, *args):
        text = run(tool, *args)
        if tool == command and args[0] == option:
            edited = re.sub(pattern, replacement, text, flags=re.M)
            if edited == text:
                raise RuntimeError("unmatched control: " + pattern)
            return edited
        return text
    return observe


def policy_controls(run, key, obj, su, before, after, rows, rel, frame, index, size):
    controls(obj.read_bytes(), index, size, before, after)
    bad = re.sub(r"(@" + PROPOSE + r"\(i64 )%p0,", r"\g<1>1,", before)
    require(bad != before, "missing token control")
    reject("unreviewed operation", reachable_ir, key, bad)
    reject("unexpected operation ABI", reachable_ir, key,
           before.replace("@" + PROPOSE + "(i64, i32)", "@" + PROPOSE + "(i64, i64)"))
    reject("wrong reachable functions", reachable_ir, key, before + "\ndeclare void @other()\n")
    for pattern, value in ((r"R_X86_64_(?:PC32|PLT32)", "R_X86_64_GOTPCRELX"),
                           (r" - 4\s*$", " - 8\n")):
        reject("wrong fixup", inspect, changed(run, "llvm-readelf", "-Wr", pattern, value), key, obj, su)
    reject("frame mismatch", machine, rows, rel, frame + 8)
    first = next(pc for pc in rel if rel[pc] == SNAPSHOT)
    second = next(pc for pc in rel if rel[pc] == PROPOSE)
    reject("unapproved call", machine, {**rows, first: (b"\xff\xd0", "callq", "*%rax")}, rel, frame)
    reject("indirect or backward edge", machine, {**rows, first: (b"\xeb\xfe", "jmp", "0x0")}, rel, frame)
    reject("unapproved machine instruction", machine, {**rows, first: (b"\x0f\x0b", "ud2", "")}, rel, frame)
    # Inject one decoded observation just before an existing instruction. Keep
    # branch destinations pointing at the new observation, never touch ELF.
    def inject(site, op, operands):
        data, ins, args = rows[site]
        require(len(data) > 1 and site + 1 not in rows, "no injection room")
        return {**rows, site: (data[:1], op, operands), site + 1: (data[1:], ins, args)}

    # Replace the token save or restore and check volatile and partial aliases.
    restore = next(pc for pc, (_, op, args) in rows.items()
                   if first < pc < second and op == "movq" and args.endswith(", %rdi"))
    data, _, _ = rows[restore]
    reject("undefined register", path, key, {**rows, restore: (data, "movq", "%rdi, %rdi")}, rel, 0)
    reject("token not preserved", path, key, {**rows, restore: (data, "movl", "$0, %edi")}, rel, 0)
    candidate_control(key, rows, rel, second)
    entry = next(pc for pc, (raw, _, _) in rows.items() if len(raw) > 1 and pc < first)
    reject("unsaved register", path, key, inject(entry, "movl", "$0, %r15d"), rel, 0)
    ret = next(pc for pc, (_, op, _) in rows.items() if op == "retq")
    reject("unbalanced return", machine, {**rows, first: rows[ret]}, rel, frame)
    # Clobber the complete result at the return reached by each outcome.
    for sample in (-13, 4095):
        visited = path(key, rows, rel, sample)
        end = next(pc for pc in visited if rows[pc][1] == "retq")
        changed_rows = {**rows, end: (b"\x90", "movl", "$0, %eax"),
                        end + 1: rows[end]}
        reject("wrong full-width return", path, key, changed_rows, rel, sample)


def candidate_control(key, rows, rel, second):
    writes = [pc for pc, (_, _, args) in rows.items() if pc < second and
              args.split(",")[-1].strip() in ("%esi", "%rsi", "%sil")]
    pc = max(writes)
    reject("wrong candidate", path, key, {**rows, pc: (rows[pc][0], "movl", "$0xff, %esi")}, rel, 0)
