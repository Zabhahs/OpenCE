/*
HOST_PERF.H

The host's account of where the app's processor time goes, and the placing
of its threads (host_perf.c).
*/

#ifndef __HALO_ANDROID_HOST_PERF_H
#define __HALO_ANDROID_HOST_PERF_H

#include <stdint.h>

/* the threads that do the game's work */
enum
{
	HOST_PERF_ROLE_GAME,
	HOST_PERF_ROLE_GL,
	HOST_PERF_ROLE_AUDIO,
	HOST_PERF_ROLES
};

/* display.stats_log and debug.thread_placement (host_main.c reads them) */
void host_perf_configure(int stats, int placement);
/* 1 with display.stats_log */
int host_perf_stats(void);
/* the calling thread has this role from now on */
void host_perf_thread(int role);
/* on the thread that has the GL context, after each present */
void host_perf_presented(void);
/* what the game's thread can be held up by, each counted for the report:
a GL call it has to wait for (host_gl_thread.c), a frame still queued ahead
of its present, a full queue, a misaligned access the host performs
(host_memory.c), and, told by the guest (host_perf_guest_waited): the
mixer's lock, a file read or written (a sound, a checkpoint), the frame
limiter's sleep, and a texture not yet read from the map
(port/linux/include/halo_wait.h has the same numbers) */
enum
{
	HOST_PERF_WAIT_GL_CALL,
	HOST_PERF_WAIT_GL_FRAME,
	HOST_PERF_WAIT_GL_QUEUE,
	HOST_PERF_WAIT_TRAP,
	HOST_PERF_WAIT_AUDIO,
	HOST_PERF_WAIT_DISK,
	HOST_PERF_WAIT_PACING,
	HOST_PERF_WAIT_TEXTURE,
	/* (the host's own again: a first write to a page whose writes are watched,
	which is a signal and an mprotect, on whichever thread wrote: host_memory.c) */
	HOST_PERF_WAIT_WATCH,
	/* (the guest's: the last slices of a job its workers run,
	port/linux/src/jobs.c) */
	HOST_PERF_WAIT_JOBS,
	HOST_PERF_WAITS
};

/* a monotonic clock, and one wait of the game's thread that took this long
(spinning counts: the thread was held up either way) */
uint64_t host_perf_now(void);
void host_perf_waited(int kind, uint64_t nanoseconds);
/* (the guest's import: kinds from HOST_PERF_WAIT_AUDIO on) */
void host_perf_guest_waited(uint32_t kind, uint32_t nanoseconds);

#endif
