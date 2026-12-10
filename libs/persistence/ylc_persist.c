#define _POSIX_C_SOURCE 200809L

#include "ylc_persist.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint32_t YLC_PERSIST_MAGIC = 0x594c5042u;
static const uint32_t YLC_PERSIST_VERSION = 1u;
static const size_t YLC_PERSIST_HEADER_SIZE = 20u;

typedef struct {
  int fd;
  size_t map_size;
  unsigned char *map;
  uint32_t type;
  uint32_t size;
} ylc_persist_handle;

static void put32(unsigned char *dst, uint32_t value) {
  dst[0] = (unsigned char)value;
  dst[1] = (unsigned char)(value >> 8);
  dst[2] = (unsigned char)(value >> 16);
  dst[3] = (unsigned char)(value >> 24);
}

static uint32_t get32(const unsigned char *src) {
  return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
         ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static int valid_type(int32_t type) {
  return type >= YLC_PERSIST_BYTES && type <= YLC_PERSIST_BLOB;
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

static int header_ok(const unsigned char *header, int32_t type,
                     int32_t size) {
  return get32(header) == YLC_PERSIST_MAGIC &&
         get32(header + 4) == YLC_PERSIST_VERSION &&
         get32(header + 8) == (uint32_t)type &&
         get32(header + 12) == (uint32_t)size &&
         get32(header + 16) == YLC_PERSIST_HEADER_SIZE;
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

    if (ftruncate(fd, (off_t)map_size) < 0 ||
        write_all(fd, header, sizeof(header), 0) < 0 || fsync(fd) < 0) {
      flock(fd, LOCK_UN);
      close(fd);
      return NULL;
    }
  } else {
    if (info.st_size != (off_t)map_size ||
        read_header(fd, header) < 0 || !header_ok(header, type, size)) {
      flock(fd, LOCK_UN);
      close(fd);
      errno = EINVAL;
      return NULL;
    }
  }

  unsigned char *map = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                            fd, 0);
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

  *handle = (ylc_persist_handle){fd, map_size, map, (uint32_t)type,
                                 (uint32_t)size};
  flock(fd, LOCK_UN);
  return handle;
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

int32_t ylc_persist_close(void *opaque) {
  ylc_persist_handle *handle = opaque;
  if (!handle) {
    return -1;
  }

  int32_t result = ylc_persist_flush(handle);
  munmap(handle->map, handle->map_size);
  close(handle->fd);
  free(handle);
  return result;
}
