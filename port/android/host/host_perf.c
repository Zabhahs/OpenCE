/*
HOST_PERF.C

Where the app's processor time goes, and where its threads run.

The threads that do the game's work each have a role: the game's own (the
guest's main thread), the GL thread (host_gl_thread.c, with display.gl_thread)
and the audio mixer's (host_sdl.c's audio_thread, which runs the guest's
callback). On a device with four cores or more, debug.thread_placement gives
each role a core of its own, so that the scheduler does not stack two of
them on one core while another idles, and a priority: the mixer's is
audio's, as it has a deadline every callback. The app's other threads (the
cache's reader, the timers, the network's, SDL's and the Java side's) are
kept off the game's core only: the GL thread's and the mixer's cores have
time to spare, which their priorities keep for them first, and a reader
kept to the one core left over (four cores, three roles) waited behind every
other thread there while the game waited for it. They are placed when the
roles register and every few
seconds after for the ones started since: a pinned thread cannot move out
of the way of one that lands on its core. A device with fewer cores keeps
the scheduler's own placing.

With display.stats_log the thread that presents frames writes two lines a
second to the log:

  PERF fps=59.9 frame_ms p50=16.7 p95=16.9 p99=17.2 max=33.4 cpu_ms game=9.10 gl=5.20 audio=3.90 other=1.20 gpu_ms=7.4
    wait_ms gl_call=0.00 gl_frame=0.31 gl_queue=0.00 trap=0.00 audio=0.00 disk=0.00 pacing=0.00 texture=0.00 watch=0.00 jobs=0.00
    waits gl_call=0.0 gl_frame=0.2 gl_queue=0.0 trap=0.0 audio=0.0 disk=0.0 pacing=0.0 texture=0.0 watch=0.0 jobs=0.0
  PERFT 167 166 168 ...

frame_ms: the times between presents in that second. cpu_ms: each role's
processor time for a frame (the thread's CPU clock, so time it waits is not
in it), and the rest of the process's. gpu_ms: the GPU's time for a frame's
commands, from a timer query (GL_EXT_disjoint_timer_query), or -1 without
one. wait_ms: how long a frame the game's thread was held up, by what (the
kinds of host_perf.h; the time includes any spinning before a sleep), and
waits: how many times a frame. gl_frame is the only one a frame is meant to
have: the game's thread a whole frame ahead of the GL thread, which is the
frame's pacing.
PERFT has every frame's time in tenths of a millisecond, for percentiles
over a whole run.
*/

#include "host.h"
#include "host_perf.h"

#include <GLES3/gl32.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif

#define FRAME_SAMPLES 512
#define TIMER_QUERIES 4

static int stats_enabled;
static int placement_enabled;

struct role
{
	const char *name;
	/* the core from the last one down, and the nice value */
	int core_from_last;
	int nice;
	volatile int registered;
	pthread_t thread;
	int tid;
	clockid_t clock;
	int has_clock;
	uint64_t last_nanoseconds;
};

static struct role roles[HOST_PERF_ROLES] =
{
	{ "game", 0, -8 },
	{ "gl", 1, -8 },
	{ "audio", 2, -16 },
};

void host_perf_configure(int stats, int placement)
{
	stats_enabled = stats;
	placement_enabled = placement;
}

static uint64_t clock_nanoseconds(clockid_t clock)
{
	struct timespec now;

	if (clock_gettime(clock, &now) != 0)
		return 0;
	return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

/* keeps every thread of the process that has no role off the game's core,
and each role's to its own again: Android moves a
process between its groups of cores as the app comes to the front, which
gives every thread the group's cores back. (Threads are the tasks of
/proc/self/task; one that ends while this runs fails its call, which is
ignored.) */
static void place_other_threads(void)
{
	long cores = sysconf(_SC_NPROCESSORS_CONF);
	cpu_set_t set;
	DIR *tasks;
	struct dirent *entry;
	int core, index;

	if (!placement_enabled || cores < 4)
		return;
	CPU_ZERO(&set);
	for (core = 0; core < (int)cores; core++)
	{
		if (core != (int)cores - 1 - roles[HOST_PERF_ROLE_GAME].core_from_last)
			CPU_SET(core, &set);
	}
	tasks = opendir("/proc/self/task");
	if (!tasks)
		return;
	while ((entry = readdir(tasks)) != NULL)
	{
		int tid = atoi(entry->d_name);

		if (tid <= 0)
			continue;
		for (index = 0; index < HOST_PERF_ROLES; index++)
		{
			if (__atomic_load_n(&roles[index].registered, __ATOMIC_ACQUIRE) && roles[index].tid == tid)
				break;
		}
		if (index == HOST_PERF_ROLES)
		{
			sched_setaffinity(tid, sizeof(set), &set);
		}
		else
		{
			cpu_set_t own;

			CPU_ZERO(&own);
			CPU_SET((int)cores - 1 - roles[index].core_from_last, &own);
			sched_setaffinity(tid, sizeof(own), &own);
		}
	}
	closedir(tasks);
}

void host_perf_thread(int role_index)
{
	struct role *role;

	if (role_index < 0 || role_index >= HOST_PERF_ROLES)
		return;
	role = &roles[role_index];
	role->thread = pthread_self();
	role->tid = gettid();
	role->has_clock = pthread_getcpuclockid(role->thread, &role->clock) == 0;
	role->last_nanoseconds = role->has_clock ? clock_nanoseconds(role->clock) : 0;
	__atomic_store_n(&role->registered, 1, __ATOMIC_RELEASE);
	if (placement_enabled)
	{
		long cores = sysconf(_SC_NPROCESSORS_CONF);
		int placed = 0, priority;

		if (cores >= 4)
		{
			cpu_set_t set;

			CPU_ZERO(&set);
			CPU_SET((int)cores - 1 - role->core_from_last, &set);
			placed = sched_setaffinity(0, sizeof(set), &set) == 0;
		}
		priority = setpriority(PRIO_PROCESS, (id_t)gettid(), role->nice) == 0;
		host_logf(HOST_LOG_INFO, "thread %s (tid %d): %s%d, nice %d%s", role->name, gettid(),
			placed ? "on core " : "not placed, core wanted ", (int)cores - 1 - role->core_from_last, role->nice,
			priority ? "" : " refused");
		place_other_threads();
	}
}

/* ---------- a second's frames */

static uint64_t last_present;
static uint64_t window_start;
static uint32_t frame_tenths[FRAME_SAMPLES];
static int frame_count;
static uint64_t last_process_nanoseconds;
static volatile uint32_t waited_nanoseconds[HOST_PERF_WAITS];
static volatile uint32_t waited_count[HOST_PERF_WAITS];
static const char *const wait_names[HOST_PERF_WAITS] =
{
	"gl_call", "gl_frame", "gl_queue", "trap", "audio", "disk", "pacing", "texture", "watch", "jobs"
};

static GLuint timer_queries[TIMER_QUERIES];
/* 0 not looked for, 1 there, -1 not */
static int timer_state;
static int timer_begun = -1;
static int timer_pending[TIMER_QUERIES];
static uint64_t gpu_nanoseconds;
static int gpu_frames;

/* (32-bit sums, which every processor adds atomically: a second of waits
is under 4.29 s, and the report takes them each second) */
void host_perf_waited(int kind, uint64_t nanoseconds)
{
	if (kind < 0 || kind >= HOST_PERF_WAITS)
		return;
	__atomic_fetch_add(&waited_nanoseconds[kind], (uint32_t)(nanoseconds > 0xffffffffull ? 0xffffffffull : nanoseconds),
		__ATOMIC_RELAXED);
	__atomic_fetch_add(&waited_count[kind], 1, __ATOMIC_RELAXED);
}

void host_perf_guest_waited(uint32_t kind, uint32_t nanoseconds)
{
	if (kind >= HOST_PERF_WAIT_AUDIO)
		host_perf_waited((int)kind, nanoseconds);
}

uint64_t host_perf_now(void)
{
	return clock_nanoseconds(CLOCK_MONOTONIC);
}

int host_perf_stats(void)
{
	return stats_enabled;
}

static void timer_frame(void)
{
	int index;

	if (!timer_state)
	{
		GLint count = 0;

		timer_state = -1;
		glGetIntegerv(GL_NUM_EXTENSIONS, &count);
		for (index = 0; index < count; index++)
		{
			const char *extension = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)index);

			if (extension && !strcmp(extension, "GL_EXT_disjoint_timer_query"))
				timer_state = 1;
		}
		if (timer_state == 1)
			glGenQueries(TIMER_QUERIES, timer_queries);
		host_logf(HOST_LOG_INFO, "GPU time: %s", timer_state == 1 ? "timer queries" : "no GL_EXT_disjoint_timer_query");
	}
	if (timer_state != 1)
		return;
	if (timer_begun >= 0)
	{
		glEndQuery(GL_TIME_ELAPSED_EXT);
		timer_pending[timer_begun] = 1;
	}
	for (index = 0; index < TIMER_QUERIES; index++)
	{
		GLuint available = 0, elapsed = 0;

		if (!timer_pending[index] || index == timer_begun)
			continue;
		glGetQueryObjectuiv(timer_queries[index], GL_QUERY_RESULT_AVAILABLE, &available);
		if (!available)
			continue;
		glGetQueryObjectuiv(timer_queries[index], GL_QUERY_RESULT, &elapsed);
		timer_pending[index] = 0;
		gpu_nanoseconds += elapsed;
		gpu_frames++;
	}
	/* the next frame's, in a query whose last result has been read */
	timer_begun = -1;
	for (index = 0; index < TIMER_QUERIES; index++)
	{
		if (!timer_pending[index])
		{
			glBeginQuery(GL_TIME_ELAPSED_EXT, timer_queries[index]);
			timer_begun = index;
			break;
		}
	}
}

static int compare_tenths(const void *left, const void *right)
{
	uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;

	return a < b ? -1 : a > b;
}

static void report(uint64_t now)
{
	static uint32_t sorted[FRAME_SAMPLES];
	char line[1024];
	char waits[512];
	double cpu[HOST_PERF_ROLES];
	double roles_total = 0.0, process_milliseconds;
	uint64_t process_nanoseconds = clock_nanoseconds(CLOCK_PROCESS_CPUTIME_ID);
	int index, length = 0;

	if (!frame_count)
		return;
	for (index = 0; index < HOST_PERF_ROLES; index++)
	{
		struct role *role = &roles[index];

		cpu[index] = 0.0;
		if (__atomic_load_n(&role->registered, __ATOMIC_ACQUIRE) && role->has_clock)
		{
			uint64_t nanoseconds = clock_nanoseconds(role->clock);

			if (nanoseconds > role->last_nanoseconds && role->last_nanoseconds)
				cpu[index] = (double)(nanoseconds - role->last_nanoseconds) / 1e6;
			role->last_nanoseconds = nanoseconds;
		}
		roles_total += cpu[index];
	}
	process_milliseconds = last_process_nanoseconds ? (double)(process_nanoseconds - last_process_nanoseconds) / 1e6 : 0.0;
	last_process_nanoseconds = process_nanoseconds;
	{
		char counts[256];
		int count_length = 0;

		length = snprintf(waits, sizeof(waits), " wait_ms");
		count_length = snprintf(counts, sizeof(counts), " waits");
		for (index = 0; index < HOST_PERF_WAITS; index++)
		{
			uint32_t nanoseconds = __atomic_exchange_n(&waited_nanoseconds[index], 0, __ATOMIC_RELAXED);
			uint32_t count = __atomic_exchange_n(&waited_count[index], 0, __ATOMIC_RELAXED);

			if (length < (int)sizeof(waits))
				length += snprintf(waits + length, sizeof(waits) - (size_t)length, " %s=%.2f", wait_names[index],
					(double)nanoseconds / 1e6 / frame_count);
			if (count_length < (int)sizeof(counts))
				count_length += snprintf(counts + count_length, sizeof(counts) - (size_t)count_length, " %s=%.1f",
					wait_names[index], (double)count / frame_count);
		}
		if (length < (int)sizeof(waits))
			snprintf(waits + length, sizeof(waits) - (size_t)length, "%s", counts);
		length = 0;
	}
	memcpy(sorted, frame_tenths, (size_t)frame_count * sizeof(sorted[0]));
	qsort(sorted, (size_t)frame_count, sizeof(sorted[0]), compare_tenths);
	host_logf(HOST_LOG_INFO,
		"PERF fps=%.1f frame_ms p50=%.1f p95=%.1f p99=%.1f max=%.1f cpu_ms game=%.2f gl=%.2f audio=%.2f other=%.2f "
		"gpu_ms=%.2f%s",
		(double)frame_count * 1e9 / (double)(now - window_start),
		sorted[frame_count / 2] / 10.0, sorted[(frame_count * 95) / 100] / 10.0, sorted[(frame_count * 99) / 100] / 10.0,
		sorted[frame_count - 1] / 10.0,
		cpu[HOST_PERF_ROLE_GAME] / frame_count, cpu[HOST_PERF_ROLE_GL] / frame_count, cpu[HOST_PERF_ROLE_AUDIO] / frame_count,
		process_milliseconds > roles_total ? (process_milliseconds - roles_total) / frame_count : 0.0,
		gpu_frames ? (double)gpu_nanoseconds / 1e6 / gpu_frames : -1.0, waits);
	for (index = 0; index < frame_count && length < (int)sizeof(line) - 12; index++)
		length += snprintf(line + length, sizeof(line) - (size_t)length, " %u", frame_tenths[index]);
	host_logf(HOST_LOG_INFO, "PERFT%s", line);
	gpu_nanoseconds = 0;
	gpu_frames = 0;
	frame_count = 0;
	window_start = now;
}

/* on the thread that has the context, after each present */
void host_perf_presented(void)
{
	static unsigned int presents;
	uint64_t now;

	/* (the threads started since the last look: every few seconds) */
	if (placement_enabled && !(++presents & 255))
		place_other_threads();
	if (!stats_enabled)
		return;
	now = clock_nanoseconds(CLOCK_MONOTONIC);
	timer_frame();
	if (last_present && frame_count < FRAME_SAMPLES)
	{
		uint64_t tenths = (now - last_present) / 100000;

		frame_tenths[frame_count++] = tenths > 100000 ? 100000 : (uint32_t)tenths;
	}
	last_present = now;
	if (!window_start)
		window_start = now;
	else if (now - window_start >= 1000000000ull)
		report(now);
}
