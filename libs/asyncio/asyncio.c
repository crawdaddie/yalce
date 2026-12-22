#include "asyncio_mir.h"

#include "backend_llvm/lib_registry.h"
#include "mir/mir_extension.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { ASYNC_EXT_VERSION = 1 };

static YlcAsyncLoweringHooks lowering_hooks;

void ylc_async_set_lowering_hooks(const YlcAsyncLoweringHooks *hooks) {
  lowering_hooks = hooks ? *hooks : (YlcAsyncLoweringHooks){0};
}

MirValueId ylc_async_lower_async(MirBuilder *builder, Ast *app, MirCtx *ctx,
                                 MirBuiltinSymbol *symbol) {
  if (lowering_hooks.async) {
    return lowering_hooks.async(builder, app, ctx, symbol);
  }

  fprintf(stderr, "asyncio: @Async MIR lowering is not installed\n");
  return MIR_NO_VALUE;
}

MirValueId ylc_async_lower_await(MirBuilder *builder, Ast *app, MirCtx *ctx,
                                 MirBuiltinSymbol *symbol) {
  if (lowering_hooks.await) {
    return lowering_hooks.await(builder, app, ctx, symbol);
  }

  fprintf(stderr, "asyncio: await MIR lowering is not installed\n");
  return MIR_NO_VALUE;
}

static void register_symbol(const char *name, MirBuiltinHandler handler) {
  TypeEnv entry = {.name = name};
  mir_register_builtin(ylc_mir_program, &entry, handler,
                       MIR_BUILTIN_SYMBOL_EXTENSION, NULL, 0, MIR_RESULT_NONE);
}

void ylc_async_register_current_program(void) {
  if (!ylc_mir_program || !ylc_mir_ctx) {
    return;
  }

  register_symbol("Async", ylc_async_lower_async);
  register_symbol("await", ylc_async_lower_await);
}

static void ylc_async_register_program(MirProgram *program, MirCtx *ctx) {
  MirProgram *saved_program = ylc_mir_program;
  MirCtx *saved_ctx = ylc_mir_ctx;

  ylc_mir_program = program;
  ylc_mir_ctx = ctx;
  ylc_async_register_current_program();

  ylc_mir_program = saved_program;
  ylc_mir_ctx = saved_ctx;
}

static bool async_cache_pack(const MirSymbol *symbol, MirArena *arena,
                             MirExtPayload *out) {
  (void)symbol;
  (void)arena;
  (void)out;
  return false;
}

static bool async_cache_unpack(const MirExtPayload *in, MirArena *arena,
                               MirSymbol *symbol) {
  (void)in;
  (void)arena;
  (void)symbol;
  return false;
}

static bool async_cache_builtin(const MirBuiltinSymbol *symbol) {
  if (!symbol || symbol->kind != MIR_BUILTIN_SYMBOL_EXTENSION || symbol->data) {
    return false;
  }
  return symbol->handler == ylc_async_lower_async ||
         symbol->handler == ylc_async_lower_await;
}

typedef struct {
  char *path;
  struct stat loaded;
} AsyncCacheImage;

static AsyncCacheImage async_cache_image;

static bool async_cache_ready(void) {
  AsyncCacheImage *image = &async_cache_image;
  struct stat current;
  if (!image->path || stat(image->path, &current) ||
      current.st_dev != image->loaded.st_dev ||
      current.st_ino != image->loaded.st_ino ||
      current.st_size != image->loaded.st_size ||
      current.st_ctime != image->loaded.st_ctime) {
    return false;
  }
#ifdef __APPLE__
  if (current.st_ctimespec.tv_nsec != image->loaded.st_ctimespec.tv_nsec) {
    return false;
  }
#else
  if (current.st_ctim.tv_nsec != image->loaded.st_ctim.tv_nsec) {
    return false;
  }
#endif
  return true;
}

static void async_cache_record(void) {
  Dl_info info;
  if (!dladdr((const void *)ylc_async_lower_async, &info) || !info.dli_fname) {
    return;
  }
  async_cache_image.path = realpath(info.dli_fname, NULL);
  if (async_cache_image.path) {
    stat(async_cache_image.path, &async_cache_image.loaded);
  }
}

// The plugin binary affects generated MIR for Async and await.
static const char *const *async_cache_resources(const char *library,
                                                size_t *count) {
  static const char *paths[1];
  if (!async_cache_image.path || strcmp(library, async_cache_image.path)) {
    return NULL;
  }
  paths[0] = async_cache_image.path;
  *count = sizeof(paths) / sizeof(*paths);
  return paths;
}

static const MirExtProvider async_cache_provider = {
    .name = "asyncio",
    .version = ASYNC_EXT_VERSION,
    .ready = async_cache_ready,
    .pack = async_cache_pack,
    .unpack = async_cache_unpack,
    .builtin = async_cache_builtin,
    .resources = async_cache_resources};

__attribute__((constructor)) static void ylc_async_init(void) {
  async_cache_record();
  mir_ext_register(&async_cache_provider);
  ylc_register_mir_program_init(ylc_async_register_program);
  ylc_async_register_current_program();
}
