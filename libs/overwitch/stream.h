#ifndef OVERBRIDGE_STREAM_H
#define OVERBRIDGE_STREAM_H

#include <stdint.h>

typedef struct ObStream ObStream;

typedef enum {
  OB_CLOSED,
  OB_TUNING,
  OB_RUNNING,
  OB_RETUNING,
  OB_FAILED
} ObStatus;

int ob_stream_list(void);
ObStream *ob_stream_open(const char *name, int sample_rate, int frames);
int ob_stream_channels(ObStream *stream);
const char *ob_stream_name(ObStream *stream);
const char *ob_stream_channel_name(ObStream *stream, int channel);
int ob_stream_read(ObStream *stream, uint64_t time, float *samples);
ObStatus ob_stream_status(ObStream *stream);
ObStatus ob_stream_wait(ObStream *stream);
void ob_stream_close(ObStream *stream);
void ob_stream_free(ObStream *stream);

#endif
