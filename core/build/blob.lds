/* Link addresses are blob offsets. Keep Linux init sections resident. */
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(lkl_ctl_entry)
/* The ELF is build metadata, not an executable loaded by an ELF loader. */
PHDRS { image PT_LOAD FLAGS(7); }
SECTIONS
{
    . = 0;
    .lkl_header : { KEEP(*(.lkl_header)) } :image
    . = ALIGN(64);
    .lkl_keep : { KEEP(*(.lkl_keep .lkl_keep.*)) }
    . = ALIGN(4096);
    __core_text_start = .;
    .text : { *(.text .text.* .init.text .exit.text) }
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
