ENTRY(probe_entry)
/* roy/stock_probe.c in the stock heap claim (0x2001D090-0x2001E490, roy/stock_timeslots.py):
 * MPSL records at 0x2001D0A0, private stack down from 0x2001D900, state 0x2001D900-0x2001DB80,
 * code from 0x2001DB80, run through the Code RAM alias (Zephyr's MPU makes SRAM execute-never).
 * Other Roy builds move the heap: the code is built -fropi, and app/wake_radio.cpp loads it at
 * the same offset into the running build's heap.
 * Explicit PHDRS keep lld from loading the ELF headers over live stock RAM. */
PHDRS {
    code PT_LOAD FLAGS(5);
}
SECTIONS {
    . = 0x0081db80;
    .text : { *(.text.entry) *(.text*) *(.rodata*) } :code
    ASSERT(. <= 0x0081e480, "wake probe overruns the heap claim")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) }
}
