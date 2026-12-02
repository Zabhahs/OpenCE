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
/* a monotonic clock, and time the game's thread spent waiting for the GL
thread (host_gl_thread.c), for the report */
uint64_t host_perf_now(void);
void host_perf_waited(uint64_t nanoseconds);

#endif
