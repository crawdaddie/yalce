#ifndef YLC_EXECUTABLE_H
#define YLC_EXECUTABLE_H
#include <llvm-c/TargetMachine.h>

int emit_executable(LLVMTargetMachineRef target, LLVMModuleRef module,
                    const char *path);
#endif
