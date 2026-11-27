/* PS5 target link script.  IDENTICAL to blob.lds except for the page-aligned code end (__core_code_end) that lets the packer publish the code leaves
 * RX and every later leaf RW+NX.  tests/ps5_blob_pack_host.py asserts the two scripts differ by exactly that.  Do not edit one without the other. */
/* Link addresses are blob offsets. Keep Linux init sections resident. */
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(lkl_ctl_entry)
/* The ELF is build metadata, not an executable loaded by an ELF loader. */
PHDRS { image PT_LOAD FLAGS(7); }
SECTIONS
{
    LKL_PS5_CODE_END = 0xC00000;
    . = 0;
    .lkl_header : { KEEP(*(.lkl_header)) } :image
    . = ALIGN(64);
    .lkl_keep : { KEEP(*(.lkl_keep .lkl_keep.*)) }
    . = ALIGN(4096);
    __core_text_start = .;
    .text : { *(.text .text.* .init.text .exit.text) }
    /* PS5 (loader option A, docs/PS5_PORT_PLAN.md 3.4): code and everything written at first INIT (the RELATIVE relocations land in .rodata) must not share a 4 KiB leaf. */
    /* FIXED code region (hwgl13c+): the RX/RW boundary must be identical in every build, or a re-arm changes a page between NX and X for CPUs whose TLBs still hold the old data translation
     * (ps5/loader-patches README 99h, docs/PS5_FIRST_CORE_RUN.md 'Resuming a module without a loader' and the pin + local flush design).  The code region ends at 12 MiB whatever the code size;
     * the link FAILS when .text outgrows it (raise LKL_PS5_CODE_END deliberately: that one transition needs a console restart, no re-arm across it). */
    __core_text_used = .;
    ASSERT(__core_text_used <= LKL_PS5_CODE_END, "PS5 core: .text outgrew the fixed code region LKL_PS5_CODE_END (core/build/blob-ps5.lds)")
    . = LKL_PS5_CODE_END;
    __core_code_end = .;
    .rodata : { *(.rodata .rodata.*) *(.notes) }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .hash : { *(.hash) }
    .gnu.hash : { *(.gnu.hash) }
    .rela.dyn : { *(.rela .rela.*) }
    __core_text_end = .;
    . = ALIGN(4096);
    __core_data_start = .;
    .data : {
        *(.data .data.* .init.data .init.data.* .exit.data)
        *(.pci_fixup) *(__param) *(.got .got.*) *(.dynamic)
    }
    __core_data_end = .;
    . = ALIGN(8);
    __core_pristine_start = .;
    .lkl_pristine : { BYTE(0); . += SIZEOF(.data) - 1; }
    . = ALIGN(8);
    __core_reloc_start = .;
    .lkl_relocs : { BYTE(0); . += (SIZEOF(.rela.dyn) / 24) * 16; }
    __core_image_end = .;
    . = ALIGN(4096);
    __core_bss_start = .;
    .bss (NOLOAD) : { *(.bss .bss.*) *(COMMON) }
    __core_bss_end = .;
    /DISCARD/ : { *(.comment .note.GNU-stack .eh_frame .eh_frame_hdr) }
}
ASSERT(lkl_blob_header == 0, "blob header must be at offset zero")
