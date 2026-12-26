#ifndef _ENGINE_AUDIO_PROFILE_H
#define _ENGINE_AUDIO_PROFILE_H

#include <stdbool.h>

enum { AUDIO_MAX_WORKERS = 32 };

typedef enum {
  PROFILE_CALLBACK,
  PROFILE_RENDER,
  PROFILE_REBUILD,
  PROFILE_WORKER_WAIT,
  PROFILE_READY_WAIT,
  PROFILE_DSP,
  PROFILE_MIX,
  PROFILE_HELPER_DSP,
  PROFILE_HELPER_READY,
  PROFILE_GRAPH,
  PROFILE_CHAIN,
  PROFILE_GRAPH_LOCK,
  PROFILE_HELPER_LOCK,
  PROFILE_FIRST_JOB,
  PROFILE_SPIN,
  PROFILE_SLEEP,
  PROFILE_COMPLETION_GAP,
  PROFILE_METRIC_COUNT
} AudioProfileMetric;

typedef enum { PROFILE_UNDERFLOW_NOTICE, PROFILE_UNDERFLOW_WRITE } AudioUnderrun;

typedef struct {
  double started;
  double last_dsp;
  double budget;
  double helper_capacity;
  double elapsed[PROFILE_METRIC_COUNT];
  unsigned rebuilds;
  unsigned rejected_plans;
  unsigned batches;
  unsigned graphs;
  unsigned chains;
  unsigned jobs;
  unsigned helper_jobs[AUDIO_MAX_WORKERS];
  unsigned sleeps;
  unsigned skipped;
} AudioProfileSample;

void audio_profile_report(void);

#ifdef YLC_AUDIO_PROFILE_BUILD
void audio_profile_init(void);
void audio_profile_worker(int index);
void audio_profile_dispatch(void);
void audio_profile_collect(int workers, double resumed);
void audio_profile_skip(void);
void audio_profile_reject(void);
void audio_profile_begin(AudioProfileSample *sample);
void audio_profile_end(int frames, double seconds_per_frame);
double audio_profile_now(void);
void audio_profile_add(AudioProfileMetric metric, double start);
bool audio_profile_underrun(AudioUnderrun source);
#else
#define audio_profile_init() ((void)0)
#define audio_profile_worker(index) ((void)(index))
#define audio_profile_dispatch() ((void)0)
#define audio_profile_collect(workers, resumed) ((void)(resumed))
#define audio_profile_skip() ((void)0)
#define audio_profile_reject() ((void)0)
#define audio_profile_begin(sample) ((void)(sample))
#define audio_profile_end(frames, spf) ((void)0)
#define audio_profile_now() (0.)
#define audio_profile_add(metric, start) ((void)(start))
#define audio_profile_underrun(source) false
#endif

#endif
