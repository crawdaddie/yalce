#include "module_object.h"
#include <llvm-c/Core.h>
#include <llvm-c/Object.h>
#include <llvm-c/Target.h>
#include <llvm-c/Transforms/PassBuilder.h>
#include <llvm/Config/llvm-config.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct MirObjectTarget {
  LLVMTargetMachineRef machine;
  char *triple;
  char *cpu;
  char *features;
  char *layout;
  char *pipeline;
  char *settings;
  LLVMCodeGenOptLevel codegen;
  LLVMRelocMode relocation;
  LLVMCodeModel code_model;
};

struct MirObject {
  LLVMMemoryBufferRef bytes;
  char *settings;
};

static const char OBJECT_ABI[] = "ylc-object-v1/module-abi-v1/mir-codec-v1";

static LLVMErrorRef error_message(char *message) {
  LLVMErrorRef error = LLVMCreateStringError(message ? message : "LLVM failure");
  LLVMDisposeMessage(message);
  return error;
}

// Length prefixes prevent ambiguous keys when fields contain punctuation.
static char *join_fields(const char *const *fields, size_t count) {
  size_t size = 1;
  for (size_t i = 0; i < count; i++) {
    size_t length = strlen(fields[i]);
    const size_t prefix_space = 32;
    if (length > SIZE_MAX - prefix_space ||
        size > SIZE_MAX - length - prefix_space) {
      return NULL;
    }
    size += length + prefix_space;
  }
  char *result = malloc(size);
  if (!result) {
    return NULL;
  }
  char *p = result;
  for (size_t i = 0; i < count; i++) {
    p += sprintf(p, "%zu:%s", strlen(fields[i]), fields[i]);
  }
  return result;
}

void mir_object_target_free(MirObjectTarget *t) {
  if (!t) {
    return;
  }
  if (t->machine) {
    LLVMDisposeTargetMachine(t->machine);
  }
  free(t->triple);
  free(t->cpu);
  free(t->features);
  free(t->layout);
  free(t->pipeline);
  free(t->settings);
  free(t);
}

LLVMErrorRef mir_object_target(const MirObjectConfig *c, MirObjectTarget **out) {
  if (!out) {
    return LLVMCreateStringError("missing target output");
  }
  *out = NULL;
  if (!c || !c->triple || !*c->triple || !c->cpu || !c->features ||
      !c->layout || !*c->layout || !c->pipeline || !*c->pipeline ||
      c->codegen < LLVMCodeGenLevelNone ||
      c->codegen > LLVMCodeGenLevelAggressive ||
      c->relocation < LLVMRelocDefault || c->relocation > LLVMRelocROPI_RWPI ||
      c->code_model < LLVMCodeModelDefault || c->code_model > LLVMCodeModelLarge) {
    return LLVMCreateStringError("invalid object target configuration");
  }
  if (LLVMInitializeNativeTarget() || LLVMInitializeNativeAsmPrinter()) {
    return LLVMCreateStringError("native target unavailable");
  }
  LLVMTargetRef target;
  char *message = NULL;
  if (LLVMGetTargetFromTriple(c->triple, &target, &message)) {
    return error_message(message);
  }
  MirObjectTarget *t = calloc(1, sizeof(*t));
  if (!t) {
    return LLVMCreateStringError("object target allocation failed");
  }
  t->machine = LLVMCreateTargetMachine(target, c->triple, c->cpu, c->features,
      c->codegen, c->relocation, c->code_model);
  if (!t->machine) {
    mir_object_target_free(t);
    return LLVMCreateStringError("target machine creation failed");
  }
  LLVMTargetDataRef data = LLVMCreateTargetDataLayout(t->machine);
  char *layout = LLVMCopyStringRepOfTargetData(data);
  int mismatch = strcmp(layout, c->layout);
  LLVMDisposeMessage(layout);
  LLVMDisposeTargetData(data);
  if (mismatch) {
    mir_object_target_free(t);
    return LLVMCreateStringError("target data layout mismatch");
  }
  t->triple = strdup(c->triple);
  t->cpu = strdup(c->cpu);
  t->features = strdup(c->features);
  t->layout = strdup(c->layout);
  t->pipeline = strdup(c->pipeline);
  t->codegen = c->codegen;
  t->relocation = c->relocation;
  t->code_model = c->code_model;
  char options[64];
  snprintf(options, sizeof(options), "%u/%u/%u", c->codegen, c->relocation,
           c->code_model);
  const char *fields[] = {OBJECT_ABI, LLVM_VERSION_STRING, c->triple, c->cpu,
      c->features, c->layout, c->pipeline, options};
  t->settings = join_fields(fields, sizeof(fields) / sizeof(*fields));
  if (!t->triple || !t->cpu || !t->features || !t->layout || !t->pipeline ||
      !t->settings) {
    mir_object_target_free(t);
    return LLVMCreateStringError("target settings allocation failed");
  }
  *out = t;
  return LLVMErrorSuccess;
}

const char *mir_object_settings(const MirObjectTarget *t) {
  return t ? t->settings : NULL;
}

LLVMErrorRef mir_object_key(const MirObjectTarget *t, const MirObjectIdentity *id,
                            char **out) {
  if (!out) {
    return LLVMCreateStringError("missing key output");
  }
  *out = NULL;
  if (!t || !id || !id->typed_unit || !*id->typed_unit || !id->dependencies ||
      !id->compiler || !*id->compiler || !id->runtime || !*id->runtime ||
      !id->entry || !*id->entry ||
      (id->role != MIR_NATIVE_OWNER && id->role != MIR_NATIVE_IMPORT)) {
    return LLVMCreateStringError("incomplete object identity");
  }
  const char *fields[] = {t->settings, id->typed_unit, id->dependencies,
      id->compiler, id->runtime, id->entry,
      id->role == MIR_NATIVE_OWNER ? "owner" : "import"};
  *out = join_fields(fields, sizeof(fields) / sizeof(*fields));
  return *out ? LLVMErrorSuccess : LLVMCreateStringError("key allocation failed");
}

void mir_object_free(MirObject *object) {
  if (!object) {
    return;
  }
  if (object->bytes) {
    LLVMDisposeMemoryBuffer(object->bytes);
  }
  free(object->settings);
  free(object);
}

const void *mir_object_bytes(const MirObject *object, size_t *length) {
  if (length) {
    *length = object ? LLVMGetBufferSize(object->bytes) : 0;
  }
  return object ? LLVMGetBufferStart(object->bytes) : NULL;
}

static LLVMErrorRef emit_module(const MirObjectTarget *t, LLVMModuleRef module,
                                MirObject **out) {
  LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
  LLVMErrorRef error = LLVMRunPasses(module, t->pipeline, t->machine, options);
  LLVMDisposePassBuilderOptions(options);
  if (error) {
    return error;
  }
  MirObject *object = calloc(1, sizeof(*object));
  if (!object) {
    return LLVMCreateStringError("object allocation failed");
  }
  object->settings = strdup(t->settings);
  if (!object->settings) {
    mir_object_free(object);
    return LLVMCreateStringError("object settings allocation failed");
  }
  char *message = NULL;
  if (LLVMTargetMachineEmitToMemoryBuffer(t->machine, module, LLVMObjectFile,
                                         &message, &object->bytes)) {
    mir_object_free(object);
    return error_message(message);
  }
  LLVMDisposeMessage(message);
  *out = object;
  return LLVMErrorSuccess;
}

LLVMErrorRef mir_object_emit(const MirObjectTarget *t, LLVMModuleRef module,
                             MirObject **out) {
  if (!out) {
    return LLVMCreateStringError("missing object output");
  }
  *out = NULL;
  if (!t || !module) {
    return LLVMCreateStringError("missing target or module");
  }
  const char *triple = LLVMGetTarget(module);
  const char *layout = LLVMGetDataLayoutStr(module);
  if ((*triple && strcmp(triple, t->triple)) ||
      (*layout && strcmp(layout, t->layout))) {
    return LLVMCreateStringError("module target mismatch");
  }
  LLVMModuleRef copy = LLVMCloneModule(module);
  LLVMSetTarget(copy, t->triple);
  LLVMSetDataLayout(copy, t->layout);
  LLVMErrorRef error = emit_module(t, copy, out);
  LLVMDisposeModule(copy);
  return error;
}

LLVMErrorRef mir_object_compile(const MirObjectTarget *t, MirNative *native,
                                MirNativeRole role, const char *entry,
                                MirObject **out) {
  if (!out) {
    return LLVMCreateStringError("missing object output");
  }
  *out = NULL;
  if (!t || !native || !entry || !*entry) {
    return LLVMCreateStringError("missing target, native unit or entry");
  }
  // Give lowering the final layout: aggregate sizes must match code generation.
  LLVMContextRef context = LLVMContextCreate();
  LLVMModuleRef module = LLVMModuleCreateWithNameInContext(entry, context);
  LLVMBuilderRef builder = LLVMCreateBuilderInContext(context);
  LLVMSetTarget(module, t->triple);
  LLVMSetDataLayout(module, t->layout);
  MirUnitStatus status = mir_native_lower(native, role, module, builder, entry);
  LLVMErrorRef error = LLVMErrorSuccess;
  if (status != MIR_UNIT_OK) {
    char message[64];
    const char *reason = status == MIR_UNIT_UNSUPPORTED ? "unsupported" :
        status == MIR_UNIT_NO_MEMORY ? "allocation failed" : "invalid";
    snprintf(message, sizeof(message), "native partition lowering failed: %s", reason);
    error = LLVMCreateStringError(message);
  } else {
    error = emit_module(t, module, out);
  }
  LLVMDisposeBuilder(builder);
  LLVMDisposeModule(module);
  LLVMContextDispose(context);
  return error;
}

LLVMErrorRef mir_object_link(const MirObjectTarget *t,
                             const MirObject *const *objects, size_t count,
                             const char *const *roots, size_t root_count,
                             LLVMOrcLLJITRef *out) {
  if (!out) {
    return LLVMCreateStringError("missing JIT output");
  }
  *out = NULL;
  if (!t || !objects || !count || !roots || !root_count) {
    return LLVMCreateStringError("empty object batch or roots");
  }
  for (size_t i = 0; i < count; i++) {
    if (!objects[i] || strcmp(t->settings, objects[i]->settings)) {
      return LLVMCreateStringError("object target settings mismatch");
    }
  }
  for (size_t i = 0; i < root_count; i++) {
    if (!roots[i] || !*roots[i]) {
      return LLVMCreateStringError("empty object root");
    }
  }
  char *host = LLVMGetDefaultTargetTriple();
  int mismatch = strcmp(host, t->triple);
  LLVMDisposeMessage(host);
  if (mismatch) {
    return LLVMCreateStringError("JIT requires the host target triple");
  }
  // Recreate the configured machine: ORC consumes it, emission retains its own.
  LLVMTargetRef target = LLVMGetTargetMachineTarget(t->machine);
  LLVMTargetMachineRef machine = LLVMCreateTargetMachine(target, t->triple,
      t->cpu, t->features, t->codegen, t->relocation, t->code_model);
  if (!machine) {
    return LLVMCreateStringError("JIT target machine creation failed");
  }
  LLVMOrcJITTargetMachineBuilderRef tm =
      LLVMOrcJITTargetMachineBuilderCreateFromTargetMachine(machine);
  LLVMOrcLLJITBuilderRef builder = LLVMOrcCreateLLJITBuilder();
  LLVMOrcLLJITBuilderSetJITTargetMachineBuilder(builder, tm);
  LLVMOrcLLJITRef jit = NULL;
  LLVMErrorRef error = LLVMOrcCreateLLJIT(&jit, builder);
  if (error) {
    return error;
  }
  if (strcmp(LLVMOrcLLJITGetTripleString(jit), t->triple) ||
      strcmp(LLVMOrcLLJITGetDataLayoutStr(jit), t->layout)) {
    error = LLVMCreateStringError("JIT target mismatch");
    goto fail;
  }
  LLVMOrcJITDylibRef dylib = LLVMOrcLLJITGetMainJITDylib(jit);
  LLVMOrcDefinitionGeneratorRef generator;
  error = LLVMOrcCreateDynamicLibrarySearchGeneratorForProcess(&generator,
      LLVMOrcLLJITGetGlobalPrefix(jit), NULL, NULL);
  if (error) {
    goto fail;
  }
  LLVMOrcJITDylibAddGenerator(dylib, generator);
  for (size_t i = 0; i < count; i++) {
    LLVMMemoryBufferRef bytes = objects[i]->bytes;
    LLVMMemoryBufferRef copy = LLVMCreateMemoryBufferWithMemoryRangeCopy(
        LLVMGetBufferStart(bytes), LLVMGetBufferSize(bytes), "module-object");
    error = LLVMOrcLLJITAddObjectFile(jit, dylib, copy);
    if (error) {
      goto fail;
    }
  }
  // Materialize the requested entries only after every dependency is submitted.
  for (size_t i = 0; i < root_count; i++) {
    LLVMOrcExecutorAddress address;
    error = LLVMOrcLLJITLookup(jit, &address, roots[i]);
    if (error) {
      goto fail;
    }
  }
  *out = jit;
  return LLVMErrorSuccess;

fail:
  // The unpublished namespace owns all transferred buffers, including failures.
  LLVMErrorRef cleanup = LLVMOrcDisposeLLJIT(jit);
  if (cleanup) {
    char *primary = LLVMGetErrorMessage(error);
    char *secondary = LLVMGetErrorMessage(cleanup);
    const char *fields[] = {primary, secondary};
    char *combined = join_fields(fields, 2);
    error = LLVMCreateStringError(combined ? combined : primary);
    free(combined);
    LLVMDisposeErrorMessage(primary);
    LLVMDisposeErrorMessage(secondary);
  }
  return error;
}

LLVMErrorRef mir_object_restore(const MirObjectTarget *t, const void *bytes,
                                size_t length, MirObject **out) {
  if (!out) {
    return LLVMCreateStringError("missing object output");
  }
  *out = NULL;
  if (!t || !bytes || !length) {
    return LLVMCreateStringError("missing object bytes");
  }
  MirObject *object = calloc(1, sizeof(*object));
  if (!object) {
    return LLVMCreateStringError("object allocation failed");
  }
  object->settings = strdup(t->settings);
  object->bytes = LLVMCreateMemoryBufferWithMemoryRangeCopy(bytes, length,
                                                            "module-object");
  char *message = NULL;
  LLVMBinaryRef binary = LLVMCreateBinary(object->bytes, NULL, &message);
  if (!binary) {
    mir_object_free(object);
    return error_message(message);
  }
  LLVMBinaryType kind = LLVMBinaryGetType(binary);
  LLVMDisposeBinary(binary);
  if (!object->settings || kind < LLVMBinaryTypeCOFF ||
      kind > LLVMBinaryTypeMachO64B) {
    mir_object_free(object);
    return LLVMCreateStringError("unsupported native object format");
  }
  *out = object;
  return LLVMErrorSuccess;
}

LLVMErrorRef mir_object_extend(LLVMOrcLLJITRef jit,
                              const MirObject *const *objects, size_t count,
                              const char *const *roots, size_t root_count) {
  LLVMOrcResourceTrackerRef tracker = LLVMOrcJITDylibCreateResourceTracker(
      LLVMOrcLLJITGetMainJITDylib(jit));
  LLVMErrorRef error = LLVMErrorSuccess;
  for (size_t i = 0; !error && i < count; i++) {
    LLVMMemoryBufferRef bytes = objects[i]->bytes;
    LLVMMemoryBufferRef copy = LLVMCreateMemoryBufferWithMemoryRangeCopy(
        LLVMGetBufferStart(bytes), LLVMGetBufferSize(bytes), "module-object");
    error = LLVMOrcLLJITAddObjectFileWithRT(jit, tracker, copy);
  }
  for (size_t i = 0; !error && i < root_count; i++) {
    LLVMOrcExecutorAddress address;
    error = LLVMOrcLLJITLookup(jit, &address, roots[i]);
  }
  if (error) {
    LLVMErrorRef cleanup = LLVMOrcResourceTrackerRemove(tracker);
    if (cleanup) {
      LLVMConsumeError(cleanup);
    }
  }
  LLVMOrcReleaseResourceTracker(tracker);
  return error;
}
