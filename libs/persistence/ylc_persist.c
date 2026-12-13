#define _POSIX_C_SOURCE 200809L

#include "ylc_persist.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint32_t YLC_PERSIST_MAGIC = 0x594c5042u;
static const uint32_t YLC_PERSIST_VERSION = 1u;
static const size_t YLC_PERSIST_HEADER_SIZE = 24u;
static const uint32_t YLC_BLOB_MAGIC = 0x594c424cu;
static const uint32_t YLC_BLOB_VERSION = 1u;
static const size_t YLC_BLOB_FILE_SIZE = 64u * 1024u * 1024u;
static const size_t YLC_BLOB_DIR_SIZE = 128u;
enum { YLC_BLOB_DIR_COUNT = 256 };
static const size_t YLC_BLOB_DATA_OFFSET = 64u + 128u * 256u;
enum { YLC_BLOB_KEY_SIZE = 96 };

typedef struct __attribute__((packed)) {
  uint32_t magic;
  uint32_t version;
  uint32_t header_size;
  uint32_t chunk_count;
  uint64_t data_end;
  unsigned char reserved[40];
} ylc_blob_header;

typedef struct __attribute__((packed)) {
  char key[YLC_BLOB_KEY_SIZE];
  uint32_t count;
  uint32_t element_size;
  uint32_t byte_size;
  uint32_t reserved;
  uint64_t offset;
} ylc_blob_entry;

typedef struct {
  int fd;
  size_t map_size;
  unsigned char *map;
  uint32_t type;
  uint32_t size;
  uint32_t count;
  int blob;
  uint64_t touched[YLC_BLOB_DIR_COUNT / 64];
} ylc_persist_handle;

static ylc_persist_handle *active_blob;

static ylc_blob_header *blob_header(ylc_persist_handle *handle) {
  return (ylc_blob_header *)handle->map;
}

static ylc_blob_entry *blob_entries(ylc_persist_handle *handle) {
  return (ylc_blob_entry *)(handle->map + sizeof(ylc_blob_header));
}

static ylc_blob_entry *blob_find(ylc_persist_handle *handle, const char *key) {
  ylc_blob_entry *entries = blob_entries(handle);
  for (size_t i = 0; i < YLC_BLOB_DIR_COUNT; i++) {
    if (entries[i].key[0] &&
        strncmp(entries[i].key, key, YLC_BLOB_KEY_SIZE) == 0) {
      return &entries[i];
    }
  }

  return NULL;
}

static ylc_blob_entry *blob_empty(ylc_persist_handle *handle) {
  ylc_blob_entry *entries = blob_entries(handle);
  for (size_t i = 0; i < YLC_BLOB_DIR_COUNT; i++) {
    if (!entries[i].key[0]) {
      return &entries[i];
    }
  }

  return NULL;
}

static void blob_mark(ylc_persist_handle *handle, ylc_blob_entry *entry) {
  size_t index = (size_t)(entry - blob_entries(handle));
  handle->touched[index / 64] |= UINT64_C(1) << (index % 64);
}

static void blob_prune(ylc_persist_handle *handle) {
  ylc_blob_header *header = blob_header(handle);
  ylc_blob_entry *entries = blob_entries(handle);
  for (size_t i = 0; i < YLC_BLOB_DIR_COUNT; i++) {
    if (entries[i].key[0] &&
        !(handle->touched[i / 64] & (UINT64_C(1) << (i % 64)))) {
      memset(&entries[i], 0, sizeof(entries[i]));
      header->chunk_count--;
    }
  }
}

static void put32(unsigned char *dst, uint32_t value) {
  dst[0] = (unsigned char)value;
  dst[1] = (unsigned char)(value >> 8);
  dst[2] = (unsigned char)(value >> 16);
  dst[3] = (unsigned char)(value >> 24);
}

static uint32_t get32(const unsigned char *src) {
  return (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) |
         ((uint32_t)src[3] << 24);
}

static int valid_type(int32_t type) {
  return type >= YLC_PERSIST_BYTES && type <= YLC_PERSIST_ARRAY;
}

static int write_all(int fd, const unsigned char *data, size_t size,
                     off_t offset) {
  while (size > 0) {
    ssize_t written = pwrite(fd, data, size, offset);
    if (written <= 0) {
      return -1;
    }

    data += written;
    size -= (size_t)written;
    offset += written;
  }

  return 0;
}

static int read_header(int fd, unsigned char *header) {
  size_t remaining = YLC_PERSIST_HEADER_SIZE;
  size_t offset = 0;

  while (remaining > 0) {
    ssize_t read_count = pread(fd, header + offset, remaining, (off_t)offset);
    if (read_count <= 0) {
      return -1;
    }

    offset += (size_t)read_count;
    remaining -= (size_t)read_count;
  }

  return 0;
}

static int header_ok(const unsigned char *header, int32_t type, int32_t size) {
  return get32(header) == YLC_PERSIST_MAGIC &&
         get32(header + 4) == YLC_PERSIST_VERSION &&
         get32(header + 8) == (uint32_t)type &&
         get32(header + 12) == (uint32_t)size &&
         get32(header + 16) == YLC_PERSIST_HEADER_SIZE;
}

void *ylc_persist_blob_open(const char *path) {
  if (!path || !path[0]) {
    errno = EINVAL;
    return NULL;
  }

  int fd = open(path, O_RDWR | O_CREAT, 0600);
  if (fd < 0 || flock(fd, LOCK_EX) < 0) {
    if (fd >= 0) {
      close(fd);
    }
    return NULL;
  }

  struct stat info;
  if (fstat(fd, &info) < 0 ||
      (info.st_size != 0 && (size_t)info.st_size != YLC_BLOB_FILE_SIZE)) {
    flock(fd, LOCK_UN);
    close(fd);
    errno = EINVAL;
    return NULL;
  }

  if (ftruncate(fd, (off_t)YLC_BLOB_FILE_SIZE) < 0) {
    flock(fd, LOCK_UN);
    close(fd);
    return NULL;
  }

  unsigned char *map =
      mmap(NULL, YLC_BLOB_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    flock(fd, LOCK_UN);
    close(fd);
    return NULL;
  }

  ylc_persist_handle *handle = calloc(1, sizeof(*handle));
  if (!handle) {
    munmap(map, YLC_BLOB_FILE_SIZE);
    flock(fd, LOCK_UN);
    close(fd);
    return NULL;
  }

  handle->fd = fd;
  handle->map_size = YLC_BLOB_FILE_SIZE;
  handle->map = map;
  handle->blob = 1;

  ylc_blob_header *header = blob_header(handle);
  if (info.st_size == 0) {
    memset(map, 0, YLC_BLOB_DATA_OFFSET);
    header->magic = YLC_BLOB_MAGIC;
    header->version = YLC_BLOB_VERSION;
    header->header_size = (uint32_t)YLC_BLOB_DATA_OFFSET;
    header->data_end = YLC_BLOB_DATA_OFFSET;
    if (msync(map, YLC_BLOB_DATA_OFFSET, MS_SYNC) < 0) {
      ylc_persist_close(handle);
      flock(fd, LOCK_UN);
      return NULL;
    }
  } else if (header->magic != YLC_BLOB_MAGIC ||
             header->version != YLC_BLOB_VERSION ||
             header->header_size != YLC_BLOB_DATA_OFFSET ||
             header->data_end < YLC_BLOB_DATA_OFFSET ||
             header->data_end > YLC_BLOB_FILE_SIZE ||
             header->chunk_count > YLC_BLOB_DIR_COUNT) {
    ylc_persist_close(handle);
    flock(fd, LOCK_UN);
    errno = EINVAL;
    return NULL;
  }

  if (active_blob && active_blob != handle) {
    ylc_persist_close(active_blob);
  }
  active_blob = handle;
  flock(fd, LOCK_UN);
  return handle;
}

YlcPersistArray ylc_persist_blob_array(void *opaque, const char *key,
                                       YlcPersistArray defaults,
                                       int32_t element_size) {
  ylc_persist_handle *handle = opaque;
  if (!handle || !handle->blob || !key || !key[0] ||
      strnlen(key, YLC_BLOB_KEY_SIZE) >= YLC_BLOB_KEY_SIZE ||
      element_size <= 0 || defaults.size < 0 ||
      (size_t)defaults.size > (size_t)UINT32_MAX / (size_t)element_size) {
    errno = EINVAL;
    return (YlcPersistArray){0, 0, NULL};
  }

  if (flock(handle->fd, LOCK_EX) < 0) {
    return (YlcPersistArray){0, 0, NULL};
  }

  ylc_blob_entry *entry = blob_find(handle, key);
  size_t bytes = (size_t)defaults.size * (size_t)element_size;
  if (!entry) {
    entry = blob_empty(handle);
    ylc_blob_header *header = blob_header(handle);
    if (!entry || header->data_end > YLC_BLOB_FILE_SIZE - bytes) {
      flock(handle->fd, LOCK_UN);
      errno = ENOSPC;
      return (YlcPersistArray){0, 0, NULL};
    }

    memset(entry, 0, YLC_BLOB_DIR_SIZE);
    memcpy(entry->key, key, strlen(key));
    entry->count = (uint32_t)defaults.size;
    entry->element_size = (uint32_t)element_size;
    entry->byte_size = (uint32_t)bytes;
    entry->offset = header->data_end;
    if (bytes && !defaults.data) {
      flock(handle->fd, LOCK_UN);
      errno = EINVAL;
      return (YlcPersistArray){0, 0, NULL};
    }
    if (bytes) {
      memcpy(handle->map + entry->offset, defaults.data, bytes);
    }
    header->chunk_count++;
    header->data_end += bytes;
  } else {
    if (entry->element_size != (uint32_t)element_size ||
        entry->offset > YLC_BLOB_FILE_SIZE - entry->byte_size) {
      flock(handle->fd, LOCK_UN);
      errno = EINVAL;
      return (YlcPersistArray){0, 0, NULL};
    }

    if (entry->count != (uint32_t)defaults.size) {
      ylc_blob_header *header = blob_header(handle);
      if (header->data_end > YLC_BLOB_FILE_SIZE - bytes) {
        flock(handle->fd, LOCK_UN);
        errno = ENOSPC;
        return (YlcPersistArray){0, 0, NULL};
      }

      unsigned char *old_data = handle->map + entry->offset;
      unsigned char *new_data = handle->map + header->data_end;
      if (bytes && !defaults.data) {
        flock(handle->fd, LOCK_UN);
        errno = EINVAL;
        return (YlcPersistArray){0, 0, NULL};
      }
      if (bytes) {
        memcpy(new_data, defaults.data, bytes);
        size_t overlap = entry->byte_size < bytes ? entry->byte_size : bytes;
        memcpy(new_data, old_data, overlap);
      }
      entry->offset = header->data_end;
      entry->count = (uint32_t)defaults.size;
      entry->byte_size = (uint32_t)bytes;
      header->data_end += bytes;
    }
  }

  blob_mark(handle, entry);
  YlcPersistArray result = {(int32_t)entry->count, 0,
                            handle->map + entry->offset};
  flock(handle->fd, LOCK_UN);
  return result;
}

YlcPersistArray ylc_persist_active_array(uint64_t key, YlcPersistArray defaults,
                                         int32_t element_size) {
  if (!active_blob) {
    return defaults;
  }

  char name[32];
  int length = snprintf(name, sizeof(name), "A.%" PRIx64, key);
  if (length < 0 || (size_t)length >= sizeof(name)) {
    errno = EOVERFLOW;
    return (YlcPersistArray){0, 0, NULL};
  }

  return ylc_persist_blob_array(active_blob, name, defaults, element_size);
}

YlcPersistArray ylc_persist_active_array_named(_String key,
                                               YlcPersistArray defaults,
                                               int32_t element_size) {
  if (!active_blob) {
    return defaults;
  }
  if (!key.chars || key.size <= 0 || key.offset < 0 ||
      key.size >= YLC_BLOB_KEY_SIZE ||
      memchr(key.chars + key.offset, '\0', (size_t)key.size)) {
    errno = EINVAL;
    return (YlcPersistArray){0, 0, NULL};
  }

  char name[YLC_BLOB_KEY_SIZE];
  memcpy(name, key.chars + key.offset, (size_t)key.size);
  name[key.size] = '\0';

  return ylc_persist_blob_array(active_blob, name, defaults, element_size);
}

void *ylc_persist_open(const char *path, int32_t type, int32_t size) {
  if (!path || !path[0] || !valid_type(type) || size < 0) {
    errno = EINVAL;
    return NULL;
  }

  size_t map_size = YLC_PERSIST_HEADER_SIZE + (size_t)size;
  if (map_size < (size_t)size || map_size > (size_t)LLONG_MAX) {
    errno = EOVERFLOW;
    return NULL;
  }

  int fd = open(path, O_RDWR | O_CREAT, 0600);
  if (fd < 0) {
    return NULL;
  }

  if (flock(fd, LOCK_EX) < 0) {
    close(fd);
    return NULL;
  }

  struct stat info;
  if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode)) {
    flock(fd, LOCK_UN);
    close(fd);
    errno = EINVAL;
    return NULL;
  }

  unsigned char header[YLC_PERSIST_HEADER_SIZE];
  if (info.st_size == 0) {
    memset(header, 0, sizeof(header));
    put32(header, YLC_PERSIST_MAGIC);
    put32(header + 4, YLC_PERSIST_VERSION);
    put32(header + 8, (uint32_t)type);
    put32(header + 12, (uint32_t)size);
    put32(header + 16, (uint32_t)YLC_PERSIST_HEADER_SIZE);
    put32(header + 20, 0);

    if (ftruncate(fd, (off_t)map_size) < 0 ||
        write_all(fd, header, sizeof(header), 0) < 0 || fsync(fd) < 0) {
      flock(fd, LOCK_UN);
      close(fd);
      return NULL;
    }
  } else {
    if (info.st_size != (off_t)map_size || read_header(fd, header) < 0 ||
        !header_ok(header, type, size)) {
      flock(fd, LOCK_UN);
      close(fd);
      errno = EINVAL;
      return NULL;
    }
  }

  unsigned char *map =
      mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    flock(fd, LOCK_UN);
    close(fd);
    return NULL;
  }

  ylc_persist_handle *handle = malloc(sizeof(*handle));
  if (!handle) {
    munmap(map, map_size);
    flock(fd, LOCK_UN);
    close(fd);
    return NULL;
  }

  *handle = (ylc_persist_handle){0};
  handle->fd = fd;
  handle->map_size = map_size;
  handle->map = map;
  handle->type = (uint32_t)type;
  handle->size = (uint32_t)size;
  flock(fd, LOCK_UN);
  return handle;
}

void *ylc_persist_array_open(const char *path, int32_t count,
                             int32_t element_size) {
  if (count < 0 || element_size <= 0 ||
      (size_t)count > (size_t)INT32_MAX / (size_t)element_size) {
    errno = EINVAL;
    return NULL;
  }

  ylc_persist_handle *handle =
      ylc_persist_open(path, YLC_PERSIST_ARRAY, count * element_size);
  if (handle) {
    handle->count = (uint32_t)count;
  }

  return handle;
}

YlcPersistArray ylc_persist_array_data(void *opaque) {
  ylc_persist_handle *handle = opaque;
  if (!handle || handle->type != YLC_PERSIST_ARRAY) {
    return (YlcPersistArray){0, 0, NULL};
  }

  return (YlcPersistArray){(int32_t)handle->count, 0,
                           handle->map + YLC_PERSIST_HEADER_SIZE};
}

void *ylc_persist_data(void *opaque) {
  ylc_persist_handle *handle = opaque;
  return handle ? handle->map + YLC_PERSIST_HEADER_SIZE : NULL;
}

int32_t ylc_persist_size(void *opaque) {
  ylc_persist_handle *handle = opaque;
  return handle ? (int32_t)handle->size : -1;
}

int32_t ylc_persist_type(void *opaque) {
  ylc_persist_handle *handle = opaque;
  return handle ? (int32_t)handle->type : -1;
}

int32_t ylc_persist_flush(void *opaque) {
  ylc_persist_handle *handle = opaque;
  if (!handle || msync(handle->map, handle->map_size, MS_SYNC) < 0 ||
      fsync(handle->fd) < 0) {
    return -1;
  }

  return 0;
}

void save_blob(void) {
  ylc_persist_handle *handle = active_blob;
  if (!handle) {
    return;
  }

  if (flock(handle->fd, LOCK_EX) == 0) {
    blob_prune(handle);
    flock(handle->fd, LOCK_UN);
  }
  ylc_persist_flush(handle);
}

int32_t ylc_persist_close(void *opaque) {
  ylc_persist_handle *handle = opaque;
  if (!handle) {
    return -1;
  }

  int32_t result;
  if (handle->blob && handle == active_blob) {
    save_blob();
    result = 0;
  } else {
    result = ylc_persist_flush(handle);
  }

  if (handle == active_blob) {
    active_blob = NULL;
  }
  munmap(handle->map, handle->map_size);
  close(handle->fd);
  free(handle);
  return result;
}
