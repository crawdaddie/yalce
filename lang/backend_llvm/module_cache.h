#ifndef YLC_MODULE_CACHE_H
#define YLC_MODULE_CACHE_H
#include <llvm-c/LLJIT.h>
#include <llvm-c/TargetMachine.h>
#include <stdbool.h>
#include "mir/mir.h"
// Scripts and interactive submissions retain owners until JIT teardown.
void module_cache_begin(LLVMOrcLLJITRef host, LLVMTargetMachineRef machine);
MirProgram *module_cache_prepare(const Ast *entry, TypeEnv **env,
                                 MirStackFrame *frame);
bool module_cache_lower(MirProgram *program, LLVMModuleRef module,
                        LLVMBuilderRef builder, const char *entry);
void module_cache_end(void);
#endif
