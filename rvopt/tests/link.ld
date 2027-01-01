SECTIONS {
  . = 0x1000; .text : { *(.text.start) *(.text .text.*) }
  . = 0x20000; .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) } .bss : { *(.bss .bss.*) *(COMMON) }
  __heap_start = ALIGN(16); __stack_top = 0xffff0;
}
