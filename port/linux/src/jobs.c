/*
JOBS.C

The workers that run jobs (halo_jobs.h) beside the game's thread:
debug.jobs of them, started at the first job, each waiting on one list of
jobs under one lock. A job's slices are taken by an atomic add on its next
item, so a worker and the thread that waits for the job never run the same
slice; the waiting thread takes what is left before it sleeps, so a worker
that is late, or asleep on a busy core, delays a job by at most the slice it
holds. With no workers (debug.jobs = 0, and the web build, which has no
threads) the waiting thread does the whole job, as the code did before it
was a job.

In the 32-bit Android app the workers have no role of their own
(port/android/host/host_perf.c): they run on every core but the game's, below
the GL thread's and the mixer's priorities, so a job never takes time the
mixer or the GL thread wants. The game's thread's time waiting for a job's
last slices is the PERF line's "jobs" wait.
*/

#include "halo_jobs.h"
#include "halo_wait.h"

#include <stddef.h>

#ifndef HALO_WEB
#include <pthread.h>
#define JOBS_THREADS
#endif

/* (four cores: the game's, the GL thread's, the mixer's, and one) */
#define MAXIMUM_JOB_WORKERS 3

enum
{
	_job_not_started,
	_job_started, /* by the thread that waits for it, alone */
	_job_listed /* and by the workers */
};

/* port/linux/src/port_config.c */
long config_integer(const char *name);

static int jobs_initialized;
static long jobs_workers;

#ifdef JOBS_THREADS
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t jobs_done = PTHREAD_COND_INITIALIZER;
static struct halo_job *jobs_first;
static struct halo_job *jobs_last;
#endif

/* runs slices of the job until none is left to take */
static void job_take(struct halo_job *job)
{
	for (;;)
	{
		long first = __atomic_fetch_add(&job->next, job->grain, __ATOMIC_ACQ_REL);
		long count;

		if (first >= job->item_count)
			break;
		count = job->item_count - first < job->grain ? job->item_count - first : job->grain;
		job->function(job->context, first, count);
		__atomic_sub_fetch(&job->remaining, count, __ATOMIC_ACQ_REL);
	}
}

#ifdef JOBS_THREADS
static void *jobs_worker(void *unused)
{
	(void)unused;
	pthread_mutex_lock(&jobs_lock);
	for (;;)
	{
		struct halo_job *job;

		for (job = jobs_first;
			job && __atomic_load_n(&job->next, __ATOMIC_ACQUIRE) >= job->item_count;
			job = job->queued_next)
		{
		}
		if (!job)
		{
			pthread_cond_wait(&jobs_work, &jobs_lock);
			continue;
		}
		/* (the job stays listed, so where it is, until its workers are out of
		it: halo_jobs_wait) */
		job->workers++;
		pthread_mutex_unlock(&jobs_lock);
		job_take(job);
		pthread_mutex_lock(&jobs_lock);
		if (!--job->workers && !__atomic_load_n(&job->remaining, __ATOMIC_ACQUIRE))
			pthread_cond_broadcast(&jobs_done);
	}
	return NULL;
}
#endif

static void jobs_initialize(void)
{
#ifdef JOBS_THREADS
	long count, index;
#endif

	if (jobs_initialized)
		return;
	jobs_initialized = 1;
#ifdef JOBS_THREADS
	count = config_integer("debug.jobs");
	if (count < 0)
		count = 0;
	if (count > MAXIMUM_JOB_WORKERS)
		count = MAXIMUM_JOB_WORKERS;
	for (index = 0; index < count; index++)
	{
		pthread_attr_t attributes;
		pthread_t thread;

		pthread_attr_init(&attributes);
		pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&thread, &attributes, jobs_worker, NULL) == 0)
			jobs_workers++;
		pthread_attr_destroy(&attributes);
	}
#endif
}

long halo_jobs_worker_count(void)
{
	jobs_initialize();
	return jobs_workers;
}

void halo_jobs_start(struct halo_job *job, halo_job_function function, void *context, long item_count, long grain)
{
	jobs_initialize();
	job->function = function;
	job->context = context;
	job->item_count = item_count > 0 ? item_count : 0;
	job->grain = grain > 0 ? grain : 1;
	job->next = 0;
	job->remaining = job->item_count;
	job->workers = 0;
	job->queued_next = NULL;
	job->queued = _job_started;
#ifdef JOBS_THREADS
	if (jobs_workers && job->item_count)
	{
		pthread_mutex_lock(&jobs_lock);
		if (jobs_last)
			jobs_last->queued_next = job;
		else
			jobs_first = job;
		jobs_last = job;
		job->queued = _job_listed;
		if (job->item_count > job->grain)
			pthread_cond_broadcast(&jobs_work);
		else
			pthread_cond_signal(&jobs_work);
		pthread_mutex_unlock(&jobs_lock);
	}
#endif
}

void halo_jobs_wait(struct halo_job *job)
{
	if (job->queued == _job_not_started)
		return;
	job_take(job);
#ifdef JOBS_THREADS
	if (job->queued == _job_listed)
	{
		struct halo_job **link;

		pthread_mutex_lock(&jobs_lock);
		if (__atomic_load_n(&job->remaining, __ATOMIC_ACQUIRE) || job->workers)
		{
			unsigned long long begun = halo_wait_begun();

			while (__atomic_load_n(&job->remaining, __ATOMIC_ACQUIRE) || job->workers)
				pthread_cond_wait(&jobs_done, &jobs_lock);
			halo_wait_ended(_halo_wait_jobs, begun);
		}
		for (link = &jobs_first; *link && *link != job; link = &(*link)->queued_next)
		{
		}
		if (*link)
		{
			*link = job->queued_next;
			if (jobs_last == job)
			{
				struct halo_job *last;

				for (last = jobs_first; last && last->queued_next; last = last->queued_next)
				{
				}
				jobs_last = last;
			}
		}
		pthread_mutex_unlock(&jobs_lock);
	}
#endif
	job->queued = _job_not_started;
}

void halo_jobs_parallel_for(halo_job_function function, void *context, long item_count, long grain)
{
	struct halo_job job;

	halo_jobs_start(&job, function, context, item_count, grain);
	halo_jobs_wait(&job);
}
