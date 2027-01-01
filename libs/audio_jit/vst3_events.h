#pragma once
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>

namespace {
using namespace Steinberg;
using namespace Steinberg::Vst;
constexpr int event_capacity = 256;
constexpr int midi_keys = 128;

template <class Interface, const TUID &uid> struct BlockList : Interface {
  // ProcessData borrows these interfaces for one block.
  uint32 addRef() override { return 1; }
  uint32 release() override { return 1; }
  tresult queryInterface(const TUID id, void **out) override {
    if (!memcmp(id, FUnknown_iid, sizeof(TUID)) ||
        !memcmp(id, uid, sizeof(TUID))) {
      *out = static_cast<Interface *>(this);
      return kResultOk;
    }
    *out = nullptr;
    return kNoInterface;
  }
};

struct Notes final : BlockList<IEventList, IEventList_iid> {
  Event events[event_capacity]{};
  int count = 0;
  int32 getEventCount() override { return count; }
  tresult getEvent(int32 i, Event &e) override {
    if (i < 0 || i >= count) {
      return kInvalidArgument;
    }
    e = events[i];
    return kResultOk;
  }
  tresult addEvent(Event &e) override {
    if (count == event_capacity) {
      return kResultFalse;
    }
    events[count++] = e;
    return kResultOk;
  }
};

struct Point {
  int32 offset;
  double value;
};
struct Values final : BlockList<IParamValueQueue, IParamValueQueue_iid> {
  ParamID id{};
  Point points[event_capacity];
  int count = 0;
  ParamID getParameterId() override { return id; }
  int32 getPointCount() override { return count; }
  tresult getPoint(int32 i, int32 &offset, double &value) override {
    if (i < 0 || i >= count) {
      return kInvalidArgument;
    }
    offset = points[i].offset;
    value = points[i].value;
    return kResultOk;
  }
  tresult addPoint(int32 offset, double value, int32 &index) override {
    if (count && points[count - 1].offset == offset) {
      --count;
    }
    if (count == event_capacity) {
      return kResultFalse;
    }
    index = count;
    points[count++] = {offset, value};
    return kResultOk;
  }
};

struct Changes final : BlockList<IParameterChanges, IParameterChanges_iid> {
  Values queues[event_capacity];
  int count = 0;
  int32 getParameterCount() override { return count; }
  IParamValueQueue *getParameterData(int32 i) override {
    return i >= 0 && i < count ? &queues[i] : nullptr;
  }
  IParamValueQueue *addParameterData(const ParamID &id, int32 &index) override {
    for (index = 0; index < count; ++index) {
      if (queues[index].id == id) {
        return &queues[index];
      }
    }
    if (count == event_capacity) {
      return nullptr;
    }
    auto &q = queues[count++];
    q.id = id;
    q.count = 0;
    return &q;
  }
};

enum class Action { On, Off, Parameter, Editor };
struct Message {
  uint64_t tick;
  Action action;
  uint32 id;
  double value;
};
struct Events {
  Notes notes;
  Changes changes;
  Message pending[event_capacity];
  int count = 0;
  std::mutex lock;
  bool accepts_notes = false;
  bool held[midi_keys]{};
  int reserved = 0;
  int rate = 0;
  struct Parameter {
    ParamID id;
    bool valid = false;
    std::atomic<double> display{-1.};
  };
  std::unique_ptr<Parameter[]> params;
  int param_count = 0;

  void insert(Message m) {
    int i = count++;
    while (i && pending[i - 1].tick > m.tick) {
      pending[i] = pending[i - 1];
      --i;
    }
    pending[i] = m;
  }
  void key(int pitch, double velocity, uint64_t tick) {
    if (!accepts_notes || pitch < 0 || pitch >= midi_keys) {
      return;
    }
    const bool down = velocity > 0;
    if (held[pitch] == down) {
      return;
    }
    std::lock_guard guard(lock);
    // Keep room for each release even during automation bursts.
    if (down && count + reserved + 2 > event_capacity) {
      return;
    }
    held[pitch] = down;
    reserved += down ? 1 : -1;
    insert({tick, down ? Action::On : Action::Off, uint32(pitch), velocity});
  }
  bool note(int pitch, double velocity, double seconds, uint64_t tick) {
    if (!accepts_notes || pitch < 0 || pitch >= midi_keys ||
        !(velocity > 0 && velocity <= 1) ||
        !(seconds > 0 && seconds * rate <= INT32_MAX)) {
      return false;
    }
    std::lock_guard guard(lock);
    if (count + reserved + 2 > event_capacity) {
      return false;
    }
    // Reserve the release even if the pattern stops before the note ends.
    insert({tick, Action::On, uint32(pitch), velocity});
    insert({tick + std::max(1LL, std::llround(seconds * rate)), Action::Off,
            uint32(pitch), 0.});
    return true;
  }
  bool set(int index, double value, uint64_t tick, Action action) {
    if (index < 0 || index >= param_count || !params[index].valid ||
        !(value >= 0 && value <= 1)) {
      return false;
    }
    std::lock_guard guard(lock);
    if (count + reserved >= event_capacity) {
      return false;
    }
    insert({tick, action, uint32(index), value});
    return true;
  }

  void collect(uint64_t start, int frames) {
    notes.count = changes.count = 0;
    std::unique_lock guard(lock, std::try_to_lock);
    if (!guard) {
      return;
    }
    int used = 0;
    while (used < count && pending[used].tick < start + frames) {
      auto m = pending[used++];
      int offset = m.tick > start ? int(m.tick - start) : 0;
      if (m.action == Action::Parameter || m.action == Action::Editor) {
        auto &param = params[m.id];
        int32 index;
        auto *queue = changes.addParameterData(param.id, index);
        queue->addPoint(offset, m.value, index);
        param.display.store(m.action == Action::Parameter ? m.value : -1.);
        continue;
      }
      Event event{};
      event.sampleOffset = offset;
      if (m.action == Action::On) {
        event.type = Event::kNoteOnEvent;
        event.noteOn = {0, int16(m.id), 0, float(m.value), 0, -1};
      } else {
        event.type = Event::kNoteOffEvent;
        event.noteOff = {0, int16(m.id), 0, -1, 0};
      }
      notes.addEvent(event);
    }
    if (used) {
      count -= used;
      std::move(pending + used, pending + used + count, pending);
    }
  }
};
} // namespace
