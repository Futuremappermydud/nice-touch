ENTRY(host)

PHDRS {
    code PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}

SECTIONS {
    . = 0x20002000;
    .text : { *(.text.entry) *(.text*) *(.rodata*) } :code
    . = 0x20008000;
    .bss (NOLOAD) : { *(.bss*) *(COMMON) } :data
    . = 0x20010000;
    .mailbox (NOLOAD) : { *(.mailbox) } :data
    /DISCARD/ : { *(.ARM.exidx*) }
}
