/* Static /sbin/init for the A5 ramdisk, linked at the ARM user text base. */
ENTRY(_start)
PHDRS
{
	text PT_LOAD FLAGS(5);
	note PT_NOTE FLAGS(4);
}
SECTIONS
{
	. = 0x10000;
	.note.netbsd.ident : { KEEP(*(.note.netbsd.ident)) } :text :note
	.text : { *(.text) } :text
	.rodata : { *(.rodata*) } :text
	.data : { *(.data*) } :text
	.bss : { *(.bss*) *(COMMON) } :text
}
