#include "../audio_affinity.c"
#include <assert.h>

#ifdef __linux__
static void *capture_callback(void *arg) {
  (void)arg;
  audio_affinity_capture();
  return NULL;
}
#endif

int main(void) {
#ifdef __linux__
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  CPU_SET(2, &allowed);
  CPU_SET(5, &allowed);

  assert(parse_cpu_map("5,2", 2, &allowed));
  assert(cpus[0] == 5 && cpus[1] == 2);
  assert(!parse_cpu_map("5,5", 2, &allowed));
  assert(!parse_cpu_map("5,3", 2, &allowed));
  assert(!parse_cpu_map("5,", 2, &allowed));
  assert(!parse_cpu_map("5,2,2", 2, &allowed));

  enabled = true;
  control_tid = gettid();
  audio_affinity_capture();
  assert(atomic_load(&callback_tid) == 0);

  pthread_t callback;
  assert(pthread_create(&callback, NULL, capture_callback, NULL) == 0);
  assert(pthread_join(callback, NULL) == 0);
  assert(atomic_load(&callback_tid) != 0);
  assert(atomic_load(&callback_tid) != control_tid);
#endif
}
