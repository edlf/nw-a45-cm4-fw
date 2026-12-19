/*
 * The CM4 runs code from its code SRAM at 0 (SoC 0x11300000, 192 KiB).
 * Its data goes where the stock firmware kept its own, in the SRAM behind
 * the shared lp_info page (SoC 0x11340000): 0x20010000-0x20014fff, stack
 * on top at 0x20015000. The driver checks the stack pointer is that.
 * The image has no initialised data: .data must stay empty, so the raw
 * .text is the whole image.
 */
MEMORY {
	CODE (rx)  : ORIGIN = 0x00000000, LENGTH = 0x30000
	RAM  (rw)  : ORIGIN = 0x20010000, LENGTH = 0x4000
}

ENTRY(reset)

SECTIONS {
	.text : {
		KEEP(*(.vectors))
		KEEP(*(.header))
		*(.text*)
		*(.rodata*)
		. = ALIGN(4);
	} > CODE

	.data : {
		*(.data*)
	} > RAM
	ASSERT(SIZEOF(.data) == 0, "no initialised data: the image is .text alone")

	.bss (NOLOAD) : {
		__bss_start = .;
		*(.bss*)
		*(COMMON)
		. = ALIGN(4);
		__bss_end = .;
	} > RAM

	__stack_top = 0x20015000;

	/DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes) *(.comment) }
}
