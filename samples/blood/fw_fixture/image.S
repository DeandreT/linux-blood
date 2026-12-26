/* SPDX-License-Identifier: GPL-2.0-only */
/* x86-64 layout from drivers/base/firmware_loader/builtin/Makefile. */
	.section .rodata,"a",@progbits
	.globl bk_fw_payload
bk_fw_payload:
	.byte 0x42, 0x4b, 0x00, 0x02, 0x17, 0x80, 0x00, 0xa5
.Lend:
.Lname:
	.asciz "blood-kunit-v1.bin"
	.section .builtin_fw,"a",@progbits
	.balign 8
	.quad .Lname, bk_fw_payload, .Lend - bk_fw_payload
