#include "mir/mir_extension.h"
#include <stdlib.h>
#include <string.h>

static bool ready(void) { return true; }

static bool pack(const MirSymbol *symbol, MirArena *arena, MirExtPayload *out) {
  return false;
}

static bool unpack(const MirExtPayload *in, MirArena *arena, MirSymbol *symbol) {
  return false;
}

static bool builtin(const MirBuiltinSymbol *symbol) { return false; }

// Test a non-audio provider with an independent compiler resource.
static const char *const *resources(const char *library, size_t *count) {
  static const char *paths[2];
  paths[0] = getenv("YLC_TEST_PLUGIN");
  paths[1] = getenv("YLC_TEST_RESOURCE");
  if (!paths[0] || !paths[1] || strcmp(paths[0], library)) {
    return NULL;
  }
  *count = sizeof(paths) / sizeof(*paths);
  return paths;
}

static const MirExtProvider provider = {
    .name = "cache_test", .version = 1, .ready = ready,
    .pack = pack, .unpack = unpack, .builtin = builtin, .resources = resources};

__attribute__((constructor)) static void register_provider(void) {
  mir_ext_register(&provider);
}
