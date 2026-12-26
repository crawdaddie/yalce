#ifndef _ENGINE_RENDER_WORKERS_H
#define _ENGINE_RENDER_WORKERS_H

#include <stdbool.h>

void render_workers_init(void);
bool render_workers_active(void);
bool render_workers_run(int jobs, void (*perform)(void *, int), void *data);

#endif
