/*
GUEST_MISC.C

Runtime support functions the guest's code generator (clang's Darwin
arm64_32 target) or the platform layer expect, which neither the game nor
musl provides.
*/

#include "guest_host.h"

#include <math.h>
#include <string.h>
#include <time.h>

/* halo_wait.h's: a wait of the game's thread, timed and told to the app */
unsigned long long halo_wait_begun(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;
}

void halo_wait_ended(int kind, unsigned long long begun)
{
	unsigned long long taken = halo_wait_begun() - begun;

	host_perf_guest_waited((unsigned int)kind, taken > 0xffffffffULL ? 0xffffffffU : (unsigned int)taken);
}

/* Darwin's combined sine and cosine, which clang substitutes for
sin()/cos() pairs of the same argument */
struct guest_sincos_result { double sine, cosine; };
struct guest_sincosf_result { float sine, cosine; };

__attribute__((no_builtin)) struct guest_sincos_result __sincos_stret(double x)
{
	struct guest_sincos_result result;

	/* no_builtin: clang would turn sincos(), like a sin() and cos() pair,
	back into a call to this function */
	sincos(x, &result.sine, &result.cosine);
	return result;
}

__attribute__((no_builtin)) struct guest_sincosf_result __sincosf_stret(float x)
{
	struct guest_sincosf_result result;

	sincosf(x, &result.sine, &result.cosine);
	return result;
}

/* Darwin's exp10, which clang substitutes for pow(10, x) (so these must
not be written with pow, which would become calls to themselves) */
__attribute__((no_builtin)) float __exp10f(float x)
{
	return exp10f(x);
}

__attribute__((no_builtin)) double __exp10(double x)
{
	return exp10(x);
}

__attribute__((no_builtin)) void __bzero(void *buffer, size_t size)
{
	memset(buffer, 0, size);
}

/* no_builtin: the loop must not become a call to itself */
__attribute__((no_builtin)) void memset_pattern4(void *buffer, const void *pattern, size_t size)
{
	unsigned char *out = buffer;
	size_t index;

	for (index = 0; index < size; index++)
		out[index] = ((const unsigned char *)pattern)[index & 3];
}

/* no_builtin: the loop must not become a call to itself */
__attribute__((no_builtin)) void memset_pattern8(void *buffer, const void *pattern, size_t size)
{
	unsigned char *out = buffer;
	size_t index;

	for (index = 0; index < size; index++)
		out[index] = ((const unsigned char *)pattern)[index & 7];
}

/* no_builtin: the loop must not become a call to itself */
__attribute__((no_builtin)) void memset_pattern16(void *buffer, const void *pattern, size_t size)
{
	unsigned char *out = buffer;
	size_t index;

	for (index = 0; index < size; index++)
		out[index] = ((const unsigned char *)pattern)[index & 15];
}

void __stack_chk_fail(void)
{
	host_abort("stack smashing detected");
}

/* <execinfo.h>: the guest has no unwinder */
int backtrace(void **frames, int size)
{
	(void)frames;
	(void)size;
	return 0;
}

void backtrace_symbols_fd(void *const *frames, int size, int fd)
{
	(void)frames;
	(void)size;
	(void)fd;
}

/* A diagnostic build's report of shifts by a count the type does not have
(configure.py --android-guest-flags="-fsanitize=shift -fsanitize-minimal-runtime
-fsanitize-recover=shift"): x86, AArch64 and WebAssembly take such a count
modulo the width, and 32-bit ARM gives 0, so code that only ever ran on those
can depend on it. Each place is logged once, by its return address
(llvm-symbolizer --obj=halo_guest.elf <address>). */
void __ubsan_handle_shift_out_of_bounds_minimal(void)
{
	static void *reported[256];
	static volatile int count;
	void *from = __builtin_return_address(0);
	int index, known = count < 256 ? count : 256;
	char line[96];
	static const char digits[] = "0123456789abcdef";
	unsigned long address = (unsigned long)from;
	const char *prefix = "guest: a shift by an out-of-range count at 0x";
	int length = 0;

	for (index = 0; index < known; index++)
	{
		if (reported[index] == from)
			return;
	}
	if (known < 256)
	{
		reported[known] = from;
		count = known + 1;
	}
	while (prefix[length])
	{
		line[length] = prefix[length];
		length++;
	}
	for (index = 28; index >= 0; index -= 4)
		line[length++] = digits[(address >> index) & 15];
	line[length] = 0;
	host_log(5, line);
}

#ifdef __arm__
/* MSVC's compiler barrier (source/scenario/scenario.c), an intrinsic clang
has on x86 and AArch64 and not for 32-bit ARM (as port/web/src/web_stubs.c) */
void _ReadWriteBarrier(void)
{
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
}
#endif
