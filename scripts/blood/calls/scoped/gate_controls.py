"""Future isolated object-stage controls. Never write altered observations to disk."""
import struct

from verify import alignment, allocated_sections


def reject(fn, reason, *args):
    try:
        fn(*args)
    except ValueError as exc:
        if str(exc) == reason:
            return
        raise
    raise RuntimeError("accepted control: " + reason)


def controls(obj, index, length, before, localized):
    # Supply actual policy bytes and the audited .text index/size from the ELF.
    allocated_sections(obj, index, length)
    start = struct.unpack_from("<Q", obj, 40)[0]
    strings = struct.unpack_from("<H", obj, 62)[0]
    extra = bytearray(obj)
    # The real nonallocated string table becomes a second allocated section
    # with an OS-specific flag. Text flag parsing could miss a mixed-case row.
    struct.pack_into("<Q", extra, start + 64 * strings + 8, 0x00100002)
    reject(allocated_sections, "unexpected allocated contents", extra, index, length)
    alignment(before, False)
    alignment(localized, True)
    reject(alignment, "pre-existing stack alignment", localized, False)
    reason = "missing unique active stack ABI"
    reject(alignment, reason, localized.replace("!llvm.module.flags =", "!detached ="), True)
    reject(alignment, reason, localized.replace('"override-stack-alignment", i32 8',
                                               '"override-stack-alignment", i32 16'), True)
