// gulfstream input (src\input): the pieces gameinput.dll is made of, shared with input_test.exe.
//
//   keymap     : keyboard + mouse -> one gamepad state, from a small text table (input_map.txt)
//   pad script : timed pad events for unattended runs (GULFSTREAM_PAD_SCRIPT)
//   gameinput  : the console's GameInput (v0, the title's header) answered by us, one pad fed by the sources above
//                and the host's real controllers (gameinput.cpp)
//
// Everything here is plain data and pure functions: parsed once, then evaluated on the title's polling thread with
// no allocation.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <GameInput.h>

namespace xin {

// --- pad targets: what a key, a mouse button or a script line can act on ---------------------------------------
// Buttons are GameInputGamepadButtons bits; the rest are axis directions and triggers, in the high bits.
enum Target : uint32_t {
    kLeftTrigger = 1u << 16,
    kRightTrigger = 1u << 17,
    kLeftUp = 1u << 18,
    kLeftDown = 1u << 19,
    kLeftLeft = 1u << 20,
    kLeftRight = 1u << 21,
    kRightUp = 1u << 22,
    kRightDown = 1u << 23,
    kRightLeft = 1u << 24,
    kRightRight = 1u << 25,
    kWalk = 1u << 26,        // while held: the left stick is scaled by `walk_scale`
    kButtonMask = 0xFFFFu,  // GameInputGamepadButtons
};
// "a", "lb", "left_up", ... -> bits (0 when unknown).
uint32_t target_from_name(const char* name);

// --- keyboard + mouse to pad ---------------------------------------------------------------------------------
enum MouseSource : uint32_t { kMouseLeft, kMouseRight, kMouseMiddle, kMouse4, kMouse5, kWheelUp, kWheelDown, kWheelLeft, kWheelRight, kMouseSources };

struct Keymap {
    uint32_t key[256] = {};                 // by Windows virtual-key code
    uint32_t mouse[kMouseSources] = {};
    bool mouse_to_right_stick = true;
    float mouse_sensitivity = 0.25f;        // stick deflection per 1000 mouse counts per second
    float mouse_min = 0.15f;                // smallest deflection once the mouse moves (the title's dead zone)
    float mouse_exponent = 1.0f;            // response curve on |deflection|
    float mouse_smoothing_ms = 15.0f;       // time constant of the smoothing (0: none)
    bool mouse_invert_y = false;
    bool mouse_capture = false;             // keep the cursor inside the game's window while it has the focus
    float walk_scale = 0.4f;
};
// Parses the table (format: see input_map.txt). Unknown names are reported in `errors` (one per line) and skipped.
bool keymap_parse(const char* text, Keymap* out, std::string* errors);
// The default table (the text of input_map.txt as shipped), for when no file is there.
const char* keymap_default_text();

// One sample of the keyboard and mouse.
struct KbmSample {
    uint8_t keys[16];       // virtual keys held
    uint32_t key_count;
    uint32_t mouse_buttons;  // GameInputMouseButtons
    int64_t dx, dy;         // mouse counts since the previous sample
    int64_t wheel_x, wheel_y;
    uint64_t dt_us;         // time since the previous sample
};
// What the mapping keeps between samples (the smoothed mouse).
struct KbmFilter {
    float rx = 0, ry = 0;
};
// The pad state the sample stands for. Pure apart from `filter`.
void kbm_to_pad(const Keymap& map, const KbmSample& sample, KbmFilter* filter, GameInputGamepadState* out);

// Several host keyboards and mice as one sample: the keys of every keyboard or-ed, the movement of every mouse summed
// (each mouse against its own last position, so that a key held on one keyboard or the motion of one mouse is not
// lost when another device reports), the buttons or-ed. Used on the sampling thread only (under the pad's lock).
struct KbmGather {
    static constexpr uint32_t kMice = 8;
    struct MouseBase {
        const void* device = nullptr;  // the host's device object the position belongs to (a key, not held)
        int64_t x = 0, y = 0, wheel_x = 0, wheel_y = 0;
    };
    MouseBase mice[kMice];
    uint64_t last_us = 0;  // the previous sample's time (0: none since the focus came)
    KbmSample sample{};

    void begin() { sample = {}; }
    void key(uint8_t vk) {
        if (!vk) return;
        for (uint32_t i = 0; i < sample.key_count; i++)
            if (sample.keys[i] == vk) return;
        if (sample.key_count < 16) sample.keys[sample.key_count++] = vk;
    }
    // Mouse `slot` (its place in the host's table) reported `m`; a new device in the slot starts a new baseline.
    void mouse(uint32_t slot, const void* device, const GameInputMouseState& m) {
        if (slot >= kMice) return;
        sample.mouse_buttons |= m.buttons;
        MouseBase& b = mice[slot];
        if (b.device == device) {
            sample.dx += m.positionX - b.x;
            sample.dy += m.positionY - b.y;
            sample.wheel_x += m.wheelX - b.wheel_x;
            sample.wheel_y += m.wheelY - b.wheel_y;
        }
        b = {device, m.positionX, m.positionY, m.wheelX, m.wheelY};
    }
    // The finished sample at `now`; dt is the time since the previous one (0 for the first: no velocity yet).
    const KbmSample& end(uint64_t now) {
        sample.dt_us = last_us && now > last_us ? now - last_us : 0;
        last_us = now;
        return sample;
    }
    // The focus went away: forget every position and the smoothed mouse, so that nothing moves when it comes back.
    void lose_focus(KbmFilter* filter) {
        for (MouseBase& b : mice) b = {};
        last_us = 0;
        *filter = {};
    }
};

// The host's devices of one kind as its device callback reports them (controllers, keyboards, mice): N slots.
// The host keeps one object per physical device and resurrects it when the same device comes back (same device id;
// a wired device in another port gets a new id and a new object), so a slot whose device went away is reused for a
// new one; the old object's reference is released only after every reader that may hold its pointer is done.
//   writers: the host's callback threads (update(), serialized by `write`); they never wait for readers;
//   readers: hold `readers` shared while they use the pointers (each() does);
//   reclaim(): releases dropped objects after a grace period: on a thread of ours that holds no other lock.
template <class D, uint32_t N>
struct DeviceTable {
    enum Change { kNew, kBack, kGone, kReplaced, kFull, kIgnored };
    std::atomic<D*> device[N]{};
    std::atomic<bool> connected[N]{};
    SRWLOCK readers = SRWLOCK_INIT;
    SRWLOCK write = SRWLOCK_INIT;
    D* retired[N]{};  // under `write`
    uint32_t retired_count = 0;
    std::atomic<uint32_t> full_said{0};

    Change update(D* d, bool now_connected, uint32_t* slot_out = nullptr) {
        AcquireSRWLockExclusive(&write);
        Change c = kIgnored;
        uint32_t slot = N;
        for (uint32_t i = 0; i < N && slot == N; i++)
            if (device[i].load() == d) slot = i, c = now_connected ? kBack : kGone, connected[i].store(now_connected);
        if (slot == N && now_connected) {
            for (uint32_t i = 0; i < N && slot == N; i++)
                if (!device[i].load()) slot = i, c = kNew;
            for (uint32_t i = 0; i < N && slot == N && retired_count < N; i++)
                if (!connected[i].load()) slot = i, c = kReplaced, retired[retired_count++] = device[i].load();
            if (slot == N) {
                c = kFull;
            } else {
                d->AddRef();  // kept while the device is in the table: the object is our key for it
                device[slot].store(d);
                connected[slot].store(true);
            }
        }
        ReleaseSRWLockExclusive(&write);
        if (slot_out) *slot_out = slot;
        return c;
    }
    // Calls f(slot, device) for every connected device, under `readers` shared.
    template <class F>
    void each(F&& f) {
        AcquireSRWLockShared(&readers);
        for (uint32_t i = 0; i < N; i++) {
            D* d = device[i].load(std::memory_order_acquire);
            if (d && connected[i].load(std::memory_order_relaxed)) f(i, d);
        }
        ReleaseSRWLockShared(&readers);
    }
    // Releases the objects dropped since the last call; returns how many.
    uint32_t reclaim() {
        D* list[N];
        AcquireSRWLockExclusive(&write);
        uint32_t n = retired_count;
        for (uint32_t i = 0; i < n; i++) list[i] = retired[i];
        retired_count = 0;
        ReleaseSRWLockExclusive(&write);
        if (!n) return 0;
        AcquireSRWLockExclusive(&readers);  // the grace period: a reader that saw an old pointer has finished
        ReleaseSRWLockExclusive(&readers);
        for (uint32_t i = 0; i < n; i++) list[i]->Release();
        return n;
    }
    uint32_t count() {
        uint32_t n = 0;
        for (uint32_t i = 0; i < N; i++) n += device[i].load() != nullptr;
        return n;
    }
};

// Buttons OR, each axis and trigger the one pushed further: two sources as one pad.
void pad_merge(GameInputGamepadState* into, const GameInputGamepadState& other);
bool pad_equal(const GameInputGamepadState& a, const GameInputGamepadState& b);

// --- pad script ------------------------------------------------------------------------------------------------
struct ScriptEvent {
    uint64_t at_us;      // from the start of its segment
    uint32_t segment;
    uint32_t line;
    enum Op : uint8_t { kPress, kRelease, kReleaseAll, kStick, kTrigger, kLog, kQuit } op;
    uint32_t mask;       // kPress / kRelease: target bits
    uint8_t which;       // kStick / kTrigger: 0 left, 1 right
    float x, y;          // kStick: x, y; kTrigger: x
    uint32_t text;       // kLog: index into texts
};
struct ScriptSegment {
    std::string wait_for;     // empty for the first: starts at t = 0
    uint64_t timeout_us = 0;  // 0: wait for ever
    bool quit_on_timeout = false;
    uint32_t line = 0;
};
struct PadScript {
    std::vector<ScriptSegment> segments;
    std::vector<ScriptEvent> events;  // sorted by (segment, at_us, line)
    std::vector<std::string> texts;
};
// Parses a script (format: README.md, section "Input"). Errors name the line; false when any.
bool script_parse(const char* text, PadScript* out, std::string* errors);

// Runs a parsed script against a clock: the state of the pad at any time, and the events that changed it.
// Not thread-safe by itself (gameinput.cpp holds the pad's lock around it).
class ScriptPlayer {
public:
    void start(const PadScript* script);
    // A segment's start (from the log watcher, or at a timeout). Segment 0 starts at 0.
    void start_segment(uint32_t segment, uint64_t at_us);
    bool segment_started(uint32_t segment) const;
    // When the segment started (us on the script's clock), UINT64_MAX while it waits (input_test reads it).
    uint64_t segment_origin(uint32_t segment) const { return segment < origin_.size() ? origin_[segment] : UINT64_MAX; }
    // Applies, in order, every event of a started segment due at or before `now_us`; for each one that changes the
    // pad calls on_change(time of the event, new state). Returns the number of events applied. kQuit and kLog are
    // reported through on_quit / on_log.
    template <class Change, class Log, class Quit>
    uint32_t advance(uint64_t now_us, Change&& on_change, Log&& on_log, Quit&& on_quit);
    const GameInputGamepadState& state() const { return state_; }
    // The earliest pending event time of started segments (UINT64_MAX when none): when to look again. A quit is an
    // event like any other, so this is also when a quit is due (no scan of the events behind the cursors).
    uint64_t next_due() const;
    uint32_t applied() const { return applied_; }
    bool finished() const;

private:
    const PadScript* script_ = nullptr;
    std::vector<uint32_t> cursor_;        // next event per segment (index into events)
    std::vector<uint32_t> end_;           // one past the segment's last event
    std::vector<uint64_t> origin_;        // segment start, UINT64_MAX until started
    GameInputGamepadState state_{};
    uint32_t held_ = 0;                   // target bits held by press events
    float sx_[2] = {}, sy_[2] = {}, tv_[2] = {};  // explicit stick and trigger values (left, right)
    uint32_t applied_ = 0;
    void apply(const ScriptEvent& e);
};

template <class Change, class Log, class Quit>
uint32_t ScriptPlayer::advance(uint64_t now_us, Change&& on_change, Log&& on_log, Quit&& on_quit) {
    if (!script_) return 0;
    uint32_t n = 0;
    for (;;) {
        // The earliest due event over all started segments (a handful: a linear look is the cheapest).
        uint32_t best = UINT32_MAX;
        uint64_t best_at = UINT64_MAX;
        for (uint32_t s = 0; s < cursor_.size(); s++) {
            if (origin_[s] == UINT64_MAX || cursor_[s] == end_[s]) continue;
            uint64_t at = origin_[s] + script_->events[cursor_[s]].at_us;
            if (at <= now_us && at < best_at) best_at = at, best = s;
        }
        if (best == UINT32_MAX) return n;
        const ScriptEvent& e = script_->events[cursor_[best]++];
        n++;
        applied_++;
        if (e.op == ScriptEvent::kQuit) {
            on_quit(best_at, e);
            continue;
        }
        if (e.op == ScriptEvent::kLog) {
            on_log(best_at, e);
            continue;
        }
        GameInputGamepadState before = state_;
        apply(e);
        if (!pad_equal(before, state_)) on_change(best_at, state_);
    }
}

}  // namespace xin
