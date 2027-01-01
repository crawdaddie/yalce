#include <assert.h>
#include "../audio_profile.c"

static double now;

double audio_clock_now(void) { return now; }

int main(void) {
  atomic_store(&enabled, true);
  AudioProfileSample sample = {0};
  audio_profile_begin(&sample);
  now = 1.;
  double start = audio_profile_now();
  now = 2.;
  audio_profile_add(PROFILE_WORKER_WAIT, start);
  now = 3.;
  audio_profile_end(2, 0.25);

  assert(atomic_load(&published) == 1);
  assert(samples[0].budget == 0.5);
  assert(samples[0].elapsed[PROFILE_CALLBACK] == 3.);
  assert(samples[0].elapsed[PROFILE_WORKER_WAIT] == 1.);
  assert(samples[0].batches == 1);
  assert(audio_profile_now() == 0.);
  assert(audio_profile_underrun(PROFILE_UNDERFLOW_NOTICE));
  assert(audio_profile_underrun(PROFILE_UNDERFLOW_WRITE));
  assert(atomic_load(&underflow_notices) == 1);
  assert(atomic_load(&underflow_writes) == 1);

  // The latest finisher can be a helper or the callback itself.
  audio_profile_begin(&sample);
  audio_profile_dispatch();
  now = 5.;
  audio_profile_add(PROFILE_DSP, 4.);
  helpers[0].sample = (AudioProfileSample){.jobs = 1, .last_dsp = 7.};
  helpers[1].sample = (AudioProfileSample){.jobs = 1, .last_dsp = 6.};
  now = 8.;
  audio_profile_collect(2, now);
  assert(sample.elapsed[PROFILE_COMPLETION_GAP] == 1.);

  audio_profile_dispatch();
  now = 11.;
  audio_profile_add(PROFILE_DSP, 9.);
  helpers[1].sample = (AudioProfileSample){.jobs = 1, .last_dsp = 10.};
  now = 13.;
  audio_profile_collect(2, now);
  assert(sample.elapsed[PROFILE_COMPLETION_GAP] == 2.);

  // A dispatch without timed jobs must not reuse a previous timestamp.
  audio_profile_dispatch();
  now = 17.;
  audio_profile_collect(2, now);
  assert(sample.elapsed[PROFILE_COMPLETION_GAP] == 2.);
  audio_profile_end(1, 1.);

  const double sorted[] = {1., 2., 3., 4.};
  assert(percentile(sorted, 4, 500) == 2.);
  assert(percentile(sorted, 4, 999) == 4.);

  atomic_store(&published, SAMPLE_LIMIT);
  audio_profile_begin(&sample);
  audio_profile_end(1, 0.25);
  assert(atomic_load(&published) == SAMPLE_LIMIT);
  assert(atomic_load(&dropped) == 1);
}
