#ifndef YLC_MIR_INSPECT_H
#define YLC_MIR_INSPECT_H

#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum { MIR_INSPECT_SUMMARY, MIR_INSPECT_VERBOSE } MirInspectMode;

// Decode and print metadata only; never lower, link or initialize the module.
int mir_inspect_data(const unsigned char *bytes, size_t length,
                     MirInspectMode mode);

#ifdef __cplusplus
}
#endif
#endif
