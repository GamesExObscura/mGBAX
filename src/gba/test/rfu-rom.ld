ENTRY(_start)
SECTIONS {
  . = 0x08000000;
  .text : { *(.start) *(.text*) *(.rodata*) }
  .bss 0x02001000 (NOLOAD) : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.ARM.attributes) *(.comment) }
}
