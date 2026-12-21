
#include "scheduling.h"
#include "../../lang/format_utils.h"
#include "ctx.h"
#ifdef __APPLE__
#include <fcntl.h>
#include <sys/event.h>
#include <sys/time.h>
#else
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// #define SCHED_DEBUG 1
#define SCHED_DEBUG 0

#if SCHED_DEBUG
#define SCHED_DBG(fmt, ...)                                                    \
  fprintf(stderr, COLOR_RED "[sched] " fmt "\n" STYLE_RESET_ALL, ##__VA_ARGS__)
#else
#define SCHED_DBG(fmt, ...) ((void)0)
#endif

#ifdef __APPLE__
static int kqueue_fd;
static int wake_pipe[2];
#else
static int timer_fd, wake_fd, epoll_fd;
static const int scheduler_rt_priority = 10;
#endif

static pthread_mutex_t scheduler_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool scheduler_fds_ready = false;
static bool scheduler_thread_started = false;
static bool scheduler_sleeping = false;

// Lock-free queue for sample-accurate events
typedef struct {
  void (*callback)(void *userdata, int frame_offset);
  void *userdata;
  uint64_t sample_time;
} AudioThreadEvent;

// Pre-allocated ring buffer for audio thread events
#define AUDIO_EVENT_BUFFER_SIZE 1024
AudioThreadEvent audio_events[AUDIO_EVENT_BUFFER_SIZE];
atomic_size_t audio_write_index = 0;
atomic_size_t audio_read_index = 0;

// Global sample position counter (updated by audio thread)
atomic_ullong global_sample_position = 0;

enum TaskMute { TASK_AUDIBLE, TASK_MUTED };

typedef struct SchedulerTask {
  enum TaskMute mute;
  _Atomic bool cancelled;
  bool audio_cancel_sent;
  _Atomic bool completed;
  _Atomic bool effectively_muted;
  double sample_remainder;
  struct SchedulerTask *parent;
  struct SchedulerTask **children;
  size_t num_children;
  size_t children_cap;
  SchedulerCallback callback;
  void *userdata;
} SchedulerTask;

typedef struct {
  void (*callback)(void *userdata, uint64_t now);
  void *userdata;
  SchedulerTask *task;
  uint64_t tick;
  uint64_t dispatch_tick;
  uint64_t sequence;
} SchedulerEvent;

typedef struct {
  SchedulerEvent *events;
  size_t capacity;
  size_t size;
} EventHeap;

#define INITIAL_CAPACITY 64
#define INITIAL_TASK_CAPACITY 16
static const uint64_t scheduler_lookahead_samples =
    BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
static uint64_t next_event_sequence = 0;

static bool event_before(const SchedulerEvent *left,
                         const SchedulerEvent *right) {
  if (left->dispatch_tick != right->dispatch_tick) {
    return left->dispatch_tick < right->dispatch_tick;
  }
  return left->sequence < right->sequence;
}

static uint64_t task_dispatch_tick(uint64_t target_tick, uint64_t base_tick) {
  if (target_tick <= base_tick + scheduler_lookahead_samples) {
    return base_tick;
  }

  uint64_t dispatch_tick = target_tick - scheduler_lookahead_samples;
  return dispatch_tick > base_tick ? dispatch_tick : base_tick;
}

static SchedulerTask **scheduler_tasks = NULL;
static size_t scheduler_tasks_size = 0;
static size_t scheduler_tasks_cap = 0;
static _Thread_local SchedulerTask *current_task = NULL;

/* Open-addressed handle registry: stores array index + 1, preserving O(1)
   validation without dereferencing untrusted handles. */
static size_t *task_table = NULL;
static size_t task_table_cap = 0;
static size_t task_table_entries = 0;

static size_t task_hash(const void *ptr) {
  uintptr_t value = (uintptr_t)ptr;
  value ^= value >> 16;
  value *= (uintptr_t)0x7feb352dU;
  value ^= value >> 15;
  value *= (uintptr_t)0x846ca68bU;
  value ^= value >> 16;
  return (size_t)value;
}

static void task_table_rehash(size_t next_cap) {
  size_t *next = calloc(next_cap, sizeof(*next));
  if (!next) {
    return;
  }
  size_t mask = next_cap - 1;
  for (size_t i = 0; i < task_table_cap; ++i) {
    size_t key = task_table[i];
    if (!key) {
      continue;
    }
    size_t pos = task_hash(scheduler_tasks[key - 1]) & mask;
    while (next[pos]) {
      pos = (pos + 1) & mask;
    }
    next[pos] = key;
  }
  free(task_table);
  task_table = next;
  task_table_cap = next_cap;
}

static void task_table_insert(size_t index) {
  if (task_table_cap == 0) {
    task_table_rehash(INITIAL_TASK_CAPACITY * 2);
  } else if ((task_table_entries + 1) * 2 > task_table_cap) {
    task_table_rehash(task_table_cap * 2);
  }
  if (!task_table) {
    return;
  }
  size_t mask = task_table_cap - 1;
  size_t pos = task_hash(scheduler_tasks[index]) & mask;
  while (task_table[pos]) {
    pos = (pos + 1) & mask;
  }
  task_table[pos] = index + 1;
  task_table_entries++;
}

static void init_task_store(void) {
  if (scheduler_tasks) {
    return;
  }
  scheduler_tasks = malloc(sizeof(SchedulerTask *) * INITIAL_TASK_CAPACITY);
  scheduler_tasks_cap = scheduler_tasks ? INITIAL_TASK_CAPACITY : 0;
  scheduler_tasks_size = 0;
  if (task_table) {
    memset(task_table, 0, task_table_cap * sizeof(*task_table));
    task_table_entries = 0;
  }
}

static SchedulerTask *find_task(void *handle) {
  SchedulerTask *needle = (SchedulerTask *)handle;
  if (!needle || !scheduler_tasks || scheduler_tasks_size == 0 || !task_table) {
    return NULL;
  }
  size_t mask = task_table_cap - 1;
  size_t pos = task_hash(needle) & mask;
  for (;;) {
    size_t key = task_table[pos];
    if (!key) {
      return NULL;
    }
    size_t index = key - 1;
    if (index < scheduler_tasks_size && scheduler_tasks[index] == needle) {
      return needle;
    }
    pos = (pos + 1) & mask;
  }
}

static SchedulerTask *create_task(SchedulerCallback callback, void *userdata,
                                  SchedulerTask *parent) {
  init_task_store();
  if (!scheduler_tasks) {
    return NULL;
  }

  if (scheduler_tasks_size >= scheduler_tasks_cap) {
    size_t next_cap = scheduler_tasks_cap > 0 ? scheduler_tasks_cap * 2
                                              : INITIAL_TASK_CAPACITY;
    SchedulerTask **tasks =
        realloc(scheduler_tasks, sizeof(SchedulerTask *) * next_cap);
    if (!tasks) {
      return NULL;
    }
    scheduler_tasks = tasks;
    scheduler_tasks_cap = next_cap;
  }

  SchedulerTask *task = calloc(1, sizeof(*task));
  if (!task) {
    return NULL;
  }

  task->callback = callback;
  task->userdata = userdata;
  task->parent = parent;
  atomic_store(&task->effectively_muted,
               parent && atomic_load(&parent->effectively_muted));
  scheduler_tasks[scheduler_tasks_size++] = task;
  task_table_insert(scheduler_tasks_size - 1);
  return task;
}

static void propagate_mute(SchedulerTask *task) {
  if (!task) {
    return;
  }
  bool parent_muted =
      task->parent && atomic_load(&task->parent->effectively_muted);
  atomic_store(&task->effectively_muted,
               task->mute == TASK_MUTED || parent_muted);
  for (size_t i = 0; i < task->num_children; ++i) {
    propagate_mute(task->children[i]);
  }
}

static void set_task_mute(void *handle, enum TaskMute mute) {
  pthread_mutex_lock(&scheduler_mutex);
  SchedulerTask *task = find_task(handle);
  if (task) {
    task->mute = mute;
    propagate_mute(task);
  }
  pthread_mutex_unlock(&scheduler_mutex);
}

void mute_task(void *handle) { set_task_mute(handle, TASK_MUTED); }
void unmute_task(void *handle) { set_task_mute(handle, TASK_AUDIBLE); }

bool task_is_muted(void *handle) {
  if (!handle) {
    return false;
  }
  /* Hot path: the current task token is already live on this thread. */
  if ((SchedulerTask *)handle == current_task && current_task) {
    return atomic_load(&current_task->effectively_muted);
  }

  pthread_mutex_lock(&scheduler_mutex);
  SchedulerTask *task = find_task(handle);
  bool muted = task && atomic_load(&task->effectively_muted);
  pthread_mutex_unlock(&scheduler_mutex);
  return muted;
}

static void task_add_child(SchedulerTask *parent, SchedulerTask *child) {
  if (!parent || !child) {
    return;
  }

  if (parent->num_children >= parent->children_cap) {
    size_t next_cap = parent->children_cap > 0 ? parent->children_cap * 2 : 4;
    SchedulerTask **children =
        realloc(parent->children, sizeof(SchedulerTask *) * next_cap);
    if (!children) {
      return;
    }
    parent->children = children;
    parent->children_cap = next_cap;
  }

  parent->children[parent->num_children++] = child;
  propagate_mute(child);
}

static void cancel_task_recursive(SchedulerTask *task, uint64_t tick) {
  if (!task || atomic_load(&task->cancelled)) {
    return;
  }

  atomic_store(&task->cancelled, true);
  cancel_audio_task(&ctx.msg_queue, task, tick);
  task->audio_cancel_sent = true;
  for (size_t i = 0; i < task->num_children; ++i) {
    cancel_task_recursive(task->children[i], tick);
  }
}

static bool task_is_done(SchedulerTask *task) {
  return task &&
         (atomic_load(&task->cancelled) || atomic_load(&task->completed));
}

static uint64_t scheduler_seconds_to_samples(double seconds) {
  int sr = ctx_sample_rate();
  if (sr <= 0) {
    sr = 48000;
  }
  return seconds > 0.0 ? (uint64_t)(seconds * (double)sr) : 0;
}

static uint64_t task_delay_samples(SchedulerTask *task, double seconds) {
  if (!task || seconds <= 0.0) {
    return 0;
  }

  int sr = ctx_sample_rate();
  if (sr <= 0) {
    sr = 48000;
  }

  double exact = seconds * (double)sr + task->sample_remainder;
  uint64_t samples = (uint64_t)exact;
  task->sample_remainder = exact - (double)samples;
  return samples;
}

void init_heap(EventHeap *heap) {
  if (!heap || heap->events) {
    return;
  }

  heap->events = malloc(sizeof(SchedulerEvent) * INITIAL_CAPACITY);
  heap->capacity = heap->events ? INITIAL_CAPACITY : 0;
  heap->size = 0;
}

void heap_swap_events(SchedulerEvent *a, SchedulerEvent *b) {
  SchedulerEvent temp = *a;
  *a = *b;
  *b = temp;
}

void heapify_up(EventHeap *heap, size_t index) {
  while (index > 0) {
    size_t parent = (index - 1) / 2;
    if (event_before(&heap->events[index], &heap->events[parent])) {
      heap_swap_events(&heap->events[index], &heap->events[parent]);
      index = parent;
    } else {
      break;
    }
  }
}

void heapify_down(EventHeap *heap, size_t index) {
  while (1) {
    size_t left_child = 2 * index + 1;
    size_t right_child = 2 * index + 2;
    size_t smallest = index;

    if (left_child < heap->size &&
        event_before(&heap->events[left_child], &heap->events[smallest])) {
      smallest = left_child;
    }

    if (right_child < heap->size &&
        event_before(&heap->events[right_child], &heap->events[smallest])) {
      smallest = right_child;
    }

    if (smallest != index) {
      heap_swap_events(&heap->events[index], &heap->events[smallest]);
      index = smallest;
    } else {
      break;
    }
  }
}
EventHeap scheduler_queue = {};
SchedulerEvent pop_event(EventHeap *heap) {
  if (heap->size == 0) {
    SchedulerEvent empty = {
        .callback = NULL,
        .userdata = NULL,
        .task = NULL,
        .tick = 0,
        .dispatch_tick = 0,
        .sequence = 0,
    };
    return empty;
  }

  SchedulerEvent earliest = heap->events[0];
  heap->size--;

  if (heap->size > 0) {
    heap->events[0] = heap->events[heap->size];
    heapify_down(heap, 0);
  }

  return earliest;
}

static void arm_timer(uint64_t target_tick) {
#ifdef __APPLE__
  (void)target_tick;
  return;
#else
  uint64_t now = get_current_sample();
  struct itimerspec its = {0};
  if (target_tick <= now) {
    its.it_value.tv_nsec = 1; // fire immediately
    SCHED_DBG("arm_timer: tick=%llu <= now=%llu, firing immediately",
              (unsigned long long)target_tick, (unsigned long long)now);
  } else {
    double seconds = (double)(target_tick - now) / ctx_sample_rate();
    its.it_value.tv_sec = (time_t)seconds;
    its.it_value.tv_nsec =
        (long)((seconds - (double)its.it_value.tv_sec) * 1e9);
    if (its.it_value.tv_nsec == 0 && its.it_value.tv_sec == 0)
      its.it_value.tv_nsec = 1; // timerfd disarms on {0,0}
    SCHED_DBG("arm_timer: tick=%llu, now=%llu, delay=%.4fs",
              (unsigned long long)target_tick, (unsigned long long)now,
              seconds);
  }
  timerfd_settime(timer_fd, 0, &its, NULL);
#endif
}

void scheduler_wake() {
  if (!scheduler_fds_ready) {
    return;
  }

#ifdef __APPLE__
  char value = 1;
  write(wake_pipe[1], &value, sizeof(value));
#else
  uint64_t value = 1;
  write(wake_fd, &value, sizeof(value));
#endif
}

static bool request_wake_locked(void) {
  if (!scheduler_sleeping || !scheduler_fds_ready) {
    return false;
  }
  scheduler_sleeping = false;
  return true;
}

/* Caller must hold scheduler_mutex. */
static bool push_event_locked(SchedulerEvent event) {
  EventHeap *queue = &scheduler_queue;
  init_heap(queue);
  if (!queue->events) {
    return false;
  }

  if (queue->size >= queue->capacity) {
    size_t next_cap =
        queue->capacity > 0 ? queue->capacity * 2 : INITIAL_CAPACITY;
    SchedulerEvent *events =
        realloc(queue->events, sizeof(SchedulerEvent) * next_cap);
    if (!events) {
      return false;
    }
    queue->events = events;
    queue->capacity = next_cap;
  }

  queue->events[queue->size] = event;
  heapify_up(queue, queue->size);
  queue->size++;
  return request_wake_locked();
}

/* Caller must hold scheduler_mutex. */
static bool push_task_event_locked(SchedulerTask *task,
                                   uint64_t delay_in_samples,
                                   uint64_t target_base,
                                   uint64_t dispatch_base) {
  if (!task || task_is_done(task)) {
    return false;
  }

  uint64_t target_time = target_base + delay_in_samples;
  uint64_t dispatch_time = task_dispatch_tick(target_time, dispatch_base);
  SchedulerEvent event = {.callback = task->callback,
                          .userdata = task->userdata,
                          .task = task,
                          .tick = target_time,
                          .dispatch_tick = dispatch_time,
                          .sequence = next_event_sequence++};
  return push_event_locked(event);
}

static void push_task_event(SchedulerTask *task, uint64_t delay_in_samples,
                            uint64_t target_base, uint64_t dispatch_base) {
  pthread_mutex_lock(&scheduler_mutex);
  bool wake = push_task_event_locked(task, delay_in_samples, target_base,
                                     dispatch_base);
  pthread_mutex_unlock(&scheduler_mutex);
  if (wake) {
    scheduler_wake();
  }
}

void push_event(void (*callback)(void *, uint64_t), void *userdata,
                uint64_t delay_in_samples, uint64_t base_time) {
  uint64_t target_time = base_time + delay_in_samples;
  SchedulerEvent event = {.callback = callback,
                          .userdata = userdata,
                          .task = NULL,
                          .tick = target_time,
                          .dispatch_tick = target_time,
                          .sequence = next_event_sequence++};

  pthread_mutex_lock(&scheduler_mutex);
  bool wake = push_event_locked(event);
  pthread_mutex_unlock(&scheduler_mutex);
  if (wake) {
    scheduler_wake();
  }
}
static _Thread_local uint64_t sched_now = 0;
static _Thread_local uint64_t cur_tick = 0;
static _Thread_local bool in_callback = false;

uint64_t get_tl_tick() {
  // Tick zero is a valid event time, even while the audio thread advances.
  return in_callback ? cur_tick : get_current_sample();
}
uint64_t get_sched_tick() { return sched_now; }

void *get_current_task_token(void) { return current_task; }

void scheduler_init_fds() {
  if (scheduler_fds_ready) {
    return;
  }

#ifdef __APPLE__
  kqueue_fd = kqueue();
  if (kqueue_fd < 0 || pipe(wake_pipe) < 0) {
    return;
  }

  fcntl(wake_pipe[0], F_SETFL, O_NONBLOCK);
  fcntl(wake_pipe[1], F_SETFL, O_NONBLOCK);

  struct kevent event;
  EV_SET(&event, wake_pipe[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
  if (kevent(kqueue_fd, &event, 1, NULL, 0, NULL) < 0) {
    return;
  }

  scheduler_fds_ready = true;
  return;
#else
  timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
  wake_fd = eventfd(0, EFD_NONBLOCK);
  epoll_fd = epoll_create1(0);
  if (timer_fd < 0 || wake_fd < 0 || epoll_fd < 0) {
    return;
  }

  struct epoll_event ev = {.events = EPOLLIN};
  ev.data.fd = timer_fd;
  epoll_ctl(epoll_fd, EPOLL_CTL_ADD, timer_fd, &ev);
  ev.data.fd = wake_fd;
  epoll_ctl(epoll_fd, EPOLL_CTL_ADD, wake_fd, &ev);
  scheduler_fds_ready = true;
#endif
}

// Batch of events to fire outside the lock
#define MAX_BATCH 64
static SchedulerEvent pending_batch[MAX_BATCH];
// Caller must hold scheduler_mutex. Returns count of events collected.
static int collect_due_events(uint64_t current_sample) {
  int count = 0;
  while (scheduler_queue.size > 0 &&
         scheduler_queue.events[0].dispatch_tick <= current_sample &&
         count < MAX_BATCH) {
    pending_batch[count++] = pop_event(&scheduler_queue);
  }
  return count;
}

// Fire collected events. Must be called WITHOUT the mutex held,
// since callbacks may call push_event/schedule_event.
static void fire_events(int count) {
  for (int i = 0; i < count; i++) {
    SchedulerEvent event = pending_batch[i];

    if (event.task && task_is_done(event.task)) {
      continue;
    }

    cur_tick = event.tick;
    in_callback = true;
    if (event.userdata == NULL) {
      current_task = NULL;
      void (*cb)(uint64_t) = (void (*)(uint64_t))event.callback;
      cb(event.tick);
    } else {
      current_task = event.task;
      event.callback(event.userdata, cur_tick);
      current_task = NULL;
    }
  }
  in_callback = false;
  cur_tick = 0;
}

uint64_t get_current_sample() { return atomic_load(&global_sample_position); }

void *scheduler_thread_fn(void *arg) {
#ifndef __APPLE__
  struct sched_param param = {.sched_priority = scheduler_rt_priority};
  int priority_result = pthread_setschedparam(pthread_self(), SCHED_RR, &param);
#endif

#ifdef __APPLE__
  SCHED_DBG("thread started, kqueue_fd=%d wake_fd=%d", kqueue_fd, wake_pipe[0]);
  struct kevent events[2];
  for (;;) {
    sched_now = get_current_sample();
    uint64_t now = sched_now;

    for (;;) {
      pthread_mutex_lock(&scheduler_mutex);
      int count = collect_due_events(now);
      pthread_mutex_unlock(&scheduler_mutex);
      if (count == 0) {
        break;
      }
      fire_events(count);
    }

    struct timespec timeout;
    struct timespec *timeout_ptr = NULL;
    pthread_mutex_lock(&scheduler_mutex);
    bool due_now = scheduler_queue.size > 0 &&
                   scheduler_queue.events[0].dispatch_tick <= now;
    if (!due_now) {
      if (scheduler_queue.size > 0) {
        uint64_t target = scheduler_queue.events[0].dispatch_tick;
        int sample_rate = ctx_sample_rate();
        if (sample_rate <= 0) {
          sample_rate = 48000;
        }
        double seconds =
            target <= now ? 0.0 : (double)(target - now) / sample_rate;
        timeout.tv_sec = (time_t)seconds;
        timeout.tv_nsec = (long)((seconds - (double)timeout.tv_sec) * 1e9);
        if (timeout.tv_sec == 0 && timeout.tv_nsec == 0) {
          timeout.tv_nsec = 1;
        }
        timeout_ptr = &timeout;
      }
      scheduler_sleeping = true;
    }
    pthread_mutex_unlock(&scheduler_mutex);
    if (due_now) {
      continue;
    }

    int nfds = kevent(kqueue_fd, NULL, 0, events, 2, timeout_ptr);

    pthread_mutex_lock(&scheduler_mutex);
    scheduler_sleeping = false;
    pthread_mutex_unlock(&scheduler_mutex);

    if (nfds < 0) {
      perror("[sched] kevent");
      continue;
    }

    for (int i = 0; i < nfds; i++) {
      if (events[i].filter == EVFILT_READ) {
        char buffer[64];
        while (read(wake_pipe[0], buffer, sizeof(buffer)) > 0) {
        }
      }
    }
  }
  return NULL;
#else
  SCHED_DBG("thread started, epoll_fd=%d timer_fd=%d wake_fd=%d", epoll_fd,
            timer_fd, wake_fd);
  struct epoll_event events[2];
  for (;;) {
    sched_now = get_current_sample();
    uint64_t now = sched_now;

    // Drain all due events before sleeping again, including events pushed by
    // callbacks or producers during this drain.
    for (;;) {
      pthread_mutex_lock(&scheduler_mutex);
      SCHED_DBG(
          "processing: now=%llu, heap size=%zu, earliest=%llu",
          (unsigned long long)now, scheduler_queue.size,
          scheduler_queue.size > 0
              ? (unsigned long long)scheduler_queue.events[0].dispatch_tick
              : 0ULL);

      int count = collect_due_events(now);
      pthread_mutex_unlock(&scheduler_mutex);

      if (count == 0) {
        break;
      }

      SCHED_DBG("firing %d events", count);
      fire_events(count);
    }

    // The scheduler thread exclusively owns the timerfd. Re-arm under the
    // lock, then sleep with wake gating so producers only signal when needed.
    pthread_mutex_lock(&scheduler_mutex);
    bool due_now = scheduler_queue.size > 0 &&
                   scheduler_queue.events[0].dispatch_tick <= now;
    if (!due_now) {
      if (scheduler_queue.size > 0) {
        SCHED_DBG("re-arming to next tick=%llu",
                  (unsigned long long)scheduler_queue.events[0].dispatch_tick);
        arm_timer(scheduler_queue.events[0].dispatch_tick);
      } else {
        SCHED_DBG("heap empty, sleeping until next push");
      }
      scheduler_sleeping = true;
    }
    pthread_mutex_unlock(&scheduler_mutex);
    if (due_now) {
      continue;
    }

    int nfds = epoll_wait(epoll_fd, events, 2, -1); // blocks, zero CPU

    pthread_mutex_lock(&scheduler_mutex);
    scheduler_sleeping = false;
    pthread_mutex_unlock(&scheduler_mutex);

    if (nfds < 0) {
      perror("[sched] epoll_wait");
      continue;
    }

    // drain the fds so they don't re-trigger
    for (int i = 0; i < nfds; i++) {
      uint64_t buf;
      read(events[i].data.fd, &buf, sizeof(buf));
      SCHED_DBG("woke: fd=%d (%s)", events[i].data.fd,
                events[i].data.fd == timer_fd ? "timer" : "eventfd");
    }
  }
  return NULL;
#endif
}

void *schedule_event(uint64_t now, double delay_seconds,
                     SchedulerCallback callback, void *userdata) {
  if (userdata == NULL)
    return userdata;
  uint64_t delay_samps = scheduler_seconds_to_samples(delay_seconds);
  SCHED_DBG("schedule_event: now=%llu delay_sec=%.6f sr=%d delay_samps=%llu",
            (unsigned long long)now, delay_seconds, ctx_sample_rate(),
            (unsigned long long)delay_samps);
  push_event(callback, userdata, delay_samps, now);
  return userdata;
}

void *ylc_schedule_current_task_event(uint64_t now, double delay_seconds) {
  if (!current_task) {
    return NULL;
  }

  SchedulerTask *task = current_task;
  pthread_mutex_lock(&scheduler_mutex);
  bool can_schedule =
      !atomic_load(&task->cancelled) && !atomic_load(&task->completed);
  if (!can_schedule) {
    pthread_mutex_unlock(&scheduler_mutex);
    return task;
  }

  /* Prepare future coroutine steps against the scheduler clock.  Using the
     yielded event tick here makes every step in the lookahead immediately
     due and can run an unbounded coroutine chain in one wakeup. */
  uint64_t delay_samps = task_delay_samples(task, delay_seconds);
  bool wake = push_task_event_locked(task, delay_samps, now, get_sched_tick());
  pthread_mutex_unlock(&scheduler_mutex);
  if (wake) {
    scheduler_wake();
  }
  return task;
}

void ylc_complete_current_task(void) {
  if (!current_task) {
    return;
  }

  atomic_store(&current_task->completed, true);
}

void cancel_task(void *handle) {
  if (!handle) {
    return;
  }

  pthread_mutex_lock(&scheduler_mutex);
  SchedulerTask *task = find_task(handle);
  if (task) {
    uint64_t tick = current_task ? get_tl_tick() : get_current_sample();
    cancel_task_recursive(task, tick);
  }
  pthread_mutex_unlock(&scheduler_mutex);
}

static void defer_quant_impl(double quant, double offset,
                             DeferQuantCallback callback) {
  int sr = ctx_sample_rate();
  if (sr <= 0) {
    sr = 48000;
  }

  uint64_t quant_samps = (uint64_t)(quant * (double)sr);
  uint64_t now = get_current_sample();
  if (quant_samps == 0) {
    push_event((SchedulerCallback)callback, NULL, 0, now);
    return;
  }

  uint64_t offset_samps =
      offset > 0.0 ? (uint64_t)(offset * (double)sr) % quant_samps : 0;
  uint64_t target = now - (now % quant_samps) + offset_samps;
  if (target <= now) {
    target += quant_samps;
  }

  // userdata=NULL signals fire_events to cast as DeferQuantCallback
  push_event((SchedulerCallback)callback, NULL, target - now, now);
}

void defer_quant(double quant, DeferQuantCallback callback) {
  defer_quant_impl(quant, 0.0, callback);
}

void defer_quant_offset(double quant, double offset,
                        DeferQuantCallback callback) {
  defer_quant_impl(quant, offset, callback);
}

/* Start a `play_pattern` event chain. `callback` is the per-step
   SchedulerCallback (the MIR-lowered `__ylc_play_pattern_step`); `handle` is
   the coroutine handle passed through as userdata. `quant` selects when the
   first step fires: 0 (or negative) fires immediately; a positive value x
   defers to the next multiple of x seconds of `global_sample_position` (i.e.
   since the scheduler/engine started), exactly like defer_quant. Each step then
   reschedules itself with the wait-time yielded by the coroutine. */
void *ylc_play_pattern_start(double quant, SchedulerCallback callback,
                             void *handle) {
  if (!callback || !handle) {
    return NULL;
  }

  pthread_mutex_lock(&scheduler_mutex);
  SchedulerTask *parent = current_task;
  if (current_task && task_is_done(parent)) {
    pthread_mutex_unlock(&scheduler_mutex);
    return NULL;
  }

  SchedulerTask *task = create_task(callback, handle, parent);
  if (parent && task) {
    task_add_child(parent, task);
  }
  pthread_mutex_unlock(&scheduler_mutex);

  if (!task) {
    return NULL;
  }

  /* A fork created by an early callback inherits its logical event tick.
     Top-level starts still use the live audio clock. */
  uint64_t now = current_task ? get_tl_tick() : get_current_sample();

  double delay_seconds = 0.0;

  if (quant > 0.0) {
    int sr = ctx_sample_rate();
    if (sr == 0) {
      sr = 48000;
    }
    uint64_t quant_samps = (uint64_t)(quant * sr);
    if (quant_samps > 0) {
      uint64_t offset_in_cycle = now % quant_samps;
      uint64_t remainder =
          (offset_in_cycle == 0) ? quant_samps : quant_samps - offset_in_cycle;
      delay_seconds = (double)remainder / (double)sr;
    }
  }

  uint64_t delay_samps = scheduler_seconds_to_samples(delay_seconds);

  push_task_event(task, delay_samps, now, get_sched_tick());
  return task;
}

int scheduler_event_loop() {
  if (scheduler_thread_started) {
    return 0;
  }

  init_heap(&scheduler_queue);
  if (!scheduler_queue.events) {
    return 1;
  }
  scheduler_init_fds();
  if (!scheduler_fds_ready) {
    return 1;
  }

  pthread_t thread;
  if (pthread_create(&thread, NULL, scheduler_thread_fn, NULL) != 0) {
    fprintf(stderr, "Failed to create timer thread\n");
    return 1;
  }
  scheduler_thread_started = true;
  return 0;
}
