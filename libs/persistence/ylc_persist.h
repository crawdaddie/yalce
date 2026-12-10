#ifndef YLC_PERSIST_H
#define YLC_PERSIST_H

#include <stdint.h>

enum ylc_persist_type {
  YLC_PERSIST_BYTES = 1,
  YLC_PERSIST_I32 = 2,
  YLC_PERSIST_F64 = 3,
  YLC_PERSIST_BLOB = 4,
  YLC_PERSIST_ARRAY = 5
};

typedef struct {
  int32_t size;
  int32_t offset;
  void *data;
} YlcPersistArray;

void *ylc_persist_blob_open(const char *path);
YlcPersistArray ylc_persist_blob_array(void *blob, const char *key,
                                       YlcPersistArray defaults,
                                       int32_t element_size);

void *ylc_persist_open(const char *path, int32_t type, int32_t size);
void *ylc_persist_array_open(const char *path, int32_t count,
                             int32_t element_size);
YlcPersistArray ylc_persist_array_data(void *handle);
void *ylc_persist_data(void *handle);
int32_t ylc_persist_size(void *handle);
int32_t ylc_persist_type(void *handle);
int32_t ylc_persist_flush(void *handle);
int32_t ylc_persist_close(void *handle);

int32_t save_blob(void *handle);

#endif
