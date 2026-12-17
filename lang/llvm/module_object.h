#ifndef YLC_MODULE_OBJECT_H
#define YLC_MODULE_OBJECT_H

#include "module_abi.h"
#include <llvm-c/Error.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/TargetMachine.h>

typedef struct MirObjectTarget MirObjectTarget;
typedef struct MirObject MirObject;

// All settings are explicit; strings are copied. Layout must match the machine.
typedef struct {
  const char *triple;
  const char *cpu;
  const char *features;
  const char *layout;
  const char *pipeline;
  LLVMCodeGenOptLevel codegen;
  LLVMRelocMode relocation;
  LLVMCodeModel code_model;
} MirObjectConfig;

// Fingerprints cover canonical MIR, specialization dependencies and build/ABI.
typedef struct {
  const char *typed_unit;
  const char *dependencies;
  const char *compiler;
  const char *runtime;
  const char *entry;
  MirNativeRole role;
} MirObjectIdentity;

// LLVM errors are caller-owned; every failing constructor leaves *out NULL.
LLVMErrorRef mir_object_target(const MirObjectConfig *config,
                               MirObjectTarget **out);
void mir_object_target_free(MirObjectTarget *target);
const char *mir_object_settings(const MirObjectTarget *target);
LLVMErrorRef mir_object_key(const MirObjectTarget *target,
                            const MirObjectIdentity *identity, char **out);

// Lower in a private context, optimize, verify and emit. MIR remains borrowed.
LLVMErrorRef mir_object_compile(const MirObjectTarget *target, MirNative *native,
                                MirNativeRole role, const char *entry,
                                MirObject **out);
// Emit a clone: the input module and its context remain caller-owned/unmodified.
LLVMErrorRef mir_object_emit(const MirObjectTarget *target, LLVMModuleRef module,
                             MirObject **out);
const void *mir_object_bytes(const MirObject *object, size_t *length);
void mir_object_free(MirObject *object);
// Restore validated object bytes only after the loader verifies its manifest.
LLVMErrorRef mir_object_restore(const MirObjectTarget *target, const void *bytes,
                                size_t length, MirObject **out);

// Resolve a live batch before initialization; failures remove its resources.
LLVMErrorRef mir_object_extend(LLVMOrcLLJITRef jit,
                              const MirObject *const *objects, size_t count,
                              const char *const *roots, size_t root_count);

// Publish only a complete fresh JIT; copy buffers, resolve roots, never initialize.
// A failed batch is discarded. The loader owns initialization and session lifetime.
LLVMErrorRef mir_object_link(const MirObjectTarget *target,
                             const MirObject *const *objects, size_t count,
                             const char *const *roots, size_t root_count,
                             LLVMOrcLLJITRef *out);

#endif
