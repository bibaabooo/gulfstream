// input_test.exe: the keyboard/mouse table, the pad script, and our gameinput.dll as the title calls it.
//
//   input_test            all checks (built and run by build.cmd); the module is loaded with a pad script of its own
//   input_test --host     the module on the host's real devices: what it costs per call when it samples them
//   input_test --child <mode>  (internal) one scenario in its own process, with its own pad script and switches
//                         (the audit's findings: host + script, a full ring, many threads, segment order, unload, ...)
#include "xl.h"
#include "input.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

using namespace xin;

static int g_checks = 0, g_failed = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failed++;                                                          \
            printf("FAILED line %d: %s\n", __LINE__, #cond);                     \
        }                                                                        \
    } while (0)
static bool near_(float a, float b, float eps = 1e-4f) { return fabsf(a - b) <= eps; }

static std::wstring here() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p;
    return s.substr(0, s.find_last_of(L'\\'));
}
static std::string read_all(const std::wstring& path) {  // also a log that is being written (fopen would deny that)
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    std::string s;
    char b[65536];
    DWORD n;
    while (ReadFile(f, b, sizeof b, &n, nullptr) && n) s.append(b, n);
    CloseHandle(f);
    return s;
}
static void write_all(const std::wstring& path, const char* text) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f) return;
    fputs(text, f);
    fclose(f);
}
static double qpc_us() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1e6 / double(f.QuadPart);
}

// --- waiting for a state, not for the clock --------------------------------------------------------------------------
// This test runs on a PC that is often busy (build steps, other jobs, the game): this thread or the module's may run
// tens or hundreds of ms late. Nothing here assumes that something happened by a wall-clock time:
//   - every step waits for the state it needs, bounded (kBoundMs; then a FAILED line naming what did not come);
//   - timed script events are counted from a segment that starts on a log line this test writes once it is ready
//     (`after "input_test: go"`), and the segment's exact start comes from the module (XlInputSegmentStart), so every
//     event's reading is checked against its exact time however late anything ran;
//   - a check that needs the history of the last 0.5 s (the console's limit) is judged only when this thread ran in
//     time for it: otherwise the scenario is played again (at most 3 times; a child says so with exit code 2), so
//     only a machine that kept the test from running for half a second three times running fails it.
constexpr int kBoundMs = 3000;
template <class F>
static bool wait_for(const char* what, F&& cond, int bound_ms = kBoundMs) {
    const double end = qpc_us() + bound_ms * 1000.0;
    for (;;) {
        if (cond()) return true;  // looked at once more after a late wake, before the bound is judged
        if (qpc_us() > end) {
            printf("FAILED wait: %s did not happen within %d ms\n", what, bound_ms);
            return false;
        }
        Sleep(1);
    }
}
constexpr int kInconclusive = 2;  // a child's exit code: this thread ran too late to judge; the parent plays it again
using SegmentStartFn = uint64_t (*)(uint32_t);

// --- the table ---------------------------------------------------------------------------------------------------
static void test_keymap() {
    Keymap builtin, shipped;
    std::string errors;
    CHECK(keymap_parse(keymap_default_text(), &builtin, &errors));
    CHECK(errors.empty());
    std::string file = read_all(here() + L"\\..\\src\\input\\input_map.txt");  // the shipped one (run\ holds the user's copy)
    CHECK(!file.empty());
    errors.clear();
    CHECK(keymap_parse(file.c_str(), &shipped, &errors));
    if (!errors.empty()) printf("%s", errors.c_str());
    // the shipped file and the built-in table say the same
    CHECK(!memcmp(builtin.key, shipped.key, sizeof builtin.key));
    CHECK(!memcmp(builtin.mouse, shipped.mouse, sizeof builtin.mouse));
    CHECK(builtin.mouse_sensitivity == shipped.mouse_sensitivity && builtin.mouse_min == shipped.mouse_min &&
          builtin.mouse_exponent == shipped.mouse_exponent && builtin.mouse_smoothing_ms == shipped.mouse_smoothing_ms &&
          builtin.mouse_invert_y == shipped.mouse_invert_y && builtin.mouse_capture == shipped.mouse_capture && builtin.walk_scale == shipped.walk_scale);
    const Keymap& m = shipped;
    CHECK(m.key['W'] == kLeftUp && m.key[VK_LSHIFT] == GameInputGamepadA && m.key[VK_RSHIFT] == GameInputGamepadA && m.key[VK_SHIFT] == GameInputGamepadA);
    CHECK(m.key[VK_ESCAPE] == GameInputGamepadMenu && m.mouse[kMouseLeft] == kRightTrigger && m.key[VK_UP] == GameInputGamepadDPadUp);

    // errors name the line and skip it
    Keymap bad;
    errors.clear();
    CHECK(!keymap_parse("W = left_up\nNoSuchKey = a\nE = nothing\nmouse_min = abc\nX\n", &bad, &errors));
    CHECK(bad.key['W'] == kLeftUp && bad.key['E'] == 0);
    CHECK(errors.find("line 2") != std::string::npos && errors.find("line 3") != std::string::npos && errors.find("line 4") != std::string::npos &&
          errors.find("line 5") != std::string::npos);
    errors.clear();
    CHECK(keymap_parse("E = a b\nmouse = off\nF5 = menu\nNumpad8 = left_up\nWheelUp = dpad_up\n", &bad, &errors));
    CHECK(bad.key['E'] == (GameInputGamepadA | GameInputGamepadB) && !bad.mouse_to_right_stick && bad.key[VK_F5] == GameInputGamepadMenu &&
          bad.key[VK_NUMPAD8] == kLeftUp && bad.mouse[kWheelUp] == GameInputGamepadDPadUp);

    // samples -> pad
    KbmFilter filter;
    GameInputGamepadState p;
    KbmSample s{};
    s.keys[s.key_count++] = 'W';
    kbm_to_pad(m, s, &filter, &p);
    CHECK(near_(p.leftThumbstickY, 1) && near_(p.leftThumbstickX, 0) && p.buttons == 0);
    s.keys[s.key_count++] = 'D';
    kbm_to_pad(m, s, &filter, &p);
    CHECK(near_(p.leftThumbstickX, 0.70710678f) && near_(p.leftThumbstickY, 0.70710678f));
    s.keys[s.key_count++] = VK_LMENU;
    kbm_to_pad(m, s, &filter, &p);
    CHECK(near_(p.leftThumbstickX, 0.70710678f * 0.4f) && near_(p.leftThumbstickY, 0.70710678f * 0.4f));
    s = {};
    s.keys[s.key_count++] = 'A';
    s.keys[s.key_count++] = 'D';  // both: they cancel, as on a pad with both directions held
    s.keys[s.key_count++] = VK_LSHIFT;
    s.keys[s.key_count++] = VK_SPACE;
    s.mouse_buttons = GameInputMouseLeftButton | GameInputMouseRightButton;
    kbm_to_pad(m, s, &filter, &p);
    CHECK(near_(p.leftThumbstickX, 0) && p.buttons == (GameInputGamepadA | GameInputGamepadX) && p.rightTrigger == 1 && p.leftTrigger == 1);

    // the mouse: fast -> full deflection; slow -> past the dead zone; standing -> back to 0; up is +y
    filter = {};
    s = {};
    s.dx = 100;
    s.dt_us = 10000;  // 10000 counts/s
    kbm_to_pad(m, s, &filter, &p);
    CHECK(near_(p.rightThumbstickX, 1) && near_(p.rightThumbstickY, 0));
    filter = {};
    s.dx = 4;
    s.dy = 0;
    s.dt_us = 33333;  // 120 counts/s: 0.03 before shaping
    kbm_to_pad(m, s, &filter, &p);
    CHECK(p.rightThumbstickX > 0.15f && p.rightThumbstickX < 0.2f);
    s.dx = 0;
    for (int i = 0; i < 10; i++) kbm_to_pad(m, s, &filter, &p);
    CHECK(p.rightThumbstickX == 0 && p.rightThumbstickY == 0);
    filter = {};
    s.dx = 0;
    s.dy = -50;  // the mouse moves up
    s.dt_us = 16000;
    kbm_to_pad(m, s, &filter, &p);
    CHECK(p.rightThumbstickY > 0.5f && near_(p.rightThumbstickX, 0));
    Keymap inverted = m;
    inverted.mouse_invert_y = true;
    filter = {};
    kbm_to_pad(inverted, s, &filter, &p);
    CHECK(p.rightThumbstickY < -0.5f);
    // keys and the mouse on the same stick: the further one
    filter = {};
    s = {};
    s.keys[s.key_count++] = 'J';  // right_left
    s.dx = 3;
    s.dt_us = 33333;
    kbm_to_pad(m, s, &filter, &p);
    CHECK(near_(p.rightThumbstickX, -1));

    // merging two pads
    GameInputGamepadState a{}, b{};
    a.buttons = GameInputGamepadA;
    a.leftThumbstickX = 0.3f;
    a.rightTrigger = 0.2f;
    b.buttons = GameInputGamepadB;
    b.leftThumbstickX = -0.6f;
    b.rightTrigger = 0.1f;
    pad_merge(&a, b);
    CHECK(a.buttons == (GameInputGamepadA | GameInputGamepadB) && near_(a.leftThumbstickX, -0.6f) && near_(a.rightTrigger, 0.2f));

    // cost of one mapping (the title's thread pays this once per sample)
    filter = {};
    s = {};
    s.keys[s.key_count++] = 'W';
    s.keys[s.key_count++] = VK_LSHIFT;
    s.dx = 7;
    s.dy = -3;
    s.dt_us = 16666;
    double t0 = qpc_us();
    float sink = 0;
    for (int i = 0; i < 1000000; i++) {
        kbm_to_pad(m, s, &filter, &p);
        sink += p.rightThumbstickX;
    }
    printf("keymap: one keyboard+mouse sample -> pad: %.3f us (%g)\n", (qpc_us() - t0) / 1e6, sink > 0 ? 1.0 : 0.0);

    // Several keyboards and mice as one sample (audit 2: the host's newest report of ANY keyboard or mouse lost a
    // key held on another keyboard, and the motion of a mouse whenever another one reported).
    int dev_a, dev_b, dev_c;
    KbmGather g;
    g.begin();
    g.key('W');
    g.key(VK_LSHIFT);  // the second keyboard
    g.key('W');        // held on both: once
    g.key(0);
    CHECK(g.sample.key_count == 2 && g.sample.keys[0] == 'W' && g.sample.keys[1] == VK_LSHIFT);
    GameInputMouseState ma{}, mb{};
    ma.positionX = 1000;
    mb.positionX = -500;
    mb.positionY = 70;
    g.begin();
    g.mouse(0, &dev_a, ma);
    g.mouse(1, &dev_b, mb);
    const KbmSample& k0 = g.end(1000000);
    CHECK(k0.dx == 0 && k0.dy == 0 && k0.dt_us == 0);  // the first sample only sets each mouse's baseline
    ma.positionX = 1010;
    mb.positionX = -480;
    mb.positionY = 60;
    mb.buttons = GameInputMouseLeftButton;
    g.begin();
    g.mouse(0, &dev_a, ma);
    g.mouse(1, &dev_b, mb);
    const KbmSample& k1 = g.end(1016000);
    CHECK(k1.dx == 30 && k1.dy == -10 && k1.dt_us == 16000 && k1.mouse_buttons == GameInputMouseLeftButton);  // both mice, summed
    g.begin();
    g.mouse(0, &dev_c, ma);  // another device in slot 0: a new baseline, no jump
    g.mouse(1, &dev_b, mb);
    CHECK(g.end(1032000).dx == 0);

    // The focus goes away while the mouse moves fast and comes back with the mouse standing (audit 9: the smoothed
    // mouse survived the focus loss and the camera turned at full speed after the focus came back).
    {
        KbmGather k;
        KbmFilter f;
        GameInputMouseState mm{};
        uint64_t now = 5000000;
        for (int i = 0; i < 6; i++) {
            k.begin();
            mm.positionX += 400;
            k.mouse(0, &dev_a, mm);
            kbm_to_pad(m, k.end(now += 16667), &f, &p);
        }
        CHECK(near_(p.rightThumbstickX, 1));
        k.lose_focus(&f);
        float worst = 0;
        for (int i = 0; i < 5; i++) {
            k.begin();
            k.mouse(0, &dev_a, mm);  // standing
            kbm_to_pad(m, k.end(now += 16667), &f, &p);
            worst = std::max(worst, fabsf(p.rightThumbstickX));
        }
        printf("keymap: the mouse after the focus came back (standing): right stick at most %.2f\n", worst);
        CHECK(worst == 0);
    }
}

// --- the host's device table (audit 15) -----------------------------------------------------------------------------
struct FakeDevice {
    std::atomic<long> refs{0};
    ULONG AddRef() { return ULONG(++refs); }
    ULONG Release() { return ULONG(--refs); }
};
static void test_device_table() {
    using T = DeviceTable<FakeDevice, 2>;
    T t;
    FakeDevice a, b, c, d;
    CHECK(t.update(&a, true) == T::kNew && a.refs == 1);
    CHECK(t.update(&a, false) == T::kGone);
    CHECK(t.update(&a, true) == T::kBack && a.refs == 1);  // the host resurrects the same object: no second reference
    CHECK(t.update(&b, true) == T::kNew);
    CHECK(t.update(&c, true) == T::kFull && c.refs == 0);  // both slots connected: not taken (said once by the module)
    CHECK(t.update(&a, false) == T::kGone);
    uint32_t slot = 9;
    CHECK(t.update(&c, true, &slot) == T::kReplaced && slot == 0 && c.refs == 1 && a.refs == 1);  // a: released after the grace period
    int seen = 0;
    t.each([&](uint32_t, FakeDevice* x) {
        seen++;
        CHECK(x == &b || x == &c);
    });
    CHECK(seen == 2);
    CHECK(t.reclaim() == 1 && a.refs == 0 && t.reclaim() == 0);
    CHECK(t.update(&d, false) == T::kIgnored && t.count() == 2);
    // The grace period: a reader inside each() keeps a dropped object alive until it is done. The reader stays inside
    // until this thread lets it go (an event, not a sleep: under load a sleeping reader could be done before reclaim()
    // even starts), and reclaim() runs on a thread of its own, so this one can look while it must wait.
    CHECK(t.update(&b, false) == T::kGone);
    static T* s_table;
    static FakeDevice* s_dropped;
    static HANDLE s_inside, s_let_go;
    static std::atomic<long> s_refs_seen{-1};
    static std::atomic<long> s_reclaimed{-1};
    s_table = &t;
    s_dropped = &b;
    s_inside = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s_let_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE reader = CreateThread(nullptr, 0, [](void*) -> DWORD {
        s_table->each([&](uint32_t, FakeDevice*) {
            SetEvent(s_inside);
            WaitForSingleObject(s_let_go, 10000);
            s_refs_seen = s_dropped->refs.load();  // the reader could still be using the dropped object here
        });
        return 0;
    }, nullptr, 0, nullptr);
    CHECK(WaitForSingleObject(s_inside, 10000) == WAIT_OBJECT_0);
    CHECK(t.update(&d, true) == T::kReplaced && d.refs == 1);
    HANDLE reclaimer = CreateThread(nullptr, 0, [](void*) -> DWORD {
        s_reclaimed = long(s_table->reclaim());
        return 0;
    }, nullptr, 0, nullptr);
    // whatever the scheduler does, reclaim() cannot be through while the reader is inside
    bool through_early = WaitForSingleObject(reclaimer, 50) == WAIT_OBJECT_0;
    CHECK(!through_early && b.refs == 1 && s_reclaimed == -1);
    SetEvent(s_let_go);
    CHECK(WaitForSingleObject(reclaimer, 10000) == WAIT_OBJECT_0 && WaitForSingleObject(reader, 10000) == WAIT_OBJECT_0);
    CloseHandle(reclaimer);
    CloseHandle(reader);
    CloseHandle(s_inside);
    CloseHandle(s_let_go);
    CHECK(s_reclaimed == 1 && b.refs == 0 && s_refs_seen == 1);  // released only after the reader was done
}

// --- the script, without the module ------------------------------------------------------------------------------
static void test_script() {
    PadScript s;
    std::string errors;
    const char* text =
        "# a comment\n"
        "at 1 press a\n"
        "at 1.5 release a\n"
        "every 2 from 2 to 10 tap x 0.1\n"
        "at 3 stick right 0.25 0 for 4\n"
        "at 3 trigger left 0.5\n"
        "at 12 log hello there\n"
        "after \"marker one\" timeout 30\n"
        "at 0.5 press left_up\n"
        "at 1 release all\n"
        "at 2 quit\n";
    CHECK(script_parse(text, &s, &errors));
    if (!errors.empty()) printf("%s", errors.c_str());
    CHECK(s.segments.size() == 2 && s.segments[1].wait_for == "marker one" && s.segments[1].timeout_us == 30000000);
    // 2 (a) + 5 taps * 2 + 2 (stick and its end) + 1 (trigger) + 1 (log) | 1 + 1 + 1
    CHECK(s.events.size() == 16 + 3);
    CHECK(s.texts.size() == 1 && s.texts[0] == "hello there");
    for (size_t i = 1; i < s.events.size(); i++)
        CHECK(s.events[i - 1].segment < s.events[i].segment || (s.events[i - 1].segment == s.events[i].segment && s.events[i - 1].at_us <= s.events[i].at_us));

    ScriptPlayer p;
    p.start(&s);
    std::vector<std::pair<uint64_t, GameInputGamepadState>> changes;
    int logs = 0, quits = 0;
    auto run = [&](uint64_t t) {
        return p.advance(t, [&](uint64_t at, const GameInputGamepadState& st) { changes.push_back({at, st}); }, [&](uint64_t, const ScriptEvent&) { logs++; },
                         [&](uint64_t, const ScriptEvent&) { quits++; });
    };
    run(999999);
    CHECK(changes.empty() && p.next_due() == 1000000);
    run(1000000);
    CHECK(changes.size() == 1 && changes[0].first == 1000000 && changes[0].second.buttons == GameInputGamepadA);
    run(3050000);  // release a 1.5; tap x 2.0/2.1; stick and trigger at 3
    CHECK(changes.size() == 6);
    CHECK(changes[1].first == 1500000 && changes[1].second.buttons == 0);
    CHECK(changes[2].first == 2000000 && changes[2].second.buttons == GameInputGamepadX);
    CHECK(changes[3].first == 2100000 && changes[3].second.buttons == 0);
    CHECK(changes[4].first == 3000000 && near_(changes[4].second.rightThumbstickX, 0.25f));
    CHECK(changes[5].first == 3000000 && near_(changes[5].second.leftTrigger, 0.5f) && near_(changes[5].second.rightThumbstickX, 0.25f));
    run(7000000);  // stick ends at 7
    CHECK(near_(p.state().rightThumbstickX, 0) && near_(p.state().leftTrigger, 0.5f));
    run(20000000);
    CHECK(logs == 1 && quits == 0 && !p.finished() && p.next_due() == UINT64_MAX);  // segment 1 waits
    p.start_segment(1, 20000000);
    CHECK(p.next_due() == 20500000);
    run(20500000);
    CHECK(near_(p.state().leftThumbstickY, 1));
    run(21000000);
    CHECK(p.next_due() == 22000000);  // a quit is an event like any other: the next due time, no scan for it
    run(22000000);
    CHECK(quits == 1 && p.finished() && p.state().buttons == 0 && near_(p.state().leftTrigger, 0) && near_(p.state().leftThumbstickY, 0));

    // the shipped scripts parse
    for (const wchar_t* name : {L"start.pad", L"turn.pad", L"smoke.pad"}) {
        std::string body = read_all(here() + L"\\..\\src\\input\\scripts\\" + name);
        errors.clear();
        PadScript shipped;
        CHECK(!body.empty() && script_parse(body.c_str(), &shipped, &errors) && !shipped.events.empty());
        if (!errors.empty()) printf("%ls: %s", name, errors.c_str());
        bool quits = false;
        for (const ScriptEvent& e : shipped.events) quits = quits || e.op == ScriptEvent::kQuit;
        CHECK(quits);
    }
    // ... and those that run until the launcher ends the run (no quit): parsed, with their `after` segments
    for (const wchar_t* name : {L"ingame.pad", L"firstrun.pad"}) {
        std::string body = read_all(here() + L"\\..\\src\\input\\scripts\\" + name);
        errors.clear();
        PadScript shipped;
        CHECK(!body.empty() && script_parse(body.c_str(), &shipped, &errors) && !shipped.events.empty());
        if (!errors.empty()) printf("%ls: %s", name, errors.c_str());
    }

    // errors name their lines
    errors.clear();
    CHECK(!script_parse("at x press a\nat 1 press nothing\nat 1 stick middle 0 0\nat 1 stick left 2 0\nbefore 3\nafter nothing\nat 1 tap a 0.1 extra\n", &s, &errors));
    for (int line = 1; line <= 7; line++) CHECK(errors.find("line " + std::to_string(line) + ":") != std::string::npos);
}

// --- the module, with a pad script of its own (t = 0 is the start of this process) --------------------------------
using CreateFn = HRESULT(WINAPI*)(IGameInput**);
using CountersFn = void (*)(long long*, unsigned);

static void test_module(HMODULE dll, const std::wstring& log_path) {
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(dll, MAKEINTRESOURCEA(1)));
    auto counters = reinterpret_cast<CountersFn>(GetProcAddress(dll, "XlInputCounters"));
    auto start_of = reinterpret_cast<uint64_t (*)()>(GetProcAddress(dll, "XlInputProcessStart"));
    auto segment_start = reinterpret_cast<SegmentStartFn>(GetProcAddress(dll, "XlInputSegmentStart"));
    CHECK(create && counters && start_of && segment_start);
    if (!create || !counters || !start_of || !segment_start) return;
    IGameInput* gi = nullptr;
    CHECK(SUCCEEDED(create(&gi)) && gi);
    const uint64_t t0 = start_of();
    auto t = [&]() { return gi->GetCurrentTimestamp() - t0; };

    // devices, as the title lists them
    struct Seen {
        int count = 0;
        IGameInputDevice* last = nullptr;
    } pads, keyboards;
    auto cb = [](GameInputCallbackToken, void* ctx, IGameInputDevice* d, uint64_t, GameInputDeviceStatus cur, GameInputDeviceStatus) {
        auto* s = static_cast<Seen*>(ctx);
        s->count++;
        s->last = d;
        CHECK(cur & GameInputDeviceConnected);
    };
    GameInputCallbackToken tp = 0, tk = 0;
    CHECK(SUCCEEDED(gi->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceConnected, GameInputBlockingEnumeration, &pads, cb, &tp)));
    CHECK(SUCCEEDED(gi->RegisterDeviceCallback(nullptr, GameInputKindKeyboard, GameInputDeviceConnected, GameInputBlockingEnumeration, &keyboards, cb, &tk)));
    CHECK(pads.count == 1 && keyboards.count == 0 && tp && tk && tp != tk);
    IGameInputDevice* pad = pads.last;
    pad->AddRef();
    const GameInputDeviceInfo* info = pad->GetDeviceInfo();
    CHECK(info->vendorId == 0x045E && info->productId == 0x0B12 && info->deviceFamily == GameInputFamilyXboxOne && (info->supportedInput & GameInputKindGamepad));
    CHECK(info->gamepadInfo && info->gamepadInfo->aButtonLabel == GameInputLabelXboxA && info->displayName && info->displayName->data);
    CHECK(pad->GetDeviceStatus() & GameInputDeviceConnected);
    IGameInputDevice* found = nullptr;
    CHECK(SUCCEEDED(gi->FindDeviceFromId(&info->deviceId, &found)) && found == pad);
    if (found) found->Release();

    // the current reading before the script's first event (every segment waits for a line in the log): neutral
    IGameInputReading* r = nullptr;
    CHECK(SUCCEEDED(gi->GetCurrentReading(GameInputKindGamepad, pad, &r)) && r);
    GameInputGamepadState st{};
    CHECK(r && r->GetGamepadState(&st) && st.buttons == 0 && r->GetInputKind() & GameInputKindGamepad);
    IGameInputDevice* of = nullptr;
    r->GetDevice(&of);
    CHECK(of == pad);
    of->Release();
    r->Release();
    CHECK(gi->GetCurrentReading(GameInputKindKeyboard, nullptr, &r) == GAMEINPUT_E_READING_NOT_FOUND && !r);

    // A segment that waits for a line in the log (the script, written by main: B 0.1 s after the marker; B stays).
    const uint64_t marker_at = t();
    xl::log("input_test: marker for the pad script");
    CHECK(wait_for("the segment after the marker", [&] { return segment_start(1) != UINT64_MAX; }));
    const uint64_t marked = segment_start(1);
    IGameInputReading* b_reading = nullptr;
    CHECK(wait_for("B (0.1 s after the marker)", [&] {
        IGameInputReading* x = nullptr;
        GameInputGamepadState s{};
        if (FAILED(gi->GetCurrentReading(GameInputKindGamepad, pad, &x))) return false;
        if (x->GetGamepadState(&s) && s.buttons == GameInputGamepadB) return b_reading = x, true;
        x->Release();
        return false;
    }));
    if (!b_reading) return;
    // the segment starts when the log is looked at (10 times a second) after the line was written, never before it;
    // its event carries the segment's start + 0.1 s exactly
    CHECK(marked != UINT64_MAX && marked >= marker_at && b_reading->GetTimestamp() == t0 + marked + 100000);
    const double lag = double(marked) - double(marker_at);
    printf("pad script: the segment after the log line started %.1f ms after the line was written\n", lag / 1000.0);
    CHECK(lag < 150000);
    const uint64_t b_at = b_reading->GetTimestamp();
    b_reading->Release();

    // Timed events and the history: press a, stick right 0.2 / 0.4 / 0.6 at +0.10 / 0.12 / 0.14 s, release a at
    // +0.16, in a segment that starts on "input_test: attempt-go" (three such segments: an attempt this thread was
    // too late to judge is played again by the next one).
    const uint64_t offs[5] = {0, 100000, 120000, 140000, 160000};
    const float xs[5] = {0, 0.2f, 0.4f, 0.6f, 0.6f};
    const uint32_t bs[5] = {GameInputGamepadA | GameInputGamepadB, GameInputGamepadA | GameInputGamepadB, GameInputGamepadA | GameInputGamepadB,
                            GameInputGamepadA | GameInputGamepadB, GameInputGamepadB};
    int attempts = 0;
    bool judged = false;
    uint64_t before_at = b_at;  // the newest reading before the attempt
    for (int k = 0; k < 3 && !judged; k++) {
        attempts++;
        struct Verdict {  // this attempt's checks: counted only when it is judged
            int checks = 0;
            std::vector<std::string> failed;
            void check(bool ok, int line, const char* what) {
                checks++;
                if (!ok) failed.push_back("line " + std::to_string(line) + ": " + what);
            }
        } v;
#define ACHECK(cond) v.check(!!(cond), __LINE__, #cond)
        xl::log("input_test: attempt-go");
        const uint32_t seg = 2 + k;
        if (!wait_for("the attempt's segment", [&] { return segment_start(seg) != UINT64_MAX; })) {
            CHECK(false);
            break;
        }
        const uint64_t base = t0 + segment_start(seg);
        // every current reading seen meanwhile is the one before the attempt or an event's, with the event's exact time
        int unknown = 0, seen = 0;
        ACHECK(wait_for("the attempt's last event", [&] {
            IGameInputReading* x = nullptr;
            GameInputGamepadState s{};
            if (FAILED(gi->GetCurrentReading(GameInputKindGamepad, pad, &x))) return false;
            x->GetGamepadState(&s);
            uint64_t at = x->GetTimestamp();
            bool known = at == before_at;
            for (int j = 0; j < 5 && !known; j++)  // (a later attempt starts with the stick where the one before left it)
                known = at == base + offs[j] && s.buttons == bs[j] && near_(s.rightThumbstickX, j == 0 && k > 0 ? xs[4] : xs[j]);
            unknown += !known;
            seen++;
            x->Release();
            return at == base + offs[4];
        }));
        ACHECK(unknown == 0 && seen > 0);
        // the history, from the first event's reading (the newest at or before its time) forward
        IGameInputReading* ref = nullptr;
        ACHECK(SUCCEEDED(gi->GetTemporalReading(base, pad, &ref)) && ref);
        if (ref) {
            ACHECK(ref->GetTimestamp() == base);  // the event's time, not the time of a call
            ACHECK(ref->GetGamepadState(&st) && st.buttons == bs[0]);
            IGameInputReading* walk = ref;
            walk->AddRef();
            for (int i = 1; i < 5; i++) {
                IGameInputReading* next = nullptr;
                HRESULT hr = gi->GetNextReading(walk, GameInputKindGamepad, pad, &next);
                ACHECK(SUCCEEDED(hr) && next);
                if (!next) break;
                ACHECK(next->GetTimestamp() == base + offs[i]);
                ACHECK(next->GetGamepadState(&st) && near_(st.rightThumbstickX, xs[i]) && st.buttons == bs[i]);
                ACHECK(next->GetSequenceNumber(GameInputKindGamepad) == walk->GetSequenceNumber(GameInputKindGamepad) + 1);
                walk->Release();
                walk = next;
            }
            IGameInputReading* none = nullptr;
            ACHECK(gi->GetNextReading(walk, GameInputKindGamepad, pad, &none) == GAMEINPUT_E_READING_NOT_FOUND && !none);
            IGameInputReading* prev = nullptr;
            ACHECK(SUCCEEDED(gi->GetPreviousReading(walk, GameInputKindGamepad, nullptr, &prev)) && prev && prev->GetTimestamp() == base + offs[3]);
            if (prev) prev->Release();
            IGameInputReading* temporal = nullptr;
            ACHECK(SUCCEEDED(gi->GetTemporalReading(base + 130000, pad, &temporal)) && temporal && temporal->GetTimestamp() == base + offs[2]);
            if (temporal) temporal->Release();
            walk->Release();
        }
        // Judged only if every call above ran within half a second of the first event (the module's clock at each
        // call is at most this one): later, the reference has rightly left the history.
        const uint64_t done_at = gi->GetCurrentTimestamp();
        judged = done_at <= base + 500000;
        if (judged && ref) {
            // just past half a second after the event's own time the held reference has left the history
            wait_for("half a second after the first event", [&] { return gi->GetCurrentTimestamp() > base + 500000; });
            IGameInputReading* none = nullptr;
            ACHECK(gi->GetNextReading(ref, GameInputKindGamepad, pad, &none) == GAMEINPUT_E_REFERENCE_READING_TOO_OLD && !none);
        }
#undef ACHECK
        if (ref) ref->Release();
        before_at = base + offs[4];
        if (judged) {
            g_checks += v.checks;
            g_failed += int(v.failed.size());
            for (const std::string& f : v.failed) printf("FAILED %s\n", f.c_str());
        } else {
            printf("module: attempt %d not judged: this thread came %.1f ms after the half second of history it needs (the machine is busy); again\n",
                   k + 1, (double(done_at) - double(base) - 500000) / 1000.0);
        }
    }
    if (!judged) printf("FAILED: three attempts at the timed events, each one run too late to judge\n");
    CHECK(judged);

    // cost per call, as the title calls it every frame: GetCurrentReading(pad) + GetGamepadState + Release
    const int N = 1000000;
    double c0 = qpc_us();
    for (int i = 0; i < N; i++) {
        IGameInputReading* x = nullptr;
        if (SUCCEEDED(gi->GetCurrentReading(GameInputKindGamepad, pad, &x))) {
            x->GetGamepadState(&st);
            x->Release();
        }
    }
    printf("module: GetCurrentReading(pad) + GetGamepadState + Release: %.3f us per frame's call (script source, %d calls)\n", (qpc_us() - c0) / N, N);
    c0 = qpc_us();
    for (int i = 0; i < N; i++) pad->GetDeviceInfo();
    printf("module: GetDeviceInfo: %.3f us\n", (qpc_us() - c0) / N);

    // everything back: callbacks, references, readings
    CHECK(gi->UnregisterCallback(tp, 1000000) && gi->UnregisterCallback(tk, 1000000) && !gi->UnregisterCallback(tk, 0));
    pad->Release();
    long long c[8];
    counters(c, 8);
    printf("module counters: readings held %lld, pad refs %lld, keyboard refs %lld, callbacks %lld, interface refs %lld (1 = this test's), dropped %lld, script events %lld, readings made %lld (%d attempt(s))\n",
           c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], attempts);
    // events: B and the log line, 5 per attempt; readings: the neutral one, B, 5 per attempt
    CHECK(c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0 && c[4] == 1 && c[5] == 0 && c[6] == 2 + 5 * attempts && c[7] == 2 + 5 * attempts);
    gi->Release();
    counters(c, 8);
    CHECK(c[4] == 0);
    (void)log_path;
}

// --- scenarios in child processes: each with its own pad script and switches (the module reads them at load) -------
// The audit of 2026-11-29 (xl-scratch\input-audit) found each of these; a child prints one result line and returns 0
// when it holds.
struct ChildModule {
    HMODULE dll = nullptr;
    IGameInput* gi = nullptr;
    IGameInputDevice* pad = nullptr;
    CountersFn counters = nullptr;
    SegmentStartFn segment_start = nullptr;
    uint64_t t0 = 0;
    bool load() {
        dll = LoadLibraryW((here() + L"\\gameinput.dll").c_str());
        if (!dll) return false;
        auto create = reinterpret_cast<CreateFn>(GetProcAddress(dll, MAKEINTRESOURCEA(1)));
        counters = reinterpret_cast<CountersFn>(GetProcAddress(dll, "XlInputCounters"));
        segment_start = reinterpret_cast<SegmentStartFn>(GetProcAddress(dll, "XlInputSegmentStart"));
        auto start_of = reinterpret_cast<uint64_t (*)()>(GetProcAddress(dll, "XlInputProcessStart"));
        if (!create || !counters || !segment_start || !start_of || FAILED(create(&gi))) return false;
        t0 = start_of();
        gi->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceConnected, GameInputBlockingEnumeration, &pad,
                                   [](GameInputCallbackToken, void* c, IGameInputDevice* d, uint64_t, GameInputDeviceStatus, GameInputDeviceStatus) {
                                       *static_cast<IGameInputDevice**>(c) = d;
                                   },
                                   nullptr);
        return pad != nullptr;
    }
    uint64_t t() const { return gi->GetCurrentTimestamp() - t0; }
    // Starts the script's timed segment (these scripts begin with `after "input_test: go"`, see test_children) and
    // returns its exact start (us after the start of the process), UINT64_MAX if it did not start.
    uint64_t go() const {
        xl::log("input_test: go");
        if (!wait_for("the script's segment after 'go'", [&] { return segment_start(1) != UINT64_MAX; })) return UINT64_MAX;
        return segment_start(1);
    }
    GameInputGamepadState state() const {
        IGameInputReading* r = nullptr;
        GameInputGamepadState st{};
        if (SUCCEEDED(gi->GetCurrentReading(GameInputKindGamepad, pad, &r))) {
            r->GetGamepadState(&st);
            r->Release();
        }
        return st;
    }
    void count(long long* c) const {  // -1 for what an older module does not count
        for (int i = 0; i < 15; i++) c[i] = -1;
        counters(c, 15);
    }
    long long counter(int i) const {
        long long c[15];
        count(c);
        return c[i];
    }
    long long samples_in_summary(const std::wstring& log) const {  // "sampling the sources N" of the last summary
        reinterpret_cast<void (*)()>(GetProcAddress(dll, "XlInputSummary"))();
        std::string text = read_all(log);
        size_t at = text.rfind("sampling the sources ");
        return at == std::string::npos ? 0 : atoll(text.c_str() + at + 21);
    }
};

// Audit 1: with GULFSTREAM_INPUT_HOST=1 the script's press never reached the title (the host's sample was pushed over it).
// Judged by the readings' own times: every reading the title gets that was made between the press and the release
// carries A (a reading made before the press may still come back a moment after it: a call that finds the module's
// thread pushing takes the newest reading as it is).
static int child_hostscript(ChildModule& m) {
    const uint64_t base = m.go();  // press a at +0, release at +0.30
    if (base == UINT64_MAX) return 1;
    const uint64_t from = m.t0 + base, to = from + 300000;
    int polls = 0, with_a = 0;
    bool released = wait_for("the script's release", [&] {
        IGameInputReading* r = nullptr;
        if (FAILED(m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &r))) return false;
        GameInputGamepadState st{};
        r->GetGamepadState(&st);
        uint64_t at = r->GetTimestamp();
        r->Release();
        if (at >= from && at < to) polls++, with_a += (st.buttons & GameInputGamepadA) != 0;
        return at >= to;
    });
    printf("child hostscript: script 'press a' for 0.30 s with GULFSTREAM_INPUT_HOST=1: A in %d of %d polls that got a reading of that time\n", with_a, polls);
    if (!released || with_a != polls) return 1;
    return polls > 5 ? 0 : kInconclusive;  // fewer: this thread hardly ran during the 0.3 s
}
// Audit 1, the other way: the script's own pushes dropped a button the host held.
static int child_hostmerge(ChildModule& m) {
    auto set = reinterpret_cast<void (*)(const GameInputGamepadState*)>(GetProcAddress(m.dll, "XlInputTestHostState"));
    if (!set) {
        printf("child hostmerge: no XlInputTestHostState\n");
        return 1;
    }
    GameInputGamepadState y{};
    y.buttons = GameInputGamepadY;
    set(&y);
    bool y_now = wait_for("the host's Y in the pad", [&] { return (m.state().buttons & GameInputGamepadY) != 0; });  // sampled
    const long long applied = m.counter(6);
    const uint64_t base = m.go();  // press a at +0, press b at +0.04, release a at +0.08
    if (base == UINT64_MAX) return 1;
    // no call of ours meanwhile (go() and the counters do not sample): the three events are pushed by the module's thread
    bool pushed = wait_for("the module's thread applying the three events", [&] { return m.counter(6) >= applied + 3; });
    IGameInputReading* r = nullptr;
    int walked = 0, without_y = 0, ok_events = 0;
    if (SUCCEEDED(m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &r))) {
        for (;;) {
            GameInputGamepadState st{};
            r->GetGamepadState(&st);
            uint64_t at = r->GetTimestamp() - m.t0;
            if (at < base) break;
            walked++;
            without_y += !(st.buttons & GameInputGamepadY);
            uint32_t want = at == base ? GameInputGamepadA | GameInputGamepadY
                            : at == base + 40000 ? GameInputGamepadA | GameInputGamepadB | GameInputGamepadY
                            : at == base + 80000 ? GameInputGamepadB | GameInputGamepadY : 0;
            ok_events += want && st.buttons == want;
            IGameInputReading* p = nullptr;
            HRESULT hr = m.gi->GetPreviousReading(r, GameInputKindGamepad, m.pad, &p);
            r->Release();
            r = p;
            if (FAILED(hr)) break;
        }
        if (r) r->Release();
    }
    const bool in_time = m.t() <= base + 500000;  // the first event's reading is still in the half second of history
    printf("child hostmerge: host holds Y (seen %d), script presses A/B at +0..0.08 s: %d readings walked, %d without Y, %d of 3 events with the host's Y%s\n", y_now,
           walked, without_y, ok_events, in_time ? "" : " (walked too late to judge)");
    if (!y_now || !pushed || without_y) return 1;
    if (!in_time) return kInconclusive;
    return walked >= 3 && ok_events == 3 ? 0 : 1;
}
// Audit 4: a full ring froze the pad (in script mode for good), and a reading released twice went below zero.
static int child_ring(ChildModule& m) {
    const uint64_t base = m.go();  // taps of A every 4 ms for 0.8 s, then X at +1.2 s
    if (base == UINT64_MAX) return 1;
    std::vector<IGameInputReading*> held;
    uint64_t last_seq = 0, full_at = UINT64_MAX;
    while (m.t() < base + 900000) {  // a title that keeps every reading, until the taps are over
        IGameInputReading* r = nullptr;
        if (FAILED(m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &r))) continue;
        uint64_t seq = r->GetSequenceNumber(GameInputKindGamepad);
        if (seq != last_seq && held.size() < 200) {
            last_seq = seq, held.push_back(r);
            if (held.size() == 64) full_at = m.t();
        } else {
            r->Release();
        }
    }
    // judged when the ring was full while taps were still to come (at least 25 of them)
    const bool judged = full_at < base + 700000;
    bool dropped = judged && wait_for("a reading dropped while the title holds them all", [&] { return m.counter(5) > 0; });
    long long dropped_n = m.counter(5);
    for (IGameInputReading* r : held) r->Release();
    // the taps are over: the pad catches up (it may have shown A; the script's state is nothing)
    GameInputGamepadState after{};
    bool caught_up = wait_for("the pad catching up after the title let go", [&] { return (after = m.state()).buttons == 0; });
    bool later = wait_for("X (+1.2 s)", [&] { return m.state().buttons == GameInputGamepadX; },
                          kBoundMs + int(std::max<int64_t>(0, int64_t(base + 1200000) - int64_t(m.t())) / 1000));
    IGameInputReading* r = nullptr;
    m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &r);
    r->Release();
    r->Release();  // once too often
    long long c[15];
    m.count(c);
    printf("child ring: %zu readings kept (all 64 at +%.0f ms), %lld dropped; after the title let go: buttons %#x (want 0), later X %s; one release too many: held %lld (want 0), counted %lld\n",
           held.size(), full_at == UINT64_MAX ? -1.0 : (double(full_at) - double(base)) / 1000, dropped_n, after.buttons, later ? "seen" : "NOT seen", c[0],
           c[10]);
    if (!caught_up || !later || c[0] != 0 || c[10] != 1) return 1;
    if (!judged) return kInconclusive;  // this thread did not fill the ring while taps were still to come
    return dropped ? 0 : 1;
}
// Audit 5: the clock was read before the lock: with several threads the sources were sampled far more often than
// once per 0.5 ms. Audit 8: sampling under the fast path's lock. Holds whatever the scheduler does (fewer samples
// when the threads run less); the 8 callers run below normal while they spin (the user works on this PC).
static int child_multisample(ChildModule& m, const std::wstring& log) {
    std::atomic<bool> stop{false};
    std::atomic<long long> calls{0};
    std::vector<HANDLE> threads;
    struct Args {
        ChildModule* m;
        std::atomic<bool>* stop;
        std::atomic<long long>* calls;
    } args{&m, &stop, &calls};
    long long before = m.samples_in_summary(log);
    double t0 = qpc_us();
    for (int i = 0; i < 8; i++) {
        HANDLE h = CreateThread(nullptr, 0, [](void* p) -> DWORD {
            auto* a = static_cast<Args*>(p);
            long long n = 0;
            while (!a->stop->load(std::memory_order_relaxed)) {
                IGameInputReading* r = nullptr;
                if (SUCCEEDED(a->m->gi->GetCurrentReading(GameInputKindGamepad, a->m->pad, &r))) r->Release();
                n++;
            }
            *a->calls += n;
            return 0;
        }, &args, CREATE_SUSPENDED, nullptr);
        SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        ResumeThread(h);
        threads.push_back(h);
    }
    Sleep(1000);
    stop = true;
    for (HANDLE h : threads) SetThreadPriority(h, THREAD_PRIORITY_NORMAL);  // a busy machine must not keep them from seeing `stop`
    for (HANDLE h : threads) WaitForSingleObject(h, INFINITE), CloseHandle(h);
    double took = qpc_us() - t0;
    long long samples = m.samples_in_summary(log) - before;
    double bound = took / 500.0;
    printf("child multisample: 8 threads, %.2f s: %.1f M calls (%.3f us per call and thread), sources sampled %lld times (at most %.0f at one per 0.5 ms)\n", took / 1e6,
           calls / 1e6, calls ? took * 8 / double(calls) : 0.0, samples, bound);
    return samples <= bound * 1.05 + 10 ? 0 : 1;
}
// Audit 6: the first reading of a segment that a log line started could be older than the reading before it.
static int child_segorder(ChildModule& m) {
    std::atomic<bool> stop{false};
    HANDLE poller = CreateThread(nullptr, 0, [](void* p) -> DWORD {
        auto* mm = static_cast<std::pair<ChildModule*, std::atomic<bool>*>*>(p);
        while (!mm->second->load(std::memory_order_relaxed)) {
            IGameInputReading* r = nullptr;
            if (SUCCEEDED(mm->first->gi->GetCurrentReading(GameInputKindGamepad, mm->first->pad, &r))) r->Release();
        }
        return 0;
    }, new std::pair<ChildModule*, std::atomic<bool>*>(&m, &stop), 0, nullptr);
    const long long applied = m.counter(6);
    const uint64_t base = m.go();  // taps of A every 1 ms for 3 s; then B on "segmark"
    bool tapping = base != UINT64_MAX && wait_for("the script's taps", [&] { return m.counter(6) >= applied + 200; });
    // 8 MB of log in one write just before the marker: the module's thread spends milliseconds reading it, while the
    // poller pushes the script's taps (one every 0.5 ms)
    std::string filler;
    for (int i = 0; i < 80000; i++) filler += "[     0] input_test: filler filler filler filler filler filler filler filler filler filler filler fill\n";
    wchar_t log_path[MAX_PATH];
    GetEnvironmentVariableW(L"GULFSTREAM_LOG", log_path, MAX_PATH);
    HANDLE f = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD written = 0;
    WriteFile(f, filler.data(), DWORD(filler.size()), &written, nullptr);
    CloseHandle(f);
    xl::log("input_test: segmark");
    int backwards = 0, walked = 0;
    bool crossed = false;  // the walk went past the segment's first reading into the readings before it
    IGameInputReading* r = nullptr;
    bool found = tapping && wait_for("B (the segment after the marker)", [&] {
        if (FAILED(m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &r))) return false;
        GameInputGamepadState st{};
        r->GetGamepadState(&st);
        if (st.buttons & GameInputGamepadB) return true;
        r->Release();
        r = nullptr;
        return false;
    });
    if (found) {
        for (;;) {  // the whole history back: timestamps never grow going back
            IGameInputReading* p = nullptr;
            if (FAILED(m.gi->GetPreviousReading(r, GameInputKindGamepad, m.pad, &p))) break;
            walked++;
            backwards += p->GetTimestamp() > r->GetTimestamp();
            GameInputGamepadState st{};
            p->GetGamepadState(&st);
            crossed = crossed || !(st.buttons & GameInputGamepadB);
            r->Release();
            r = p;
        }
        r->Release();
    }
    stop = true;
    WaitForSingleObject(poller, INFINITE);
    CloseHandle(poller);
    printf("child segorder: segment started by a log line while another thread polls: B %s, %d readings walked back%s, %d steps where time ran backwards\n",
           found ? "seen" : "NOT seen", walked, crossed ? " (past the segment's start)" : " (not past the segment's start)", backwards);
    if (!found || backwards) return 1;
    // judged when the walk reached the readings before the segment (a walk that ran late finds them reused)
    return crossed && walked > 10 ? 0 : kInconclusive;
}
// Audit 12: a second `after` with the same text started on the module's own echo of the first.
static int child_selfmatch(ChildModule& m, const std::wstring&) {
    xl::log("input_test: mark-A (written once)");
    bool a = wait_for("A (the first segment after 'mark-A')", [&] { return (m.state().buttons & GameInputGamepadA) != 0; });
    // the module's echo of the match is written before its next look at the log: three more looks have read it
    const long long looks = m.counter(14);
    bool looked = a && wait_for("three more looks at the log", [&] { return m.counter(14) >= looks + 3; });
    uint32_t b = m.state().buttons;
    printf("child selfmatch: 'mark-A' written once, two segments wait for it: A %s, B %s (want A only)%s\n", (b & GameInputGamepadA) ? "pressed" : "not pressed",
           (b & GameInputGamepadB) ? "pressed" : "not pressed", looked ? "" : " (the module stopped looking at the log)");
    return a && looked && b == GameInputGamepadA ? 0 : 1;
}
// Audit 13: the 32nd registration failed and listed no device.
static int g_listed;
static int child_regs(ChildModule& m) {
    std::vector<GameInputCallbackToken> tokens;
    int bad = 0;
    for (int i = 0; i < 70; i++) {
        GameInputCallbackToken tok = 0;
        int before = g_listed;
        HRESULT hr = m.gi->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceConnected, GameInputBlockingEnumeration, nullptr,
                                                  [](GameInputCallbackToken, void*, IGameInputDevice*, uint64_t, GameInputDeviceStatus, GameInputDeviceStatus) { g_listed++; },
                                                  &tok);
        if (FAILED(hr) || !tok || g_listed != before + 1) bad++;
        for (GameInputCallbackToken t : tokens) bad += t == tok;
        tokens.push_back(tok);
    }
    int unregistered = 0;
    for (GameInputCallbackToken t : tokens) unregistered += m.gi->UnregisterCallback(t, 0);
    long long c[15];
    m.count(c);
    printf("child regs: 70 registrations without unregistering: %d failed or listed no pad; %d unregistered; callbacks open now %lld (1 = the child's own), untracked %lld\n",
           bad, unregistered, c[3], c[13]);
    return bad == 0 && unregistered == 70 && c[3] == 1 && c[13] == 0 ? 0 : 1;
}
// Audit 10: FreeLibrary while the module's thread lives crashed the process.
static int child_unload(ChildModule& m) {
    m.gi->Release();
    BOOL freed = FreeLibrary(m.dll);
    Sleep(1500);  // the module's thread wakes meanwhile
    printf("child unload: FreeLibrary -> %d, the process lives 1.5 s later\n", freed);
    return 0;
}
// Audit 7: the summary was written inside the title's timed GetCurrentReading. The title calls (once a millisecond)
// until the module's thread has written two summaries (GULFSTREAM_INPUT_SUMMARY=0.2) while it did.
static int child_summary(ChildModule& m, const std::wstring& log) {
    char mine[16];
    sprintf_s(mine, "[%6lu] ", GetCurrentThreadId());
    int by_me = 0, by_other = 0, calls = 0;
    auto tally = [&] {
        std::string text = read_all(log);
        by_me = by_other = 0;
        for (size_t at = 0; (at = text.find("input (every", at)) != std::string::npos; at++) {
            size_t line = text.rfind('\n', at);
            line = line == std::string::npos ? 0 : line + 1;
            if (!text.compare(line, strlen(mine), mine)) by_me++;
            else by_other++;
        }
    };
    tally();
    const int other_before = by_other;
    bool two = wait_for("two summaries while the title calls", [&] {
        m.state();
        if (++calls % 20) return false;
        tally();
        return by_other >= other_before + 2;
    }, 2 * kBoundMs);
    tally();
    printf("child summary: GULFSTREAM_INPUT_SUMMARY=0.2, %d calls: %d summaries written by the title's thread, %d by the module's\n", calls, by_me, by_other);
    return two && by_me == 0 && by_other >= 2 ? 0 : 1;
}
// Audit 3: at every wake the module's thread looked through the remaining events for a quit, under the pad's lock.
static int child_bigscript(ChildModule& m) {
    if (!wait_for("the script's first events (from 1 s on)", [&] { return m.counter(6) > 0; }, kBoundMs + 1000)) return 1;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    long long n = 0, over100 = 0;
    double worst = 0, blocked = 0;
    const double end = qpc_us() + 1500000;
    while (qpc_us() < end) {
        double t0 = qpc_us();
        IGameInputReading* r = nullptr;
        if (SUCCEEDED(m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &r))) r->Release();
        double took = qpc_us() - t0;
        n++;
        if (took > 100) over100++, blocked += took;
        worst = std::max(worst, took);
    }
    long long c[15];
    m.count(c);
    printf("child bigscript: 900 000 events: 1.5 s of calls: %lld, %lld over 100 us (%.1f ms in all), slowest %.0f us; the module's thread worked at most %lld us under the pad's lock\n", n,
           over100, blocked / 1000, worst, c[12]);
    return c[12] >= 0 && c[12] < 300 ? 0 : 1;
}

// Audit 15: a title that released a reading once too often while another thread held the module's short-lived
// reference on it took that reference, and the module's own release then drove the count to -1. With a keyboard
// (GULFSTREAM_KEYBOARD=1) every GetCurrentReading over both kinds takes the newest reading of each device and drops the
// older one's (the pad's): two threads do that while a third releases the pad's reading, which it does not hold.
static int child_overrelease(ChildModule& m) {
    const GameInputKind both = GameInputKind(GameInputKindGamepad | GameInputKindKeyboard);
    IGameInputReading* p = nullptr;
    IGameInputReading* k = nullptr;
    if (FAILED(m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &p)) || FAILED(m.gi->GetCurrentReading(both, nullptr, &k))) {
        printf("child overrelease: no readings (GULFSTREAM_KEYBOARD=1?)\n");
        return 1;
    }
    const bool keyboard_newer = (k->GetInputKind() & GameInputKindKeyboard) != 0;  // so the pad's is the one dropped
    k->Release();
    p->Release();  // the title holds it no more; every release below is one too many
    struct Shared {
        ChildModule* m;
        IGameInputReading* p;
        GameInputKind both;
        std::atomic<bool> stop{false};
        std::atomic<long long> calls{0};
    } sh{&m, p, both};
    auto caller = [](void* a) -> DWORD {
        auto* x = static_cast<Shared*>(a);
        long long n = 0;
        while (!x->stop.load(std::memory_order_relaxed)) {
            IGameInputReading* r = nullptr;
            if (SUCCEEDED(x->m->gi->GetCurrentReading(x->both, nullptr, &r))) r->Release();
            n++;
        }
        x->calls += n;
        return 0;
    };
    auto releaser = [](void* a) -> DWORD {
        auto* x = static_cast<Shared*>(a);
        long long n = 0;
        while (!x->stop.load(std::memory_order_relaxed)) x->p->Release(), n++;
        return 0;
    };
    HANDLE th[3] = {CreateThread(nullptr, 0, caller, &sh, 0, nullptr), CreateThread(nullptr, 0, caller, &sh, 0, nullptr),
                    CreateThread(nullptr, 0, releaser, &sh, 0, nullptr)};
    Sleep(300);
    sh.stop = true;
    WaitForMultipleObjects(3, th, TRUE, INFINITE);
    for (HANDLE h : th) CloseHandle(h);
    long long c[15];
    m.count(c);
    // the pad's reading is still sound: one reference taken and given back
    IGameInputReading* again = nullptr;
    ULONG after = 99;
    if (SUCCEEDED(m.gi->GetCurrentReading(GameInputKindGamepad, m.pad, &again))) after = again->Release();
    long long held = m.counter(0);
    printf("child overrelease: %lld calls over pad + keyboard (keyboard newer: %d) while the pad's reading was released too often %lld times: readings held %lld (want 0), "
           "then a reference taken and given back leaves %lu (want 0), held %lld (want 0)\n",
           sh.calls.load(), keyboard_newer, c[10], c[0], after, held);
    return keyboard_newer && c[10] > 0 && c[0] == 0 && after == 0 && held == 0 ? 0 : 1;
}

static int child_main(const char* mode) {
    std::wstring log = here() + L"\\input_test_" + std::wstring(mode, mode + strlen(mode)) + L".log";
    ChildModule m;
    if (!m.load()) {
        printf("child %s: cannot load the module\n", mode);
        return 3;
    }
    if (!strcmp(mode, "hostscript")) return child_hostscript(m);
    if (!strcmp(mode, "hostmerge")) return child_hostmerge(m);
    if (!strcmp(mode, "ring")) return child_ring(m);
    if (!strcmp(mode, "multisample")) return child_multisample(m, log);
    if (!strcmp(mode, "segorder")) return child_segorder(m);
    if (!strcmp(mode, "selfmatch")) return child_selfmatch(m, log);
    if (!strcmp(mode, "regs")) return child_regs(m);
    if (!strcmp(mode, "unload")) return child_unload(m);
    if (!strcmp(mode, "summary")) return child_summary(m, log);
    if (!strcmp(mode, "bigscript")) return child_bigscript(m);
    if (!strcmp(mode, "overrelease")) return child_overrelease(m);
    if (!strcmp(mode, "report")) {
        printf("child report: waiting for the launcher's request\n");
        Sleep(20000);  // ended by the parent (as xlaunch ends a run) once our module answered
        return 4;
    }
    if (!strcmp(mode, "quit") || !strcmp(mode, "quit_hard")) {
        Sleep(10000);  // the script ends this process before
        return 4;
    }
    return 5;
}

struct Child {
    const char* mode;
    const char* script;
    bool host;               // GULFSTREAM_INPUT_HOST=1
    const wchar_t* summary;  // GULFSTREAM_INPUT_SUMMARY
    bool keyboard = false;   // GULFSTREAM_KEYBOARD=1
    HANDLE process = nullptr;
    double started = 0;
};
static void start_child(const std::wstring& exe, Child& c) {
    std::wstring name(c.mode, c.mode + strlen(c.mode));
    std::wstring log = here() + L"\\input_test_" + name + L".log", pad = here() + L"\\input_test_" + name + L".pad";
    DeleteFileW(log.c_str());
    write_all(pad, c.script);
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", log.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_PAD_SCRIPT", pad.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_INPUT_HOST", c.host ? L"1" : nullptr);
    SetEnvironmentVariableW(L"GULFSTREAM_INPUT_SUMMARY", c.summary);
    SetEnvironmentVariableW(L"GULFSTREAM_KEYBOARD", c.keyboard ? L"1" : nullptr);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" --child " + name;
    c.started = qpc_us();
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        c.process = pi.hProcess;
        CloseHandle(pi.hThread);
    }
    SetEnvironmentVariableW(L"GULFSTREAM_INPUT_HOST", nullptr);
    SetEnvironmentVariableW(L"GULFSTREAM_INPUT_SUMMARY", nullptr);
    SetEnvironmentVariableW(L"GULFSTREAM_KEYBOARD", nullptr);
}
// Audit 15: the launcher's request for the exit reports, as xlaunch makes it (src\launch\xlaunch.cpp): set the
// request, wait for the module's own answer, end the process with TerminateProcess. Before, the module had no answer
// of its own (it woke on xmem's, which is also the launcher's signal to terminate) and xmem reset the request at once.
static bool report_handshake(Child& c) {
    if (!c.process) return false;
    const DWORD pid = GetProcessId(c.process);
    wchar_t name[64];
    HANDLE ask = nullptr, answer = nullptr;
    bool made = wait_for("the child's report events", [&] {
        swprintf_s(name, L"Local\\gulfstream-report-%lu", pid);
        if (!ask) ask = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        swprintf_s(name, L"Local\\gulfstream-reported-input-%lu", pid);
        if (!answer) answer = OpenEventW(SYNCHRONIZE, FALSE, name);
        return ask && answer;
    });
    bool answered = made && SetEvent(ask) && WaitForSingleObject(answer, kBoundMs) == WAIT_OBJECT_0;
    TerminateProcess(c.process, 0);
    WaitForSingleObject(c.process, 5000);
    if (ask) CloseHandle(ask);
    if (answer) CloseHandle(answer);
    return answered;
}
static void finish_child(const std::wstring& exe, Child& c, int tries = 1) {
    std::wstring name(c.mode, c.mode + strlen(c.mode));
    const bool report = !strcmp(c.mode, "report");
    const bool answered = report && report_handshake(c);
    DWORD code = 99;
    bool ended = c.process && WaitForSingleObject(c.process, 20000) == WAIT_OBJECT_0;
    double took = (qpc_us() - c.started) / 1e6;
    if (c.process) {
        if (!ended) TerminateProcess(c.process, 98);
        GetExitCodeProcess(c.process, &code);
        FILETIME created, exited, k, u;  // the child's own life (the children run together and are waited for in turn)
        if (ended && GetProcessTimes(c.process, &created, &exited, &k, &u))
            took = double((uint64_t(exited.dwHighDateTime) << 32 | exited.dwLowDateTime) - (uint64_t(created.dwHighDateTime) << 32 | created.dwLowDateTime)) / 1e7;
        CloseHandle(c.process);
    }
    std::string log = read_all(here() + L"\\input_test_" + name + L".log");
    if (!strcmp(c.mode, "quit") || !strcmp(c.mode, "quit_hard")) {
        bool hard = c.mode[4] == '_';
        bool exit_line = log.find("input (exit, the pad script quits") != std::string::npos;
        bool said = log.find(hard ? "(TerminateProcess)" : "(ExitProcess)") != std::string::npos;
        printf("child %s: 'at 0.25 quit%s' ended the child after %.3f s with exit code %lu; exit report written before the end: %s\n", c.mode, hard ? " hard" : "", took,
               code, exit_line ? "yes" : "NO");
        // at its time, never before; within the bound of every wait here after it
        if (code != 0 || took < 0.24 || took > 0.25 + kBoundMs / 1000.0 || !exit_line || !said) printf("FAILED child %s\n", c.mode), g_failed++;
    } else if (report) {
        bool line = log.find("input (exit, the launcher ends the run") != std::string::npos;
        printf("child report: the launcher's request answered by the module %s, its exit report in the log before the end: %s\n", answered ? "yes" : "NO",
               line ? "yes" : "NO");
        if (!answered || !line) printf("FAILED child report\n"), g_failed++;
    } else if (code == kInconclusive && tries < 3) {
        printf("child %s: not judged (it ran too late for what it looks at; the machine is busy): again\n", c.mode);
        DeleteFileW((here() + L"\\input_test_" + name + L".pad").c_str());
        start_child(exe, c);
        finish_child(exe, c, tries + 1);
        return;
    } else if (code == kInconclusive) {
        printf("FAILED child %s: three runs, each one too late to judge\n", c.mode);
        g_failed++;
    } else if (code != 0) {
        printf("FAILED child %s: exit code %#lx%s\n", c.mode, code, code == 0xC0000005 ? " (access violation)" : "");
        g_failed++;
    }
    g_checks++;
    DeleteFileW((here() + L"\\input_test_" + name + L".pad").c_str());
}
static void test_children(const std::wstring& exe) {
    // Timed events count from `after "input_test: go"` (ChildModule::go): the child says when it is ready, so a child
    // that starts late on a busy machine still sees every event at its time. Only quit and quit_hard count from the
    // start of the process (segment 0).
    // together (they sleep most of the time and do not measure) ...
    Child together[] = {
        {"hostscript", "after \"input_test: go\" timeout 60\nat 0 press a\nat 0.30 release a\n", true, nullptr},
        {"hostmerge", "after \"input_test: go\" timeout 60\nat 0 press a\nat 0.04 press b\nat 0.08 release a\n", true, nullptr},
        {"selfmatch", "after \"mark-A\" timeout 20\nat 0 press a\nafter \"mark-A\" timeout 20\nat 0 press b\n", false, nullptr},
        {"regs", "at 100 press a\n", false, nullptr},
        {"unload", "at 100 press a\n", false, nullptr},
        {"summary", "at 100 press a\n", false, L"0.2"},
        {"quit", "at 0.25 quit\n", false, nullptr},
        {"quit_hard", "at 0.25 quit hard\n", false, nullptr},
        {"report", "at 100 press a\n", false, nullptr},
    };
    for (Child& c : together) start_child(exe, c);
    for (Child& c : together) finish_child(exe, c);
    // ... and one after the other (they keep threads busy: at most 8 at a time, CONTRIBUTING.md)
    Child alone[] = {
        {"ring", "after \"input_test: go\" timeout 60\nevery 0.004 from 0 to 0.8 tap a 0.002\nat 1.2 press x\n", false, nullptr},
        {"segorder", "after \"input_test: go\" timeout 60\nevery 0.001 from 0 to 3 tap a 0.0005\nafter \"segmark\" timeout 20\nat 0 press b\n", false, nullptr},
        {"multisample", "at 100 press a\n", false, nullptr},
        {"bigscript", "every 0.002 from 1 to 900 tap a 0.001\nat 1000 quit\n", false, nullptr},
        {"overrelease", "at 100 press a\n", false, nullptr, true},
    };
    for (Child& c : alone) start_child(exe, c), finish_child(exe, c);
}

// --- the host's devices: what a call costs when the module samples them ----------------------------------------------
static int host_mode(HMODULE dll) {
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(dll, MAKEINTRESOURCEA(1)));
    IGameInput* gi = nullptr;
    if (!create || FAILED(create(&gi))) return 1;
    Sleep(1500);  // the host lists its controllers asynchronously
    IGameInputDevice* pad = nullptr;
    gi->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceConnected, GameInputBlockingEnumeration, &pad,
                               [](GameInputCallbackToken, void* c, IGameInputDevice* d, uint64_t, GameInputDeviceStatus, GameInputDeviceStatus) {
                                   *static_cast<IGameInputDevice**>(c) = d;
                               },
                               nullptr);
    double worst = 0, sum = 0;
    const int N = 200;
    for (int i = 0; i < N; i++) {
        Sleep(1);  // past the 0.5 ms within which a second call reuses the last sample
        double c0 = qpc_us();
        IGameInputReading* r = nullptr;
        GameInputGamepadState st;
        if (SUCCEEDED(gi->GetCurrentReading(GameInputKindGamepad, pad, &r))) {
            r->GetGamepadState(&st);
            r->Release();
        }
        double d = qpc_us() - c0;
        sum += d;
        if (d > worst) worst = d;
    }
    printf("host mode: GetCurrentReading(pad) + GetGamepadState + Release with the host's devices sampled: %.2f us on average, %.2f us at worst (%d calls; keyboard and mouse only when the window has the focus, which this console has not)\n",
           sum / N, worst, N);
    reinterpret_cast<void (*)()>(GetProcAddress(dll, "XlInputSummary"))();
    gi->Release();
    return 0;
}

int main(int argc, char** argv) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring log_path = here() + L"\\input_test.log";
    // Normal priority, on purpose (and so the children): this test sleeps nearly all the time and checks timing
    // contracts of the module's thread, which must wake when it is due. Below normal (as before), any job at normal
    // priority that keeps the 16 hardware threads busy starved it completely (measured: a run stood still for the
    // 90 s such a load lasted). What spins here is short, and multisample's 8 callers run below normal.
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    if (argc > 2 && !strcmp(argv[1], "--child")) {
        setvbuf(stdout, nullptr, _IONBF, 0);
        return child_main(argv[2]);
    }
    if (argc > 1 && !strcmp(argv[1], "--host")) {
        SetEnvironmentVariableW(L"GULFSTREAM_LOG", log_path.c_str());
        SetEnvironmentVariableW(L"GULFSTREAM_PAD_SCRIPT", nullptr);
        HMODULE dll = LoadLibraryW((here() + L"\\gameinput.dll").c_str());
        return dll ? host_mode(dll) : 3;
    }
    // The module first: its script's times count from the start of this process.
    DeleteFileW(log_path.c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_LOG", log_path.c_str());
    std::wstring script = here() + L"\\input_test.pad";
    const std::string attempt =  // three times: see test_module
        "after \"input_test: attempt-go\" timeout 60\n"
        "at 0 press a\n"
        "at 0.10 stick right 0.2 0\n"
        "at 0.12 stick right 0.4 0\n"
        "at 0.14 stick right 0.6 0\n"
        "at 0.16 release a\n";
    write_all(script, ("after \"marker for the pad script\" timeout 60\n"
                       "at 0.1 press b\n"
                       "at 0.1 log the segment after the marker started\n" +
                       attempt + attempt + attempt)
                          .c_str());
    SetEnvironmentVariableW(L"GULFSTREAM_PAD_SCRIPT", script.c_str());
    HMODULE dll = LoadLibraryW((here() + L"\\gameinput.dll").c_str());
    CHECK(dll != nullptr);
    if (dll) test_module(dll, log_path);
    DeleteFileW(script.c_str());
    test_keymap();
    test_device_table();
    test_script();
    test_children(exe);
    printf("input_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
