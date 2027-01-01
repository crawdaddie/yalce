#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include <SDL3/SDL.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
extern "C" {
#include "../engine/audio_loop.h"
int ctx_sample_rate();
uint64_t get_tl_tick();
uint64_t audio_event_tick(uint64_t);
uint64_t get_current_sample();
Node *play_node(Node *);
}
#include "vst3_events.h"
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <map>
#include <memory>
#include <poll.h>
#include <vector>

extern "C" void ylc_imgui_listener(void *, void (*)(void *), void (*)(void *));
namespace {
using namespace Steinberg;
using namespace Steinberg::Vst;
using namespace Steinberg::Linux;
using Clock = std::chrono::steady_clock;
struct Timer {
  std::chrono::milliseconds interval;
  Clock::time_point next;
};

struct AudioNode {
  Node node{};
  Events events;
  double output[BUF_SIZE * LAYOUT]{};
  float in[LAYOUT][BUF_SIZE]{}, out[LAYOUT][BUF_SIZE]{};
  float *inputs[LAYOUT] = {in[0], in[1]}, *outputs[LAYOUT] = {out[0], out[1]};
  AudioBusBuffers input{}, bus{};
  ProcessData data{};
  std::atomic<IAudioProcessor *> processor{nullptr};
  std::atomic<bool> rendering{false};
  std::atomic<bool> failed{false};

  AudioNode() {
    node.output = {LAYOUT, BUF_SIZE, output};
    node.state_ptr = this;
    node.block_perform = render;
    node.meta = const_cast<char *>("VST3");
    input.channelBuffers32 = inputs;
    bus.channelBuffers32 = outputs;
    data.inputs = &input;
    data.outputs = &bus;
    data.numOutputs = 1;
  }

  static void render(void *raw, void *state, void *sources, int begin, int end,
                     double) {
    auto &audio = *static_cast<AudioNode *>(state);
    auto *node = static_cast<Node *>(raw);
    auto *dst = node->output.buf + begin * LAYOUT;
    int count = end - begin;
    std::fill_n(dst, count * LAYOUT, 0.);
    if (audio.rendering.exchange(true)) {
      return;
    }
    auto *processor = audio.processor.load();
    if (!processor) {
      node->trig_end = true;
      audio.rendering.store(false);
      return;
    }
    auto *source =
        node->num_inputs ? static_cast<Node **>(sources)[0] : nullptr;
    for (int c = 0; c < audio.input.numChannels; c++) {
      for (int i = 0; i < count; i++) {
        audio.in[c][i] = node_read_lane(source, begin + i, c);
      }
    }
    audio.input.silenceFlags = source ? 0 : (1u << audio.input.numChannels) - 1;
    audio.bus.silenceFlags = 0;
    audio.data.numSamples = count;
    audio.events.collect(get_current_sample() + begin, count);
    if (processor->process(audio.data) == kResultOk) {
      for (int c = 0; c < LAYOUT; c++) {
        int lane = c % audio.bus.numChannels;
        if (audio.bus.silenceFlags & (1u << lane)) {
          continue;
        }
        for (int i = 0; i < count; i++) {
          dst[i * LAYOUT + c] = audio.out[lane][i];
        }
      }
    } else {
      audio.failed.store(true);
    }
    audio.rendering.store(false);
  }

  void stop(IComponent *component) {
    // A queued node can outlive its editor. Retire it on the next render.
    auto *p = processor.exchange(nullptr);
    while (rendering.load()) {
      std::this_thread::yield();
    }
    p->setProcessing(false);
    component->setActive(false);
    p->release();
  }

  bool prepare(IComponent *component, int rate) {
    events.rate = rate;
    events.accepts_notes =
        component->getBusCount(kEvent, kInput) > 0 &&
        component->activateBus(kEvent, kInput, 0, true) == kResultOk;
    if (events.accepts_notes) {
      data.inputEvents = &events.notes;
    }
    data.inputParameterChanges = &events.changes;
    data.numInputs = component->getBusCount(kAudio, kInput) > 0;
    for (auto dir : {kInput, kOutput}) {
      if (dir == kInput && !data.numInputs) {
        continue;
      }
      BusInfo info{};
      if (component->getBusInfo(kAudio, dir, 0, info) != kResultOk ||
          info.channelCount < 1 || info.channelCount > LAYOUT ||
          component->activateBus(kAudio, dir, 0, true) != kResultOk) {
        return false;
      }
      (dir == kInput ? input : bus).numChannels = info.channelCount;
    }
    node.num_inputs = data.numInputs;
    IAudioProcessor *p = nullptr;
    if (component->queryInterface(IAudioProcessor_iid, (void **)&p) !=
        kResultOk) {
      return false;
    }
    ProcessSetup setup{kRealtime, kSample32, BUF_SIZE, double(rate)};
    if (p->canProcessSampleSize(kSample32) != kResultOk ||
        p->setupProcessing(setup) != kResultOk ||
        component->setActive(true) != kResultOk) {
      p->release();
      return false;
    }
    auto result = p->setProcessing(true);
    if (result != kResultOk && result != kNotImplemented) {
      component->setActive(false);
      p->release();
      return false;
    }
    processor.store(p);
    return true;
  }
};

struct Plugin final : IHostApplication,
                      IPlugFrame,
                      IRunLoop,
                      IComponentHandler {
  AudioNode *audio = nullptr;
  bool keyboard = false;
  bool editor_focused = false;

  static constexpr char keys[] = "awsedftgyhujkolp";
  static constexpr int key_count = sizeof(keys) - 1;
  static constexpr int octave = 12;
  int base_note = 60;
  int pitches[key_count]{};
  bool z_down = false, x_down = false;

  template <typename Pressed> void update_keys(Pressed pressed) {
    const bool z = pressed('z'), x = pressed('x');
    int shift = int(x && !x_down) - int(z && !z_down);
    int next = base_note + shift * octave;
    if (next >= 0 && next + key_count <= midi_keys) {
      base_note = next;
    }
    z_down = z;
    x_down = x;

    // Keep held pitches across octave shifts, including overlapping keys.
    bool sounding[midi_keys]{};
    for (int i = 0; i < key_count; ++i) {
      if (!pressed(keys[i])) {
        pitches[i] = 0;
        continue;
      }
      if (!pitches[i]) {
        pitches[i] = base_note + i + 1;
      }
      sounding[pitches[i] - 1] = true;
    }
    constexpr double velocity = 0.6;
    const auto tick = get_current_sample();
    for (int pitch = 0; pitch < midi_keys; ++pitch) {
      audio->events.key(pitch, sounding[pitch] ? velocity : 0., tick);
    }
  }

  void play_keys() {
    auto *host = SDL_GetKeyboardFocus();
    const auto *state = host && !SDL_TextInputActive(host)
                            ? SDL_GetKeyboardState(nullptr)
                            : nullptr;
    char map[32]{};
    if (editor_focused && window) {
      XQueryKeymap(display, map);
    }
    update_keys([&](char key) {
      int letter = key - 'a';
      if (state && state[SDL_SCANCODE_A + letter]) {
        return true;
      }
      if (!editor_focused || !window) {
        return false;
      }
      auto code = XKeysymToKeycode(display, XK_a + letter);
      return (map[code / 8] & (1 << (code % 8))) != 0;
    });
  }
  Node *play() {
    if (audio) {
      return &audio->node;
    }
    auto next = std::make_unique<AudioNode>();
    if (init_audio() != 0 || !next->prepare(component, ctx_sample_rate())) {
      fprintf(stderr, "VST3 audio setup failed\n");
      return nullptr;
    }
    auto &events = next->events;
    events.param_count = controller->getParameterCount();
    events.params = std::make_unique<Events::Parameter[]>(events.param_count);
    for (int i = 0; i < events.param_count; ++i) {
      ParameterInfo info{};
      if (controller->getParameterInfo(i, info) != kResultOk) {
        continue;
      }
      events.params[i].id = info.id;
      events.params[i].valid = true;
    }
    if (!play_node(&next->node)) {
      next->stop(component);
      return nullptr;
    }
    audio = next.release();
    return &audio->node;
  }
  void *module = nullptr;
  bool (*exit_module)() = nullptr;
  IPluginFactory *factory = nullptr;
  IComponent *component = nullptr;
  IEditController *controller = nullptr;
  bool separate = false;
  IConnectionPoint *processor_port = nullptr, *editor_port = nullptr;
  IPlugView *view = nullptr;
  Display *display = nullptr;
  Window window = 0;
  Atom close_atom = 0;
  // JUCE registers several file descriptors per handler.
  std::multimap<IEventHandler *, int> handlers;
  std::map<ITimerHandler *, Timer> timers;

  // The UI loop owns the host until all plugin interfaces are released.
  uint32 addRef() override { return 1; }
  uint32 release() override { return 1; }
  tresult queryInterface(const TUID id, void **out) override {
    if (!memcmp(id, FUnknown_iid, sizeof(TUID)) ||
        !memcmp(id, IHostApplication_iid, sizeof(TUID))) {
      *out = static_cast<IHostApplication *>(this);
    } else if (!memcmp(id, IPlugFrame_iid, sizeof(TUID))) {
      *out = static_cast<IPlugFrame *>(this);
    } else if (!memcmp(id, IRunLoop_iid, sizeof(TUID))) {
      *out = static_cast<IRunLoop *>(this);
    } else if (!memcmp(id, IComponentHandler_iid, sizeof(TUID))) {
      *out = static_cast<IComponentHandler *>(this);
    } else {
      *out = nullptr;
      return kNoInterface;
    }
    return kResultOk;
  }
  tresult getName(String128 name) override {
    std::memcpy(name, u"Yalce", sizeof(u"Yalce"));
    return kResultOk;
  }
  tresult createInstance(TUID, TUID, void **out) override {
    *out = nullptr;
    return kNoInterface;
  }
  tresult beginEdit(ParamID) override { return kResultOk; }
  tresult endEdit(ParamID) override { return kResultOk; }
  tresult performEdit(ParamID id, ParamValue value) override {
    if (!audio) {
      return kResultFalse;
    }
    auto &events = audio->events;
    for (int i = 0; i < events.param_count; ++i) {
      if (events.params[i].valid && events.params[i].id == id) {
        return events.set(i, value, get_current_sample(), Action::Editor)
                   ? kResultOk
                   : kResultFalse;
      }
    }
    return kInvalidArgument;
  }
  tresult restartComponent(int32) override { return kNotImplemented; }
  tresult registerEventHandler(IEventHandler *h, int fd) override {
    handlers.emplace(h, fd);
    return kResultOk;
  }
  tresult unregisterEventHandler(IEventHandler *h) override {
    handlers.erase(h);
    return kResultOk;
  }
  tresult registerTimer(ITimerHandler *h, TimerInterval ms) override {
    std::chrono::milliseconds interval(ms);
    timers[h] = {interval, Clock::now() + interval};
    return kResultOk;
  }
  tresult unregisterTimer(ITimerHandler *h) override {
    timers.erase(h);
    return kResultOk;
  }

  bool load(std::filesystem::path path) {
    if (path.extension() == ".vst3") {
      path =
          path / "Contents" / "x86_64-linux" / (path.stem().string() + ".so");
    }
    // Vital can still run renderer code after ModuleExit returns.
    module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!module) {
      fprintf(stderr, "%s\n", dlerror());
      return false;
    }
    auto enter = (bool (*)(void *))dlsym(module, "ModuleEntry");
    auto get = (IPluginFactory * (*)()) dlsym(module, "GetPluginFactory");
    if (!enter || !get || !enter(module)) {
      return false;
    }
    exit_module = (bool (*)())dlsym(module, "ModuleExit");
    factory = get();
    if (!factory) {
      return false;
    }
    for (int i = 0; i < factory->countClasses(); i++) {
      PClassInfo info{};
      if (factory->getClassInfo(i, &info) != kResultOk ||
          strcmp(info.category, kVstAudioEffectClass)) {
        continue;
      }
      if (factory->createInstance(info.cid, IComponent_iid,
                                  (void **)&component) != kResultOk) {
        return false;
      }
      if (component->initialize(static_cast<IHostApplication *>(this)) !=
          kResultOk) {
        component->release();
        component = nullptr;
        return false;
      }
      if (component->queryInterface(IEditController_iid,
                                    (void **)&controller) != kResultOk) {
        TUID cid{};
        if (component->getControllerClassId(cid) != kResultOk ||
            factory->createInstance(cid, IEditController_iid,
                                    (void **)&controller) != kResultOk) {
          return false;
        }
        if (controller->initialize(static_cast<IHostApplication *>(this)) !=
            kResultOk) {
          return false;
        }
        separate = true;
        component->queryInterface(IConnectionPoint_iid,
                                  (void **)&processor_port);
        controller->queryInterface(IConnectionPoint_iid, (void **)&editor_port);
        if (processor_port && editor_port) {
          processor_port->connect(editor_port);
          editor_port->connect(processor_port);
        }
      }
      controller->setComponentHandler(this);
      return true;
    }
    return false;
  }

  tresult resizeView(IPlugView *v, ViewRect *r) override {
    if (!window || v != view || !r || r->getWidth() <= 0 ||
        r->getHeight() <= 0) {
      return kInvalidArgument;
    }
    XResizeWindow(display, window, r->getWidth(), r->getHeight());
    return view->onSize(r);
  }
  bool show() {
    if (window) {
      XMapRaised(display, window);
      return true;
    }
    if (!display) {
      display = XOpenDisplay(nullptr);
    }
    if (!display) {
      return false;
    }
    view = controller->createView(ViewType::kEditor);
    if (!view) {
      return false;
    }
    ViewRect r{};
    if (view->isPlatformTypeSupported(kPlatformTypeX11EmbedWindowID) !=
            kResultOk ||
        view->getSize(&r) != kResultOk || r.getWidth() <= 0 ||
        r.getHeight() <= 0) {
      hide();
      return false;
    }
    window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                 r.getWidth(), r.getHeight(), 0, 0, 0);
    close_atom = XInternAtom(display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(display, window, &close_atom, 1);
    XSelectInput(display, window, FocusChangeMask);
    XStoreName(display, window, "Yalce VST3");
    XSync(display, False);
    view->setFrame(this);
    if (view->attached(reinterpret_cast<void *>(window),
                       kPlatformTypeX11EmbedWindowID) != kResultOk) {
      XDestroyWindow(display, window);
      window = 0;
      hide();
      return false;
    }
    XMapRaised(display, window);
    return true;
  }
  void hide() {
    editor_focused = false;
    if (view) {
      if (window) {
        view->removed();
      }
      view->setFrame(nullptr);
      view->release();
      view = nullptr;
    }
    if (window) {
      XDestroyWindow(display, window);
      window = 0;
      XFlush(display);
    }
  }
  void tick() {
    if (audio) {
      auto &events = audio->events;
      for (int i = 0; i < events.param_count; ++i) {
        auto &param = events.params[i];
        if (param.display.load() < 0.) {
          continue;
        }
        double value = param.display.exchange(-1.);
        if (value >= 0) {
          controller->setParamNormalized(param.id, value);
        }
      }
    }
    if (audio && audio->failed.exchange(false)) {
      fprintf(stderr, "VST3 processing failed, output silenced\n");
    }
    while (display && XPending(display)) {
      XEvent e;
      XNextEvent(display, &e);
      if (e.xany.window == window &&
          (e.type == FocusIn || e.type == FocusOut) &&
          e.xfocus.detail != NotifyInferior) {
        editor_focused = e.type == FocusIn;
      }
      if (e.type == ClientMessage && e.xclient.window == window &&
          Atom(e.xclient.data.l[0]) == close_atom) {
        hide();
      }
    }
    if (keyboard && audio) {
      play_keys();
    }
    // Callbacks can unregister themselves or another handler.
    auto ready = handlers;
    for (auto [handler, fd] : ready) {
      pollfd p{fd, POLLIN, 0};
      if (handlers.count(handler) && poll(&p, 1, 0) > 0 &&
          (p.revents & POLLIN)) {
        handler->onFDIsSet(fd);
      }
    }
    auto pending = timers;
    for (auto [handler, t] : pending) {
      auto now = Clock::now();
      if (timers.count(handler) && now >= t.next) {
        timers[handler].next = now + t.interval;
        handler->onTimer();
      }
    }
  }
  ~Plugin() {
    if (audio) {
      audio->stop(component);
    }
    hide();
    if (processor_port && editor_port) {
      processor_port->disconnect(editor_port);
      editor_port->disconnect(processor_port);
    }
    if (processor_port) {
      processor_port->release();
    }
    if (editor_port) {
      editor_port->release();
    }
    if (controller) {
      controller->setComponentHandler(nullptr);
      if (separate) {
        controller->terminate();
      }
      controller->release();
    }
    if (component) {
      component->terminate();
      component->release();
    }
    if (factory) {
      factory->release();
    }
    if (exit_module) {
      exit_module();
    }
    if (module) {
      dlclose(module);
    }
    if (display) {
      XCloseDisplay(display);
    }
  }
};
} // namespace
extern "C" void *ylc_vst3_load(const char *path) {
  auto plugin = std::make_unique<Plugin>();
  if (!path || !plugin->load(path)) {
    fprintf(stderr, "VST3 load failed\n");
    return nullptr;
  }
  ylc_imgui_listener(
      plugin.get(), [](void *p) { static_cast<Plugin *>(p)->tick(); },
      [](void *p) { delete static_cast<Plugin *>(p); });
  return plugin.release();
}
extern "C" void ylc_vst3_show(void *plugin) {
  if (!plugin || !static_cast<Plugin *>(plugin)->show()) {
    fprintf(stderr, "Cannot open VST3 X11 editor\n");
  }
}
extern "C" Node *ylc_vst3_play(void *plugin) {
  return plugin ? static_cast<Plugin *>(plugin)->play() : nullptr;
}

extern "C" int ylc_vst3_note(Node *node, int pitch, double velocity,
                             double seconds) {
  if (!node || node->block_perform != AudioNode::render) {
    return 0;
  }
  return static_cast<AudioNode *>(node->state_ptr)
      ->events.note(pitch, velocity, seconds, audio_event_tick(get_tl_tick()));
}
extern "C" int ylc_vst3_param(Node *node, int index, double value) {
  if (!node || node->block_perform != AudioNode::render) {
    return 0;
  }
  return static_cast<AudioNode *>(node->state_ptr)
      ->events.set(index, value, audio_event_tick(get_tl_tick()),
                   Action::Parameter);
}
extern "C" void ylc_vst3_list(Plugin *plugin) {
  if (!plugin) {
    return;
  }
  auto *controller = plugin->controller;
  for (int i = 0; i < controller->getParameterCount(); ++i) {
    ParameterInfo info{};
    if (controller->getParameterInfo(i, info) != kResultOk) {
      continue;
    }
    printf("%d  ", i);
    for (auto c : info.title) {
      if (!c) {
        break;
      }
      putchar(c < 128 ? c : '?');
    }
    printf("  %.3f\n", controller->getParamNormalized(info.id));
  }
}
extern "C" void ylc_vst3_keyboard(Plugin *plugin) {
  if (plugin) {
    plugin->keyboard = true;
  }
}
