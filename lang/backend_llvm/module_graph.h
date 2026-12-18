#ifndef YLC_MODULE_GRAPH_H
#define YLC_MODULE_GRAPH_H
#include "modules.h"

typedef struct ModuleGraph ModuleGraph;
// Snapshot and validate all imports before inference can register plugin effects.
ModuleGraph *module_graph_create(const Ast *entry, const char *settings,
                                 const char **reason);
bool module_graph_valid(const ModuleGraph *graph);
void module_graph_free(ModuleGraph *graph);
size_t module_graph_count(const ModuleGraph *graph);
YLCModule *module_graph_at(const ModuleGraph *graph, size_t index);
const char *module_graph_key(const ModuleGraph *graph, size_t index);
#endif
