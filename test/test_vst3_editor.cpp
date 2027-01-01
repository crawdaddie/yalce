#include "../libs/audio_jit/vst3_editor.cpp"
#include <X11/Xutil.h>
#include <cassert>
#include <thread>

extern "C" void ylc_imgui_listener(void *, void (*)(void *), void (*)(void *)) {
}

static int submissions;
static uint64_t sample;
extern "C" uint64_t audio_event_tick(uint64_t tick) { return tick; }
extern "C" uint64_t get_current_sample() { return sample; }
extern "C" uint64_t get_tl_tick() { return 0; }
extern "C" int init_audio() { return 0; }
extern "C" int ctx_sample_rate() { return 48000; }
extern "C" Node *play_node(Node *node) {
  ++submissions;
  return node;
}

int main(int argc, char **argv) {
  assert(argc == 2 || argc == 3);
  const bool audio_only = argc == 3 && !strcmp(argv[2], "--audio-only");
  Node *node;
  {
    Plugin plugin;
    assert(plugin.load(argv[1]));
    node = plugin.play();
    assert(node && plugin.play() == node && submissions == 1);
    auto &events = plugin.audio->events;
    assert(events.accepts_notes && events.param_count > 1);
    assert(!ylc_vst3_note(node, 128, 0.5, 0.1));
    assert(!ylc_vst3_param(node, 1, 1.1));
    assert(ylc_vst3_note(node, 36, 0.5, double(BUF_SIZE) / ctx_sample_rate()));
    assert(ylc_vst3_param(node, 1, 0.25));
    assert(events.set(1, 0.75, 64, Action::Parameter));
    Node *inputs[MAX_INPUTS] = {};
    node->output.buf[0] = 1.;
    node->block_perform(node, node_state(node), inputs, 1, BUF_SIZE,
                        1. / ctx_sample_rate());
    assert(!plugin.audio->failed.load());
    assert(node->output.buf[0] == 1.);
    Event note{};
    assert(events.notes.getEvent(0, note) == kResultOk);
    assert(note.type == Event::kNoteOnEvent && note.noteOn.pitch == 36);
    auto *pan = events.changes.getParameterData(0);
    int32 offset;
    double value;
    assert(pan && pan->getParameterId() == events.params[1].id);
    assert(pan->getPoint(1, offset, value) == kResultOk && offset == 63 &&
           value == 0.75);
    sample = BUF_SIZE;
    node->block_perform(node, node_state(node), inputs, 0, BUF_SIZE,
                        1. / ctx_sample_rate());
    assert(events.notes.getEvent(0, note) == kResultOk);
    assert(note.type == Event::kNoteOffEvent && note.sampleOffset == 0);
    events.key(60, 0.6, sample);
    events.key(60, 0.6, sample);
    events.key(64, 0.6, sample);
    events.collect(sample, BUF_SIZE);
    assert(events.notes.count == 2 && events.reserved == 2);
    events.key(60, 0., sample);
    events.key(64, 0., sample);
    events.collect(sample, BUF_SIZE);
    assert(events.notes.count == 2 && events.reserved == 0);
    assert(events.notes.events[0].type == Event::kNoteOffEvent);
    auto press = [&](const char *keys) {
      plugin.update_keys([&](char key) { return strchr(keys, key) != nullptr; });
      events.collect(sample, BUF_SIZE);
    };
    press("a");
    press("ax");
    press("ax");
    assert(events.held[60] && plugin.base_note == 72);
    press("");
    assert(!events.held[60] && !events.reserved);
    press("a");
    assert(events.held[72]);
    press("azk");
    assert(plugin.base_note == 60 && events.reserved == 1);
    press("k");
    assert(events.held[72]);
    press("");
    assert(!events.reserved);
    assert(plugin.performEdit(events.params[1].id, 0.5) == kResultOk);
    for (int i = LAYOUT; i < BUF_SIZE * LAYOUT; ++i) {
      assert(std::isfinite(node->output.buf[i]));
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (!audio_only) {
        assert(plugin.show());
      }
      for (int i = 0; i < 320; ++i) {
        node->block_perform(node, node_state(node), inputs, 0, BUF_SIZE,
                            1. / ctx_sample_rate());
        assert(!plugin.audio->failed.load());
        plugin.tick();
        if (!audio_only) {
          std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
      }
      if (audio_only) {
        continue;
      }
      XWindowAttributes attr{};
      XGetWindowAttributes(plugin.display, plugin.window, &attr);
      auto *img = XGetImage(plugin.display, plugin.window, 0, 0, attr.width,
                            attr.height, AllPlanes, ZPixmap);
      assert(img);
      {
        int changes = 0;
        for (int j = 4; j < img->bytes_per_line * img->height; j += 4) {
          changes += memcmp(img->data + j, img->data + j - 4, 4) != 0;
        }
        assert(changes > 0);
        XDestroyImage(img);
      }
      plugin.hide();
    }
  }
  node->block_perform(node, node_state(node), nullptr, 0, BUF_SIZE,
                      1. / ctx_sample_rate());
  assert(node->trig_end);
  delete static_cast<AudioNode *>(node->state_ptr);
}
