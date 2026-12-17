#include "module_graph.h"
#include "module_store.h"
#include "module_plugin.h"
#include "input.h"
#include "config.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum { GRAPH_MAX_MODULES = 256, GRAPH_KEY_SIZE = 64 };
typedef enum { GRAPH_VISITING, GRAPH_READY } GraphState;
typedef struct {
  YLCModule *module;
  char *source;
  char *key;
  char *plugin;
  GraphState state;
} GraphNode;
struct ModuleGraph {
  GraphNode nodes[GRAPH_MAX_MODULES];
  GraphNode *order[GRAPH_MAX_MODULES];
  size_t count;
  size_t ordered;
  const char *settings;
};

static bool word_char(char c) {
  return isalnum((unsigned char)c) || c == '_';
}

static bool plugin_source(const char *source) {
  const char *word = "dlopen";
  size_t size = strlen(word);
  for (const char *p = source; (p = strstr(p, word)); p += size) {
    if ((p == source || !word_char(p[-1])) && !word_char(p[size])) {
      return true;
    }
  }
  return false;
}

static GraphNode *visit_module(ModuleGraph *graph, YLCModule *module);

// Only lexical file imports are accepted; ambiguous/local module opens bypass.
static bool scan_imports(ModuleGraph *graph, const char *path, const char *source,
                          char **dependencies) {

  size_t used = 0;
  char *keys = calloc(GRAPH_MAX_MODULES + 1, GRAPH_KEY_SIZE + 1);
  if (!keys) {
    return false;
  }
  ParsingContext saved = pctx;
  char *directory = strdup(path);
  char *slash = strrchr(directory, '/');
  if (slash) {
    *slash = 0;
  } else {
    strcpy(directory, ".");
  }
  pctx.import_current_dir = directory;
  bool valid = true;
  const char *p = source;
  while (*p && valid) {
    if (*p == '#') {
      while (*p && *p != '\n') {
        p++;
      }
      continue;
    }
    if (*p == '"' || *p == '`' || *p == '\'') {
      char quote = *p++;
      while (*p && *p != quote) {
        // Interpolations may contain code. Ambiguous import text must bypass.
        if ((!strncmp(p, "import", 6) && !word_char(p[6])) ||
            (!strncmp(p, "open", 4) && !word_char(p[4]))) {
          valid = false;
          break;
        }
        if (*p == '\\' && p[1]) {
          p++;
        }
        p++;
      }
      if (!valid || !*p) {
        valid = false;
        break;
      }
      p++;
      continue;
    }
    if (!word_char(*p)) {
      p++;
      continue;
    }
    const char *start = p;
    while (word_char(*p)) {
      p++;
    }
    size_t size = p - start;
    if (!((size == 6 && !memcmp(start, "import", size)) ||
          (size == 4 && !memcmp(start, "open", size)))) {
      continue;
    }
    while (isspace((unsigned char)*p)) {
      p++;
    }
    start = p;
    while (word_char(*p) || *p == '/' || *p == '.') {
      p++;
    }
    if (p == start || used == GRAPH_MAX_MODULES) {
      valid = false;
      break;
    }
    char *name = strndup(start, p - start);
    Ast *import = ast_import_stmt((ObjString){.chars = name, .length = p - start}, false);
    const char *resolved = import ? import->data.AST_IMPORT.fully_qualified_name : NULL;
    YLCModule *mod = resolved ? get_module(resolved) : NULL;
    GraphNode *child = mod ? visit_module(graph, mod) : NULL;
    if (!child) {
      valid = false;
      break;
    }
    if (child->key) {
      memcpy(keys + used++ * (GRAPH_KEY_SIZE + 1), child->key, GRAPH_KEY_SIZE + 1);
    }
  }
  pctx = saved;
  free(directory);
  if (!valid) {
    free(keys);
    return false;
  }
  // Fixed-width child revisions make the transitive identity unambiguous.
  for (size_t i = 0; i < used; i++) {
    memmove(keys + i * GRAPH_KEY_SIZE, keys + i * (GRAPH_KEY_SIZE + 1), GRAPH_KEY_SIZE);
  }
  keys[used * GRAPH_KEY_SIZE] = 0;
  *dependencies = keys;
  return true;
}

static GraphNode *visit_module(ModuleGraph *graph, YLCModule *module) {
  for (size_t i = 0; i < graph->count; i++) {
    GraphNode *node = &graph->nodes[i];
    if (node->module == module) {
      return node->state == GRAPH_READY ? node : NULL;
    }
  }
  if (graph->count == GRAPH_MAX_MODULES) {
    return NULL;
  }
  GraphNode *node = &graph->nodes[graph->count++];
  node->module = module;
  node->source = read_script(module->path);
  if (!node->source) {
    return NULL;
  }
  module->source = node->source;
  node->plugin = module_plugin_prepare(module->path, node->source);
  if (!node->plugin) {
    if (ylc_config.debug_cache) {
      fprintf(stderr, "module-cache bypass %s: undeclared or unsupported plugin load\n",
              module->path);
    }
    return NULL;
  }
  char *deps = NULL;
  if (!scan_imports(graph, module->path, node->source, &deps)) {
    return NULL;
  }
  free(deps);
  node->state = GRAPH_READY;
  graph->order[graph->ordered++] = node;
  return node;
}

ModuleGraph *module_graph_create(const char *source, const char *settings) {
  if (!source || plugin_source(source) || !ht_length(&module_registry)) {
    return NULL;
  }
  ModuleGraph *graph = calloc(1, sizeof(*graph));
  if (!graph) {
    return NULL;
  }
  graph->settings = settings;
  YLCModule *roots[GRAPH_MAX_MODULES];
  size_t count = 0;
  hti it = ht_iterator(&module_registry);
  while (ht_next(&it)) {
    if (count == GRAPH_MAX_MODULES) {
      module_graph_free(graph);
      return NULL;
    }
    roots[count++] = it.value;
  }
  for (size_t i = 0; i < count; i++) {
    if (!visit_module(graph, roots[i])) {
      module_graph_free(graph);
      return NULL;
    }
  }
  // Bitcode can feed sibling owners; conservatively key the complete graph.
  char plugins[GRAPH_MAX_MODULES * GRAPH_KEY_SIZE + 1] = {0};
  size_t plugin_size = 0;
  for (size_t i = 0; i < graph->ordered; i++) {
    const char *plugin = graph->order[i]->plugin;
    size_t size = strlen(plugin);
    if (!size) {
      continue;
    }
    bool present = false;
    for (size_t j = 0; j < plugin_size; j += GRAPH_KEY_SIZE) {
      present |= !memcmp(plugins + j, plugin, GRAPH_KEY_SIZE);
    }
    if (!present) {
      memcpy(plugins + plugin_size, plugin, size);
      plugin_size += size;
    }
  }
  // Bootstrap every declared plugin before any loaded-image fingerprint is taken.
  for (size_t i = 0; i < graph->ordered; i++) {
    GraphNode *node = graph->order[i];
    char *deps = NULL;
    if (!scan_imports(graph, node->module->path, node->source, &deps)) {
      module_graph_free(graph);
      return NULL;
    }
    char *key_settings = NULL;
    asprintf(&key_settings, "%s/graph=%s/plugin=%s", settings, deps, plugins);
    free(deps);
    node->key = key_settings ? module_store_key(node->module->path,
                                                node->source, key_settings) : NULL;
    free(key_settings);
    if (!node->key) {
      module_graph_free(graph);
      return NULL;
    }
  }
  return graph;
}

void module_graph_free(ModuleGraph *graph) {
  if (!graph) {
    return;
  }
  for (size_t i = 0; i < graph->count; i++) {
    GraphNode *node = &graph->nodes[i];
    node->module->source = NULL;
    free(node->source);
    free(node->key);
    free(node->plugin);
  }
  free(graph);
}

size_t module_graph_count(const ModuleGraph *graph) {
  return graph ? graph->ordered : 0;
}

YLCModule *module_graph_at(const ModuleGraph *graph, size_t index) {
  return graph && index < graph->ordered ? graph->order[index]->module : NULL;
}

const char *module_graph_key(const ModuleGraph *graph, size_t index) {
  return graph && index < graph->ordered ? graph->order[index]->key : NULL;
}

// Compilation rereads bitcode; reject resource changes before publishing objects.
bool module_graph_valid(const ModuleGraph *graph) {
  if (!graph) {
    return false;
  }
  for (size_t i = 0; i < graph->count; i++) {
    const GraphNode *node = &graph->nodes[i];
    if (!node->plugin || !*node->plugin) {
      continue;
    }
    char *current = module_plugin_prepare(node->module->path, node->source);
    bool matches = current && !strcmp(current, node->plugin);
    free(current);
    if (!matches) {
      if (ylc_config.debug_cache) {
        fprintf(stderr, "module-cache bypass %s: plugin resources changed during compilation\n",
                node->module->path);
      }
      return false;
    }
  }
  return true;
}
