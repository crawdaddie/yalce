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

  file = ylc_persist_array_open(path, 3, sizeof(double));
  assert(file);
  YlcPersistArray array = ylc_persist_array_data(file);
  assert(array.size == 3);
  ((double *)array.data)[1] = 2.5;
  ylc_persist_flush(file);
  assert(ylc_persist_close(file) == 0);

  file = ylc_persist_array_open(path, 3, sizeof(double));
  assert(file);
  array = ylc_persist_array_data(file);
  assert(((double *)array.data)[1] == 2.5);
  assert(ylc_persist_close(file) == 0);
  unlink(path);

  double first_defaults[] = {1., 2.};
  double second_defaults[] = {3., 4., 5.};
  file = ylc_persist_blob_open(path);
  assert(file);
  YlcPersistArray first = {2, 0, first_defaults};
  YlcPersistArray second = {3, 0, second_defaults};
  YlcPersistArray mapped_first =
      ylc_persist_blob_array(file, "M.x", first, sizeof(double));
  YlcPersistArray mapped_second =
      ylc_persist_blob_array(file, "M.y", second, sizeof(double));
  assert(mapped_first.size == 2 && mapped_second.size == 3);
  ((double *)mapped_first.data)[0] = 9.;
  save_blob();
  assert(ylc_persist_close(file) == 0);

  double ignored[] = {0., 0.};
  file = ylc_persist_blob_open(path);
  assert(file);
  mapped_first = ylc_persist_blob_array(
      file, "M.x", (YlcPersistArray){2, 0, ignored}, sizeof(double));
  assert(mapped_first.size == 2 && ((double *)mapped_first.data)[0] == 9.);
  assert(ylc_persist_close(file) == 0);

  double resized_defaults[] = {7., 8., 9.};
  file = ylc_persist_blob_open(path);
  assert(file);
  mapped_first = ylc_persist_blob_array(
      file, "M.x", (YlcPersistArray){3, 0, resized_defaults}, sizeof(double));
  assert(mapped_first.size == 3);
  assert(((double *)mapped_first.data)[0] == 9.);
  assert(((double *)mapped_first.data)[1] == 2.);
  assert(((double *)mapped_first.data)[2] == 9.);
  save_blob();
  assert(ylc_persist_close(file) == 0);

  double removed_default[] = {8., 8., 8.};
  file = ylc_persist_blob_open(path);
  assert(file);
  mapped_first = ylc_persist_blob_array(
      file, "M.x", (YlcPersistArray){3, 0, resized_defaults}, sizeof(double));
  save_blob();
  assert(ylc_persist_close(file) == 0);

  file = ylc_persist_blob_open(path);
  assert(file);
  mapped_second = ylc_persist_blob_array(
      file, "M.y", (YlcPersistArray){3, 0, removed_default}, sizeof(double));
  assert(((double *)mapped_second.data)[0] == 8.);
  assert(ylc_persist_close(file) == 0);

  double active_defaults[] = {6., 7.};
  file = ylc_persist_blob_open(path);
  assert(file);
  YlcPersistArray active = ylc_persist_active_array(
      UINT64_C(0x1234), (YlcPersistArray){2, 0, active_defaults},
      sizeof(double));
  assert(active.size == 2 && ((double *)active.data)[0] == 6.);
  ((double *)active.data)[0] = 10.;
  save_blob();
  assert(ylc_persist_close(file) == 0);

  file = ylc_persist_blob_open(path);
  assert(file);
  active = ylc_persist_active_array(
      UINT64_C(0x1234), (YlcPersistArray){2, 0, active_defaults},
      sizeof(double));
  assert(active.size == 2 && ((double *)active.data)[0] == 10.);
  assert(ylc_persist_close(file) == 0);

  unlink(path);
  return 0;
}
