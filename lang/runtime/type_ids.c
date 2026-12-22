#include "../ht.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

// The table owns each key for the process lifetime. Resizing moves entries,
// but the copied key addresses stay valid across JIT and module unloads.
const char *__ylc_intern_type(const char *encoding, uint64_t hash) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static ht types;

  pthread_mutex_lock(&lock);
  if (!types.entries) {
    ht_init(&types);
  }

  // Only the canonical key matters. The table requires a non-null value.
  const char *id = ht_set_hash(&types, encoding, hash, &types);
  pthread_mutex_unlock(&lock);

  if (!id) {
    fputs("Failed to intern DynamicRef type\n", stderr);
    abort();
  }
  return id;
}
