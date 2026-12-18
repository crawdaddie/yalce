#ifndef YLC_MIR_EXTENSION_H
#define YLC_MIR_EXTENSION_H
#include "mir.h"

// Plugins own their schema; core owns bounded fields and graph references.
typedef struct {
  const char *provider;
  unsigned version;
  size_t word_count;
  uint32_t *words;
  size_t string_count;
  const char **strings;
  size_t function_count;
  MirFunction **functions;
} MirExtPayload;

typedef struct {
  const char *name;
  unsigned version;
  bool (*ready)(void); // Loaded compiler images must still match their files.
  bool (*pack)(const MirSymbol *, MirArena *, MirExtPayload *);
  bool (*unpack)(const MirExtPayload *, MirArena *, MirSymbol *);
  bool (*builtin)(const MirBuiltinSymbol *);
  // Validate the resolved library and return borrowed compiler resource paths.
  const char *const *(*resources)(const char *library, size_t *count);
} MirExtProvider;

const MirExtProvider *mir_ext_at(size_t index);
bool mir_ext_register(const MirExtProvider *provider);
const MirExtProvider *mir_ext_find(const char *name, unsigned version);
bool mir_ext_pack(const MirSymbol *symbol, MirArena *arena, MirExtPayload *out);
const MirExtProvider *mir_ext_builtin(const MirBuiltinSymbol *builtin);
#endif
