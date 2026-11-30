#ifndef YLC_OVERBRIDGE_H
#define YLC_OVERBRIDGE_H

#include <stdbool.h>

// Control-thread call: starts silent capture and waits for calibration.
void *ob_open(const char *name);
void *ob_channel(void *device, int channel);
void *ob_stereo(void *device, int first);
int ob_channels(void *device);
void ob_list_channels(void *device);
double ob_level(void *device, int channel);
int ob_status(void *device);
int ob_wait(void *device);
int ob_calibrate(void *device, int destination, int channel, int first,
                 int layout, double note);
int ob_latency_samples(void *device);
void ob_close(void *device);

#endif
