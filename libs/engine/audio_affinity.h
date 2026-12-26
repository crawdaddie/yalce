#ifndef _ENGINE_AUDIO_AFFINITY_H
#define _ENGINE_AUDIO_AFFINITY_H

#include <pthread.h>

void audio_affinity_init(int workers);
void audio_affinity_pin_worker(pthread_t thread, int worker);
void audio_affinity_capture(void);
void audio_affinity_pin_callback(void);

#endif
