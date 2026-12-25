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
    LKL_PS5_CODE_END = DEFINED(__lkl_smp_blob) ? 0x1400000 : 0xC00000;
    . = 0;
    .lkl_header : { KEEP(*(.lkl_header)) } :image
    . = ALIGN(64);
    .lkl_keep : { KEEP(*(.lkl_keep .lkl_keep.*)) }
    . = ALIGN(4096);
    __core_text_start = .;
    .text : { *(.text .text.* .init.text .exit.text) }
    /* PS5 (loader option A, docs/PS5_PORT_PLAN.md 3.4): code and everything written at first INIT (the RELATIVE relocations land in .rodata) must not share a 4 KiB leaf. */
    /* Fixed 4 KiB-aligned RX/RW split: 12 MiB UP, 20 MiB SMP (13, then 16 MiB
     * in older builds). SMP reserves room for the diagnostics build as well.
     * A launch over a blob with another split is fine: the loader flushes every
     * page whose role changes on all CPUs (patch 99zzzz-layout-reload). */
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
        *(.data)
        /* SMP's static per-CPU chunk must start on a page; UP keeps its original layout. */
        . = DEFINED(__lkl_smp_blob) ? ALIGN(4096) : .;
        *(.data..percpu)
        *(.data.* .init.data .init.data.* .exit.data)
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
