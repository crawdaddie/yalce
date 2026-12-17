#ifndef YLC_MODULE_ABI_H
#define YLC_MODULE_ABI_H

#include "../mir/mir_codec.h"
#include <llvm-c/Types.h>

typedef struct MirNative MirNative;
typedef struct MirNativeSession MirNativeSession;

typedef enum { MIR_NATIVE_OWNER, MIR_NATIVE_IMPORT } MirNativeRole;

// Revision must identify the complete typed artifact and native ABI settings.
// The decoded graph remains borrowed until free. Import lowering needs $top;
// owner lowering synthesizes a void wrapper and runs MIR passes when absent.
MirUnitStatus mir_native_create(MirDecoded *decoded, const char *revision,
                                 MirNative **out);
void mir_native_free(MirNative *native);
// Bind a caller program seeded with this decoded unit; both remain borrowed.
MirUnitStatus mir_native_bind(MirNative *native, MirProgram *program);
// Borrow revision mappings for all dependency units during lowering.
MirUnitStatus mir_native_graph(MirNative *native, MirNative *const *units,
                                size_t count);
const char *mir_native_symbol(const MirNative *native, MirUnitRef ref);
MirUnitStatus mir_native_lower(MirNative *native, MirNativeRole role,
                               LLVMModuleRef module, LLVMBuilderRef builder,
                               const char *entry);

// One registry per JIT lifetime; calls are serialized by its owner. Code and
// storage must outlive the session and every escaped function/closure reference.
MirNativeSession *mir_native_session(void);
void mir_native_session_free(MirNativeSession *session);
MirUnitStatus mir_native_register(MirNativeSession *session, const char *key,
                                  void (*initializer)(void),
                                  const char *const *dependencies, size_t count);
MirUnitStatus mir_native_init(MirNativeSession *session, const char *key);

#endif
