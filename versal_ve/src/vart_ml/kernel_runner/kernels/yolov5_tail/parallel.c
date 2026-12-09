/*
 * Copyright 2026 Advanced Micro Devices Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "parallel.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

/*
 * The pool is process-wide rather than per context: it is sized by the machine
 * and not by the model, so a board serving several graphs should not end up
 * with one set of threads per tail.
 */
#define MAX_WORKERS (YOLOV5_PARALLEL_MAX_PARTS - 1)

/*
 * Parking a worker on the condition variable and waking it again costs on the
 * order of 100 us, which is a large fraction of a tail. So a worker that has
 * just finished a job stays hot for a short while before it sleeps, which is
 * enough to cover the gap between the images of a batch, the calls being back
 * to back. The gap between frames is far longer than this on purpose: spinning
 * across it would burn the cores the rest of the pipeline needs, which is the
 * problem this pool exists to avoid.
 */
#define SPIN_ITERS 20000

static inline void cpu_relax(void)
{
#if defined(__aarch64__)
	__asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
	__asm__ __volatile__("pause" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

#define MAX_PARTS (MAX_WORKERS + 1)

/*
 * How many items a participant takes from someone else's range at a time. One
 * at a time would put two cores back to writing alternate pieces of the same
 * rows, which is the thing this schedule exists to avoid; a handful keeps each
 * visit to a foreign range long enough to be worth it while still splitting
 * the remainder finely enough to be worth stealing at all.
 */
#define STEAL_GRAB 4

/*
 * One participant's share. Padded to a cache line: these counters are written
 * by every participant that helps, and sharing a line between two of them
 * would cost more than the stealing saves.
 */
typedef struct
{
	_Alignas(64) size_t next;
	size_t end;
} range_t;

typedef struct
{
	yolov5_parallel_fn fn;
	void*              arg;
	int                nparts;
	range_t            part[MAX_PARTS];
} job_t;

static pthread_mutex_t mtx     = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  posted  = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  drained = PTHREAD_COND_INITIALIZER;

static pthread_t workers[MAX_WORKERS];
static int       nworkers = -1; /* -1 until the first call starts the pool */
static int       busy;

/*
 * Read outside the lock by the spinning paths, so every access is atomic.
 * `generation` is bumped once per job and is what tells a worker there is work
 * without it having to hold anything; `running` counts the workers still in
 * the job; `joining` says the submitter has given up spinning and is on the
 * condition variable, so the last worker out has to signal it.
 */
static unsigned generation;
static int      running;
static int      joining;
static int      stopping;
static job_t*   posted_job;

/* Empties the range belonging to `owner`, on behalf of `me`, `grab` at a step. */
static void run_range(job_t* job, int owner, int me, size_t grab)
{
	range_t* const r = &job->part[owner];

	for (;;)
	{
		const size_t first = __atomic_fetch_add(&r->next, grab, __ATOMIC_RELAXED);
		if (first >= r->end)
			return;

		const size_t last = first + grab < r->end ? first + grab : r->end;

		for (size_t i = first; i < last; i++)
			job->fn(job->arg, i, me);
	}
}

/*
 * Runs the participant's own share and then helps with what is left of the
 * others. Runs on the workers and on the submitting thread.
 *
 * The shares are contiguous rather than handed out one item at a time from a
 * common cursor, because the tail writes a channel-major tensor: consecutive
 * tiles are consecutive pieces of the same 84 rows. Interleaving them across
 * cores turns each core's march through those rows into a scatter and costs
 * more than the extra core is worth -- measurably slower than not threading at
 * all. Stealing afterwards is what keeps the schedule balanced, which the
 * thresholded path needs since the cost of a tile depends on how many
 * detections fall inside it.
 */
static void drain(job_t* job, int me)
{
	run_range(job, me, me, 1);

	for (int v = 0; v < job->nparts; v++)
		if (v != me)
			run_range(job, v, me, STEAL_GRAB);
}

/* Spins for a bounded time, then returns whether the wait is over. */
static int spin_until_ne_uint(const unsigned* what, unsigned value)
{
	for (int i = 0; i < SPIN_ITERS; i++)
	{
		if (__atomic_load_n(what, __ATOMIC_ACQUIRE) != value)
			return 1;

		cpu_relax();
	}
	return __atomic_load_n(what, __ATOMIC_ACQUIRE) != value;
}

static void* worker_main(void* arg)
{
	/* Matches the initial generation, so a worker that starts before the first
	 * job waits for it, and one that starts after it has been posted takes it
	 * straight away instead of sleeping through it. */
	unsigned  seen = 0;
	const int me   = (int)(intptr_t)arg;

	for (;;)
	{
		if (!spin_until_ne_uint(&generation, seen) && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
		{
			/* Nothing came while spinning. Re-check under the lock, which is
			 * what makes the sleep safe against a job posted right now. */
			pthread_mutex_lock(&mtx);
			while (!stopping && generation == seen)
				pthread_cond_wait(&posted, &mtx);
			pthread_mutex_unlock(&mtx);
		}

		if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
			break;

		seen           = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
		job_t* const j = posted_job;

		drain(j, me);

		if (__atomic_sub_fetch(&running, 1, __ATOMIC_SEQ_CST) == 0
		    && __atomic_load_n(&joining, __ATOMIC_SEQ_CST))
		{
			pthread_mutex_lock(&mtx);
			pthread_cond_signal(&drained);
			pthread_mutex_unlock(&mtx);
		}
	}

	return NULL;
}

/* Called with the lock held, once. */
static void pool_start(void)
{
	const char* request  = getenv("VAISW_NEON_THREADS");
	int         nthreads = request != NULL ? atoi(request) : 0;

	if (nthreads <= 0)
	{
		const long online = sysconf(_SC_NPROCESSORS_ONLN);
		nthreads          = online > 0 ? (int)online : 1;
	}

	/* One of the participants is the thread that submits the job. */
	nthreads--;
	if (nthreads > MAX_WORKERS)
		nthreads = MAX_WORKERS;

	nworkers = 0;
	for (int i = 0; i < nthreads; i++)
	{
		/* Participant 0 is the thread that submits; workers are 1 upwards. */
		if (pthread_create(&workers[nworkers], NULL, worker_main, (void*)(intptr_t)(nworkers + 1)) != 0)
			break;

		nworkers++;
	}
}

/* Cuts the items into one contiguous range per participant. */
static void split(job_t* job, size_t nitems, int nparts)
{
	job->nparts = nparts;

	for (int p = 0; p < nparts; p++)
	{
		job->part[p].next = nitems * (size_t)p / (size_t)nparts;
		job->part[p].end  = nitems * (size_t)(p + 1) / (size_t)nparts;
	}
}

int yolov5_parallel_for(size_t nitems, yolov5_parallel_fn fn, void* arg)
{
	job_t job;

	if (nitems == 0)
		return 0;

	job.fn  = fn;
	job.arg = arg;

	pthread_mutex_lock(&mtx);

	if (nworkers < 0)
		pool_start();

	/* Another frame already owns the workers. The runtime pipelines
	 * inferences, so this is a normal state and not an error: run the job here
	 * rather than queue behind one that is about to use every core anyway. */
	if (busy || nworkers == 0)
	{
		pthread_mutex_unlock(&mtx);
		split(&job, nitems, 1);
		drain(&job, 0);
		return 1;
	}

	split(&job, nitems, nworkers + 1);

	busy       = 1;
	posted_job = &job;
	__atomic_store_n(&running, nworkers, __ATOMIC_RELEASE);
	__atomic_store_n(&generation, generation + 1, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&posted);
	pthread_mutex_unlock(&mtx);

	drain(&job, 0);

	for (int i = 0; i < SPIN_ITERS && __atomic_load_n(&running, __ATOMIC_ACQUIRE) != 0; i++)
		cpu_relax();

	if (__atomic_load_n(&running, __ATOMIC_ACQUIRE) != 0)
	{
		pthread_mutex_lock(&mtx);
		/* Published before the last re-read of `running`, and read by a worker
		 * after its decrement, so the two cannot both decide the other will
		 * handle it. */
		__atomic_store_n(&joining, 1, __ATOMIC_SEQ_CST);
		while (__atomic_load_n(&running, __ATOMIC_SEQ_CST) != 0)
			pthread_cond_wait(&drained, &mtx);
		__atomic_store_n(&joining, 0, __ATOMIC_SEQ_CST);
		pthread_mutex_unlock(&mtx);
	}

	pthread_mutex_lock(&mtx);
	busy = 0;
	pthread_mutex_unlock(&mtx);

	return job.nparts;
}

/*
 * The runtime unloads libvart_ml_runner.so when a model goes away, so the
 * workers have to be gone before the code they are parked in is unmapped.
 */
__attribute__((destructor)) static void pool_stop(void)
{
	pthread_mutex_lock(&mtx);
	if (nworkers <= 0)
	{
		pthread_mutex_unlock(&mtx);
		return;
	}
	__atomic_store_n(&stopping, 1, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&posted);
	pthread_mutex_unlock(&mtx);

	for (int i = 0; i < nworkers; i++)
		pthread_join(workers[i], NULL);

	nworkers = 0;
}
