#define _POSIX_C_SOURCE 200809L

#include "../libs/persistence/ylc_persist.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

int main(void) {
  char path[64];
  assert(snprintf(path, sizeof(path), "/tmp/ylc-persist-%ld", (long)getpid()) > 0);
  unlink(path);

  void *file = ylc_persist_open(path, YLC_PERSIST_BYTES, 4);
  assert(file);
  assert(ylc_persist_size(file) == 4);
  assert(ylc_persist_type(file) == YLC_PERSIST_BYTES);
  memcpy(ylc_persist_data(file), "test", 4);
  assert(ylc_persist_flush(file) == 0);
  assert(ylc_persist_close(file) == 0);

  file = ylc_persist_open(path, YLC_PERSIST_BYTES, 4);
  assert(file && memcmp(ylc_persist_data(file), "test", 4) == 0);
  assert(ylc_persist_close(file) == 0);

  assert(ylc_persist_open(path, YLC_PERSIST_I32, 4) == NULL);

  int broken = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  assert(broken >= 0);
  assert(write(broken, "bad", 3) == 3);
  close(broken);
  assert(ylc_persist_open(path, YLC_PERSIST_BYTES, 4) == NULL);

  unlink(path);
  return 0;
}
