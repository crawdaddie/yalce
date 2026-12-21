#ifndef YLC_SF_BUFFER_H
#define YLC_SF_BUFFER_H

#include "../../lang/ylc_datatypes.h"
#include <stdbool.h>

/* Borrowed immutable metadata; the registry owns its storage. */
typedef struct {
  const double *data;
  int frames;
  int channels;
  int samplerate;
} SfBufferView;

// SfBuffer starts with its immutable view so kernels need no registry call.
static inline const SfBufferView *sf_buffer_view(const void *buffer) {
  return (const SfBufferView *)buffer;
}

void *sf_ref_load(_String path);
void *sf_ref_load_sel(_String path, double start, double end);
bool sf_ref_valid(void *buffer);
const SfBufferView *sf_ref_view(void *buffer);

#endif
