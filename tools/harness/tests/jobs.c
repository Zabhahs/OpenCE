/*
JOBS.C (test)

The real jobs (port/linux/src/jobs.c, port/linux/include/halo_jobs.h): every
item of a job is done exactly once, whatever the number of workers and the
size of its slices; a job started and left to the workers is done by them
while the starting thread does other work, and is complete when
halo_jobs_wait returns, even when its last slice is still a worker's; the
starting thread does the job itself with no worker. test_jobs.py takes the
two files without their includes (under_test.inc), and sets the number of
workers by the case's name.
*/

#include "harness.h"

#include <pthread.h>
#include <stddef.h>
#include <time.h>

/* halo_wait.h's: the waits the game's thread is held up by */
enum { _halo_wait_jobs = 9 };
static long waits;
#define halo_wait_begun() 0ULL
static void halo_wait_ended(int kind, unsigned long long begun)
{
	(void)begun;
	CHECK(kind == _halo_wait_jobs, "a wait of kind %d", kind);
	waits++;
}

static long configured_workers;
long config_integer(const char *name)
{
	CHECK(!strcmp(name, "debug.jobs"), "a setting not the jobs': %s", name);
	return configured_workers;
}

#include "under_test.inc"

static void sleep_milliseconds(long milliseconds)
{
	struct timespec time = { milliseconds / 1000, (milliseconds % 1000) * 1000000L };

	nanosleep(&time, NULL);
}

/* ---------- each item once */

#define ITEMS 4099

static volatile long counts[ITEMS + 64];

static void count_items(void *context, long first, long count)
{
	long index;

	CHECK(context == (void *)counts, "the job's context");
	CHECK(first >= 0 && count > 0 && first + count <= ITEMS + 64, "a slice [%ld, %ld)", first, first + count);
	for (index = first; index < first + count; index++)
		__atomic_add_fetch(&counts[index], 1, __ATOMIC_RELAXED);
}

static void case_each_once(void)
{
	static long const sizes[] = { 0, 1, 2, 7, 8, 9, 63, 64, 65, 1000, ITEMS };
	static long const grains[] = { 1, 3, 8, 64, 5000 };
	long round, size_index, grain_index, index;

	for (round = 0; round < 40; round++)
	{
		for (size_index = 0; size_index < (long)(sizeof(sizes) / sizeof(sizes[0])); size_index++)
		{
			for (grain_index = 0; grain_index < (long)(sizeof(grains) / sizeof(grains[0])); grain_index++)
			{
				long size = sizes[size_index];

				memset((void *)counts, 0, sizeof(counts));
				halo_jobs_parallel_for(count_items, (void *)counts, size, grains[grain_index]);
				for (index = 0; index < ITEMS + 64; index++)
				{
					CHECK(counts[index] == (index < size ? 1 : 0),
						"item %ld of %ld (slices of %ld) done %ld times", index, size, grains[grain_index], counts[index]);
				}
			}
		}
	}
	/* several jobs at once, waited for in another order than started */
	for (round = 0; round < 200; round++)
	{
		struct halo_job jobs[3];
		long job;

		for (job = 0; job < 3; job++)
			halo_jobs_start(&jobs[job], count_items, (void *)counts, 0, 1);
		for (job = 0; job < 3; job++)
			halo_jobs_wait(&jobs[job]);
		memset((void *)counts, 0, sizeof(counts));
		halo_jobs_start(&jobs[0], count_items, (void *)counts, 1000, 16);
		halo_jobs_start(&jobs[1], count_items, (void *)counts, 2000, 5);
		halo_jobs_start(&jobs[2], count_items, (void *)counts, ITEMS, 128);
		halo_jobs_wait(&jobs[2]);
		halo_jobs_wait(&jobs[0]);
		halo_jobs_wait(&jobs[1]);
		for (index = 0; index < ITEMS; index++)
		{
			long expected = (index < 1000) + (index < 2000) + 1;

			CHECK(counts[index] == expected, "item %ld of three jobs done %ld times, not %ld", index, counts[index], expected);
		}
	}
}

/* ---------- left to the workers */

struct slow_job
{
	volatile long done;
	pthread_t thread;
	long milliseconds;
};

static void slow_item(void *context, long first, long count)
{
	struct slow_job *slow = context;

	CHECK(first == 0 && count == 1, "the one slice");
	slow->thread = pthread_self();
	sleep_milliseconds(slow->milliseconds);
	__atomic_store_n(&slow->done, 1, __ATOMIC_RELEASE);
}

static void case_left_to_workers(void)
{
	struct slow_job slow;
	struct halo_job job;

	/* a job never started, and one waited for twice */
	memset(&job, 0, sizeof(job));
	halo_jobs_wait(&job);
	memset(&slow, 0, sizeof(slow));
	slow.milliseconds = 300;
	waits = 0;
	halo_jobs_start(&job, slow_item, &slow, 1, 1);
	/* (the game's thread drawing the objects meanwhile) */
	sleep_milliseconds(100);
	halo_jobs_wait(&job);
	CHECK(__atomic_load_n(&slow.done, __ATOMIC_ACQUIRE), "the job not complete when its wait returned");
	if (configured_workers)
	{
		CHECK(halo_jobs_worker_count() == configured_workers, "%ld workers, not %ld", halo_jobs_worker_count(),
			configured_workers);
		CHECK(!pthread_equal(slow.thread, pthread_self()), "a worker did not take the job while it was left");
		CHECK(waits == 1, "the wait for a worker's last slice counted %ld times", waits);
	}
	else
	{
		CHECK(halo_jobs_worker_count() == 0, "workers with debug.jobs = 0");
		CHECK(pthread_equal(slow.thread, pthread_self()), "no worker, but the job ran on another thread");
		CHECK(waits == 0, "a wait counted with nothing to wait for");
	}
	halo_jobs_wait(&job);
	CHECK(waits <= 1, "a job waited for again counted a wait");
}

int main(int argc, char **argv)
{
	char const *name = argc > 1 ? argv[1] : "";
	char const *workers = strrchr(name, '-');

	CHECK(workers != NULL, "a case is <case>-<workers>");
	configured_workers = atol(workers + 1);
	if (!strncmp(name, "each-once-", 10))
		case_each_once();
	else if (!strncmp(name, "left-to-workers-", 16))
		case_left_to_workers();
	else
		CHECK(FALSE, "no case %s", name);
	return 0;
}
