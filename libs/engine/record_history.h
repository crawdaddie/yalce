#ifndef ENGINE_RECORD_HISTORY_H
#define ENGINE_RECORD_HISTORY_H

#include "../../lang/ylc_datatypes.h"
#include <stdbool.h>

bool record_history_on(void);
bool record_history_off(void);
bool record_history_save(void);
bool record_history_wait(void);
_String record_history_path(void);
void record_history_write(const double *samples, int frames, double volume);

#endif
