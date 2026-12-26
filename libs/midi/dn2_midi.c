#include "../engine/midi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
  PATTERN_A01 = 0,
  PATTERN_H16 = 127,
  PROGRAM_CHANNEL = 15,
  CHANNEL_AUTO = 0xff,
  SETTINGS_PATTERN = 11,
  SETTINGS_AUTO_CHANNEL = 27,
  SETTINGS_PC_CHANNEL = 45,
  SETTINGS_PC_RECEIVE = 56,
  SETTINGS_PERFORM_KIT = 91,
  SETTINGS_BYTES = 512,
  SETTINGS_EXT_BYTES = 1024,
  REPLY_CAPACITY = 2048,
  PACKED_START = 10,
  TRAILER_BYTES = 5,
  MIDI_DATA_MASK = 0x7f,
  CHECKSUM_MASK = 0x3fff,
  SETTINGS_REPLY = 0x54,
  QUERY_TIMEOUT_MS = 300,
  SELECT_POLLS = 10,
  SELECT_WAIT_US = 50000
};

static const unsigned char settings_request[] = {
    0xf0, 0, 0x20, 0x3c, 0x15, 0, 0x64, 1, 1, 0, 0, 0, 0, 5, 0xf7};
static int restore_device, restore_pattern, restore_channel;

// Read only: 0x64 requests the current project settings; it writes no data.
static int read_settings(int device, unsigned char *settings) {
  unsigned char reply[REPLY_CAPACITY];
  int size =
      midi_sysex_request(device, settings_request, sizeof(settings_request),
                         reply, sizeof(reply), QUERY_TIMEOUT_MS);
  if (size < PACKED_START + TRAILER_BYTES || reply[size - 1] != 0xf7 ||
      memcmp(reply, settings_request, 6) != 0 || reply[6] != SETTINGS_REPLY) {
    return -1;
  }
  int end = size - TRAILER_BYTES, sum = 0;
  for (int i = 1; i < size - 1; i++) {
    if (reply[i] > MIDI_DATA_MASK) {
      return -1;
    }
    if (i >= PACKED_START && i < end) {
      sum += reply[i];
    }
  }
  int checksum = (reply[end] << 7) | reply[end + 1];
  int length = (reply[end + 2] << 7) | reply[end + 3];
  if ((sum & CHECKSUM_MASK) != checksum || length != size - PACKED_START) {
    return -1;
  }

  int decoded = 0;
  for (int i = PACKED_START; i < end;) {
    unsigned char high = reply[i++];
    if (i == end) {
      return -1;
    }
    for (int bit = 6; bit >= 0 && i < end; bit--, i++) {
      if (decoded == SETTINGS_EXT_BYTES) {
        return -1;
      }
      settings[decoded++] = reply[i] | (((high >> bit) & 1) << 7);
    }
  }
  return decoded == SETTINGS_BYTES || decoded == SETTINGS_EXT_BYTES ? 0 : -1;
}

int dn2_current_pattern(int device) {
  unsigned char settings[SETTINGS_EXT_BYTES];
  if (read_settings(device, settings) < 0 ||
      settings[SETTINGS_PATTERN] > PATTERN_H16) {
    return -1;
  }
  return settings[SETTINGS_PATTERN];
}

static int select_pattern(int device, int channel, int pattern) {
  if (send_program_change((midi_endpoint_t)(uintptr_t)device, channel,
                          pattern) < 0) {
    return -1;
  }
  for (int i = 0; i < SELECT_POLLS; i++) {
    usleep(SELECT_WAIT_US);
    int current = dn2_current_pattern(device);
    if (current == pattern) {
      return 0;
    }
    if (current < 0) {
      // shortcut: without readback, calibration onsets are the switch check.
      fprintf(stderr, "DN2: pattern change sent; readback unavailable\n");
      return 0;
    }
  }
  fprintf(stderr,
          "DN2: pattern change not applied; stop the hardware transport\n");
  return -1;
}

int dn2_cal_end(int device) {
  if (!restore_device || device != restore_device) {
    return -1;
  }
  if (select_pattern(device, restore_channel, restore_pattern) < 0) {
    fprintf(stderr, "DN2: failed to restore pattern\n");
    return -1;
  }
  printf("DN2: restored %c%02d\n", 'A' + restore_pattern / 16,
         restore_pattern % 16 + 1);
  restore_device = 0;
  return 0;
}

static void restore_on_exit(void) {
  if (restore_device) {
    dn2_cal_end(restore_device);
  }
}

int dn2_cal_begin(int device) {
  if (device <= 0 || restore_device) {
    return -1;
  }
  unsigned char settings[SETTINGS_EXT_BYTES];
  int previous = PATTERN_A01, channel = PROGRAM_CHANNEL;
  int status = read_settings(device, settings);
  if (status < 0) {
    // USB configuration can briefly interrupt the first MIDI exchange.
    status = read_settings(device, settings);
  }
  if (status == 0) {
    // Auto channel addresses the selected track, not necessarily track 16.
    if (settings[SETTINGS_AUTO_CHANNEL] == PROGRAM_CHANNEL) {
      fprintf(stderr, "DN2: Auto channel 16 conflicts with calibration; set "
                      "AUTO CHANNEL to 10 and PROGRAM CHG IN CH to 16\n");
      return -1;
    }
    previous = settings[SETTINGS_PATTERN];
    channel = settings[SETTINGS_PC_CHANNEL];
    if (channel == CHANNEL_AUTO) {
      channel = settings[SETTINGS_AUTO_CHANNEL];
    }
    if (previous > PATTERN_H16 || channel != PROGRAM_CHANNEL ||
        !settings[SETTINGS_PC_RECEIVE] || settings[SETTINGS_PERFORM_KIT]) {
      fprintf(stderr, "DN2: enable Program Change receive, set IN CH to 16, "
                      "and disable Perform Kit mode\n");
      return -1;
    }
  } else {
    fprintf(stderr, "DN2: pattern readback unavailable; using MIDI channel 16, "
                    "returning to A01\n");
  }

  static int exit_registered;
  if (!exit_registered) {
    if (atexit(restore_on_exit) != 0) {
      return -1;
    }
    exit_registered = 1;
  }
  restore_device = device;
  restore_pattern = previous;
  restore_channel = channel;
  printf("DN2: selecting H16 for calibration\n");
  if (select_pattern(device, channel, PATTERN_H16) < 0) {
    dn2_cal_end(device);
    return -1;
  }
  return 0;
}
