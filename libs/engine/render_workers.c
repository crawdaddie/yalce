#include "render_workers.h"
#include "audio_affinity.h"
#include "audio_profile.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

enum { DEFAULT_WORKERS = 8 };

static pthread_t threads[AUDIO_MAX_WORKERS];
static atomic_int thread_count;

/* The flat batch path differs by platform:

   Linux uses a futex pool. Dispatch publishes a batch in plain atomics and
   wakes helpers with FUTEX_WAKE, so no helper ever queues on a mutex and a
   wake storm of N threads does not serialize through one lock. One packed
   claim word holds the whole batch state, so a helper woken from a stale
   generation can never swallow an index of the next batch while it is being
   published. The barrier counts *remaining jobs*: every claimed job
   decrements once after it runs, and the dispatcher drains unclaimed jobs
   before waiting, so a helper that misses its wake cannot deadlock it.

       dispatcher                            helper
       ----------                            ------
       remaining=jobs, perform, data         park: futex_wait(generation)
       publish claim word (release)          wake -> acquire load generation
       generation++ (release)                try_claim -> run -> remaining--
       futex_wake(generation, jobs-1)         last helper to finish batch wakes dispatcher
       run job 0, then drain unclaimed jobs
       spin, then futex_wait(remaining)

   Other platforms keep the condvar pool below. */

#ifdef __linux__

#include <limits.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Claim word layout: [generation:32][jobs:16][next:16]. Index 0 is reserved
   for the dispatcher, so worker claims start at 1 and the batch is drained
   once the index reaches the job count. */
enum {
  CLAIM_BATCH_SHIFT = 32,
  CLAIM_JOBS_SHIFT = 16,
  CLAIM_MAX_JOBS = UINT16_MAX,
};

static pthread_mutex_t dispatch_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool stopping;
static atomic_bool active;
static atomic_uint generation;
static atomic_ullong claim;
static atomic_uint remaining;
static void (*job_perform)(void *, int);
static void *job_data;

static long futex_wait(atomic_uint *word, unsigned expected) {
  return syscall(SYS_futex, (int *)word, FUTEX_WAIT_PRIVATE, expected, NULL,
                 NULL, 0);
}

static long futex_wake(atomic_uint *word, int count) {
  return syscall(SYS_futex, (int *)word, FUTEX_WAKE_PRIVATE, count, NULL, NULL,
                 0);
}

static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#else
  __asm__ __volatile__("" ::: "memory");
#endif
}

/* Keep the barrier spin short: it covers the last helper's job (~us), never
   the whole batch. shortcut: 2000 pauses ~= 5-10us, tune per workload. */
enum { BARRIER_SPINS = 2000 };

/* A successful CAS acquires the current payload even if a packed value
   repeats after generation wrap. */
static int try_claim(void) {
  unsigned batch = atomic_load_explicit(&generation, memory_order_acquire);
  unsigned long long word = atomic_load_explicit(&claim, memory_order_relaxed);
  for (;;) {
    if ((unsigned)(word >> CLAIM_BATCH_SHIFT) != batch) {
      return -1;
    }

    uint16_t index = (uint16_t)word;
    uint16_t jobs = (uint16_t)(word >> CLAIM_JOBS_SHIFT);
    if (index >= jobs) {
      return -1;
    }
    unsigned long long next = word + 1;
    if (atomic_compare_exchange_weak_explicit(&claim, &word, next,
                                              memory_order_acq_rel,
                                              memory_order_relaxed)) {
      return (int)index;
    }
  }
}

static bool run_jobs(int index) {
  while (index >= 0) {
    job_perform(job_data, index);
    if (atomic_fetch_sub_explicit(&remaining, 1, memory_order_release) == 1) {
      return true;
    }
    index = try_claim();
  }
  return false;
}

static void *worker(void *arg) {
  audio_profile_worker((int)(intptr_t)arg);
  unsigned seen = 0;

  for (;;) {
    unsigned gen = atomic_load_explicit(&generation, memory_order_acquire);
    if (gen == seen) {
      // The kernel re-checks the value under its bucket lock, so a wake
      // that races with this park cannot be lost.
      futex_wait(&generation, gen);
      continue;
    }

    seen = gen;
    if (atomic_load_explicit(&stopping, memory_order_acquire)) {
      return NULL;
    }
    if (run_jobs(try_claim())) {
      futex_wake(&remaining, 1);
    }
  }
}

static void stop_workers(void) {
  pthread_mutex_lock(&dispatch_lock);
  atomic_store_explicit(&stopping, true, memory_order_release);
  // An in-flight batch finishes without this lock, so drain first.
  while (atomic_load_explicit(&active, memory_order_acquire)) {
    cpu_relax();
  }
  atomic_fetch_add_explicit(&generation, 1, memory_order_release);
  futex_wake(&generation, INT_MAX);
  pthread_mutex_unlock(&dispatch_lock);

  int count = atomic_exchange(&thread_count, 0);
  for (int i = 0; i < count; i++) {
    pthread_join(threads[i], NULL);
  }
}

bool render_workers_run(int jobs, void (*perform)(void *, int), void *data) {
  if (atomic_load_explicit(&thread_count, memory_order_relaxed) == 0 ||
      jobs < 2 || (unsigned)jobs > CLAIM_MAX_JOBS) {
    return false;
  }

  pthread_mutex_lock(&dispatch_lock);
  if (atomic_load_explicit(&active, memory_order_acquire)) {
    pthread_mutex_unlock(&dispatch_lock);
    return false;
  }

  // The batch id rides the generation counter; helpers parked on it wake
  // only after the claim word is already published.
  unsigned batch = atomic_load_explicit(&generation, memory_order_relaxed) + 1;
  atomic_store_explicit(&remaining, (unsigned)jobs, memory_order_relaxed);
  job_perform = perform;
  job_data = data;
  audio_profile_dispatch();
  atomic_store_explicit(&active, true, memory_order_relaxed);
  atomic_store_explicit(
      &claim,
      ((unsigned long long)batch << CLAIM_BATCH_SHIFT) |
          ((unsigned long long)jobs << CLAIM_JOBS_SHIFT) | 1ULL,
      memory_order_release);
  atomic_store_explicit(&generation, batch, memory_order_release);
  pthread_mutex_unlock(&dispatch_lock);
  futex_wake(&generation, jobs - 1);

  run_jobs(0);

  double wait_start = audio_profile_now();
  unsigned spins = 0;
  double spin_start = wait_start;
  for (;;) {
    // run_jobs exhausted all unclaimed indices. Only in-flight jobs remain.
    unsigned left = atomic_load_explicit(&remaining, memory_order_acquire);
    if (!left) {
      break;
    }
    if (spins++ < BARRIER_SPINS) {
      cpu_relax();
      continue;
    }
    if (spin_start) {
      audio_profile_add(PROFILE_SPIN, spin_start);
      spin_start = 0.;
    }
    double sleep_start = audio_profile_now();
    futex_wait(&remaining, left);
    audio_profile_add(PROFILE_SLEEP, sleep_start);
  }
  double resumed = wait_start ? audio_profile_now() : 0.;
  if (spin_start) {
    audio_profile_add(PROFILE_SPIN, spin_start);
  }
  audio_profile_add(PROFILE_WORKER_WAIT, wait_start);
  audio_profile_collect(atomic_load_explicit(&thread_count, memory_order_relaxed),
                        resumed);
  atomic_store_explicit(&active, false, memory_order_release);
  return true;
}

#else

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done = PTHREAD_COND_INITIALIZER;
static bool stopping;
static unsigned generation;
static int pending;
static unsigned job_count;
static atomic_uint next_job;
static void (*job_perform)(void *, int);
static void *job_data;

static unsigned claim_job(void) {
  return atomic_fetch_add_explicit(&next_job, 1, memory_order_relaxed);
}

static void run_jobs(unsigned index) {
  for (; index < job_count; index = claim_job()) {
    job_perform(job_data, (int)index);
  }
}

static void *worker(void *arg) {
  audio_profile_worker((int)(intptr_t)arg);
  unsigned seen = 0;

  pthread_mutex_lock(&lock);
  for (;;) {
    while (!stopping && seen == generation) {
      pthread_cond_wait(&ready, &lock);
    }
    if (stopping) {
      pthread_mutex_unlock(&lock);
      return NULL;
    }
    seen = generation;
    if (!job_count) {
      continue;
    }

    // Join the barrier only after taking work from the current batch.
    unsigned index = claim_job();
    if (index >= job_count) {
      continue;
    }
    pending++;
    pthread_mutex_unlock(&lock);
    run_jobs(index);
    pthread_mutex_lock(&lock);
    if (--pending == 0) {
      pthread_cond_broadcast(&done);
    }
  }
}

static void stop_workers(void) {
  pthread_mutex_lock(&lock);
  int count = atomic_exchange(&thread_count, 0);
  while (job_count) {
    pthread_cond_wait(&done, &lock);
  }
  stopping = true;
  pthread_cond_broadcast(&ready);
  pthread_mutex_unlock(&lock);

  for (int i = 0; i < count; i++) {
    pthread_join(threads[i], NULL);
  }
}

bool render_workers_run(int jobs, void (*perform)(void *, int), void *data) {
  pthread_mutex_lock(&lock);
  int workers = atomic_load(&thread_count);
  if (workers == 0 || jobs < 2 || job_count) {
    pthread_mutex_unlock(&lock);
    return false;
  }

  job_count = jobs;
  job_perform = perform;
  job_data = data;
  audio_profile_dispatch();
  // Reserve the first job for the callback before waking workers.
  atomic_store_explicit(&next_job, 1, memory_order_relaxed);
  generation++;
  pthread_cond_broadcast(&ready);
  pthread_mutex_unlock(&lock);

  run_jobs(0);

  // shortcut: blocking barrier for the prototype, measure before live use.
  double wait_start = audio_profile_now();
  pthread_mutex_lock(&lock);
  while (pending) {
    pthread_cond_wait(&done, &lock);
  }
  double resumed = wait_start ? audio_profile_now() : 0.;
  audio_profile_add(PROFILE_WORKER_WAIT, wait_start);
  audio_profile_collect(workers, resumed);
  job_count = 0;
  pthread_cond_broadcast(&done);
  pthread_mutex_unlock(&lock);
  return true;
}

#endif

static void start_workers(void) {
  const char *setting = getenv("YLC_AUDIO_WORKERS");
  bool explicit_count = setting != NULL;
  long requested = DEFAULT_WORKERS;
  if (setting) {
    char *end;
    requested = strtol(setting, &end, 10);
    if (end == setting || *end || requested < 0 || requested > AUDIO_MAX_WORKERS) {
      fprintf(stderr, "YLC_AUDIO_WORKERS must be between 0 and %d\n",
              AUDIO_MAX_WORKERS);
      return;
    }
  }
  audio_affinity_init();
  if (!explicit_count) {
    // Default: keep the CPU count in view after the mask is applied.
    int cpus = audio_affinity_cpu_count();
    if (cpus >= 0 && requested > cpus) {
      requested = cpus;
    }
    if (requested < 2) {
      requested = 0;
    }
  }
  if (requested == 0 || atexit(stop_workers) != 0) {
    return;
  }

  int count = 0;
  while (count < requested && pthread_create(&threads[count], NULL, worker, (void *)(intptr_t)count) == 0) {
    count++;
  }
  atomic_store(&thread_count, count);
  if (count != requested) {
    fprintf(stderr, "Audio workers started: %d of %ld\n", count, requested);
  }
}

void render_workers_init(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, start_workers);
}

bool render_workers_active(void) { return atomic_load(&thread_count) > 0; }

typedef struct {
  AudioRenderPlan *plan;
  int first;
  int head;
  int tail;
  int remaining;
  int queued;
  int sleeping;
  void (*perform)(void *, int);
  void *data;
} ReadyGraph;

static pthread_mutex_t graph_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t graph_ready = PTHREAD_COND_INITIALIZER;

static void enqueue_ready(ReadyGraph *graph, int index) {
  AudioRenderOp *ops = graph->plan->ops;
  ops[index].worker_ready = -1;
  if (graph->head < 0) {
    graph->head = index;
  } else {
    ops[graph->tail].worker_ready = index;
  }
  graph->tail = index;
  graph->queued++;
}

static void lock_graph(void) {
  double start = audio_profile_now();
  pthread_mutex_lock(&graph_lock);
  audio_profile_add(PROFILE_GRAPH_LOCK, start);
}

static void run_ready_graph(void *raw, int lane) {
  (void)lane;
  ReadyGraph *graph = raw;
  AudioRenderOp *ops = graph->plan->ops;
  const AudioRenderEdge *edges = graph->plan->worker_edges;

  lock_graph();
  while (graph->remaining) {
    if (graph->head < 0) {
      double wait_start = audio_profile_now();
      graph->sleeping++;
      pthread_cond_wait(&graph_ready, &graph_lock);
      graph->sleeping--;
      audio_profile_add(PROFILE_READY_WAIT, wait_start);
      continue;
    }

    int index = graph->head;
    graph->head = ops[index].worker_ready;
    graph->queued--;
    pthread_mutex_unlock(&graph_lock);
    graph->perform(graph->data, index - graph->first);
    lock_graph();

    // Publishing the last input makes the consumer's buffers safe to read.
    for (size_t edge = ops[index].worker_edge; edge != SIZE_MAX; edge = edges[edge].next) {
      int target = edges[edge].target;
      if (--ops[target].worker_pending == 0) {
        enqueue_ready(graph, target);
      }
    }
    if (--graph->remaining == 0) {
      pthread_cond_broadcast(&graph_ready);
    } else {
      // This thread takes the first ready job. Wake helpers only for surplus work.
      for (int i = 1; i < graph->queued && i <= graph->sleeping; i++) {
        pthread_cond_signal(&graph_ready);
      }
    }
  }
  pthread_mutex_unlock(&graph_lock);
}

// Independent chains need no ready queue. Keep each producer with its consumer.
static void run_chain(void *raw, int lane) {
  ReadyGraph *graph = raw;
  AudioRenderOp *ops = graph->plan->ops + graph->first;
  int index = ops[lane].worker_ready;
  while (index < ops->worker_region) {
    graph->perform(graph->data, index);
    size_t edge = ops[index].worker_edge;
    if (edge == SIZE_MAX) {
      return;
    }
    index = graph->plan->worker_edges[edge].target - graph->first;
  }
}

bool render_workers_graph(AudioRenderPlan *plan, int begin, int count,
                          void (*perform)(void *, int), void *data) {
  double start = audio_profile_now();
  ReadyGraph graph = {.plan = plan, .first = begin, .head = -1, .tail = -1,
                      .remaining = count, .perform = perform, .data = data};
  AudioRenderOp *first = &plan->ops[begin];
  if (first->worker_chains) {
    if (!render_workers_run(first->worker_chains, run_chain, &graph)) {
      return false;
    }
    audio_profile_add(PROFILE_CHAIN, start);
    return true;
  }
  for (int i = begin; i < begin + count; i++) {
    AudioRenderOp *op = &plan->ops[i];
    op->worker_pending = op->worker_deps;
    if (!op->worker_pending) {
      enqueue_ready(&graph, i);
    }
  }
  int lanes = atomic_load(&thread_count) + 1;
  if (first->worker_lanes && first->worker_lanes < lanes) {
    lanes = first->worker_lanes;
  }
  if (!render_workers_run(lanes < count ? lanes : count, run_ready_graph, &graph)) {
    return false;
  }
  audio_profile_add(PROFILE_GRAPH, start);
  return true;
}
