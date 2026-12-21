#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <soundio/soundio.h>

static struct SoundIoInStream *test_input;
static atomic_bool heard_input;
static const float surround[] = {.25f, -.5f, 1.f, -.75f, .125f, -1.f};

// Find the bottom loop handles without depending on window padding.
static int loop_handle_y(SDL_Surface *screen) {
  const int handle_inset = 4;
  for (int y = screen->h - 1; y >= 0; --y) {
    for (int x = 0; x < screen->w; ++x) {
      Uint8 r, g, b, a;
      SDL_ReadSurfacePixel(screen, x, y, &r, &g, &b, &a);
      if (r > 220 && g > 100 && g < 160 && b < 90) {
        return y - handle_inset;
      }
    }
  }
  return 100;
}

// Feed real key events between frames with SDL's dummy drivers.
bool SDL_RenderPresent(SDL_Renderer *renderer) {
  static int frame;
  static bool typing;
  const char *keys = getenv("EDIT_KEYS");
  int drag_y = getenv("EDIT_HANDLE") ? 45 : 100;
  if (getenv("EDIT_LOOP_HANDLE")) {
    SDL_Surface *screen = SDL_RenderReadPixels(renderer, NULL);
    drag_y = loop_handle_y(screen);
    SDL_DestroySurface(screen);
  }
  bool (*present)(SDL_Renderer *) = dlsym(RTLD_NEXT, "SDL_RenderPresent");
  if (!typing && (getenv("CHECK_BREAKS") || getenv("CHECK_LOOPS") || getenv("CHECK_CURSOR")) && frame % 2 == 0 &&
      (frame == 0 || keys[frame / 2] == '.' || keys[frame / 2] == '!' || keys[frame / 2] == 'q')) {
    SDL_Surface *screen = SDL_RenderReadPixels(renderer, NULL);
    printf("markers");
    bool inside = false;
    int captured = 0, original = 0;
    for (int x = 0; x < screen->w; ++x) {
      Uint8 r, g, b, a;
      SDL_ReadSurfacePixel(screen, x, 110, &r, &g, &b, &a);
      if (r > 140 && r > 1.6 * g && b < 110) {
        captured++;
      }
      if (g > 150 && g > b && g > r) {
        original++;
      }
      bool pink = r > 200 && b > 140 && g < 150;
      if (pink && !inside) {
        printf(" %d", x);
      }
      inside = pink;
    }
    printf("\n");
    if (captured > 2 && original > 100) {
      printf("live waveform\n");
    }
    if (getenv("CHECK_CURSOR") && keys[frame / 2] == '!') {
      printf("cursor");
      bool inside_cursor = false;
      for (int x = 0; x < screen->w; ++x) {
        Uint8 r, g, b, a;
        SDL_ReadSurfacePixel(screen, x, 110, &r, &g, &b, &a);
        bool white = r > 220 && g > 220 && b > 220;
        if (white && !inside_cursor) {
          printf(" %d", x);
        }
        inside_cursor = white;
      }
      printf("\n");
    }
    // Loop brackets use orange, independently of selection and slice markers.
    if (getenv("CHECK_LOOPS")) {
      printf("loops");
      bool inside_loop = false;
      int loop_y = loop_handle_y(screen);
      for (int x = 0; x < screen->w; ++x) {
        Uint8 r, g, b, a;
        SDL_ReadSurfacePixel(screen, x, loop_y, &r, &g, &b, &a);
        bool orange = r > 220 && g > 100 && g < 160 && b < 90;
        if (orange && !inside_loop) {
          printf(" %d", x);
        }
        inside_loop = orange;
      }
      printf("\n");
    }
    SDL_DestroySurface(screen);
  }
  if (frame == 0 && getenv("CHECK_LANES")) {
    SDL_Surface *screen = SDL_RenderReadPixels(renderer, NULL);
    for (int y = 0; y < screen->h; ++y) {
      Uint8 r, g, b, a;
      SDL_ReadSurfacePixel(screen, screen->w / 2, y, &r, &g, &b, &a);
      if (g > 150 && g > b && g > r) {
        printf("left %d\n", y);
      }
      if (b > 170 && b > g && b > r) {
        printf("right %d\n", y);
      }
    }
    SDL_DestroySurface(screen);
  }
  if (test_input && getenv("EDIT_LIVE")) {
    test_input->read_callback(test_input, 0, 512);
  }
  if (test_input && getenv("EDIT_STALL")) {
    // The engine must hear capture before the UI can pump another frame.
    test_input->read_callback(test_input, 2, 2);
    unsetenv("EDIT_STALL");
    SDL_Delay(150);
    if (!atomic_load(&heard_input)) {
      fprintf(stderr, "Monitoring waited for a redraw\n");
      abort();
    }
  }
  bool ok = present(renderer);
  if (!frame) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    printf("first %ld\n", now.tv_sec * 1000000000L + now.tv_nsec);
    fflush(stdout);
  }
  if (frame / 2 < (int)strlen(keys)) {
    static char text_input[2];
    char key = keys[frame / 2];
    if (!typing && key == 'q' && frame % 2 == 0 && SDL_HasClipboardText()) {
      char *text = SDL_GetClipboardText();
      printf("clipboard %s\n", text);
      SDL_free(text);
    }
    SDL_Event event;
    SDL_zero(event);
    // Two digits drag between waveform positions spaced ten pixels apart.
    bool drag = getenv("EDIT_DRAG") && key >= '1' && key <= '9';
    bool click = key == '!' && getenv("EDIT_CLICK_X");
    bool wheel = key == '>' || key == '<';
    if (!typing && (drag || click || wheel)) {
      SDL_WindowID window = SDL_GetWindowID(SDL_GetRenderWindow(renderer));
      if (frame % 2 == 0) {
        event.type = SDL_EVENT_MOUSE_MOTION;
        event.motion.windowID = window;
        event.motion.x = click ? atoi(getenv("EDIT_CLICK_X")) : wheel ? 68 : 8 + (key - '0') * 10;
        event.motion.y = drag_y;
        if (click) {
          SDL_PushEvent(&event);
          SDL_zero(event);
        }
      } else if (wheel) {
        event.type = SDL_EVENT_MOUSE_WHEEL;
        event.wheel.windowID = window;
        event.wheel.y = key == '>' ? 1 : -1;
      }
      if (click || (drag && frame % 2)) {
        char next = keys[frame / 2 + 1];
        bool down = click ? frame % 2 == 0 : next >= '1' && next <= '9';
        event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        event.button.windowID = window;
        event.button.button = SDL_BUTTON_LEFT;
        event.button.down = down;
      }
      SDL_PushEvent(&event);
      frame++;
      return ok;
    }
    event.type = frame % 2 ? SDL_EVENT_KEY_UP : SDL_EVENT_KEY_DOWN;
    event.key.windowID = SDL_GetWindowID(SDL_GetRenderWindow(renderer));
    if (key == '\v') {
      key = SDLK_TAB;
      event.key.mod = SDL_KMOD_SHIFT;
    }
    if (key == SDLK_TAB && frame % 2 && getenv("EDIT_HOLD_TAB")) {
      // Keep Tab down for one frame beyond the repeat delay.
      static bool held;
      held = !held;
      if (held) {
        SDL_Delay(400);
        return ok;
      }
    }
    if (typing && key >= ' ' && frame % 2 == 0) {
      SDL_Event text = {0};
      text.type = SDL_EVENT_TEXT_INPUT;
      text.text.windowID = event.key.windowID;
      text_input[0] = key;
      text.text.text = text_input;
      SDL_PushEvent(&text);
    }
    if (frame % 2) {
      if (key == ':') {
        typing = true;
      } else if (key == '\r' || key == '\033') {
        typing = false;
      }
    }
    if (key >= 'A' && key <= 'Z') {
      event.key.mod = SDL_KMOD_SHIFT;
      key += 'a' - 'A';
    }
    event.key.key = key;
    event.key.scancode = SDL_GetScancodeFromKey(key, NULL);
    if (typing && (key == '\x01' || key == '\x02')) {
      event.key.key = key == '\x01' ? SDLK_UP : SDLK_DOWN;
      event.key.scancode = SDL_GetScancodeFromKey(event.key.key, NULL);
    } else if (typing && (key == '\x10' || key == '\x0e')) {
      event.key.key = key == '\x10' ? SDLK_P : SDLK_N;
      event.key.scancode = SDL_GetScancodeFromKey(event.key.key, NULL);
      event.key.mod = frame % 2 ? SDL_KMOD_NONE : SDL_KMOD_CTRL;
    } else if (!typing && key == '~') {
      static bool shift;
      if (frame % 2) {
        frame++;
        return ok;
      }
      shift = !shift;
      event.type = shift ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
      event.key.key = SDLK_LSHIFT;
      event.key.scancode = SDL_SCANCODE_LSHIFT;
      event.key.mod = shift ? SDL_KMOD_LSHIFT : SDL_KMOD_NONE;
    } else if (key == ':') {
      event.key.key = SDLK_SEMICOLON;
      event.key.scancode = SDL_SCANCODE_SEMICOLON;
      event.key.mod = SDL_KMOD_SHIFT;
    } else if (key == '+' || key == '-') {
      // Consecutive zoom keys model one held key until the final release.
      if (frame % 2 && keys[frame / 2 + 1] == key) {
        frame++;
        return ok;
      }
      event.key.repeat = frame % 2 == 0 && frame > 0 && keys[frame / 2 - 1] == key;
      if (getenv("EDIT_KEYPAD")) {
        event.key.key = key == '+' ? SDLK_KP_PLUS : SDLK_KP_MINUS;
        event.key.scancode = SDL_GetScancodeFromKey(event.key.key, NULL);
      } else if (getenv("EDIT_DIRECT_PLUS")) {
        event.key.scancode = key == '+' ? SDL_SCANCODE_MINUS : SDL_SCANCODE_SLASH;
      } else if (key == '+') {
        event.key.key = SDLK_EQUALS;
        event.key.scancode = SDL_SCANCODE_EQUALS;
        event.key.mod = SDL_KMOD_SHIFT;
      }
    }
    event.key.down = event.type == SDL_EVENT_KEY_DOWN;
    SDL_PushEvent(&event);
    frame++;
  }
  return ok;
}



int soundio_connect(struct SoundIo *io) {
  return soundio_connect_backend(io, SoundIoBackendDummy);
}

// Inspect the engine mix before device conversion.
void record_write(const double *samples, int frames, double volume) {
  static FILE *out;
  if (!out) {
    out = fopen("playback.raw", "wb");
  }
  for (int i = 0; i < frames; ++i) {
    if (samples[2 * i] == surround[0] && samples[2 * i + 1] == surround[1]) {
      atomic_store(&heard_input, true);
      break;
    }
  }
  fwrite(samples, sizeof(double) * 2, frames, out);
  fflush(out);
}

// libsoundio's dummy device omits the current layout.
struct SoundIoDevice *soundio_get_output_device(struct SoundIo *io, int index) {
  struct SoundIoDevice *(*get)(struct SoundIo *, int) =
      dlsym(RTLD_NEXT, "soundio_get_output_device");
  struct SoundIoDevice *device = get(io, index);
  device->current_layout =
      *soundio_channel_layout_get_builtin(SoundIoChannelLayoutIdStereo);
  return device;
}

// Check the voice layout before the engine duplicates mono to stereo.
#include "../../libs/engine/node.h"

NodeRef play_node(NodeRef node) {
  NodeRef (*play)(NodeRef) = dlsym(RTLD_NEXT, "play_node");
  printf("layout %d\n", node->output.layout);
  return play(node);
}

// A three-channel Scarlett, with distinct samples on each input.
struct SoundIoDevice *soundio_get_input_device(struct SoundIo *io, int index) {
  struct SoundIoDevice *(*get)(struct SoundIo *, int) =
      dlsym(RTLD_NEXT, "soundio_get_input_device");
  struct SoundIoDevice *device = get(io, index);
  if (!strstr(device->name, "Scarlett")) {
    device->name = strdup("Scarlett 4i4 USB: capture_FL, capture_FR, capture_LFE");
  }
  device->current_layout = *soundio_channel_layout_get_default(3);
  return device;
}

int soundio_instream_open(struct SoundIoInStream *stream) {
  return 0;
}

int soundio_instream_start(struct SoundIoInStream *stream) {
  test_input = stream;
  if (!getenv("EDIT_STALL")) {
    stream->read_callback(stream, 0, 512);
  }
  return 0;
}

void soundio_instream_destroy(struct SoundIoInStream *stream) {
  void (*destroy)(struct SoundIoInStream *) = dlsym(RTLD_NEXT, "soundio_instream_destroy");
  test_input = NULL;
  destroy(stream);
}

int soundio_instream_begin_read(struct SoundIoInStream *stream,
                                struct SoundIoChannelArea **areas, int *frames) {
  static float samples[512][3];
  static struct SoundIoChannelArea inputs[3];
  memcpy(samples, surround, sizeof(surround));
  for (int i = 0; i < 3; ++i) {
    inputs[i].ptr = (char *)&samples[0][i];
    inputs[i].step = sizeof(samples[0]);
  }
  *areas = inputs;
  return 0;
}

int soundio_instream_end_read(struct SoundIoInStream *stream) {
  return 0;
}

#if __has_include(<overwitch.h>)
#include <overwitch.h>

// Keep tests off USB. Give each stereo pair a distinct signal.
enum { dn2_channels = 42 };
struct ow_engine {
  struct ow_device *device;
  struct ow_context *context;
};

int ow_get_device_list(struct ow_device **devices, size_t *count) {
  *count = 1;
  *devices = calloc(*count, sizeof(**devices));
  strcpy((*devices)->desc.name, "Digitone II");
  (*devices)->desc.outputs = dn2_channels;
  return 0;
}

ow_err_t ow_engine_init_from_device(struct ow_engine **engine,
                                    struct ow_device *device, unsigned blocks,
                                    unsigned timeout) {
  *engine = calloc(1, sizeof(**engine));
  (*engine)->device = device;
  return OW_OK;
}

static void send_frame(struct ow_context *context, float level) {
  float samples[dn2_channels];
  for (int i = 0; i < dn2_channels; i += 2) {
    samples[i] = level * (i + 1);
    samples[i + 1] = -level * (i + 2);
  }
  context->write(context->o2h_audio, (char *)samples, sizeof(samples));
}

ow_err_t ow_engine_start(struct ow_engine *engine, struct ow_context *context) {
  engine->context = context;
  send_frame(context, 1.f / 64);
  return OW_OK;
}

ow_engine_status_t ow_engine_get_status(struct ow_engine *engine) {
  if (getenv("EDIT_LIVE")) {
    send_frame(engine->context, 1.f / 32);
  }
  return OW_ENGINE_STATUS_RUN;
}

void ow_engine_stop(struct ow_engine *engine) {
  send_frame(engine->context, 1.f / 128);
}

void ow_engine_wait(struct ow_engine *engine) {}

void ow_engine_destroy(struct ow_engine *engine) {
  free(engine->device);
  free(engine);
}
#endif
