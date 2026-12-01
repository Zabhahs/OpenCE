/*
HALO_RESERVE.C

libhaloreserve.so, for the armeabi-v7a build only: reserves the guest's
fixed addresses (halo_android_abi.h) as the first thing a process of the
app does.

A 32-bit Android process has 3 GB of addresses, and the zygote it is forked
from has filled them from the top down to about 0x80000000 before the app
has run anything: with its libraries, its JIT cache, the reservation for
the WebView library. What lies over the Xbox memory window differs with
each start of the device, and none of it can be taken back. So the app's
processes are not forked from the zygote: wrap.sh, beside this library,
makes Android start each as a new program (app_process), whose address
space is empty but for its own libraries, and names this library in
LD_PRELOAD. The constructor below then runs before the Java runtime
starts, and the host library finds the addresses reserved, under this
name, when it loads (host_memory.c).
*/

#include "halo_android_abi.h"

#include <sys/mman.h>
#include <sys/prctl.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif

__attribute__((constructor))
static void halo_reserve(void)
{
	void *wanted = (void *)(uintptr_t)HALO_GUEST_WINDOW_BASE;
	size_t size = HALO_GUEST_WINDOW_SIZE + HALO_GUEST_IMAGE_RESERVE;
	void *result = mmap(wanted, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
		-1, 0);

	if (result == wanted)
		prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, result, size, HALO_GUEST_RESERVATION_NAME);
	else if (result != MAP_FAILED)
		munmap(result, size);
	/* (a failure is the host library's to report: it tries again) */
}
