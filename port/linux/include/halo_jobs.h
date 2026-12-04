/*
HALO_JOBS.H

Work the game's thread hands to other processor cores while it goes on with
its own (port/linux/src/jobs.c). A job is a function over a range of items,
taken in slices: by the workers (debug.jobs of them) and, when it waits for
the job, by the thread that started it, so a job is done even with no worker
at all, or with every worker busy or asleep. Its result is complete once
jobs_wait returns.

What a job's function may do: read what nothing else writes until the job
is waited for, and write only what it was handed. No Direct3D or GL, no
datum_new or datum_delete, no allocation from the game's pools, no global
random seed, no error() or logging on its common path.
*/

#ifndef __HALO_JOBS_H
#define __HALO_JOBS_H

typedef void (*halo_job_function)(void *context, long first, long count);

struct halo_job
{
	halo_job_function function;
	void *context;
	long item_count;
	long grain;
	/* the next item no slice has taken, the items not yet done, and the
	workers in it (the last under the pool's lock) */
	volatile long next;
	volatile long remaining;
	long workers;
	struct halo_job *queued_next;
	int queued;
};

/* how many threads run jobs beside the one that starts them (debug.jobs;
read at the first job) */
long halo_jobs_worker_count(void);

/* starts function over items [0, item_count), in slices of grain items.
The job must stay where it is until halo_jobs_wait returns. */
void halo_jobs_start(struct halo_job *job, halo_job_function function, void *context, long item_count, long grain);

/* takes the slices no worker has, then waits for the ones being done;
returns at once for a job not started or already waited for */
void halo_jobs_wait(struct halo_job *job);

/* both at once: the calling thread takes slices too */
void halo_jobs_parallel_for(halo_job_function function, void *context, long item_count, long grain);

#endif
