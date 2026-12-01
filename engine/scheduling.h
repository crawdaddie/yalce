#ifndef _ENGINE_SCHEDULING_H
#define _ENGINE_SCHEDULING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

enum { SCHEDULER_LOOKAHEAD_SUBBLOCKS = 32 };
typedef void (*SchedulerCallback)(void *, uint64_t);
typedef void (*DeferQuantCallback)(uint64_t);

typedef void (*CoroutineSchedulerCallback)(void);

int scheduler_event_loop();

void *schedule_event(uint64_t now, double delay_seconds,
                     SchedulerCallback callback, void *userdata);
void *ylc_schedule_current_task_event(uint64_t now, double delay_seconds);
void ylc_complete_current_task(void);
void cancel_task(void *handle);
void mute_task(void *handle);
void unmute_task(void *handle);
bool task_is_muted(void *handle);

int get_tl_frame_offset();
extern atomic_ullong global_sample_position;

uint64_t get_current_sample();
uint64_t get_tl_tick();
uint64_t get_sched_tick();
void *get_current_task_token(void);

void defer_quant(double quant, DeferQuantCallback callback);
void defer_quant_offset(double quant, double offset,
                        DeferQuantCallback callback);

void *ylc_play_pattern_start(double quant, SchedulerCallback callback,
                             void *handle);
#endif
