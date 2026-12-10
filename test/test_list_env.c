#include "../libs/audio_jit/osc_kernels.c"

#include <assert.h>
#include <math.h>
#include <stdio.h>

const SfBufferView *sf_ref_view(void *buffer) {
  (void)buffer;
  return NULL;
}

static void check_snapshot(void) {
  ListEnvNode tail = {{1.0, 1.0, 0.0}, NULL};
  ListEnvNode head = {{0.0, 0.0, 0.0}, &tail};
  ListEnvState state = {0};

  assert(ylc_audio_list_env_kernel(&state, 0.25, &head, 1.0, 1.0) == 0.0);
  tail.data.value = 0.0;
  assert(fabs(ylc_audio_list_env_kernel(&state, 0.25, &head, 1.0, 1.0) -
              0.25) < 1e-12);
  assert(fabs(ylc_audio_list_env_kernel(&state, 0.25, &head, 1.0, 1.0) -
              0.5) < 1e-12);
}

static void check_resume(void) {
  ListEnvNode end = {{2.0, 0.0, 0.0}, NULL};
  ListEnvNode middle = {{1.0, 1.0, 0.0}, &end};
  ListEnvNode start = {{0.0, 0.0, 0.0}, &middle};

  ListEnvState state = {0};
  assert(fabs(ylc_audio_list_env_kernel(&state, 0.5, &start, 1.0, 1.0) - 0.0) < 1e-12);
  assert(fabs(ylc_audio_list_env_kernel(&state, 0.5, &start, 1.0, 1.0) - 0.5) < 1e-12);
  assert(fabs(ylc_audio_list_env_kernel(&state, 0.5, &start, 1.0, 1.0) - 1.0) < 1e-12);
  assert(fabs(ylc_audio_list_env_kernel(&state, 0.5, &start, 1.0, 1.0) - 0.5) < 1e-12);
  assert(fabs(ylc_audio_list_env_kernel(&state, 0.5, &start, 1.0, 1.0) - 0.0) < 1e-12);
}

int main(void) {
  check_snapshot();
  check_resume();
  puts("list_env: passed");
  return 0;
}
