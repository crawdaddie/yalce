#ifndef _ENGINE_AUDIO_ROUTING_H
#define _ENGINE_AUDIO_ROUTING_H

#include "common.h"
#include <soundio/soundio.h>

extern int num_hardware_outputs;
extern int output_channels[8];

void validate_in_layout(struct SoundIoDevice *device,
                        struct SoundIoChannelLayout *in_layout);

void validate_out_layout(struct SoundIoDevice *out_device,
                         struct SoundIoChannelLayout *_out_layout);

void print_routing_setup(struct SoundIoOutStream *outstream);
#endif
