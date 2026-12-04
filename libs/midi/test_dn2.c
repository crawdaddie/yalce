#include "../../engine/midi.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int pattern = 23, channel = 15, queries, corrupt, unavailable, fail_select;
static int initial_miss, receive_enabled = 1, perform_kit;
static int auto_channel = 9;
static int selected[8], selections;

int midi_sysex_request(int destination, const unsigned char *request, int size,
                       unsigned char *reply, int capacity, int timeout_ms) {
  const unsigned char expected[] = {
      0xf0, 0, 0x20, 0x3c, 0x15, 0, 0x64, 1, 1, 0, 0, 0, 0, 5, 0xf7};
  assert(destination == 77 && size == sizeof(expected));
  assert(memcmp(request, expected, size) == 0 && timeout_ms > 0);
  queries++;
  if (unavailable || initial_miss-- > 0) {
    return -1;
  }

  unsigned char settings[512] = {0};
  settings[11] = pattern;
  settings[27] = auto_channel;
  settings[45] = channel;
  settings[56] = receive_enabled;
  settings[91] = perform_kit;
  assert(capacity >= 1024);
  memcpy(reply, expected, 10);
  reply[6] = 0x54;
  int pos = 10, sum = 0;
  for (int i = 0; i < (int)sizeof(settings);) {
    int mask = pos++;
    reply[mask] = 0;
    for (int bit = 6; bit >= 0 && i < (int)sizeof(settings); bit--, i++) {
      reply[mask] |= (settings[i] >> 7) << bit;
      reply[pos++] = settings[i] & 0x7f;
    }
  }
  for (int i = 10; i < pos; i++) {
    sum += reply[i];
  }
  int length = pos + 5 - 10;
  reply[pos++] = (sum >> 7) & 0x7f;
  reply[pos++] = (sum & 0x7f) ^ corrupt;
  reply[pos++] = length >> 7;
  reply[pos++] = length & 0x7f;
  reply[pos++] = 0xf7;
  return pos;
}

int send_program_change(midi_endpoint_t device, uint8_t ch, uint8_t value) {
  assert((uintptr_t)device == 77 && ch == 15);
  selected[selections++] = value;
  if (fail_select) {
    return -1;
  }
  pattern = value;
  return 0;
}

#include "dn2_midi.c"

int main(void) {
  assert(dn2_current_pattern(77) == 23);
  auto_channel = 15;
  assert(dn2_cal_begin(77) == -1 && selections == 0);
  auto_channel = 9;
  receive_enabled = 0;
  assert(dn2_cal_begin(77) == -1 && selections == 0);
  receive_enabled = 1;
  perform_kit = 1;
  assert(dn2_cal_begin(77) == -1 && selections == 0);
  perform_kit = 0;
  initial_miss = 1;
  assert(dn2_cal_begin(77) == 0 && pattern == 127);
  assert(dn2_cal_end(77) == 0 && pattern == 23);
  assert(selections == 2 && selected[0] == 127 && selected[1] == 23);

  corrupt = 1;
  assert(dn2_current_pattern(77) == -1);
  corrupt = 0;
  unavailable = 1;
  assert(dn2_cal_begin(77) == 0 && pattern == 127);
  assert(dn2_cal_end(77) == 0 && pattern == 0);
  unavailable = 0;

  fail_select = 1;
  assert(dn2_cal_begin(77) == -1);
  fail_select = 0;
  assert(dn2_cal_end(77) == 0 && pattern == 0);
  assert(queries > 0);
  puts("DN2 selects H16, restores its previous pattern, and falls back to A01");
}
