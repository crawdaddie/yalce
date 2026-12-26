#ifndef _ENGINE_AUDIO_PROFILE_H
#define _ENGINE_AUDIO_PROFILE_H

#include <stdbool.h>

typedef enum {
  PROFILE_CALLBACK,
  PROFILE_RENDER,
  PROFILE_REBUILD,
  PROFILE_WORKER_WAIT,
  PROFILE_READY_WAIT,
  PROFILE_METRIC_COUNT
} AudioProfileMetric;

typedef enum { PROFILE_UNDERFLOW_NOTICE, PROFILE_UNDERFLOW_WRITE } AudioUnderrun;

typedef struct {
  double started;
  double budget;
  double elapsed[PROFILE_METRIC_COUNT];
  unsigned rebuilds;
  unsigned batches;
} AudioProfileSample;

void audio_profile_init(void);
void audio_profile_begin(AudioProfileSample *sample);
void audio_profile_end(int frames, double seconds_per_frame);
double audio_profile_now(void);
void audio_profile_add(AudioProfileMetric metric, double start);
bool audio_profile_underrun(AudioUnderrun source);
void audio_profile_report(void);

#endif
