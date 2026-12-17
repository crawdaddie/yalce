#include "module_plugin.h"
#include "module_store.h"
#include "mir/mir_extension.h"
#include <ctype.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char plugin_path[] = "libs/audio_jit/libaudio_jit.so";
static const char engine_path[] = "engine/build/libyalce_synth.so";
static const char bitcode_path[] = "libs/audio_jit/build/osc_kernels.bc";
static const char provider_name[] = "audio_jit";
enum { PLUGIN_CODEC_VERSION = 1 };

static bool word_char(char c) {
  return isalnum((unsigned char)c) || c == '_';
}

char *module_plugin_prepare(const char *path, const char *source) {
  static const char load_word[] = "dlopen";
  const size_t load_size = sizeof(load_word) - 1;
  const char *load = NULL;
  for (const char *p = source; (p = strstr(p, load_word)); p += load_size) {
    if ((p != source && word_char(p[-1])) || word_char(p[load_size])) {
      continue;
    }
    if (load) {
      return NULL;
    }
    load = p;
  }
  if (!load) {
    return strdup("");
  }

  // A declaration opts into compiler-only loading; arbitrary dlopen still falls back.
  static const char declaration[] = "# module-cache-plugin audio_jit v1\n";
  if (strncmp(source, declaration, sizeof(declaration) - 1) || !path) {
    return NULL;
  }
  const char *line = load;
  while (line > source && line[-1] != '\n') {
    line--;
  }
  static const char prefix[] = "let _ = dlopen \"";
  if (strncmp(line, prefix, sizeof(prefix) - 1)) {
    return NULL;
  }
  const char *start = line + sizeof(prefix) - 1;
  const char *end = strchr(start, '"');
  if (!end || strncmp(end, "\";", 2)) {
    return NULL;
  }
  const char *tail = end + 2;
  while (*tail == ' ' || *tail == '\t') {
    tail++;
  }
  if (*tail && *tail != '\n') {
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
  char *expected = realpath(plugin_path, NULL);
  if (!resolved || !expected || strcmp(resolved, expected)) {
    free(resolved);
    free(expected);
    return NULL;
  }
  free(expected);

  // This known plugin's constructor only registers compiler services.
  void *handle = dlopen(resolved, RTLD_NOW | RTLD_GLOBAL);
  free(resolved);
  if (!handle || !mir_ext_find(provider_name, PLUGIN_CODEC_VERSION)) {
    return NULL;
  }
  const char *files[] = {plugin_path, engine_path, bitcode_path};
  return module_store_files(files, sizeof(files) / sizeof(*files));
}
