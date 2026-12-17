#pragma once
#include "config.h"
#include <llvm-c/LLJIT.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CacheEntry CacheEntry;

LLVMOrcExecutorAddress jit_cache_probe(LLVMOrcLLJITRef jit,
                                       LLVMModuleRef module, const char *entry,
                                       CacheEntry **pending);
void jit_cache_finish(LLVMOrcLLJITRef jit, CacheEntry *pending,
                      LLVMErrorRef err);

#ifdef __cplusplus
}
#endif
