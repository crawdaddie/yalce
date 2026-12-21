#include "midi.h"

#ifndef __APPLE__
#include <alsa/asoundlib.h>
#include <errno.h>
#include <poll.h>
#include <time.h>

enum { SYSEX_START = 0xf0, SYSEX_END = 0xf7, REALTIME_START = 0xf8,
       ENDPOINT_PORT_MASK = 0xffff, ENDPOINT_CLIENT_SHIFT = 16,
       MIDI_ADDRESS_MAX = 255, MS_PER_SECOND = 1000,
       NS_PER_MS = 1000000, SYSEX_INPUT_BYTES = 65536, MAX_POLL_FDS = 16 };

static int64_t monotonic_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (int64_t)now.tv_sec * MS_PER_SECOND + now.tv_nsec / NS_PER_MS;
}

// ALSA may split SysEx across events and interleave realtime clock messages.
static int collect_sysex(const unsigned char *bytes, int count,
                         unsigned char *reply, int capacity, int *used) {
  for (int i = 0; i < count; i++) {
    unsigned char byte = bytes[i];
    if (byte >= REALTIME_START) {
      continue;
    }
    if (byte == SYSEX_START) {
      *used = 0;
    } else if (*used == 0) {
      continue;
    }
    if (*used == capacity) {
      return -1;
    }
    reply[(*used)++] = byte;
    if (byte == SYSEX_END) {
      return *used;
    }
  }
  return 0;
}

int midi_sysex_request(int destination, const unsigned char *request, int size,
                       unsigned char *reply, int capacity, int timeout_ms) {
  int client = (unsigned)destination >> ENDPOINT_CLIENT_SHIFT;
  int port = destination & ENDPOINT_PORT_MASK;
  if (destination <= 0 || client > MIDI_ADDRESS_MAX || port > MIDI_ADDRESS_MAX ||
      !request || size < 2 || request[0] != SYSEX_START ||
      request[size - 1] != SYSEX_END || !reply || capacity < 2 || timeout_ms <= 0) {
    return -1;
  }

  snd_seq_t *seq = NULL;
  if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0) {
    return -1;
  }
  int result = -1;
  snd_seq_set_client_name(seq, "Yalce SysEx query");
  if (snd_seq_set_input_buffer_size(seq, SYSEX_INPUT_BYTES) < 0) {
    goto close;
  }
  int local = snd_seq_create_simple_port(seq, "query",
      SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_WRITE |
      SND_SEQ_PORT_CAP_SUBS_READ | SND_SEQ_PORT_CAP_SUBS_WRITE,
      SND_SEQ_PORT_TYPE_APPLICATION);
  if (local < 0 || snd_seq_connect_from(seq, local, client, port) < 0) {
    goto close;
  }

  snd_seq_event_t event;
  snd_seq_ev_clear(&event);
  snd_seq_ev_set_source(&event, local);
  snd_seq_ev_set_dest(&event, client, port);
  snd_seq_ev_set_direct(&event);
  snd_seq_ev_set_sysex(&event, size, (void *)request);
  if (snd_seq_event_output_direct(seq, &event) < 0) {
    goto close;
  }

  int descriptors = snd_seq_poll_descriptors_count(seq, POLLIN);
  if (descriptors <= 0 || descriptors > MAX_POLL_FDS) {
    goto close;
  }
  struct pollfd fds[MAX_POLL_FDS];
  snd_seq_poll_descriptors(seq, fds, descriptors, POLLIN);
  int used = 0;
  int64_t deadline = monotonic_ms() + timeout_ms;
  while (monotonic_ms() < deadline) {
    snd_seq_event_t *incoming = NULL;
    int status = snd_seq_event_input(seq, &incoming);
    if (status >= 0) {
      int received = 0;
      if (incoming->type == SND_SEQ_EVENT_SYSEX) {
        received = collect_sysex(incoming->data.ext.ptr, incoming->data.ext.len,
                                  reply, capacity, &used);
      }
      snd_seq_free_event(incoming);
      if (received != 0) {
        result = received;
        break;
      }
      continue;
    }
    if (status != -EAGAIN && status != -EINTR) {
      break;
    }
    int remaining = deadline - monotonic_ms();
    if (remaining <= 0 || poll(fds, descriptors, remaining) < 0) {
      break;
    }
  }

close:
  snd_seq_close(seq);
  return result;
}
#else
int midi_sysex_request(int destination, const unsigned char *request, int size,
                       unsigned char *reply, int capacity, int timeout_ms) {
  (void)destination; (void)request; (void)size;
  (void)reply; (void)capacity; (void)timeout_ms;
  return -1;
}
#endif
