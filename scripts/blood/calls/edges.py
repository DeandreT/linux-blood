# SPDX-License-Identifier: GPL-2.0-only
"""ELF64 x86-64 cross-checks independent of the two policy disassemblers."""
from collections import Counter
import re
import struct

from direct_check import require


class Elf:
    def __init__(self, path, linked=False):
        self.path = path
        require(64 <= path.stat().st_size <= 256 << 20, "ELF size outside audit budget")
        self.linked = linked
        raw = self.data = path.read_bytes()
        require(raw[:7] == b"\x7fELF\x02\x01\x01" and
                struct.unpack_from("<HH", raw, 16) == (2 if linked else 1, 62), "wrong ELF")
        start = struct.unpack_from("<Q", raw, 40)[0]
        size, count, names = struct.unpack_from("<HHH", raw, 58)
        require(size == 64 and 0 < names < count < 0xff00 and start + count*64 <= len(raw),
                "unsupported section table")
        self.sections = list(struct.iter_unpack("<IIQQQQIIQQ", raw[start:start+count*64]))
        require(not any(self.sections[0]) and all(s[1] != 9 for s in self.sections),
                "unsupported relocation format")
        self.names = [self.string(names, s[0]) for s in self.sections]
        self.table, = [i for i, s in enumerate(self.sections) if s[1] == 2]
        strings = self.sections[self.table][6]
        self.symbols = [(self.string(strings, n), info, vis, idx, value, length)
                        for n, info, vis, idx, value, length in self.rows(self.table, "<IBBHQQ")]

    def rows(self, index, fmt):
        sec = self.sections[index]
        require(sec[9] == struct.calcsize(fmt) and sec[4]+sec[5] <= len(self.data), "table bounds")
        return struct.iter_unpack(fmt, self.data[sec[4]:sec[4]+sec[5]])

    def string(self, table, offset):
        s = self.sections[table]
        start = s[4] + offset
        end = self.data.find(b"\0", start, s[4]+s[5])
        require(s[1] == 3 and end >= start, "bad ELF name")
        return self.data[start:end].decode("ascii")

    def location(self, name):
        row, = [s for s in self.symbols if s[0] == name]
        _, info, vis, idx, base, size = row
        require(info in (2, 18) and vis == 2 and size and idx and
                self.sections[idx][2] & 6 == 6, "invalid protected function " + name)
        for other in self.symbols:
            n, kind, _, sec, addr, length = other
            if sec != idx or kind & 15 == 3 or n == name:
                continue
            require(addr >= base+size or addr+max(1, length) <= base, "alias into " + name + ": " + n)
        return idx, base, size

    def read(self, idx, addr, size):
        s = self.sections[idx]
        off = addr - s[3]
        require(0 <= off <= s[5]-size and s[4]+s[5] <= len(self.data), "bad section range")
        return self.data[s[4]+off:s[4]+off+size]

    def relocs(self):
        for i, s in enumerate(self.sections):
            if s[1] != 4:
                continue
            src = s[7]
            require(s[6] == self.table and self.names[i] == ".rela" + self.names[src],
                    "wrong relocation table")
            if self.names[src].startswith(".debug") and not self.sections[src][2] & 2:
                continue
            for off, info, add in self.rows(i, "<QQq"):
                yield src, off, info & 0xffffffff, self.symbols[info >> 32], add


def target_of(symbol, add, kind, executable, ranges):
    name, _, _, section, value, _ = symbol
    # PC32/PLT32 E8 operands are relative to the next PC. A PC-relative
    # address in data is relative to the field. Also screen for trailing
    # immediates in executable RIP-relative addressing; ambiguity is a hold.
    bias = 4 if executable and kind in (2, 4) else 0
    if name in ranges:
        require(add + bias == 0, "protected symbol plus addend")
        return name
    for label, (idx, base, size) in ranges.items():
        if idx != section:
            continue
        delta = value + add + bias - base
        if 0 <= delta < size:
            require(delta == 0, "protected interior")
            return label
        if bias and -8 <= delta < 0:
            require(False, "ambiguous RIP reference near " + label)
    return None


def references(elf, ranges):
    result = {}
    for src, pos, kind, symbol, add in elf.relocs():
        executable = bool(elf.sections[src][2] & 4)
        target = target_of(symbol, add, kind, executable, ranges)
        if target is None:
            continue
        raw = elf.read(src, pos-1, 5)
        disp = ranges[target][1] - pos - 4 if elf.linked else 0
        require(executable and kind in (2, 4) and raw == b"\xe8" + struct.pack("<i", disp),
                "non-call reference to " + target)
        caller, = [s for s in elf.symbols if s[3] == src and s[1] & 15 == 2 and
                   s[4] <= pos-1 and pos+4 <= s[4]+s[5]]
        site = caller[0], pos - 1 - caller[4]
        require(site not in result, "duplicate caller site")
        result[site] = target
    return result


def compare_body(source, linked, name):
    idx, start, size = source.location(name)
    dest = linked.location(name)
    require(size == dest[2], "changed extent " + name)
    old, new = bytearray(source.read(idx, start, size)), bytearray(linked.read(*dest))
    fields = set()
    for src, pos, kind, _, _ in source.relocs():
        if src != idx or not start <= pos < start+size:
            continue
        width = {1: 8, 2: 4, 4: 4, 10: 4, 11: 4}.get(kind)
        require(width and pos+width <= start+size and not fields.intersection(range(pos, pos+width)),
                "unknown or overlapping C fixup")
        fields.update(range(pos, pos+width))
        off = pos-start
        old[off:off+width] = new[off:off+width] = bytes(width)
    require(old == new, "unrelocated bytes changed: " + name)


def final_calls(lines, ranges):
    found = Counter()
    caller = None
    for line in lines:
        head = re.fullmatch(r"([0-9a-f]+) <(.+)>:", line.strip())
        if head:
            caller = head[2], int(head[1], 16)
            continue
        branch = re.match(r"\s*([0-9a-f]+):\s+(callq?|j[a-z]+|loop\w*)\s+0x([0-9a-f]+)\b", line)
        if not branch:
            continue
        pc, target = int(branch[1], 16), int(branch[3], 16)
        for name, (_, base, size) in ranges.items():
            if not base <= target < base+size:
                continue
            if base <= pc < base+size and not branch[2].startswith("call"):
                continue
            require(caller and branch[2] in ("call", "callq") and target == base,
                    "linked jump or interior target: " + name)
            found[caller[0], pc-caller[1], name] += 1
            print("BLOOD edge", caller[0], hex(pc), name, hex(target))
    return found


def check_edges(image, units, expected, run):
    final = Elf(image, True)
    aggregate = Elf(image.parent / "vmlinux.o")
    positions = {n: final.location(n) for n in units}
    require(len({p[1] for p in positions.values()}) == len(units), "folded cross-profile code")
    ranges = {n: aggregate.location(n) for n in units}
    wrappers = {n for n in units if "_invoke_" in n}
    all_sites = dict(expected)
    for path in sorted(set(units.values())):
        obj = Elf(path)
        local = {n: obj.location(n) for n in units if units[n] == path}
        # Undefined imports only match by name; index zero is never an alias.
        for n in units.keys() - local.keys():
            local[n] = (-1, 0, 0)
        require(references(obj, local) == {s: t for s, t in expected.items() if units[s[0]] == path},
                "unexpected input caller " + str(path))
        for name in units:
            if units[name] == path:
                compare_body(obj, final, name)
    for directory in sorted({p.parent for p in units.values()}):
        test = Elf(directory / "tests.o")
        require(not any(n in units and (n not in wrappers or sec) for n, _, _, sec, _, _ in test.symbols),
                "test bypass or definition")
        calls = references(test, {n: (-1, 0, 0) for n in units})
        require(set(calls.values()) == {n for n in wrappers if units[n].parent == directory}
                and all_sites.keys().isdisjoint(calls), "foreign test calls")
        all_sites.update(calls)
    require(references(aggregate, ranges) == all_sites, "aggregate cross-reference mismatch")
    if any(s[1] == 4 and final.sections[s[7]][2] & 4 for s in final.sections):
        require(references(final, positions) == all_sites, "linked relocation mismatch")
    decoded = run.lines("-d", "--no-show-raw-insn", image)
    require(final_calls(decoded, positions) == Counter((c, pc, n) for (c, pc), n in all_sites.items()),
            "final caller census mismatch")
