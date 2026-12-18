#include "mir_extension.h"
#include <string.h>

enum { EXT_MAX_PROVIDERS = 16 };
static const MirExtProvider *providers[EXT_MAX_PROVIDERS];
static size_t provider_count;

const MirExtProvider *mir_ext_at(size_t index) {
  return index < provider_count ? providers[index] : NULL;
}

bool mir_ext_register(const MirExtProvider *provider) {
  if (!provider || !provider->name || !provider->version || !provider->pack ||
      !provider->unpack || !provider->builtin || !provider->ready) {
    return false;
  }
  for (size_t i = 0; i < provider_count; i++) {
    if (!strcmp(providers[i]->name, provider->name)) {
      return providers[i] == provider;
    }
  }
  if (provider_count == EXT_MAX_PROVIDERS) {
    return false;
  }
  providers[provider_count++] = provider;
  return true;
}

const MirExtProvider *mir_ext_find(const char *name, unsigned version) {
  for (size_t i = 0; name && i < provider_count; i++) {
    if (providers[i]->version == version && !strcmp(providers[i]->name, name) &&
        providers[i]->ready()) {
      return providers[i];
    }
  }
  return NULL;
}

bool mir_ext_pack(const MirSymbol *symbol, MirArena *arena, MirExtPayload *out) {
  for (size_t i = 0; i < provider_count; i++) {
    *out = (MirExtPayload){0};
    if (providers[i]->ready() && providers[i]->pack(symbol, arena, out)) {
      out->provider = providers[i]->name;
      out->version = providers[i]->version;
      return true;
    }
  }
  return false;
}

const MirExtProvider *mir_ext_builtin(const MirBuiltinSymbol *builtin) {
  for (size_t i = 0; builtin && i < provider_count; i++) {
    if (providers[i]->ready() && providers[i]->builtin(builtin)) {
      return providers[i];
    }
  }
  return NULL;
}
