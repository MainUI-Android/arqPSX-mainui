/* arqPSX's open BIOS: a 512 KB ROM whose kernel runs from RAM at 0x500 (below 0xdf80, which some
   games patch), with the retail kernel's tables and exception handler at their addresses and the
   gaps between them left zero (games write there through null pointers). */
OUTPUT_ARCH(mips)
ENTRY(_reset)

MEMORY {
	kernel (rwx) : ORIGIN = 0x00000500, LENGTH = 0xdf80 - 0x500
	rom (rx) : ORIGIN = 0xbfc00000, LENGTH = 512K
}

globals60 = 0x60;
globals = 0x100;
tableA0 = 0x200;

SECTIONS {
	.reset 0xbfc00000 : { KEEP(*(.reset)) }
	.romheader 0xbfc00100 : { KEEP(*(.romheader)) }
	.bootvector 0xbfc00180 : { KEEP(*(.bootvector)) }
	/* (.romlate, after the rest: code added since 1.2.1. A save state holds the kernel in RAM, which calls
	   the ROM's code, which calls it back, so a state made with an older image goes on with a newer one
	   only while neither has moved.) */
	.romtext 0xbfc00200 : { KEEP(*(.romtext)) *(.romtext.*) *(.romdata .romdata.*) . = ALIGN(16); *(.romlate) . = ALIGN(16); }
	.ram : AT(ADDR(.romtext) + SIZEOF(.romtext)) {
		__ram_start = .;
		KEEP(*(.vectors))
		. = 0x674 - 0x500;
		KEEP(*(.tableC0))
		. = 0x874 - 0x500;
		KEEP(*(.tableB0))
		. = 0xc80 - 0x500;
		KEEP(*(.handler))
		*(.text .text.*)
		*(.rodata .rodata.*)
		*(.data .data.* .sdata .sdata.*)
		. = ALIGN(4);
		__ram_end = .;
	} > kernel
	__ram_image = LOADADDR(.ram);
	.bss (NOLOAD) : {
		__bss_start = .;
		*(.sbss .sbss.* .bss .bss.* COMMON)
		. = ALIGN(4);
		__bss_end = .;
	} > kernel
	.font 0xbfc66000 : { KEEP(*(.font)) }
	.romversion 0xbfc7ff32 : { KEEP(*(.romversion)) }
	/DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.comment) *(.note*) *(.gnu.attributes) *(.mdebug*) }
}
