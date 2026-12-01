/*
GUEST_ARM.LD

Layout of the 32-bit ARM guest image (tools/android_build.py,
configure.py --android-abi=armeabi-v7a): guest.ld's, at the same addresses,
for objects compiled straight to ELF.

- Constructors are in .init_array sections, with their priorities.
- Each variable is in a section of its own (-fdata-sections), and each such
  section starts at a multiple of 16 (SUBALIGN). A structure packed to its
  Xbox size has no alignment of its own, so it could otherwise start at any
  address; 32-bit ARM refuses loads and stores of several words, and those
  of its floating-point registers, at an address that is not a multiple of
  4 (port/android/host/host_memory.c, which does the ones still made).
  Nothing in the guest asks for more than 16.
- Nothing unwinds the guest: the unwinding tables of the NDK's compiler-rt
  builtins are dropped.
*/

ENTRY(__guest_header)

SECTIONS
{
	. = 0x88000000;
	.guest_header : { KEEP(*(.guest_header)) }
	.text : { *(.text .text.*) }
	.rodata : { *(.rodata .rodata.*) }
	. = ALIGN(0x10000);
	.data : SUBALIGN(16) { *(.data .data.*) }
	.guest_init : {
		__guest_init_start = .;
		KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
		KEEP(*(.init_array))
		__guest_init_end = .;
	}
	.bss : SUBALIGN(16) { *(.bss .bss.*) *(COMMON) }
	. = ALIGN(0x1000);
	__guest_image_end = .;
	/DISCARD/ : { *(.comment) *(.note.*) *(.eh_frame) *(.fini_array .fini_array.*) *(.ARM.exidx*) *(.ARM.extab*) }
}
