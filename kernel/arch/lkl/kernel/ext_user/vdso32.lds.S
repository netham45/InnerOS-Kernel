/* SPDX-License-Identifier: GPL-2.0 */
OUTPUT_FORMAT("elf32-i386")
SECTIONS {
	vvar_start = -4 * 4096;
	vvar_page = vvar_start;
	timens_page = -4096;
	. = SIZEOF_HEADERS;
	.hash : { *(.hash) } :text
	.gnu.hash : { *(.gnu.hash) }
	.dynsym : { *(.dynsym) }
	.dynstr : { *(.dynstr) }
	.gnu.version : { *(.gnu.version) }
	.gnu.version_d : { *(.gnu.version_d) }
	.gnu.version_r : { *(.gnu.version_r) }
	.dynamic : { *(.dynamic) } :text :dynamic
	.text : { *(.text*) } :text
	.rodata : { *(.rodata*) } :text
	/DISCARD/ : { *(.note.GNU-stack) *(.comment) }
}
PHDRS {
	text PT_LOAD FLAGS(5) FILEHDR PHDRS;
	dynamic PT_DYNAMIC FLAGS(4);
}
VERSION {
	LINUX_2.5 {
		global: __kernel_vsyscall; __kernel_sigreturn; __kernel_rt_sigreturn;
		local: *;
	};
}
