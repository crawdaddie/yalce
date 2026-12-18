#ifndef YLC_MIR_CORE_H
#define YLC_MIR_CORE_H

// Semantic tags identify generated adapters without relying on symbol names.
typedef enum {
  MIR_CORO_OP_NONE,
  MIR_CORO_OP_ITER_LIST,
  MIR_CORO_OP_ITER_ARRAY,
  MIR_CORO_OP_ITER_ARRAY_LOOP,
  MIR_CORO_OP_MAP,
  MIR_CORO_OP_MAP_OPT,
  MIR_CORO_OP_LOOP,
  MIR_CORO_OP_REPEAT,
  MIR_CORO_OP_ZIP,
} MirCoroOp;

struct MirProgram;
void mir_register_core_builtins(struct MirProgram *program);
const char *mir_symbol_library(const char *name);

#endif
