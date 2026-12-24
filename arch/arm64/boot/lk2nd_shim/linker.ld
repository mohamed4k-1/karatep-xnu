OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)

SECTIONS
{
	. = 0x0;

	.text : {
		KEEP(*(.text.head))
		*(.text .text.*)
	}

	.rodata : ALIGN(16) {
		*(.rodata .rodata.*)
	}

	.data : ALIGN(16) {
		*(.data .data.*)
	}

	. = ALIGN(4096);
	_shim_end = .;

	/DISCARD/ : {
		*(.bss .bss.* COMMON)
		*(.comment)
		*(.eh_frame*)
		*(.note*)
		*(.gnu*)
		*(.rela*)
		*(.dynamic)
		*(.got*)
	}
}
