#include "render_workers.h"
#include "audio_affinity.h"
#include "audio_profile.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

enum { DEFAULT_WORKERS = 8, MAX_WORKERS = 32 };

static pthread_t threads[MAX_WORKERS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done = PTHREAD_COND_INITIALIZER;
static atomic_int thread_count;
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
  (void)arg;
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

static void start_workers(void) {
  const char *setting = getenv("YLC_AUDIO_WORKERS");
  long requested = DEFAULT_WORKERS;
  if (setting) {
    char *end;
    requested = strtol(setting, &end, 10);
    if (end == setting || *end || requested < 0 || requested > MAX_WORKERS) {
      fprintf(stderr, "YLC_AUDIO_WORKERS must be between 0 and %d\n",
              MAX_WORKERS);
      return;
    }
  }
  audio_affinity_init((int)requested);
  if (requested == 0 || atexit(stop_workers) != 0) {
    return;
  }

  int count = 0;
  while (count < requested && pthread_create(&threads[count], NULL, worker, NULL) == 0) {
    audio_affinity_pin_worker(threads[count], count);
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
  job_count = 0;
  pthread_cond_broadcast(&done);
  pthread_mutex_unlock(&lock);
  audio_profile_add(PROFILE_WORKER_WAIT, wait_start);
  return true;
}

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

static void run_ready_graph(void *raw, int lane) {
  (void)lane;
  ReadyGraph *graph = raw;
  AudioRenderOp *ops = graph->plan->ops;
  const AudioRenderEdge *edges = graph->plan->worker_edges;

  pthread_mutex_lock(&graph_lock);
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
    pthread_mutex_lock(&graph_lock);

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

bool render_workers_graph(AudioRenderPlan *plan, int begin, int count,
                          void (*perform)(void *, int), void *data) {
  ReadyGraph graph = {.plan = plan, .first = begin, .head = -1, .tail = -1,
                      .remaining = count, .perform = perform, .data = data};
  for (int i = begin; i < begin + count; i++) {
    AudioRenderOp *op = &plan->ops[i];
    op->worker_pending = op->worker_deps;
    if (!op->worker_pending) {
      enqueue_ready(&graph, i);
    }
  }
  int lanes = atomic_load(&thread_count) + 1;
  return render_workers_run(lanes < count ? lanes : count, run_ready_graph, &graph);
}
