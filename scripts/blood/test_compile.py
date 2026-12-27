# SPDX-License-Identifier: GPL-2.0-only
"""Run with python3 -B scripts/blood/test_compile.py."""

import unittest

from compile import (REQUIRED, UNSUPPORTED, check_asm, check_config, check_ir,
                     check_relocations, constant_scale, order_blocks)


class CheckTest(unittest.TestCase):
    def test_config(self):
        config = "".join(f"CONFIG_{k}=y\n" for k in REQUIRED)
        check_config(config)
        for key in UNSUPPORTED:
            with self.assertRaises(ValueError):
                check_config(config + f"CONFIG_{key}=y\n")
        with self.assertRaises(ValueError):
            check_config("")

    def test_runtime(self):
        ir = ("define hidden i32 @leaf(i32 %a, i32 %b) #0 {\n"
              '  ret i32 %a\n}\nattributes #0 = { noredzone nounwind "probe-stack"="inline-asm" }\n')
        check_ir(ir, "leaf")
        check_ir(ir.replace("  ret", "  %s = mul nsw i32 %a, 1000\n  ret"), "leaf")
        check_ir(ir.replace("hidden ", "hidden range(i32 0, 2) "), "leaf")
        with self.assertRaises(ValueError):
            check_ir(ir.replace("hidden ", "hidden range(i64 0, 2) "), "leaf")
        for op in ("call void @llvm.trap()", "%r = call i32 @helper()", 'call void asm "", ""()',
                   "%r = load i32, ptr @state", "unreachable", "%r = mul i32 %a, %b",
                   "%r = sdiv i32 %a, %b"):
            with self.assertRaises(ValueError):
                check_ir(ir.replace("  ret", f"  {op}\n  ret"), "leaf")

    def test_constant_scale(self):
        for op in ("mul nsw i32 %v, 37", "mul i64 %v, -13",
                   "sdiv i32 %x, 3", "udiv i64 %x, 257"):
            self.assertTrue(constant_scale(op))
        for op in ("mul i32 %x, %y", "mul i32 %x, 4294967299", "mul i64 %x, poison",
                   "sdiv i32 %x, -1", "sdiv exact i64 %x, 3", "udiv i32 %x, 0",
                   "udiv i32 %x, 1", "sdiv i64 %x, %y", "udiv i32 %x, 4294967296"):
            self.assertFalse(constant_scale(op))

    def test_machine_code(self):
        check_asm("  0: movl %edi, %eax\n  2: retq\n")
        check_asm("  0: imull $0x3e8, %edi, %eax\n  6: retq\n")
        check_asm("  0: imulq %rax, %rdi\n  4: retq\n")
        for op in ("movl %edi, -4(%rsp)", "ud2", "callq *%rax", "movaps %xmm0, %xmm1",
                   "fld1", "jmp 0x0", "pushq %rax", "syscall", "movl 0x100, %edi",
                   "testb $0, -4096(%rsp)", "subq $0x1000, %rsp", "jmpq *(%rip)",
                   "imull $0x3e8, (%rdi), %eax", "imulq %rsp, %rdi", "idivl %esi", "divq %rdi"):
            with self.assertRaises(ValueError):
                check_asm(f"  0: {op}\n  4: retq\n")

    def test_overflow_branches(self):
        for branch in ("jo", "jno"):
            def listing(target, end="retq"):
                return ("0000000000000000 <leaf>:\n  0: addl %esi, %edi\n"
                        f"  2: {branch} {target}\n  4: movl %edi, %eax\n  6: {end}\n")

            check_asm(listing("0x6"))
            check_asm(listing("0x6 <leaf+0x6>"))
            for target in ("0x0", "0x2", "0x5", "0x8", "unknown", "*%rax", "*(%rax)",
                           "0x6(%rax)", "0x6 <foreign+0x6>", "0x6 <leaf+0x4>", "0x6, %rax"):
                with self.subTest(branch=branch, target=target), self.assertRaises(ValueError):
                    check_asm(listing(target))
            with self.assertRaises(ValueError):
                check_asm(listing("0x6", "ud2") + "  8: retq\n")
            for op in (f"set{branch[1:]} %al", f"cmov{branch[1:]}l %esi, %eax"):
                with self.assertRaises(ValueError):
                    check_asm(f"  0: {op}\n  4: retq\n")

    def test_overflow_move(self):
        check_asm("      5a:      \tcmovoq\t%rcx, %rax\n      5e:      \tretq\n")
        for reg in ("%rax", "%rcx", "%rdx", "%rsi", "%rdi", "%r8", "%r9", "%r10", "%r11"):
            check_asm(f"  0: cmovoq {reg}, %rax\n  4: retq\n")
            check_asm(f"  0: cmovoq %rcx, {reg}\n  4: retq\n")

        for operand in ("(%rcx)", "8(%rcx)", "(%rax,%rdi,8)", "%fs:0", "0x10(%rip)",
                        "*%rax", "$1", "%rsp", "%rbp", "%rip", "%rbx", "%r12", "%r15",
                        "%eax", "%ax", "%al", "%ah", "%r8d", "%r9w", "%r10b", "%spl",
                        "%r0", "%r08", "%r16", "%raxq", "%xmm0", "%mm1", "%cr0", "%k1"):
            for args in (f"{operand}, %rax", f"%rcx, {operand}"):
                with self.subTest(args=args), self.assertRaises(ValueError):
                    check_asm(f"  0: cmovoq {args}\n  4: retq\n")
        for args in ("", "%rcx", "%rcx %rax", "%rcx,, %rax", "%rcx, %rax, %rdx",
                     "%rcx, %rax # alias", "%rcx, %rax(%rsp)", "%rcx, %rax; retq"):
            with self.subTest(args=args), self.assertRaises(ValueError):
                check_asm(f"  0: cmovoq {args}\n  4: retq\n")
        for op in ("cmovo %rcx, %rax", "cmovnoq %rax, %rcx", "cmovol %ecx, %eax",
                   "cmovow %cx, %ax", "cmovob %cl, %al", "cmovpq %rcx, %rax",
                   "seto %al", "setno %al", "fcmovb %st(1), %st"):
            with self.subTest(op=op), self.assertRaises(ValueError):
                check_asm(f"  0: {op}\n  4: retq\n")
        for op in ("ud2", "jo 0x0", "jno 0x5", "callq *%rcx", "movq (%rax), %rcx"):
            with self.subTest(op=op), self.assertRaises(ValueError):
                check_asm(f"  0: cmovoq %rcx, %rax\n  4: {op}\n  6: retq\n")

    def test_inverse_overflow_move(self):
        check_asm("  51: negb %dil\n  54: movabsq $0x5106010000000000, %rax\n"
                  "  5e: \tcmovnoq\t%rcx, %rax\n  62: retq\n")
        check_asm("  0: cmovnoq %rcx,%rax\n  4: retq\n")
        for operand in ("(%rcx)", "-8(%rsp)", "(%rax,%rdi,8)", "%fs:0", "0x10(%rip)",
                        "*%rax", "$1", "%rsp", "%rbp", "%rip", "%rbx", "%r12", "%r13",
                        "%r14", "%r15", "%rdx", "%rsi", "%rdi", "%r8", "%r9", "%r10",
                        "%r11", "%ecx", "%eax", "%cx", "%cl", "%r8d", "%xmm0", "%cr0"):
            for args in (f"{operand}, %rax", f"%rcx, {operand}"):
                with self.subTest(args=args), self.assertRaises(ValueError):
                    check_asm(f"  0: cmovnoq {args}\n  4: retq\n")
        for args in ("", "%rcx", "%rcx %rax", "%rcx,, %rax", "%rcx, %rax, %rdx",
                     "%rax, %rcx", "%rax, %rax", "%rcx, %rcx", "%rcx, %rax # alias",
                     "%rcx, %rax(%rsp)", "%rcx, %rax; retq", "%rcx, %raxq"):
            with self.subTest(args=args), self.assertRaises(ValueError):
                check_asm(f"  0: cmovnoq {args}\n  4: retq\n")
        for op in ("cmovno %rcx, %rax", "cmovnol %ecx, %eax", "cmovnow %cx, %ax",
                   "cmovnob %cl, %al", "cmovnpq %rcx, %rax", "setno %al", "seto %al"):
            with self.subTest(op=op), self.assertRaises(ValueError):
                check_asm(f"  0: {op}\n  4: retq\n")
        for op in ("ud2", "jno 0x0", "jo 0x5", "callq *%rcx", "movq (%rax), %rcx"):
            with self.subTest(op=op), self.assertRaises(ValueError):
                check_asm(f"  0: cmovnoq %rcx, %rax\n  4: {op}\n  6: retq\n")
        with self.assertRaises(ValueError):
            check_asm("  0: cmovnoq %rcx, %rax\n")
        with self.assertRaises(ValueError):
            check_asm("  0: btq $1, %rdi\n  5: cmovnoq %rcx, %rax\n  9: retq\n")

    def test_bit_test(self):
        def listing(op="btq $0x20, %rdi", branch="jb 0xc3 <leaf+0xc3>", at="31"):
            return (f"0000 <leaf>:\n  2c: {op}\n  {at}: {branch}\n"
                    "  37: cmpb $0x3, %al\n  c3: retq\n")

        check_asm(listing())
        for reg in ("rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11"):
            for bit in ("0", "0x0", "32", "63", "0x3f"):
                check_asm(listing(f"btq\t${bit}, %{reg}", "jb 0xc3"))
        for args in ("$64, %rdi", "$0x40, %rdi", "$0xff, %rdi", "$-1, %rdi",
                     "$0x20+1, %rdi", "%rcx, %rdi", "32, %rdi", "$1, (%rax)",
                     "$1, 8(%rdi,%rax,8)", "$1, %rdi # suffix", "$1, %rdi, %rax",
                     "$1, %rdi:8", "$1", "%rdi, $1", "$1, %rdi; retq"):
            with self.subTest(args=args), self.assertRaises(ValueError):
                check_asm(listing("btq " + args))
        for reg in ("rbx", "rbp", "rsp", "rip", "r12", "r13", "r14", "r15",
                    "edi", "di", "dil", "r8d", "xmm0", "r16", "fs"):
            with self.subTest(reg=reg), self.assertRaises(ValueError):
                check_asm(listing(f"btq $1, %{reg}"))
        for op in ("bt", "btw", "btl", "btsq", "btrq", "btcq", "lock btq"):
            with self.subTest(op=op), self.assertRaises(ValueError):
                check_asm(listing(op + " $1, %rdi"))
        for branch in ("je 0xc3", "jbe 0xc3", "jo 0xc3", "jmp 0xc3", "jb *%rax",
                       "jb 0x2c", "jb 0x31", "jb 0x38", "jb 0xc3 <other+0xc3>",
                       "jb 0xc3 <leaf+0x37>", "jb 0xc3 # tail", "jb 0xc3, %rax",
                       "retq", "xorl %eax, %eax\n  33: jb 0xc3"):
            with self.subTest(branch=branch), self.assertRaises(ValueError):
                check_asm(listing(branch=branch))
        with self.assertRaises(ValueError):
            check_asm(listing(at="32"))
        with self.assertRaises(ValueError):
            check_asm("  0: btq $1, %rax\n")
        for op in ("pushq %rax", "movq (%rax), %rax", "callq 0xc3", "jmp 0x2c"):
            with self.subTest(op=op), self.assertRaises(ValueError):
                check_asm(listing().replace("cmpb $0x3, %al", op))

    def test_relocations(self):
        text = "Relocations [\n Section (4) .rela.stack_sizes {\n 0x0 R_X86_64_64 .text 0x0\n }\n]\n"
        check_relocations("Relocations [\n]\n")
        for bad in (text.replace(".rela.stack_sizes", ".rela.text"),
                    text.replace("R_X86_64_64", "R_X86_64_GOTPCRELX"),
                    text.replace("0x0 R_", "0x1 R_"), ""):
            with self.assertRaises(ValueError):
                check_relocations(bad)

    def test_layout(self):
        body = "\nentry:\n  br label %mid\nend:\n  ret i32 1\nmid:\n  br label %end"
        ordered = order_blocks(body)
        self.assertLess(ordered.index("mid:"), ordered.index("end:"))
        with self.assertRaises(ValueError):
            order_blocks(body.replace("br label %end", "br label %entry"))


if __name__ == "__main__":
    unittest.main()
