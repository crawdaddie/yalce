#ifndef YLC_MODULE_PLUGIN_H
#define YLC_MODULE_PLUGIN_H
#include "parse.h"
bool module_entry_load(const Ast *entry);
char *module_plugin_keys(void);
// Keys for the first `limit` registered providers only.
char *plugin_keys_until(size_t limit);
// Compiler plugins are libraries named *.ylc-plugin.so. All top-level dlopens
// resolve and eagerly load here so cached modules have their extern
// libraries resident before materialization. Returned fingerprint is
// malloc-owned; NULL means unsupported.
char *module_plugin_prepare(const char *path, const char *source,
                            const char *load);
#endif
