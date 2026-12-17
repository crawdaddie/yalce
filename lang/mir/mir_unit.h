#ifndef YLC_MIR_UNIT_H
#define YLC_MIR_UNIT_H

#include "mir.h"
#include "mir_extension.h"

typedef enum {
  MIR_UNIT_OK,
  MIR_UNIT_INVALID,
  MIR_UNIT_UNSUPPORTED,
  MIR_UNIT_NO_MEMORY,
} MirUnitStatus;

typedef enum {
  MIR_UNIT_NONE,
  MIR_UNIT_FUNCTION,
  MIR_UNIT_GLOBAL,
  MIR_UNIT_EXTERN,
  MIR_UNIT_BUILTIN,
  MIR_UNIT_TYPE,
  MIR_UNIT_MODULE,
  MIR_UNIT_EXTENSION,
} MirUnitRefKind;

// Functions use module-local indices; globals and native symbols use names.
typedef struct {
  MirUnitRefKind kind;
  const char *module;
  const char *name;
  unsigned index;
} MirUnitRef;

typedef struct {
  unsigned id;
  MirUnitRef definition;
  MirUnitRef template_ref;
  // Borrowed codec input, never a field to serialize.
  const MirFunction *source;
} MirUnitFunction;

typedef struct {
  const char *name;
  MirUnitRef target;
  const char *scope; // NULL is the file namespace; otherwise a local namespace path.
  // Borrowed type graphs preserve quantified variables and predicates.
  const Type *type;
  const TypeEnv *scheme;
  MirExtPayload extension;
} MirUnitExport;

typedef struct {
  const char *name;
  const Type *type;
} MirUnitGlobal;

typedef struct MirUnit MirUnit;

typedef struct {
  const char *identity;
  unsigned initializer;
  size_t operator_count;
  const char **operators;
  size_t function_count;
  const MirUnitFunction *functions;
  size_t export_count;
  const MirUnitExport *exports;
  size_t global_count;
  const MirUnitGlobal *globals;
  size_t dependency_count;
  const MirUnitRef *dependencies;
} MirUnitView;

// The program and its type arenas must remain alive and unchanged until free.
// This is an extraction view for a codec, not a detached graph or disk format.
MirUnitStatus mir_unit_build(const MirProgram *program, MirModuleId module,
                             const char *root_identity, MirUnit **out);
MirUnitStatus mir_unit_set_operators(MirUnit *unit, const char *const *names, size_t count);
const MirUnitView *mir_unit_view(const MirUnit *unit);
// Resolve closure implementation IDs in the source graph, including imports.
const MirFunction *mir_unit_function(const MirUnit *unit, MirFunctionId id);
void mir_unit_free(MirUnit *unit);
MirUnitStatus mir_unit_fn_ref(const MirUnit *unit, const MirFunction *fn,
                              MirUnitRef *out);
MirUnitStatus mir_unit_global_ref(const MirUnit *unit, const MirOp *op,
                                  MirUnitRef *out);

#endif
