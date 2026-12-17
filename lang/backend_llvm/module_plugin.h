#ifndef YLC_MODULE_PLUGIN_H
#define YLC_MODULE_PLUGIN_H
// Only explicitly declared, known compiler plugins may bypass source loading.
// Returned dependency fingerprint is malloc-owned; NULL means unsupported.
char *module_plugin_prepare(const char *path, const char *source);
#endif
