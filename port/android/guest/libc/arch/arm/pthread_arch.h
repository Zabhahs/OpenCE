/* The guest has no thread pointer register of its own (TPIDRURO belongs to
the host's bionic, and the kernel's helper returns the host's), so the
runtime hands out each thread's struct pthread
(guest/runtime/guest_thread.c), as in the 64-bit guest. */
uintptr_t __guest_get_tp(void);

static inline uintptr_t __get_tp()
{
	return __guest_get_tp();
}

#define MC_PC arm_pc
