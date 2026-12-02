ENTRY(_start)

SECTIONS
{
	/*
	 * All stub code and runtime state live inside the unused 2 MiB
	 * iBootIm carveout (0x9f000000..0x9f1fffff), never touching XNU's
	 * allocatable DRAM (0x80000000..0x9effffff) before pass-1 scan!
	 *
	 *   0x9f000000..0x9f00ffff : stub code + vectors + header (<= 64 KB)
	 *   0x9f010000..0x9f01ffff : stack (64 KB, sp = 0x9f020000)
	 *   0x9f020000..0x9f023fff : 16 KB identity L1 TTBR0 table
	 *   0x9f024000..0x9f02ffff : .bss (page_pa[4096] + seen bitmap)
	 *   0x9f030000..0x9f07ffff : xz_dec bump heap (320 KB)
	 *   0x9f080000..0x9f1fffff : 1.5 MiB (384 pages) evacuation scratch
	 */
	. = 0x9f000000;
	.text : {
		*(.text.start)
		*(.text .text.*)
		*(.rodata .rodata.*)
	}
	. = ALIGN(4);
	.data : {
		*(.data .data.*)
	}
	. = ALIGN(16);
	_payload_start = .;
	ASSERT(_payload_start <= 0x9f010000, "stub image exceeds 64 KB")

	.bss 0x9f024000 (NOLOAD) : {
		_bss_start = .;
		*(.bss .bss.*)
		*(COMMON)
		. = ALIGN(16);
		_bss_end = .;
	}
	ASSERT(_bss_end <= 0x9f030000, "stub BSS exceeds 0x9f030000")

	/DISCARD/ : {
		*(.comment)
		*(.note*)
		*(.ARM.exidx*)
		*(.ARM.extab*)
	}
}
