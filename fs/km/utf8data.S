/* SPDX-License-Identifier: GPL-2.0-only */
/* fs/f2/utf8data.S for an object that the linker of Visual Studio takes (mkkm.sh) */

	.section .rdata,"dr"

	.balign 8
	.globl f2fs_utf8data
f2fs_utf8data:
	.incbin "f2/utf8data.bin"
	/* the offsets in the tables of utf8data.c point into this many bytes */
	.if (. - f2fs_utf8data) != 64256
	.error "utf8data.bin does not match utf8data.c"
	.endif
