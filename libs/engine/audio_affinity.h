#ifndef _ENGINE_AUDIO_AFFINITY_H
#define _ENGINE_AUDIO_AFFINITY_H

void audio_affinity_init(void);

/* Allowed CPUs after init, or -1 when unknown. */
int audio_affinity_cpu_count(void);

#endif
