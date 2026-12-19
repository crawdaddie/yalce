#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "input.h"
#include "lib_registry.h"
#include "module_plugin.h"
#include "module_store.h"
#include "mir/mir_extension.h"
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool word_char(char c) {
  return isalnum((unsigned char)c) || c == '_';
}

// Read the provider identity without embedding any plugin's schema in core.
static char *plugin_declaration(const char *source, unsigned *version) {
  static const char prefix[] = "# module-cache-plugin ";
  if (strncmp(source, prefix, sizeof(prefix) - 1)) {
    return NULL;
  }
  const char *name = source + sizeof(prefix) - 1;
  const char *end = name;
  while (word_char(*end)) {
    end++;
  }
  if (end == name || strncmp(end, " v", 2) ||
      !isdigit((unsigned char)end[2])) {
    return NULL;
  }
  errno = 0;
  char *tail;
  unsigned long value = strtoul(end + 2, &tail, 10);
  if (errno || !value || value > UINT_MAX || *tail != '\n') {
    return NULL;
  }
  *version = value;
  return strndup(name, end - name);
}

static const char *skip_blanks(const char *p) {
  return p + strspn(p, " \t");
}

// Fingerprint resources contributed by providers registered from `first` on.
// Earlier registrations are already covered by module_plugin_keys().
static char *plugin_fingerprint(const char *library, size_t first) {
  char *fingerprint = strdup("");
  for (size_t i = first; fingerprint; i++) {
    const MirExtProvider *provider = mir_ext_at(i);
    if (!provider) {
      return fingerprint;
    }
    size_t count = 0;
    const char *const *files = provider->ready() && provider->resources
        ? provider->resources(library, &count) : NULL;
    char *key = files && count ? module_store_files(files, count) : NULL;
    if (!key) {
      free(fingerprint);
      return NULL;
    }
    char *next = NULL;
    if (asprintf(&next, "%s%s", fingerprint, key) < 0) {
      next = NULL;
    }
    free(key);
    free(fingerprint);
    fingerprint = next;
  }
  return fingerprint;
}

char *module_plugin_prepare(const char *path, const char *source,
                            const char *load) {
  if (!load) {
    return strdup("");
  }

  // A declaration opts into compiler-only loading; arbitrary dlopen still falls back.
  if (!path) {
    return NULL;
  }
  const char *line = load;
  while (line > source && line[-1] != '\n') {
    line--;
  }
  line = skip_blanks(line);
  const size_t let_size = strlen("let");
  if (strncmp(line, "let", let_size) || !isblank((unsigned char)line[let_size])) {
    return NULL;
  }
  line = skip_blanks(line + let_size);
  if (*line != '_') {
    return NULL;
  }
  line = skip_blanks(line + 1);
  if (*line != '=' || skip_blanks(line + 1) != load) {
    return NULL;
  }

  const char *start = skip_blanks(load + strlen("dlopen"));
  if (*start++ != '"') {
    return NULL;
  }
  const char *end = strpbrk(start, "\"\\\n");
  if (!end || *end != '"') {
    return NULL;
  }
  const char *tail = skip_blanks(end + 1);
  if (*tail != ';') {
    return NULL;
  }
  tail = skip_blanks(tail + 1);
  if (*tail && *tail != '\n' && *tail != '#') {
    return NULL;
  }
  char *library = strndup(start, end - start);
  char *candidate = NULL;
  if (library && library[0] == '.') {
    char *directory = strdup(path);
    char *slash = directory ? strrchr(directory, '/') : NULL;
    if (slash) {
      *slash = 0;
      asprintf(&candidate, "%s/%s", directory, library);
    }
    free(directory);
  } else if (library) {
    candidate = strdup(library);
  }
  free(library);
  char *resolved = candidate ? realpath(candidate, NULL) : NULL;
  free(candidate);
  if (!resolved) {
    return NULL;
  }

  unsigned version;
  char *name = plugin_declaration(source, &version);
  if (!name) {
    // Plain runtime library. Constructors may still register providers, so
    // load eagerly and fingerprint what this load contributed.
    size_t known = 0;
    while (mir_ext_at(known)) {
      known++;
    }
    void *handle = dlopen(resolved, RTLD_LAZY | RTLD_GLOBAL);
    if (!handle) {
      free(resolved);
      return NULL;
    }
    char *fingerprint = plugin_fingerprint(resolved, known);
    free(resolved);
    return fingerprint;
  }
  // Declared plugins opt into constructor loading before module inference.
  void *handle = dlopen(resolved, RTLD_NOW | RTLD_GLOBAL);
  const MirExtProvider *provider = handle ? mir_ext_find(name, version) : NULL;
  free(name);
  size_t count = 0;
  const char *const *files = provider && provider->resources
      ? provider->resources(resolved, &count) : NULL;
  char *fingerprint = files && count ? module_store_files(files, count) : NULL;
  free(resolved);
  return fingerprint;
}

// Owners may use symbols and MIR hooks from leading entry loads. Never hoist
// loads across other statements or out of conditional expressions.
bool module_entry_load(const Ast *entry) {
  if (entry->tag != AST_BODY) {
    return true;
  }
  for (AstList *item = entry->data.AST_BODY.stmts; item; item = item->next) {
    Ast *app = item->ast;
    if (app->tag == AST_LET && !app->data.AST_LET.in_expr) {
      app = app->data.AST_LET.expr;
    }
    if (!app || app->tag != AST_APPLICATION || app->data.AST_APPLICATION.len != 1) {
      break;
    }
    Ast *fn = app->data.AST_APPLICATION.function;
    Ast *arg = app->data.AST_APPLICATION.args;
    if (fn->tag != AST_IDENTIFIER || strcmp(fn->data.AST_IDENTIFIER.value, "dlopen") ||
        arg->tag != AST_STRING) {
      break;
    }

    const char *path = arg->data.AST_STRING.value;
    if (!app->loc_info || !app->loc_info->src_file || !strchr(path, '/')) {
      return false;
    }
    char *dir = get_dirname(app->loc_info->src_file);
    if (!dir) {
      return false;
    }
    char *file = *path == '/' ? strdup(path) : resolve_relative_path(dir, path);
    free(dir);

    ylc_runtime_load_fn = NULL;
    void *handle = file ? dlopen(file, RTLD_GLOBAL | RTLD_LAZY) : NULL;
    free(file);
    if (!handle) {
      return false;
    }
    if (ylc_runtime_load_fn) {
      ylc_runtime_load_fn();
      ylc_runtime_load_fn = NULL;
    }
  }
  return true;
}

// Include compiler resources from entry loads and prior REPL submissions.
char *module_plugin_keys(void) {
  char *keys = strdup("");
  for (size_t i = 0; keys; i++) {
    const MirExtProvider *provider = mir_ext_at(i);
    if (!provider) {
      break;
    }
    Dl_info info;
    char *path = dladdr(provider, &info) ? realpath(info.dli_fname, NULL) : NULL;
    size_t count = 0;
    const char *const *files = path && provider->ready() && provider->resources
        ? provider->resources(path, &count) : NULL;
    char *key = files && count ? module_store_files(files, count) : NULL;
    free(path);
    char *next = NULL;
    if (key && asprintf(&next, "%s%s", keys, key) < 0) {
      next = NULL;
    }
    free(key);
    free(keys);
    keys = next;
  }
  return keys;
}
