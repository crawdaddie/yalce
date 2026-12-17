#ifndef YLC_MODULE_STORE_H
#define YLC_MODULE_STORE_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
// Storage owns paths, fingerprints and atomic paired publication.
char *module_store_key(const char *path, const char *source,
                        const char *settings);
char *module_store_files(const char *const *paths, size_t count);
int module_store_read(const char *key, unsigned char **mir, size_t *mir_size,
                      unsigned char **object, size_t *object_size);
void module_store_discard(const char *key);
typedef enum { MODULE_STORE_FAILED, MODULE_STORE_STORED, MODULE_STORE_RETAINED } ModuleStoreWrite;
ModuleStoreWrite module_store_write(const char *key, const void *mir, size_t mir_size,
                       const void *object, size_t object_size);
#ifdef __cplusplus
}
#endif
#endif
