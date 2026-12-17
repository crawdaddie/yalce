#pragma once
#include "config.h"
#include <llvm-c/LLJIT.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CacheEntry CacheEntry;
typedef enum { CACHE_SCRIPT, CACHE_SUBMISSION } CacheUnit;

LLVMOrcExecutorAddress jit_cache_probe(LLVMOrcLLJITRef jit,
                                       LLVMModuleRef module, const char *entry,
                                       CacheUnit unit, CacheEntry **pending);
void jit_cache_finish(LLVMOrcLLJITRef jit, CacheEntry *pending,
                      LLVMErrorRef err);

#ifdef __cplusplus
}
#endif
