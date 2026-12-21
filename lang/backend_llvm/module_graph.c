#include "module_graph.h"
#include "module_store.h"
#include "module_plugin.h"
#include "input.h"
#include "config.h"
#include "mir/mir_extension.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum { GRAPH_MAX_MODULES = 256, GRAPH_KEY_SIZE = 64 };
typedef enum { GRAPH_VISITING, GRAPH_READY } GraphState;
typedef struct GraphNode {
  YLCModule *module;
  struct GraphNode **children;
  size_t child_count;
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
  char *plugin_keys;
  size_t plugin_count;
};

static bool word_char(char c) {
  return isalnum((unsigned char)c) || c == '_';
}

static GraphNode *visit_module(ModuleGraph *graph, YLCModule *module);

static bool scan_dependencies(ModuleGraph *graph, GraphNode *node) {
  YLCModule *imports[GRAPH_MAX_MODULES];
  size_t count = 0;
  const char *load = NULL;
  const char *path = node->module->path;
  ParsingContext saved = pctx;
  char *directory = strdup(path);
  if (!directory) {
    return false;
  }
  char *slash = strrchr(directory, '/');
  if (slash) {
    *slash = 0;
  } else {
    strcpy(directory, ".");
  }
  pctx.import_current_dir = directory;
  bool valid = true;
  const char *p = node->source;
  // Backtick text can contain code. Fall back for dependencies inside it.
  bool interpolation = false;
  while (*p && valid) {
    if (*p == '#') {
      while (*p && *p != '\n') {
        p++;
      }
      continue;
    }
    if (*p == '"' || *p == '`' || *p == '\'' || (interpolation && *p == '}')) {
      char quote = *p++;
      if (quote == '}') {
        interpolation = false;
        quote = '`';
      }
      while (*p && *p != quote && !(quote == '`' && *p == '{')) {
        if (*p == '\\' && p[1]) {
          p++;
        }
        p++;
      }
      if (!*p) {
        valid = false;
        break;
      }
      if (*p == '{') {
        interpolation = true;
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
    if (size == strlen("dlopen") && !memcmp(start, "dlopen", size)) {
      if (load || interpolation) {
        valid = false;
        break;
      }
      load = start;
      continue;
    }
    if (!((size == strlen("import") && !memcmp(start, "import", size)) ||
          (size == strlen("open") && !memcmp(start, "open", size)))) {
      continue;
    }
    while (isspace((unsigned char)*p)) {
      p++;
    }
    start = p;
    while (word_char(*p) || *p == '/' || *p == '.') {
      p++;
    }
    if (interpolation || p == start || count == GRAPH_MAX_MODULES) {
      valid = false;
      break;
    }
    char *name = strndup(start, p - start);
    if (!name) {
      valid = false;
      break;
    }
    Ast *import = ast_import_stmt((ObjString){.chars = name, .length = p - start}, false);
    const char *resolved = import ? import->data.AST_IMPORT.fully_qualified_name : NULL;
    YLCModule *mod = resolved ? get_module(resolved) : NULL;
    if (!mod) {
      valid = false;
      break;
    }
    imports[count++] = mod;
  }
  pctx = saved;
  free(directory);
  if (!valid || interpolation) {
    return false;
  }

  node->plugin = module_plugin_prepare(path, node->source, load);
  if (!node->plugin) {
    if (ylc_config.debug_cache) {
      fprintf(stderr, "module-cache bypass %s: unsupported plugin load\n",
              path);
    }
    return false;
  }
  if (!count) {
    return true;
  }
  node->children = calloc(count, sizeof(*node->children));
  if (!node->children) {
    return false;
  }
  for (size_t i = 0; i < count; i++) {
    node->children[i] = visit_module(graph, imports[i]);
    if (!node->children[i]) {
      return false;
    }
  }
  node->child_count = count;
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
  if (!scan_dependencies(graph, node)) {
    return NULL;
  }
  node->state = GRAPH_READY;
  graph->order[graph->ordered++] = node;
  return node;
}

ModuleGraph *module_graph_create(const Ast *entry, const char *settings,
                                 const char **reason) {
  if (!entry || !ht_length(&module_registry)) {
    return NULL;
  }
  ModuleGraph *graph = calloc(1, sizeof(*graph));
  if (!graph) {
    return NULL;
  }
  if (!module_entry_load(entry)) {
    *reason = "unsupported or failed entry library load";
    module_graph_free(graph);
    return NULL;
  }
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
  // Compiler hooks can contribute bitcode to any owner.
  graph->plugin_keys = module_plugin_keys();
  if (!graph->plugin_keys) {
    *reason = "unavailable compiler plugin resources";
    module_graph_free(graph);
    return NULL;
  }
  for (graph->plugin_count = 0; mir_ext_at(graph->plugin_count);
       graph->plugin_count++) {
  }
  // Each declared library must match a registered provider's resources.
  for (size_t i = 0; i < graph->ordered; i++) {
    GraphNode *node = graph->order[i];
    if (*node->plugin && !strstr(graph->plugin_keys, node->plugin)) {
      *reason = "declared plugin resource mismatch";
      module_graph_free(graph);
      return NULL;
    }
    // Postorder guarantees every child revision is available.
    char deps[GRAPH_MAX_MODULES * GRAPH_KEY_SIZE + 1];
    for (size_t j = 0; j < node->child_count; j++) {
      memcpy(deps + j * GRAPH_KEY_SIZE, node->children[j]->key, GRAPH_KEY_SIZE);
    }
    deps[node->child_count * GRAPH_KEY_SIZE] = 0;
    char *key_settings = NULL;
    asprintf(&key_settings, "%s/graph=%s/plugin=%s", settings, deps,
             graph->plugin_keys);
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
    free(node->children);
    free(node->source);
    free(node->key);
    free(node->plugin);
  }
  free(graph->plugin_keys);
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
  // Runtime dlopens may register providers after the graph built; those are
  // not part of it. Known providers must still fingerprint identically.
  char *current = plugin_keys_until(graph->plugin_count);
  bool matches = current && !strcmp(current, graph->plugin_keys);
  free(current);
  return matches;
}
