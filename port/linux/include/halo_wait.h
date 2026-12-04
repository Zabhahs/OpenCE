/*
HALO_WAIT.H

The waits of the game's thread that the Android app counts, a kind each, for
its log's PERF line (wait_ms and waits: port/android/host/host_perf.c). A
wait is timed from halo_wait_begun to halo_wait_ended; spinning counts, the
thread being held up either way. The other builds count nothing.

The kinds are the app's (port/android/host/host_perf.h, from
HOST_PERF_WAIT_AUDIO on): the mixer's lock, a file read or written (a sound
not yet read, a checkpoint saved), the frame limiter's sleep, and a texture
not yet read from the map, and a job's last slices (port/linux/src/jobs.c).
*/

#ifndef __HALO_WAIT_H
#define __HALO_WAIT_H

enum
{
	_halo_wait_audio = 4,
	_halo_wait_disk,
	_halo_wait_pacing,
	_halo_wait_texture,
	/* (8 is the app's own) */
	_halo_wait_jobs = 9
};

#ifdef HALO_ANDROID
/* (port/android/guest/runtime/guest_misc.c) */
unsigned long long halo_wait_begun(void);
void halo_wait_ended(int kind, unsigned long long begun);
#else
#define halo_wait_begun() 0ULL
#define halo_wait_ended(kind, begun) ((void)(begun))
#endif

#endif
