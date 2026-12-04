/* The 32-bit ARM host's emulation of misaligned loads and stores
(port/android/host/host_memory.c, unaligned_do), on a signal frame laid out
as the kernel's. tools/test_android_unaligned.py gives one instruction with
the registers and memory before it, and reads back what the emulation left.

Built 32-bit, so that an address in a register is one here too. It prints
its memory's address first, and then reads, as words:
	word <instruction> pc <address> fault <address> vfp <0|1>
	r <r0 ... r14> s <64 words: d0 to d31, low word first> mem <bytes, hex>
and prints the same after the instruction, with ret and kind. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef char pointers_are_32_bits[sizeof(void *) == 4 ? 1 : -1];

/* the kernel's (arch/arm/include/uapi/asm/sigcontext.h, asm/ucontext.h) */
struct sigcontext
{
	unsigned long trap_no;
	unsigned long error_code;
	unsigned long oldmask;
	unsigned long arm_r0, arm_r1, arm_r2, arm_r3, arm_r4, arm_r5, arm_r6, arm_r7, arm_r8, arm_r9, arm_r10;
	unsigned long arm_fp, arm_ip, arm_sp, arm_lr, arm_pc, arm_cpsr;
	unsigned long fault_address;
};

typedef struct
{
	unsigned long uc_flags;
	void *uc_link;
	struct { void *ss_sp; int ss_flags; unsigned long ss_size; } uc_stack;
	struct sigcontext uc_mcontext;
	unsigned long uc_sigmask[32];
	unsigned long uc_regspace[128] __attribute__((aligned(8)));
} ucontext_t;

#include "unaligned.inc"

#define MEMORY_SIZE 2048
/* the kernel's struct vfp_sigframe: magic, size, 32 doubles, fpscr and the
three exception registers, to a multiple of 8 */
#define KERNEL_VFP_FRAME_SIZE 280
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(2); } } while (0)

static unsigned char memory[MEMORY_SIZE] __attribute__((aligned(64)));

static void expect(const char *name)
{
	char word[16];

	CHECK(scanf("%15s", word) == 1 && !strcmp(word, name));
}

static uint32_t value(void)
{
	char text[32];

	CHECK(scanf("%31s", text) == 1);
	return (uint32_t)strtoul(text, NULL, 0);
}

int main(void)
{
	static ucontext_t context;
	struct sigcontext *registers = &context.uc_mcontext;
	unsigned long *r = &registers->arm_r0;
	struct vfp_frame *vfp;
	uint32_t instruction, pc, fault, singles[64];
	const char *kind = "-";
	int index, has_vfp, result;

	printf("base %08x\n", (unsigned)(uintptr_t)memory);
	fflush(stdout);

	expect("word");
	instruction = value();
	expect("pc");
	pc = value();
	expect("fault");
	fault = value();
	expect("vfp");
	has_vfp = (int)value();
	expect("r");
	for (index = 0; index < 15; index++)
		r[index] = value();
	expect("s");
	for (index = 0; index < 64; index++)
		singles[index] = value();
	expect("mem");
	for (index = 0; index < MEMORY_SIZE; index++)
	{
		unsigned byte;

		CHECK(scanf("%2x", &byte) == 1);
		memory[index] = (unsigned char)byte;
	}
	registers->arm_pc = pc;
	registers->arm_cpsr = 0x10;

	/* another record ahead of the VFP one, as the walk must step over; with
	no VFP registers the list ends at its start */
	context.uc_regspace[0] = has_vfp ? 0x5ee0001u : 0;
	context.uc_regspace[1] = 16;
	vfp = (struct vfp_frame *)&context.uc_regspace[4];
	vfp->magic = VFP_FRAME_MAGIC;
	vfp->size = KERNEL_VFP_FRAME_SIZE;
	memcpy(vfp->registers, singles, sizeof(singles));
	vfp->status = 0x03000000;
	context.uc_regspace[4 + KERNEL_VFP_FRAME_SIZE / sizeof(unsigned long)] = 0;

	result = unaligned_do(instruction, pc, registers, &context, fault, &kind);

	CHECK(vfp->magic == VFP_FRAME_MAGIC && vfp->size == KERNEL_VFP_FRAME_SIZE && vfp->status == 0x03000000);
	memcpy(singles, vfp->registers, sizeof(singles));
	printf("ret %d kind %s\nr", result, result ? kind : "-");
	for (index = 0; index < 15; index++)
		printf(" %08lx", r[index]);
	printf("\npc %08lx cpsr %08lx\ns", registers->arm_pc, registers->arm_cpsr);
	for (index = 0; index < 64; index++)
		printf(" %08x", (unsigned)singles[index]);
	printf("\nmem ");
	for (index = 0; index < MEMORY_SIZE; index++)
		printf("%02x", memory[index]);
	printf("\n");
	return 0;
}
