ENTRY(probe_entry)
/* Explicit PHDRS keep lld from mapping the ELF headers into a LOAD segment,
 * which load_image would write over live stock RAM. */
PHDRS {
    code PT_LOAD FLAGS(5);
}
SECTIONS {
    . = 0x0081d200; /* Code RAM alias of 0x2001d200 */
    .text : { *(.text.entry) *(.text*) *(.rodata*) } :code
    ASSERT(. <= 0x0081d600, "grant probe overlaps its private stack")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) }
}
