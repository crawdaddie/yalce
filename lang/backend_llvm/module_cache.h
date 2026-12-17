#ifndef YLC_MODULE_CACHE_H
#define YLC_MODULE_CACHE_H
#include <llvm-c/LLJIT.h>
#include <llvm-c/TargetMachine.h>
#include <stdbool.h>
#include "mir/mir.h"
// Fresh standalone session. False requests the unchanged source pipeline.
bool module_cache_run(const char *path, LLVMOrcLLJITRef host,
                       LLVMTargetMachineRef machine, int *result);
// The interactive adapter retains owners and decoded definitions until JIT teardown.
void module_cache_begin(LLVMOrcLLJITRef host, LLVMTargetMachineRef machine);
MirProgram *module_cache_prepare(const char *source, TypeEnv **env,
                                 MirStackFrame *frame);
bool module_cache_lower(MirProgram *program, LLVMModuleRef module,
                        LLVMBuilderRef builder, const char *entry);
void module_cache_end(void);
#endif
