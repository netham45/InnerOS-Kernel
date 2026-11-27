ENTRY(iface_init)
SECTIONS {
  . = 0;
  .text : { *(.text.iface_init) *(.text.iface_dispatch) *(.text .text.*) *(.rodata .rodata.*) }
  /DISCARD/ : { *(.eh_frame*) *(.note*) *(.comment*) *(.data*) *(.bss*) *(.got*) *(.plt*) *(.dynamic*) }
}
