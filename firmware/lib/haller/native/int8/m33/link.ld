/* Cortex-M33 test programs under QEMU (machine mps2-an505), with the memory of an RP2350:
 * FLASH  code, constants and the weights (read in place), at the secure alias of the first SSRAM (where the AN505
 *        starts: initial vector table at 0x10000000); 4 MB (the flash of a Pico 2);
 * RAM    520 KB, the RP2350's SRAM: data, bss, a heap capped at HEAP_SIZE, the main stack at the top.
 * Overflowing RAM is a link error; the heap is checked at run time (sbrk in m33_start.c). */
HEAP_SIZE = DEFINED(HEAP_SIZE) ? HEAP_SIZE : 120K;
STACK_SIZE = DEFINED(STACK_SIZE) ? STACK_SIZE : 16K;

MEMORY
{
  FLASH (rx)  : ORIGIN = 0x10000000, LENGTH = 4M
  RAM   (rwx) : ORIGIN = 0x38000000, LENGTH = 520K
}

ENTRY(reset_handler)

SECTIONS
{
  .text : {
    KEEP(*(.vectors))
    *(.text*)
    *(.rodata*)
    . = ALIGN(16);
  } > FLASH
  .ARM.exidx : { *(.ARM.exidx*) } > FLASH
  __data_load = LOADADDR(.data);
  .data : { __data_start = .; *(.data*) . = ALIGN(4); __data_end = .; } > RAM AT > FLASH
  .bss (NOLOAD) : { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(8); __bss_end = .; } > RAM
  .heap (NOLOAD) : { __heap_start = .; . += HEAP_SIZE; __heap_end = .; } > RAM
  .stack (NOLOAD) : { . = ALIGN(8); __stack_limit = .; . += STACK_SIZE; __stack_top = .; } > RAM
  __ram_used = __stack_top - ORIGIN(RAM);
}
