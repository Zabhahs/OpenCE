/*
GUEST_ARM_AEABI.S

The 32-bit ARM guest's memory functions of the ARM run-time ABI, which clang
calls in place of memcpy, memmove and memset (__aeabi_memset takes the
size before the value, and __aeabi_memclr no value). musl has them as
assembly for its own arm, which the guest's C library does not build
(tools/android_build.py); each here goes on to the C function.

The unwinder's personality routines are named by objects compiled with
unwind tables (the NDK's compiler-rt builtins); nothing unwinds the guest,
and its image has no tables (guest_arm.ld).
*/

	.syntax unified
	.arm
	.text

	.globl __aeabi_memcpy
	.globl __aeabi_memcpy4
	.globl __aeabi_memcpy8
	.type __aeabi_memcpy,%function
	.type __aeabi_memcpy4,%function
	.type __aeabi_memcpy8,%function
	.p2align 2
__aeabi_memcpy:
__aeabi_memcpy4:
__aeabi_memcpy8:
	b memcpy

	.globl __aeabi_memmove
	.globl __aeabi_memmove4
	.globl __aeabi_memmove8
	.type __aeabi_memmove,%function
	.type __aeabi_memmove4,%function
	.type __aeabi_memmove8,%function
	.p2align 2
__aeabi_memmove:
__aeabi_memmove4:
__aeabi_memmove8:
	b memmove

	.globl __aeabi_memset
	.globl __aeabi_memset4
	.globl __aeabi_memset8
	.type __aeabi_memset,%function
	.type __aeabi_memset4,%function
	.type __aeabi_memset8,%function
	.p2align 2
__aeabi_memset:
__aeabi_memset4:
__aeabi_memset8:
	mov r3, r1
	mov r1, r2
	mov r2, r3
	b memset

	.globl __aeabi_memclr
	.globl __aeabi_memclr4
	.globl __aeabi_memclr8
	.type __aeabi_memclr,%function
	.type __aeabi_memclr4,%function
	.type __aeabi_memclr8,%function
	.p2align 2
__aeabi_memclr:
__aeabi_memclr4:
__aeabi_memclr8:
	mov r2, r1
	mov r1, #0
	b memset

	.weak __aeabi_unwind_cpp_pr0
	.weak __aeabi_unwind_cpp_pr1
	.weak __aeabi_unwind_cpp_pr2
	.type __aeabi_unwind_cpp_pr0,%function
	.type __aeabi_unwind_cpp_pr1,%function
	.type __aeabi_unwind_cpp_pr2,%function
	.p2align 2
__aeabi_unwind_cpp_pr0:
__aeabi_unwind_cpp_pr1:
__aeabi_unwind_cpp_pr2:
	bx lr
