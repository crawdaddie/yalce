#ifndef YLC_MODULE_PLUGIN_H
#define YLC_MODULE_PLUGIN_H
#include "parse.h"
bool module_entry_load(const Ast *entry);
char *module_plugin_keys(void);
// Only explicitly declared, known compiler plugins may bypass source loading.
// Returned dependency fingerprint is malloc-owned; NULL means unsupported.
char *module_plugin_prepare(const char *path, const char *source,
                            const char *load);
#endif
