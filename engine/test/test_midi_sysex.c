#include "../midi_sysex.c"
#include <assert.h>
#include <stdio.h>

int main(void) {
  unsigned char reply[8];
  int used = 0;
  const unsigned char first[] = {0xf8, 0xf0, 0, 0x20};
  const unsigned char second[] = {0xf8, 0x3c, 0xf7};
  assert(collect_sysex(first, sizeof(first), reply, sizeof(reply), &used) == 0);
  assert(collect_sysex(second, sizeof(second), reply, sizeof(reply), &used) == 5);
  assert(reply[0] == 0xf0 && reply[3] == 0x3c && reply[4] == 0xf7);

  used = 0;
  const unsigned char restart[] = {1, 0xf0, 1, 0xf0, 2, 0xf7};
  assert(collect_sysex(restart, sizeof(restart), reply, sizeof(reply), &used) == 3);
  assert(reply[1] == 2);
  used = 0;
  assert(collect_sysex(first, sizeof(first), reply, 2, &used) == -1);
  assert(midi_sysex_request(0, first, sizeof(first), reply, sizeof(reply), 1) == -1);
  puts("SysEx assembly handles fragmentation, clocks, restart and overflow");
}
