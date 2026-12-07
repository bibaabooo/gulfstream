// gameinput.dll, ours: the console's GameInput for the title.
//
// What the title does (traced 2026-11-29 through the host's GameInput, see README.md "Input"): it imports
// gameinput.dll by ordinal 1 (GameInputCreate) and uses the v0 interface of the SDK's GameInput.h:
// RegisterDeviceCallback(any device, Gamepad, Connected, blocking) at start, the same for Keyboard 2.3 s later, then
// per input update: GetCurrentReading(Gamepad, <its pad>) + GetGamepadState, and per keyboard
// GetCurrentReading(Keyboard, <keyboard>) + GetNextReading + GetKeyCount; GetDeviceInfo about 25 times a second.
// Nothing else (no reading callbacks, no dispatcher, no focus policy, no rumble so far).
//
// What we give it: ONE pad, always connected, the console's first controller. It is fed by
//   - the pad script (GULFSTREAM_PAD_SCRIPT): then only by the script, so that unattended runs are repeatable
//     (GULFSTREAM_INPUT_HOST=1 adds the sources below: script and host merged);
//   - otherwise by every real controller of the host (through the host's GameInput, which also reads PlayStation
//     pads) merged (buttons or-ed, each axis the one pushed further), and by keyboard + mouse through the table in
//     input_map.txt while the game's window has the focus (every host keyboard and mouse read on its own).
// The title keeps to the pad it saw first (found by the an earlier layer project, whose module we read but do not use: a pad
// that appears or goes away later brings up the title's "controller disconnected" screen), so a second device for
// the keyboard or for a controller switched on later would hurt; one pad that every source feeds does not.
// Keyboards are not shown to the title (the keys drive the pad) unless GULFSTREAM_KEYBOARD=1.
//
// How it differs from an earlier layer's module (Rust, read only): no thread that polls the host and makes readings; a
// reading is made when the title asks and something changed (pull), from the host's GameInput readings (0.24 us a
// call, measured) instead of XInput (slow for empty slots) and a HID parser of our own; readings live in a fixed
// ring per device, nothing is allocated per call.
//
// Readings follow the console's rules: a reading is immutable, has a timestamp (microseconds, QueryPerformance
// clock) and a sequence number; GetNextReading/GetPreviousReading walk a device's history, which keeps half a
// second (older references: GAMEINPUT_E_REFERENCE_READING_TOO_OLD, as the host answers); a reading the title holds
// is never reused. Timestamps never go backwards along the sequence.
//
// Threads and locks (per device):
//   - the newest reading is taken WITHOUT a lock (current(): reference, then check it is still the newest);
//   - ring_lock: exclusive only around push(); shared while GetNext/Previous/TemporalReading walk the ring;
//   - source_lock: over the sources (the script player, the host state, the mouse); the title's threads only TRY it:
//     a caller that finds another thread sampling takes the newest reading as it is, so no title thread ever waits
//     for a host call, for the script's thread, or for another title thread's sampling;
//   - nothing on the title's sampling path writes the log: the module's own thread ("gulfstream input": the script's
//     timing, the log watch for `after`, the 10 s summary, one-time notes, the launcher's report request, dropping
//     the host's old device objects) writes every line.
#include "xl.h"
#include "input.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <string>

namespace {

using namespace xin;

// --- clock and counters --------------------------------------------------------------------------------------
LARGE_INTEGER g_qpf;
uint64_t now_us() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return uint64_t(t.QuadPart / g_qpf.QuadPart) * 1000000 + uint64_t(t.QuadPart % g_qpf.QuadPart) * 1000000 / g_qpf.QuadPart;
}
uint64_t g_process_start_us;  // our clock at the creation of the process: t = 0 of the pad script

constexpr uint64_t kHistoryUs = 500000;  // the console keeps half a second of readings per device
constexpr uint64_t kRefreshUs = 500;     // sources are sampled at most this often (several calls in one frame)
constexpr uint32_t kRing = 64;           // readings per device (the title holds one or two)
uint64_t g_summary_us_period = 10000000; // GULFSTREAM_INPUT_SUMMARY=<seconds> (0: off): the counters in the log

enum Cost { kCostCurrent, kCostNext, kCostState, kCostInfo, kCostRefresh, kCosts };
const char* const kCostNames[kCosts] = {"GetCurrentReading", "GetNext/PreviousReading", "Get*State", "GetDeviceInfo", "sampling the sources"};
// Per-call counts and cycles, one block for every thread (as before the second audit). Striped by thread they made
// 8 threads hammering the call faster (0.25 against 0.33 us) but showed no gain for the title's cold calls in the
// game (GetDeviceInfo 0.025-0.043 us striped, 0.008-0.026 us not; the runs scatter as much), so the simpler stays.
struct CallCounters {
    std::atomic<long long> calls[kCosts]{}, cycles[kCosts]{};
} g_calls;
struct Counters {
    std::atomic<long long> readings{0}, unchanged{0}, dropped{0}, not_found{0}, too_old{0}, other_device{0};
    std::atomic<long long> host_reads{0}, host_failures{0}, kbm_samples{0}, kbm_unfocused{0}, rumble{0}, script_events{0};
    std::atomic<long long> sample_busy{0}, over_released{0}, raised{0}, script_logs_lost{0}, host_dropped{0};
    std::atomic<long long> worker_hold_max_us{0}, log_looks{0};
    std::atomic<long> callbacks_open{0}, callbacks_untracked{0}, input_refs{0}, todo_said{0};
} g_counters;
struct Timed {
    Cost cost;
    uint64_t start = __rdtsc();
    explicit Timed(Cost c) : cost(c) {}
    ~Timed() {
        g_calls.calls[cost].fetch_add(1, std::memory_order_relaxed);
        g_calls.cycles[cost].fetch_add(long long(__rdtsc() - start), std::memory_order_relaxed);
    }
};
long long calls_of(int c) { return g_calls.calls[c].load(std::memory_order_relaxed); }
long long cycles_of(int c) { return g_calls.cycles[c].load(std::memory_order_relaxed); }
// TSC ticks per microsecond, measured against the QueryPerformance clock over the life of the module.
uint64_t g_tsc0, g_us0;
double tsc_per_us() {
    uint64_t us = now_us() - g_us0;
    return us > 1000 ? double(__rdtsc() - g_tsc0) / double(us) : 3000.0;
}

void todo(const char* what) {
    if (g_counters.todo_said++ < 32) xl::log("TODO input: %s (not written; the title has not called it so far)", what);
}

// One-time notes: set on any thread (never logged there), written by the module's thread.
enum Note : uint32_t { kNoteDropped = 1, kNoteOverRelease = 2, kNoteLogsLost = 4 };
std::atomic<uint32_t> g_notes{0};
HANDLE g_wake = nullptr;  // the module thread's
void note(Note n) {
    if (!(g_notes.fetch_or(n, std::memory_order_relaxed) & n) && g_wake) SetEvent(g_wake);
}

// --- configuration -------------------------------------------------------------------------------------------
std::wstring env(const wchar_t* name) {
    wchar_t v[1024];
    DWORD n = GetEnvironmentVariableW(name, v, 1024);
    return n && n < 1024 ? std::wstring(v, n) : std::wstring();
}
bool env_on(const wchar_t* name) {
    std::wstring v = env(name);
    return !v.empty() && v != L"0";
}
std::string read_file(const std::wstring& path, bool* ok) {
    *ok = false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    std::string s(size_t(size.QuadPart), '\0');
    DWORD got = 0;
    *ok = size.QuadPart < (1 << 26) && ReadFile(f, s.data(), DWORD(s.size()), &got, nullptr) && got == s.size();
    CloseHandle(f);
    return s;
}
std::wstring module_folder() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&module_folder), &self);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring s = path;
    return s.substr(0, s.find_last_of(L'\\'));
}

Keymap g_keymap;
PadScript g_script;
bool g_script_on = false;     // GULFSTREAM_PAD_SCRIPT given and parsed
bool g_host_pads = true;      // the host's controllers feed the pad (off with a script unless GULFSTREAM_INPUT_HOST=1)
bool g_kbm = true;            // keyboard + mouse feed the pad (GULFSTREAM_KBM=0: off; off with a script)
bool g_keyboard_device = false;  // GULFSTREAM_KEYBOARD=1: the title also sees a keyboard

// --- the host's GameInput: real controllers, keyboards and mice -----------------------------------------------
std::atomic<IGameInput*> g_host{nullptr};
using HostTable = DeviceTable<IGameInputDevice, 8>;
HostTable g_host_pads_table, g_host_keyboards, g_host_mice;

const char* host_kind_name(const HostTable* t) {
    return t == &g_host_pads_table ? "controller" : t == &g_host_keyboards ? "keyboard" : "mouse";
}

// The host's device callback (its own thread): the table changes; logging is fine here (not a title thread).
void CALLBACK host_device_changed(GameInputCallbackToken, void* context, IGameInputDevice* device, uint64_t, GameInputDeviceStatus now,
                                  GameInputDeviceStatus) {
    HostTable* t = static_cast<HostTable*>(context);
    bool connected = (now & GameInputDeviceConnected) != 0;
    const GameInputDeviceInfo* info = device->GetDeviceInfo();
    uint32_t slot = 0;
    const char* what = host_kind_name(t);
    switch (t->update(device, connected, &slot)) {
    case HostTable::kNew:
        xl::log("input: the host's %s %04x:%04x (family %d, status %#x) feeds the pad (slot %u)", what, info->vendorId, info->productId,
                info->deviceFamily, now, slot);
        break;
    case HostTable::kBack: xl::log("input: the host's %s %04x:%04x is back (slot %u)", what, info->vendorId, info->productId, slot); break;
    case HostTable::kGone: xl::log("input: the host's %s %04x:%04x went away (slot %u)", what, info->vendorId, info->productId, slot); break;
    case HostTable::kReplaced:
        g_counters.host_dropped++;
        xl::log("input: the host's %s %04x:%04x feeds the pad in slot %u, which held a device that went away (its object is dropped)", what,
                info->vendorId, info->productId, slot);
        if (g_wake) SetEvent(g_wake);  // the module's thread releases the old object after a grace period
        break;
    case HostTable::kFull:
        if (!t->full_said.exchange(1))
            xl::log("input: all 8 slots for the host's %ss hold connected devices: %04x:%04x is not used (said once)", what, info->vendorId,
                    info->productId);
        break;
    case HostTable::kIgnored: break;
    }
}

void host_start() {
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    lstrcatW(path, L"\\GameInput.dll");
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    auto create = m ? reinterpret_cast<HRESULT(WINAPI*)(IGameInput**)>(GetProcAddress(m, "GameInputCreate")) : nullptr;
    uint64_t t0 = now_us();
    IGameInput* host = nullptr;
    HRESULT hr = create ? create(&host) : E_NOINTERFACE;
    if (FAILED(hr) || !host) {
        xl::log("input: the host has no GameInput ('%ls', %#lx): no real controllers, no keyboard or mouse; the pad script still works", path, hr);
        return;
    }
    g_host.store(host, std::memory_order_release);
    // Asynchronous: the host lists its devices on its own thread (the title's own blocking listing through the host
    // took 1 s at start). A device found later simply starts feeding the pad.
    GameInputCallbackToken token;
    if (g_host_pads)
        host->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceAnyStatus, GameInputAsyncEnumeration, &g_host_pads_table,
                                     host_device_changed, &token);
    if (g_kbm || g_keyboard_device)
        host->RegisterDeviceCallback(nullptr, GameInputKindKeyboard, GameInputDeviceAnyStatus, GameInputAsyncEnumeration, &g_host_keyboards,
                                     host_device_changed, &token);
    if (g_kbm)
        host->RegisterDeviceCallback(nullptr, GameInputKindMouse, GameInputDeviceAnyStatus, GameInputAsyncEnumeration, &g_host_mice,
                                     host_device_changed, &token);
    xl::log("input: the host's GameInput '%ls' in %.1f ms: controllers %s, keyboard and mouse %s", path, (now_us() - t0) / 1000.0,
            g_host_pads ? "feed the pad" : "not used", g_kbm ? "feed the pad while the game has the focus (each keyboard and mouse read on its own)" : "not used");
}

// Is the foreground window one of this process? (6 ns: user32 answers from shared memory.)
HWND foreground_of_ours() {
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId() ? w : nullptr;
}

// Rumble off on every host controller (the script's quit, the launcher's end of the run). The host applies rumble
// only while the application has the focus, so a process that is gone cannot keep a pad shaking.
void rumble_off(const char* why) {
    if (!g_host.load(std::memory_order_acquire)) return;
    GameInputRumbleParams zero{};
    uint32_t n = 0;
    g_host_pads_table.each([&](uint32_t, IGameInputDevice* d) {
        d->SetRumbleState(&zero);
        n++;
    });
    xl::log("input: rumble stopped on %u host controller(s) (%s)", n, why);
}

// --- readings and devices --------------------------------------------------------------------------------------
struct Device;
std::atomic<uint64_t> g_sequence{0};  // over all devices: the order of readings

// A reading's references, one 64-bit word: the title's in the low 32 bits, the module's own short-lived ones (a
// "pin": current() while it checks that the reading is still the newest, a walk holding its best candidate) in the
// high 32. push() reuses a slot only when the whole word is 0. Kept apart because a title that releases once too
// often must not take the module's reference: before (audit 15), that release took the pin (1 -> 0) and the module's
// own decrement then drove the count to -1 (a slot that looked held for ever, or one the title held that looked free
// after its next AddRef). One word, so turning a pin into the title's reference is a single atomic add.
constexpr long long kPin = 1ll << 32;
constexpr long long kTitleRefs = kPin - 1;

struct Reading final : IGameInputReading {
    std::atomic<long long> refs{0};  // title references (low 32 bits) + pins (high 32); a reading held either way is not reused
    Device* device = nullptr;
    GameInputKind kind = GameInputKindUnknown;
    uint64_t sequence = 0;       // over all devices
    uint64_t device_sequence = 0;
    uint64_t timestamp = 0;
    GameInputGamepadState pad{};
    uint32_t key_count = 0;
    GameInputKeyState keys[16]{};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IGameInputReading)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG((++refs) & kTitleRefs); }
    // Only the title's own references, never below zero: a title that releases once too often must not make a reading
    // it (or another thread) still holds look free to reuse, nor take a pin of the module's.
    ULONG STDMETHODCALLTYPE Release() override {
        long long v = refs.load();
        for (;;) {
            if ((v & kTitleRefs) == 0) {
                g_counters.over_released++;
                note(kNoteOverRelease);
                return 0;
            }
            if (refs.compare_exchange_weak(v, v - 1)) return ULONG((v - 1) & kTitleRefs);
        }
    }
    void pin() { refs.fetch_add(kPin); }
    void unpin() { refs.fetch_sub(kPin); }
    void pin_to_title() { refs.fetch_add(1 - kPin); }  // the pin becomes the reference handed to the title
    GameInputKind STDMETHODCALLTYPE GetInputKind() override { return kind; }
    uint64_t STDMETHODCALLTYPE GetSequenceNumber(GameInputKind k) override { return (k & kind) ? device_sequence : 0; }
    uint64_t STDMETHODCALLTYPE GetTimestamp() override { return timestamp; }
    void STDMETHODCALLTYPE GetDevice(IGameInputDevice** out) override;
    bool STDMETHODCALLTYPE GetRawReport(IGameInputRawDeviceReport** out) override {
        if (out) *out = nullptr;
        return false;
    }
    uint32_t STDMETHODCALLTYPE GetControllerAxisCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerAxisState(uint32_t, float*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerButtonCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerButtonState(uint32_t, bool*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchState(uint32_t, GameInputSwitchPosition*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetKeyCount() override { return (kind & GameInputKindKeyboard) ? key_count : 0; }
    uint32_t STDMETHODCALLTYPE GetKeyState(uint32_t count, GameInputKeyState* out) override {
        Timed t(kCostState);
        if (!(kind & GameInputKindKeyboard) || !out) return 0;
        uint32_t n = count < key_count ? count : key_count;
        memcpy(out, keys, n * sizeof *out);
        return n;
    }
    bool STDMETHODCALLTYPE GetMouseState(GameInputMouseState*) override { return false; }
    uint32_t STDMETHODCALLTYPE GetTouchCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetTouchState(uint32_t, GameInputTouchState*) override { return 0; }
    bool STDMETHODCALLTYPE GetMotionState(GameInputMotionState*) override { return false; }
    bool STDMETHODCALLTYPE GetArcadeStickState(GameInputArcadeStickState*) override { return false; }
    bool STDMETHODCALLTYPE GetFlightStickState(GameInputFlightStickState*) override { return false; }
    bool STDMETHODCALLTYPE GetGamepadState(GameInputGamepadState* out) override {
        Timed t(kCostState);
        if (!(kind & GameInputKindGamepad) || !out) return false;
        *out = pad;
        return true;
    }
    bool STDMETHODCALLTYPE GetRacingWheelState(GameInputRacingWheelState*) override { return false; }
    bool STDMETHODCALLTYPE GetUiNavigationState(GameInputUiNavigationState* out) override {
        if (!(kind & GameInputKindUiNavigation) || !out) return false;
        // As a console pad: A accepts, B cancels, the d-pad and the left stick navigate, shoulders page.
        uint32_t b = pad.buttons, u = 0;
        if (b & GameInputGamepadMenu) u |= GameInputUiNavigationMenu;
        if (b & GameInputGamepadView) u |= GameInputUiNavigationView;
        if (b & GameInputGamepadA) u |= GameInputUiNavigationAccept;
        if (b & GameInputGamepadB) u |= GameInputUiNavigationCancel;
        if (b & GameInputGamepadX) u |= GameInputUiNavigationContext1;
        if (b & GameInputGamepadY) u |= GameInputUiNavigationContext2;
        if ((b & GameInputGamepadDPadUp) || pad.leftThumbstickY > 0.5f) u |= GameInputUiNavigationUp;
        if ((b & GameInputGamepadDPadDown) || pad.leftThumbstickY < -0.5f) u |= GameInputUiNavigationDown;
        if ((b & GameInputGamepadDPadLeft) || pad.leftThumbstickX < -0.5f) u |= GameInputUiNavigationLeft;
        if ((b & GameInputGamepadDPadRight) || pad.leftThumbstickX > 0.5f) u |= GameInputUiNavigationRight;
        if (b & GameInputGamepadLeftShoulder) u |= GameInputUiNavigationPageLeft;
        if (b & GameInputGamepadRightShoulder) u |= GameInputUiNavigationPageRight;
        if (pad.leftTrigger > 0.5f) u |= GameInputUiNavigationPageUp;
        if (pad.rightTrigger > 0.5f) u |= GameInputUiNavigationPageDown;
        out->buttons = GameInputUiNavigationButtons(u);
        return true;
    }
};

enum class Kind { Pad, Keyboard };
std::atomic<int> g_quit{0};  // 0 running, 1 quit (ExitProcess), 2 quit hard (TerminateProcess): one atomic, no torn pair

struct Device final : IGameInputDevice {
    Kind role;
    GameInputKind kinds;
    std::atomic<long> refs{0};  // the title's references (the object itself lives as long as the module)
    GameInputDeviceInfo info{};
    GameInputGamepadInfo pad_info{};
    GameInputUiNavigationInfo nav_info{};
    GameInputKeyboardInfo keyboard_info{};
    GameInputString name{};
    char name_text[64]{};

    // The readings. push() under ring_lock exclusive; walks under ring_lock shared; current() takes the newest
    // without the lock.
    SRWLOCK ring_lock = SRWLOCK_INIT;
    Reading ring[kRing];
    uint32_t next_slot = 0;
    std::atomic<Reading*> latest{nullptr};
    uint64_t device_sequence = 0;
    std::atomic<bool> behind{false};  // the last push was dropped (pushes are made under source_lock)

    // The sources, under source_lock (tried by the title's threads, taken by the module's thread).
    SRWLOCK source_lock = SRWLOCK_INIT;
    std::atomic<uint64_t> sampled_us{0};
    ScriptPlayer player;
    GameInputGamepadState host_state{};  // host controllers + keyboard/mouse (+ input_test's state) at the last sample
    KbmFilter filter;
    KbmGather kbm;
    bool focused = false;
    bool clipped = false;
    uint64_t clipped_us = 0;
    bool test_on = false;  // input_test: a host source it sets itself (XlInputTestHostState)
    GameInputGamepadState test_state{};
    // Script lines (log, quit) met while sampling: written to the log by the module's thread.
    struct Pending {
        uint64_t at;
        const ScriptEvent* event;
    };
    Pending pending[64];
    uint32_t pending_count = 0;

    void init(Kind r, uint8_t id_seed, const char* display) {
        role = r;
        kinds = r == Kind::Pad ? GameInputKindGamepad | GameInputKindUiNavigation : GameInputKindKeyboard;
        info.infoSize = sizeof info;
        // A console's own controller as far as the title can tell: Microsoft's vendor id, the Xbox Series pad, the
        // console's family; the id is fixed per device (the user module pairs every device with our one user).
        info.vendorId = 0x045E;
        info.productId = r == Kind::Pad ? 0x0B12 : 0x0000;
        info.revisionNumber = 0x0100;
        info.usage = r == Kind::Pad ? GameInputUsage{0x01, 0x05} : GameInputUsage{0x01, 0x06};
        info.hardwareVersion = {1, 0, 0, 0};
        info.firmwareVersion = {5, 17, 0, 0};
        for (int i = 0; i < 32; i++) info.deviceId.value[i] = uint8_t(0x58 + id_seed * 31 + i * 7);  // "X..." fixed bytes
        info.deviceRootId = info.deviceId;
        info.deviceFamily = r == Kind::Pad ? GameInputFamilyXboxOne : GameInputFamilyVirtual;
        info.capabilities = GameInputDeviceCapabilityNone;
        info.supportedInput = kinds;
        info.supportedRumbleMotors = r == Kind::Pad ? GameInputRumbleLowFrequency | GameInputRumbleHighFrequency | GameInputRumbleLeftTrigger | GameInputRumbleRightTrigger
                                                    : GameInputRumbleNone;
        if (r == Kind::Pad) {
            pad_info = {GameInputLabelXboxMenu, GameInputLabelXboxView, GameInputLabelXboxA, GameInputLabelXboxB, GameInputLabelXboxX,
                        GameInputLabelXboxY, GameInputLabelXboxDPadUp, GameInputLabelXboxDPadDown, GameInputLabelXboxDPadLeft,
                        GameInputLabelXboxDPadRight, GameInputLabelXboxLeftShoulder, GameInputLabelXboxRightShoulder,
                        GameInputLabelXboxLeftStickButton, GameInputLabelXboxRightStickButton};
            nav_info.menuButtonLabel = GameInputLabelXboxMenu;
            nav_info.viewButtonLabel = GameInputLabelXboxView;
            nav_info.acceptButtonLabel = GameInputLabelXboxA;
            nav_info.cancelButtonLabel = GameInputLabelXboxB;
            nav_info.upButtonLabel = GameInputLabelXboxDPadUp;
            nav_info.downButtonLabel = GameInputLabelXboxDPadDown;
            nav_info.leftButtonLabel = GameInputLabelXboxDPadLeft;
            nav_info.rightButtonLabel = GameInputLabelXboxDPadRight;
            nav_info.contextButton1Label = GameInputLabelXboxX;
            nav_info.contextButton2Label = GameInputLabelXboxY;
            nav_info.pageLeftButtonLabel = GameInputLabelXboxLeftShoulder;
            nav_info.pageRightButtonLabel = GameInputLabelXboxRightShoulder;
            nav_info.pageUpButtonLabel = GameInputLabelXboxLeftTrigger;
            nav_info.pageDownButtonLabel = GameInputLabelXboxRightTrigger;
            info.gamepadInfo = &pad_info;
            info.uiNavigationInfo = &nav_info;
        } else {
            keyboard_info = {GameInputAnsiKeyboard, 0x409, 104, 12, 16, 0, 0, nullptr};
            info.keyboardInfo = &keyboard_info;
        }
        strcpy_s(name_text, display);
        name = {uint32_t(strlen(name_text) + 1), uint32_t(strlen(name_text)), name_text};
        info.displayName = &name;
        for (Reading& r2 : ring) r2.device = this;
        // A connected device always has a current reading: the neutral one, made now.
        GameInputGamepadState neutral{};
        push(now_us(), neutral, nullptr, 0);
    }

    // A new reading. Its timestamp is raised to the newest one's when it would go backwards (a script event of a
    // segment that started while another source was pushed). Returns false when every slot is held by the title
    // (counted as dropped, said once in the log; the next sample tries again because the pad then differs from
    // the newest reading).
    bool push(uint64_t timestamp, const GameInputGamepadState& pad, const GameInputKeyState* keys, uint32_t key_count) {
        AcquireSRWLockExclusive(&ring_lock);
        Reading* last = latest.load(std::memory_order_relaxed);
        if (last && timestamp < last->timestamp) {
            timestamp = last->timestamp;
            g_counters.raised.fetch_add(1, std::memory_order_relaxed);
        }
        bool made = false;
        for (uint32_t tries = 0; tries < kRing && !made; tries++) {
            Reading& r = ring[next_slot];
            next_slot = (next_slot + 1) % kRing;
            // seq_cst against current(): a reader that referenced this slot before this load is seen here; one that
            // references it after sees that it is not the newest (or sees it complete once it is) and lets go.
            if (&r == last || r.refs.load() != 0) continue;
            r.kind = kinds;
            r.sequence = ++g_sequence;
            r.device_sequence = ++device_sequence;
            r.timestamp = timestamp;
            r.pad = pad;
            r.key_count = key_count < 16 ? key_count : 16;
            if (keys) memcpy(r.keys, keys, r.key_count * sizeof *keys);
            latest.store(&r);
            made = true;
        }
        behind.store(!made, std::memory_order_relaxed);  // every push carries the whole state: a later one that is made catches up
        ReleaseSRWLockExclusive(&ring_lock);
        if (made) {
            g_counters.readings.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_counters.dropped.fetch_add(1, std::memory_order_relaxed);
            note(kNoteDropped);
        }
        return made;
    }

    // Under source_lock.
    void sample(uint64_t now);
    void sample_pad(uint64_t now);
    void sample_keyboard(uint64_t now);
    GameInputGamepadState sample_host(uint64_t now);
    void sample_kbm(IGameInput* host, uint64_t now, GameInputGamepadState* into);
    void script_advance(uint64_t now);
    void defer(uint64_t at, const ScriptEvent& e) {
        if (pending_count < 64) {
            pending[pending_count++] = {at, &e};
        } else {
            g_counters.script_logs_lost.fetch_add(1, std::memory_order_relaxed);
            note(kNoteLogsLost);
        }
    }
    // What the pad is now: the script's state and the host's, merged.
    GameInputGamepadState target() const {
        GameInputGamepadState s = g_script_on ? player.state() : GameInputGamepadState{};
        pad_merge(&s, host_state);
        return s;
    }

    // Samples if the last sample is older than kRefreshUs and no other thread samples right now.
    // One clock read: the lock is only tried (no wait between the read and the lock), and the check is repeated under
    // the lock against the last sample's time, so a clock value that became stale (the thread was preempted) never
    // samples again nor underflows; a reading it makes cannot go back in time either (push raises it).
    void maybe_sample() {
        uint64_t now = now_us();
        if (now < sampled_us.load(std::memory_order_relaxed) + kRefreshUs) return;
        if (!TryAcquireSRWLockExclusive(&source_lock)) {
            g_counters.sample_busy.fetch_add(1, std::memory_order_relaxed);
            return;  // another thread samples: the newest reading as it is
        }
        if (now >= sampled_us.load(std::memory_order_relaxed) + kRefreshUs) sample(now);
        ReleaseSRWLockExclusive(&source_lock);
    }

    // The newest reading, after sampling, pinned (the caller turns the pin into the title's reference or drops it).
    // No lock: a pin taken on a slot that was replaced meanwhile is given back and the newest is taken again.
    Reading* current() {
        maybe_sample();
        for (;;) {
            Reading* r = latest.load();
            r->pin();
            if (latest.load() == r) return r;
            r->unpin();
        }
    }

    // IGameInputDevice
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IGameInputDevice)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(++refs) + 1; }
    ULONG STDMETHODCALLTYPE Release() override { return ULONG(--refs) + 1; }
    const GameInputDeviceInfo* STDMETHODCALLTYPE GetDeviceInfo() override {
        Timed t(kCostInfo);
        return &info;
    }
    GameInputDeviceStatus STDMETHODCALLTYPE GetDeviceStatus() override {
        return GameInputDeviceConnected | GameInputDeviceInputEnabled | (role == Kind::Pad ? GameInputDeviceOutputEnabled : GameInputDeviceNoStatus);
    }
    void STDMETHODCALLTYPE GetBatteryState(GameInputBatteryState* out) override {
        if (out) *out = {0, 0, 0, 0, GameInputBatteryNotPresent};  // wired
    }
    HRESULT STDMETHODCALLTYPE CreateForceFeedbackEffect(uint32_t, const GameInputForceFeedbackParams*, IGameInputForceFeedbackEffect** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;  // a pad has no force-feedback motors (rumble is SetRumbleState)
    }
    bool STDMETHODCALLTYPE IsForceFeedbackMotorPoweredOn(uint32_t) override { return false; }
    void STDMETHODCALLTYPE SetForceFeedbackMotorGain(uint32_t, float) override {}
    HRESULT STDMETHODCALLTYPE SetHapticMotorState(uint32_t, const GameInputHapticFeedbackParams*) override {
        todo("IGameInputDevice::SetHapticMotorState");
        return E_NOTIMPL;
    }
    void STDMETHODCALLTYPE SetRumbleState(const GameInputRumbleParams* params) override {
        g_counters.rumble++;
        // The title's rumble follows what happens in the game: its changes (the first 48, with the time) show that it
        // reacts to the pad even while nothing is drawn.
        static GameInputRumbleParams last{};
        static long changes = 0;
        static SRWLOCK said = SRWLOCK_INIT;
        GameInputRumbleParams now_params = params ? *params : GameInputRumbleParams{};
        AcquireSRWLockExclusive(&said);
        bool tell = memcmp(&now_params, &last, sizeof last) && changes < 48;
        if (tell) last = now_params, changes++;
        ReleaseSRWLockExclusive(&said);
        if (tell) {
            xl::log("input: %.3f s rumble low %.2f high %.2f triggers %.2f %.2f (%s)", (now_us() - g_process_start_us) / 1e6, now_params.lowFrequency,
                    now_params.highFrequency, now_params.leftTrigger, now_params.rightTrigger,
                    g_host.load() && g_host_pads ? "passed to the host's controllers" : "no real controller in use");
        }
        if (role != Kind::Pad || !g_host_pads) return;
        g_host_pads_table.each([&](uint32_t, IGameInputDevice* d) { d->SetRumbleState(&now_params); });
    }
    void STDMETHODCALLTYPE SetInputSynchronizationState(bool) override {}
    void STDMETHODCALLTYPE SendInputSynchronizationHint() override {}
    void STDMETHODCALLTYPE PowerOff() override {}
    HRESULT STDMETHODCALLTYPE CreateRawDeviceReport(uint32_t, GameInputRawDeviceReportKind, IGameInputRawDeviceReport** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetRawDeviceFeature(uint32_t, IGameInputRawDeviceReport** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetRawDeviceFeature(IGameInputRawDeviceReport*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendRawDeviceOutput(IGameInputRawDeviceReport*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendRawDeviceOutputWithResponse(IGameInputRawDeviceReport*, IGameInputRawDeviceReport** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE ExecuteRawDeviceIoControl(uint32_t, size_t, const void*, size_t, void*, size_t* used) override {
        if (used) *used = 0;
        return E_NOTIMPL;
    }
    bool STDMETHODCALLTYPE AcquireExclusiveRawDeviceAccess(uint64_t) override { return false; }
    void STDMETHODCALLTYPE ReleaseExclusiveRawDeviceAccess() override {}
};

void Reading::GetDevice(IGameInputDevice** out) {
    if (!out) return;
    device->AddRef();
    *out = device;
}

Device g_pad;
Device g_keyboard;
Device* g_devices[2];
uint32_t g_device_count = 0;

// --- the pad's sources (all under the device's source_lock) ----------------------------------------------------------
void Device::script_advance(uint64_t now) {
    uint64_t t = now > g_process_start_us ? now - g_process_start_us : 0;
    player.advance(
        t,
        [&](uint64_t at, const GameInputGamepadState& s) {
            GameInputGamepadState merged = s;  // the script's state with the host's as last sampled: no source is lost
            pad_merge(&merged, host_state);
            push(g_process_start_us + at, merged, nullptr, 0);
        },
        [&](uint64_t at, const ScriptEvent& e) { defer(at, e); },
        [&](uint64_t at, const ScriptEvent& e) {
            int none = 0;
            if (g_quit.compare_exchange_strong(none, e.mask ? 2 : 1)) defer(at, e);  // the module's thread quits (it wakes then)
        });
    g_counters.script_events = player.applied();
}

void Device::sample(uint64_t now) {
    sampled_us.store(now, std::memory_order_relaxed);
    if (role == Kind::Pad) sample_pad(now);
    else sample_keyboard(now);
}

void Device::sample_pad(uint64_t now) {
    Timed t(kCostRefresh);
    if (g_script_on) script_advance(now);
    bool host = g_host_pads || g_kbm || test_on;
    if (host) host_state = sample_host(now);
    // With a host source: compared with what the newest reading says. The script alone pushes its own changes, so
    // only a push the full ring dropped can leave the pad behind: then the next sample makes it. (The compare costs
    // a cold cache line once a frame: 0.53-0.56 us against 0.83-1.28 us per sample in the game, smoke.pad.)
    if (!host && !behind.load(std::memory_order_relaxed)) {
        g_counters.unchanged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    GameInputGamepadState want = target();
    if (pad_equal(want, latest.load(std::memory_order_relaxed)->pad)) {
        g_counters.unchanged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    push(now, want, nullptr, 0);
}

GameInputGamepadState Device::sample_host(uint64_t now) {
    GameInputGamepadState s{};
    IGameInput* host = g_host.load(std::memory_order_acquire);
    if (host && g_host_pads) {
        g_host_pads_table.each([&](uint32_t, IGameInputDevice* d) {
            IGameInputReading* r = nullptr;
            g_counters.host_reads.fetch_add(1, std::memory_order_relaxed);
            if (SUCCEEDED(host->GetCurrentReading(GameInputKindGamepad, d, &r)) && r) {
                GameInputGamepadState h;
                if (r->GetGamepadState(&h)) pad_merge(&s, h);
                r->Release();
            } else {
                g_counters.host_failures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    if (host && g_kbm) sample_kbm(host, now, &s);
    if (test_on) pad_merge(&s, test_state);
    return s;
}

void Device::sample_kbm(IGameInput* host, uint64_t now, GameInputGamepadState* into) {
    HWND window = foreground_of_ours();
    if (!window) {
        if (focused) {
            focused = false;
            kbm.lose_focus(&filter);  // a new baseline and a still mouse when the focus comes back
            if (clipped) ClipCursor(nullptr), clipped = false;
        }
        g_counters.kbm_unfocused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    focused = true;
    g_counters.kbm_samples.fetch_add(1, std::memory_order_relaxed);
    kbm.begin();
    // Every keyboard and every mouse on its own: GetCurrentReading(kind, nullptr) answers with the newest report of
    // ANY device of the kind, so a key held on one keyboard would vanish whenever another one reports.
    g_host_keyboards.each([&](uint32_t, IGameInputDevice* d) {
        IGameInputReading* r = nullptr;
        g_counters.host_reads.fetch_add(1, std::memory_order_relaxed);
        if (SUCCEEDED(host->GetCurrentReading(GameInputKindKeyboard, d, &r)) && r) {
            GameInputKeyState keys[16];
            uint32_t n = r->GetKeyState(16, keys);
            for (uint32_t i = 0; i < n; i++) {
                uint8_t vk = keys[i].virtualKey;
                if (!vk && keys[i].scanCode) vk = uint8_t(MapVirtualKeyW(keys[i].scanCode, MAPVK_VSC_TO_VK_EX));  // 0xE0xx: extended
                kbm.key(vk);
            }
            r->Release();
        }
    });
    g_host_mice.each([&](uint32_t slot, IGameInputDevice* d) {
        IGameInputReading* r = nullptr;
        g_counters.host_reads.fetch_add(1, std::memory_order_relaxed);
        if (SUCCEEDED(host->GetCurrentReading(GameInputKindMouse, d, &r)) && r) {
            GameInputMouseState m{};
            if (r->GetMouseState(&m)) kbm.mouse(slot, d, m);
            r->Release();
        }
    });
    GameInputGamepadState p;
    kbm_to_pad(g_keymap, kbm.end(now), &filter, &p);
    pad_merge(into, p);
    // Keep the cursor in the window (the mouse is the camera): Windows lifts a clip on every activation, so it is set
    // again now and then while we have the focus.
    if (g_keymap.mouse_capture && g_keymap.mouse_to_right_stick && (!clipped || now - clipped_us > 500000)) {
        RECT rect;
        if (GetClientRect(window, &rect)) {
            MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&rect), 2);
            ClipCursor(&rect);
            clipped = true;
            clipped_us = now;
        }
    }
}

void Device::sample_keyboard(uint64_t now) {
    Timed t(kCostRefresh);
    GameInputKeyState keys[16];
    uint32_t n = 0;
    IGameInput* host = g_host.load(std::memory_order_acquire);
    if (host && foreground_of_ours()) {
        g_host_keyboards.each([&](uint32_t, IGameInputDevice* d) {  // every keyboard's keys, each key once
            IGameInputReading* r = nullptr;
            g_counters.host_reads.fetch_add(1, std::memory_order_relaxed);
            if (SUCCEEDED(host->GetCurrentReading(GameInputKindKeyboard, d, &r)) && r) {
                GameInputKeyState got[16];
                uint32_t m = r->GetKeyState(16, got);
                for (uint32_t i = 0; i < m && n < 16; i++) {
                    bool seen = false;
                    for (uint32_t j = 0; j < n && !seen; j++) seen = keys[j].scanCode == got[i].scanCode;
                    if (!seen) keys[n++] = got[i];
                }
                r->Release();
            }
        });
    }
    Reading* last = latest.load(std::memory_order_relaxed);
    if (n == last->key_count && !memcmp(keys, last->keys, n * sizeof *keys)) {
        g_counters.unchanged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    GameInputGamepadState none{};
    push(now, none, keys, n);
}

bool ours(IGameInputDevice* d) {
    for (uint32_t i = 0; i < g_device_count; i++)
        if (g_devices[i] == d) return true;
    return false;
}

// --- callbacks the title registered ------------------------------------------------------------------------------
// Our devices never come or go, so a registration delivers its listing at once and nothing later: the table only
// counts what is open. When all 64 slots are taken (a title that never unregisters), the listing is still delivered
// and the token is marked (top bit) instead of stored.
struct Registration {
    GameInputCallbackToken token = 0;  // 0: free
    int type = 0;                      // 1 device, 2 guide button, 3 keyboard layout, 4 reading
};
constexpr int kRegistrations = 64;
constexpr GameInputCallbackToken kUntracked = 1ull << 63;
Registration g_registrations[kRegistrations];
std::mutex g_registration_mutex;
uint64_t g_next_token = 1;

GameInputCallbackToken add_registration(int type) {
    std::lock_guard lock(g_registration_mutex);
    g_counters.callbacks_open++;
    for (Registration& r : g_registrations) {
        if (r.token) continue;
        r.token = g_next_token++;
        r.type = type;
        return r.token;
    }
    if (g_counters.callbacks_untracked++ == 0)
        xl::log("input: all %d callback slots are open (the title does not unregister): further registrations work, untracked", kRegistrations);
    return kUntracked | g_next_token++;
}
bool remove_registration(GameInputCallbackToken token) {
    std::lock_guard lock(g_registration_mutex);
    if (!token) return false;
    if (token & kUntracked) {
        if (g_counters.callbacks_untracked <= 0) return false;
        g_counters.callbacks_untracked--;
        g_counters.callbacks_open--;
        return true;
    }
    for (Registration& r : g_registrations) {
        if (r.token != token) continue;
        r.token = 0;
        g_counters.callbacks_open--;
        return true;
    }
    return false;
}

// --- the summary --------------------------------------------------------------------------------------------------
long title_reading_refs() {
    long n = 0;
    for (uint32_t i = 0; i < g_device_count; i++)
        for (Reading& r : g_devices[i]->ring) n += long(r.refs.load() & kTitleRefs);  // the title's, not the module's pins
    return n;
}

void summary(const char* when) {
    double tpu = tsc_per_us();
    double seconds = (now_us() - g_process_start_us) / 1e6;
    char line[1024];
    int at = sprintf_s(line, "input (%s, %.1f s): ", when, seconds);
    for (int c = 0; c < kCosts; c++) {
        long long n = calls_of(c);
        if (n) at += sprintf_s(line + at, sizeof line - at, "%s %lld (%.1f/s, %.3f us each); ", kCostNames[c], n, n / (seconds > 0 ? seconds : 1),
                               cycles_of(c) / tpu / double(n));
    }
    xl::log("%s", line);
    xl::log("input (%s): readings made %lld (unchanged samples %lld, dropped %lld, timestamps raised %lld), samples skipped while another thread sampled %lld, not found %lld, too old %lld, host reads %lld (%lld failed), keyboard+mouse samples %lld (%lld without focus), host devices dropped %lld, rumble %lld, script events %lld (log lines lost %lld, longest work of the module's thread under the pad's lock %lld us); held by the title: readings %ld (released too often %lld), pad refs %ld, keyboard refs %ld, callbacks %ld (%ld untracked), interface refs %ld",
            when, g_counters.readings.load(), g_counters.unchanged.load(), g_counters.dropped.load(), g_counters.raised.load(), g_counters.sample_busy.load(),
            g_counters.not_found.load(), g_counters.too_old.load(), g_counters.host_reads.load(), g_counters.host_failures.load(),
            g_counters.kbm_samples.load(), g_counters.kbm_unfocused.load(), g_counters.host_dropped.load(), g_counters.rumble.load(),
            g_counters.script_events.load(), g_counters.script_logs_lost.load(), g_counters.worker_hold_max_us.load(), title_reading_refs(),
            g_counters.over_released.load(), g_pad.refs.load(), g_keyboard.refs.load(), g_counters.callbacks_open.load(),
            g_counters.callbacks_untracked.load(), g_counters.input_refs.load());
}
std::atomic<bool> g_exit_reported{false};
// The report of the end: once, from whichever path comes first (the script's quit, the launcher's request, the
// module's detach).
void exit_report(const char* when) {
    if (!g_exit_reported.exchange(true)) summary(when);
}

// --- IGameInput ------------------------------------------------------------------------------------------------------
bool matches(Device* d, GameInputKind kind, IGameInputDevice* filter) { return (d->kinds & kind) && (!filter || filter == d); }

HRESULT next_or_previous(Reading* ref, GameInputKind kind, IGameInputDevice* filter, IGameInputReading** out, bool next) {
    Timed t(kCostNext);
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!ref) return E_INVALIDARG;
    if (filter && !ours(filter)) {
        g_counters.other_device++;
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }
    if (next)
        for (uint32_t i = 0; i < g_device_count; i++)
            if (matches(g_devices[i], kind, filter)) g_devices[i]->maybe_sample();
    uint64_t now = now_us();  // after sampling: no reading is newer than this but one pushed meanwhile (no subtraction below)
    Reading* best = nullptr;
    for (uint32_t i = 0; i < g_device_count; i++) {
        Device* d = g_devices[i];
        if (!matches(d, kind, filter)) continue;
        AcquireSRWLockShared(&d->ring_lock);
        for (Reading& r : d->ring) {
            if (!r.sequence || r.timestamp + kHistoryUs < now) continue;
            bool after = next ? r.sequence > ref->sequence : r.sequence < ref->sequence;
            if (!after) continue;
            if (!best || (next ? r.sequence < best->sequence : r.sequence > best->sequence)) {
                if (best) best->unpin();
                best = &r;
                best->pin();  // held while other devices are looked at
            }
        }
        ReleaseSRWLockShared(&d->ring_lock);
    }
    bool too_old = ref->timestamp + kHistoryUs < now;
    if (best && best->device == ref->device && best->device_sequence != (next ? ref->device_sequence + 1 : ref->device_sequence - 1))
        too_old = true;  // the reading between them was reused
    if (too_old) {
        if (best) best->unpin();
        g_counters.too_old++;
        return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
    }
    if (!best) {
        g_counters.not_found++;
        return GAMEINPUT_E_READING_NOT_FOUND;
    }
    best->pin_to_title();
    *out = best;
    return S_OK;
}

struct Dispatcher final : IGameInputDispatcher {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = (iid == __uuidof(IUnknown) || iid == __uuidof(IGameInputDispatcher)) ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    // Our callbacks run at once on the caller's thread (device listing): there is never anything to dispatch.
    bool STDMETHODCALLTYPE Dispatch(uint64_t) override { return false; }
    HRESULT STDMETHODCALLTYPE OpenWaitHandle(HANDLE* out) override {
        if (!out) return E_POINTER;
        *out = CreateEventW(nullptr, TRUE, FALSE, nullptr);  // never signalled; the caller closes it
        return *out ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }
} g_dispatcher;

struct Input final : IGameInput {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IGameInput)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(++g_counters.input_refs); }
    ULONG STDMETHODCALLTYPE Release() override { return ULONG(--g_counters.input_refs); }
    uint64_t STDMETHODCALLTYPE GetCurrentTimestamp() override { return now_us(); }

    HRESULT STDMETHODCALLTYPE GetCurrentReading(GameInputKind kind, IGameInputDevice* filter, IGameInputReading** out) override {
        Timed t(kCostCurrent);
        if (!out) return E_POINTER;
        *out = nullptr;
        if (filter && !ours(filter)) {
            g_counters.other_device++;
            return GAMEINPUT_E_DEVICE_NOT_FOUND;
        }
        Reading* best = nullptr;
        for (uint32_t i = 0; i < g_device_count; i++) {
            Device* d = g_devices[i];
            if (!matches(d, kind, filter)) continue;
            Reading* r = d->current();
            if (!best || r->sequence > best->sequence) {
                if (best) best->unpin();
                best = r;
            } else {
                r->unpin();
            }
        }
        if (!best) {
            g_counters.not_found++;
            return GAMEINPUT_E_READING_NOT_FOUND;
        }
        best->pin_to_title();
        *out = best;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNextReading(IGameInputReading* ref, GameInputKind kind, IGameInputDevice* device, IGameInputReading** out) override {
        return next_or_previous(static_cast<Reading*>(ref), kind, device, out, true);
    }
    HRESULT STDMETHODCALLTYPE GetPreviousReading(IGameInputReading* ref, GameInputKind kind, IGameInputDevice* device, IGameInputReading** out) override {
        return next_or_previous(static_cast<Reading*>(ref), kind, device, out, false);
    }
    HRESULT STDMETHODCALLTYPE GetTemporalReading(uint64_t timestamp, IGameInputDevice* device, IGameInputReading** out) override {
        Timed t(kCostNext);
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!device || !ours(device)) return GAMEINPUT_E_DEVICE_NOT_FOUND;
        Device* d = static_cast<Device*>(device);
        d->maybe_sample();
        uint64_t now = now_us();
        if (timestamp > now || timestamp + kHistoryUs < now) return GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE;
        AcquireSRWLockShared(&d->ring_lock);
        Reading* best = nullptr;
        for (Reading& r : d->ring)
            if (r.sequence && r.timestamp <= timestamp && (!best || r.sequence > best->sequence)) best = &r;
        if (best) best->AddRef();  // the title's, at once (the module never drops it)
        ReleaseSRWLockShared(&d->ring_lock);
        if (!best) return GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE;
        *out = best;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterReadingCallback(IGameInputDevice*, GameInputKind kind, float, void*, GameInputReadingCallback, GameInputCallbackToken* token) override {
        if (token) *token = 0;
        char what[96];
        sprintf_s(what, "IGameInput::RegisterReadingCallback(kind %#x)", kind);
        todo(what);
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE RegisterDeviceCallback(IGameInputDevice* filter, GameInputKind kind, GameInputDeviceStatus status_filter, GameInputEnumerationKind enumeration,
                                                     void* context, GameInputDeviceCallback callback, GameInputCallbackToken* token_out) override {
        if (token_out) *token_out = 0;
        if (!callback) return E_INVALIDARG;
        GameInputCallbackToken token = add_registration(1);
        int listed = 0;
        // Our devices are always there and never change: the listing (blocking or not) is all a registration will
        // ever deliver, and it is delivered now, on the caller's thread, before this returns.
        if (enumeration != GameInputNoEnumeration) {
            for (uint32_t i = 0; i < g_device_count; i++) {
                Device* d = g_devices[i];
                GameInputDeviceStatus s = d->GetDeviceStatus();
                if (!matches(d, kind, filter) || !(s & status_filter)) continue;
                callback(token, context, d, now_us(), s, GameInputDeviceNoStatus);
                listed++;
            }
        }
        xl::log("input: RegisterDeviceCallback(kind %#x, status %#x, enumeration %d) -> token %#llx, %d device(s) listed at once", kind, status_filter,
                enumeration, token, listed);
        if (token_out) *token_out = token;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterGuideButtonCallback(IGameInputDevice*, void*, GameInputGuideButtonCallback, GameInputCallbackToken* token) override {
        // The guide button is the system's on a console; it never reaches the title here.
        GameInputCallbackToken t = add_registration(2);
        if (token) *token = t;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterKeyboardLayoutCallback(IGameInputDevice*, void*, GameInputKeyboardLayoutCallback, GameInputCallbackToken* token) override {
        GameInputCallbackToken t = add_registration(3);  // the layout never changes here
        if (token) *token = t;
        return S_OK;
    }
    void STDMETHODCALLTYPE StopCallback(GameInputCallbackToken) override {}  // nothing runs later than the registration
    bool STDMETHODCALLTYPE UnregisterCallback(GameInputCallbackToken token, uint64_t) override { return remove_registration(token); }
    HRESULT STDMETHODCALLTYPE CreateDispatcher(IGameInputDispatcher** out) override {
        if (!out) return E_POINTER;
        *out = &g_dispatcher;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateAggregateDevice(GameInputKind kind, IGameInputDevice** out) override {
        if (out) *out = nullptr;
        char what[96];
        sprintf_s(what, "IGameInput::CreateAggregateDevice(kind %#x)", kind);
        todo(what);
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromId(const APP_LOCAL_DEVICE_ID* id, IGameInputDevice** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        for (uint32_t i = 0; i < g_device_count && id; i++)
            if (!memcmp(&g_devices[i]->info.deviceId, id, sizeof *id)) {
                g_devices[i]->AddRef();
                *out = g_devices[i];
                return S_OK;
            }
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromObject(IUnknown*, IGameInputDevice** out) override {
        if (out) *out = nullptr;
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformHandle(HANDLE, IGameInputDevice** out) override {
        if (out) *out = nullptr;
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformString(LPCWSTR, IGameInputDevice** out) override {
        if (out) *out = nullptr;
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE EnableOemDeviceSupport(uint16_t vendor, uint16_t product, uint8_t, uint8_t) override {
        xl::log("input: EnableOemDeviceSupport(%04x:%04x): noted, no such device here", vendor, product);
        return S_OK;
    }
    void STDMETHODCALLTYPE SetFocusPolicy(GameInputFocusPolicy policy) override {
        xl::log("input: SetFocusPolicy(%#x): keyboard and mouse act only with the focus whatever it says", policy);
    }
} g_input;

// --- the module's thread: the script's timing and quit, segments that wait for a log line, the summary, notes ------
std::wstring g_log_path;
uint64_t g_log_offset = 0;  // the log's size when this module loaded: older lines belong to another run

// The launcher's request for the exit reports (src\launch\xlaunch.cpp): before it ends a run with TerminateProcess
// it sets "gulfstream-report-<pid>" (manual reset, never reset by anyone: every module that waits for it sees it, whenever
// it gets to its wait) and waits up to 3 s for each module's answer: "gulfstream-reported-<pid>" (xmem's governor) and
// "gulfstream-reported-input-<pid>" (ours). Before (audit 15), xmem reset the request at once and the launcher waited for
// xmem's answer only: a thread of ours that was not waiting at that instant woke on xmem's answer, which is also the
// launcher's signal to terminate, so our report and the rumble stop could be cut off.
HANDLE open_report_event(const wchar_t* what, DWORD access) {
    wchar_t name[64];
    swprintf_s(name, L"Local\\gulfstream-%s-%lu", what, GetCurrentProcessId());
    return OpenEventW(access, FALSE, name);
}
HANDLE create_report_event(const wchar_t* what) {  // or opens it when xmem (or the launcher's run) made it first
    wchar_t name[64];
    swprintf_s(name, L"Local\\gulfstream-%s-%lu", what, GetCurrentProcessId());
    return CreateEventW(nullptr, TRUE, FALSE, name);
}

// A soft quit ends with ExitProcess, under which the modules' detach code does not always run (seen in about 1 % of
// the audit's quits with the host's GameInput loaded): every report is written BEFORE it. Ours directly; the other
// modules' through the launcher's request events (xmem answers them).
[[noreturn]] void quit_now(bool hard) {
    rumble_off("the pad script quits");
    xl::log("pad script: the process ends now (%s)", hard ? "TerminateProcess" : "ExitProcess");
    exit_report(hard ? "exit, the pad script quits hard" : "exit, the pad script quits");
    if (!hard) {
        HANDLE ask = open_report_event(L"report", EVENT_MODIFY_STATE);
        HANDLE done = ask ? open_report_event(L"reported", SYNCHRONIZE) : nullptr;
        if (ask && done && SetEvent(ask))
            xl::log("pad script: the other modules' exit reports %s", WaitForSingleObject(done, 3000) == WAIT_OBJECT_0 ? "are written" : "were not written within 3 s");
        if (done) CloseHandle(done);
        if (ask) CloseHandle(ask);
    }
    if (hard) TerminateProcess(GetCurrentProcess(), 0);
    ExitProcess(0);
}

void say_notes() {
    static uint32_t said = 0;
    uint32_t n = g_notes.load(std::memory_order_relaxed) & ~said;
    if (!n) return;
    said |= n;
    if (n & kNoteDropped)
        xl::log("input: a reading was dropped: all %u slots of the pad's ring are held by the title (it releases readings late or not at all); the pad catches up at the next sample (said once; count in the summary)", kRing);
    if (n & kNoteOverRelease) xl::log("input: the title released a reading more often than it took it: ignored (said once; count in the summary)");
    if (n & kNoteLogsLost) xl::log("pad script: more than 64 log lines between two wakes of the module's thread: some were not written (said once)");
}

DWORD WINAPI module_thread(void*) {
    SetThreadDescription(GetCurrentThread(), L"gulfstream input");
    HANDLE log = g_script_on ? CreateFileW(g_log_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                           OPEN_EXISTING, 0, nullptr)
                             : INVALID_HANDLE_VALUE;
    uint64_t offset = g_log_offset;
    std::string carry;  // the end of the previous chunk, so that a text across two reads is found
    std::string chunk(g_script_on ? 65536 : 0, '\0');
    uint32_t waiting = 1;  // the next segment that waits for its text
    uint64_t wait_began = 0;
    uint64_t next_summary = now_us() + g_summary_us_period;
    HANDLE ask = create_report_event(L"report");             // the launcher's request (shared with xmem)
    HANDLE answered = create_report_event(L"reported-input");  // our answer, which the launcher waits for
    bool asked = false;
    for (;;) {
        uint64_t due = UINT64_MAX;
        if (g_script_on) {
            Device::Pending lines[64];
            uint32_t n;
            ULONG64 cycles0 = 0, cycles1 = 0;  // this thread's own cycles: what it does under the lock, not its preemption
            AcquireSRWLockExclusive(&g_pad.source_lock);
            QueryThreadCycleTime(GetCurrentThread(), &cycles0);
            uint64_t now = now_us();  // under the lock
            g_pad.script_advance(now);
            // whatever the title does, the pad shows the script now (a push the full ring dropped is made here)
            GameInputGamepadState want = g_pad.target();
            if (!pad_equal(want, g_pad.latest.load()->pad)) g_pad.push(now, want, nullptr, 0);
            uint64_t t = now - g_process_start_us;
            if (waiting < g_script.segments.size() && g_pad.player.segment_started(waiting - 1) && !wait_began) wait_began = t ? t : 1;
            due = g_pad.player.next_due();
            n = g_pad.pending_count;
            memcpy(lines, g_pad.pending, n * sizeof *lines);
            g_pad.pending_count = 0;
            QueryThreadCycleTime(GetCurrentThread(), &cycles1);
            ReleaseSRWLockExclusive(&g_pad.source_lock);
            long long held = long long(double(cycles1 - cycles0) / tsc_per_us());
            for (long long m = g_counters.worker_hold_max_us.load(); held > m && !g_counters.worker_hold_max_us.compare_exchange_weak(m, held);) {}
            for (uint32_t i = 0; i < n; i++) {
                const ScriptEvent& e = *lines[i].event;
                if (e.op == ScriptEvent::kLog) xl::log("pad script: %.3f s (line %u): %s", lines[i].at / 1e6, e.line, g_script.texts[e.text].c_str());
                else xl::log("pad script: %.3f s (line %u): quit%s", lines[i].at / 1e6, e.line, e.mask ? " hard" : "");
            }
        }
        if (int q = g_quit.load()) quit_now(q == 2);
        say_notes();

        uint64_t now = now_us();
        uint64_t t = now - g_process_start_us;
        uint64_t wake_in = 1000000;
        // a segment waiting for its text in the log
        if (g_script_on && waiting < g_script.segments.size() && wait_began) {
            const ScriptSegment& s = g_script.segments[waiting];
            bool found = false;
            if (log != INVALID_HANDLE_VALUE) {
                g_counters.log_looks.fetch_add(1, std::memory_order_relaxed);
                LARGE_INTEGER at;
                at.QuadPart = LONGLONG(offset);
                SetFilePointerEx(log, at, nullptr, FILE_BEGIN);
                DWORD got = 0;
                while (!found && ReadFile(log, chunk.data(), DWORD(chunk.size()), &got, nullptr) && got) {
                    offset += got;
                    std::string text = carry + chunk.substr(0, got);
                    size_t hit = text.find(s.wait_for);
                    if (hit != std::string::npos) {
                        found = true;
                        offset -= text.size() - (hit + s.wait_for.size());  // the next search goes on behind the hit
                        carry.clear();
                    } else {
                        carry = text.size() >= s.wait_for.size() ? text.substr(text.size() - (s.wait_for.size() - 1)) : text;
                    }
                }
            }
            bool timed_out = !found && s.timeout_us && t - wait_began >= s.timeout_us;
            if (found || timed_out) {
                // The time of the segment's start is taken under the pad's lock, after the log was read: no reading the
                // title's thread made meanwhile is newer than the segment's first event.
                AcquireSRWLockExclusive(&g_pad.source_lock);
                uint64_t started = now_us() - g_process_start_us;
                g_pad.player.start_segment(waiting, started);
                ReleaseSRWLockExclusive(&g_pad.source_lock);
                // The text is not repeated here: a later `after` with the same text must not find this line.
                if (timed_out) xl::log("pad script: %.3f s: the text of line %u did not appear within %.1f s: %s", started / 1e6, s.line, s.timeout_us / 1e6,
                                       s.quit_on_timeout ? "quit" : "going on");
                else xl::log("pad script: %.3f s: the text of line %u appeared in the log: its lines start now", started / 1e6, s.line);
                if (timed_out && s.quit_on_timeout) quit_now(false);
                waiting++;
                wait_began = 0;
                continue;
            }
            wake_in = 100000;  // the log is looked at ten times a second
        }
        if (g_summary_us_period && now >= next_summary) {
            char when[32];
            sprintf_s(when, "every %g s", g_summary_us_period / 1e6);
            summary(when);
            next_summary = now + g_summary_us_period;
        }
        g_host_pads_table.reclaim();
        g_host_keyboards.reclaim();
        g_host_mice.reclaim();
        if (due != UINT64_MAX) wake_in = std::min(wake_in, due > t ? due - t : 0);
        if (g_summary_us_period) wake_in = std::min(wake_in, next_summary > now ? next_summary - now : 0);
        HANDLE handles[2] = {g_wake, ask};
        DWORD count = ask && !asked ? 2 : 1;
        DWORD w = WaitForMultipleObjects(count, handles, FALSE, DWORD((wake_in + 999) / 1000));
        if (w == WAIT_OBJECT_0 + 1) {  // the launcher ends the run with TerminateProcess
            asked = true;
            rumble_off("the launcher ends the run");
            exit_report("exit, the launcher ends the run");
            if (answered) SetEvent(answered);
        }
    }
}

std::once_flag g_once;
void start() {
    std::call_once(g_once, [] {
        std::wstring map_path = env(L"GULFSTREAM_INPUT_MAP");
        if (map_path.empty()) map_path = module_folder() + L"\\input_map.txt";
        bool ok = false;
        std::string text = read_file(map_path, &ok);
        std::string errors;
        if (!ok) {
            keymap_parse(keymap_default_text(), &g_keymap, &errors);
            xl::log("input: no '%ls': the built-in keyboard and mouse table", map_path.c_str());
        } else if (!keymap_parse(text.c_str(), &g_keymap, &errors)) {
            xl::log("input: '%ls' has errors (those lines are skipped):\n%s", map_path.c_str(), errors.c_str());
        } else {
            xl::log("input: keyboard and mouse table '%ls'", map_path.c_str());
        }
        if (g_kbm || g_host_pads || g_keyboard_device) host_start();
        xl::log("input: the title sees %u device(s): the pad (%s)%s", g_device_count,
                g_script_on ? (g_host_pads ? "the script and the host's controllers" : "the pad script only") : "the host's controllers, keyboard and mouse",
                g_keyboard_device ? " and a keyboard" : "");
    });
}

}  // namespace

extern "C" HRESULT WINAPI XlGameInputCreate(IGameInput** out) {
    if (!out) return E_POINTER;
    start();
    g_input.AddRef();
    *out = &g_input;
    static std::atomic<long> said{0};
    if (said++ == 0) xl::log("input: GameInputCreate (ours) from %p, %.3f s after the start", _ReturnAddress(), (now_us() - g_process_start_us) / 1e6);
    return S_OK;
}

// For input_test.exe: [0] readings the title holds, [1] pad references, [2] keyboard references, [3] callback
// registrations open, [4] interface references, [5] readings dropped, [6] script events applied, [7] readings made,
// [8] samples of the sources, [9] samples skipped (another thread sampled), [10] releases beyond zero, [11] timestamps
// raised, [12] the module's thread's longest work under the pad's lock (us of its own cycles), [13] callbacks untracked,
// [14] looks at the log for an `after` (a test waits for these instead of for wall-clock time).
extern "C" __declspec(dllexport) void XlInputCounters(long long* out, unsigned count) {
    long long all[15] = {title_reading_refs(), g_pad.refs.load(), g_keyboard.refs.load(), g_counters.callbacks_open.load(), g_counters.input_refs.load(),
                         g_counters.dropped.load(), g_counters.script_events.load(), g_counters.readings.load(), calls_of(kCostRefresh),
                         g_counters.sample_busy.load(), g_counters.over_released.load(), g_counters.raised.load(),
                         g_counters.worker_hold_max_us.load(), g_counters.callbacks_untracked.load(), g_counters.log_looks.load()};
    for (unsigned i = 0; i < count && i < 15; i++) out[i] = all[i];
}
// For input_test.exe: when segment `segment` of the pad script started (us after the start of the process; the
// reading of an event at `at <t>` in it carries exactly that + t), UINT64_MAX while it waits or without a script.
extern "C" __declspec(dllexport) uint64_t XlInputSegmentStart(uint32_t segment) {
    if (!g_script_on) return UINT64_MAX;
    AcquireSRWLockShared(&g_pad.source_lock);
    uint64_t at = g_pad.player.segment_origin(segment);
    ReleaseSRWLockShared(&g_pad.source_lock);
    return at;
}
// For input_test.exe: our clock's value at the start of the process (t = 0 of the pad script), in microseconds.
extern "C" __declspec(dllexport) uint64_t XlInputProcessStart() { return g_process_start_us; }
extern "C" __declspec(dllexport) void XlInputSummary() { summary("asked"); }
// For input_test.exe: a host source of its own (held buttons, as a real controller would hold them), merged like the
// host's controllers from the next sample on; nullptr removes it.
extern "C" __declspec(dllexport) void XlInputTestHostState(const GameInputGamepadState* state) {
    AcquireSRWLockExclusive(&g_pad.source_lock);
    g_pad.test_on = state != nullptr;
    g_pad.test_state = state ? *state : GameInputGamepadState{};
    if (!state) g_pad.host_state = {}, g_pad.behind.store(true);  // the pad loses the test's buttons at the next sample
    g_pad.sampled_us.store(0, std::memory_order_relaxed);  // sample at the next call
    ReleaseSRWLockExclusive(&g_pad.source_lock);
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        // Never unloaded: the module's thread and the host's device callbacks run our code for the life of the
        // process, so a FreeLibrary by anyone must not take it away under them.
        HMODULE pinned;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        QueryPerformanceFrequency(&g_qpf);
        g_us0 = now_us();
        g_tsc0 = __rdtsc();
        // t = 0 of the script: the creation of the process (the launcher's --seconds counts from about there too).
        FILETIME created, a, b, c, now_ft;
        GetProcessTimes(GetCurrentProcess(), &created, &a, &b, &c);
        GetSystemTimePreciseAsFileTime(&now_ft);
        uint64_t since = ((uint64_t(now_ft.dwHighDateTime) << 32 | now_ft.dwLowDateTime) - (uint64_t(created.dwHighDateTime) << 32 | created.dwLowDateTime)) / 10;
        g_process_start_us = g_us0 > since ? g_us0 - since : 0;
        std::wstring period = env(L"GULFSTREAM_INPUT_SUMMARY");
        if (!period.empty()) g_summary_us_period = uint64_t(_wtof(period.c_str()) * 1e6);

        g_kbm = !env(L"GULFSTREAM_KBM").empty() ? env_on(L"GULFSTREAM_KBM") : true;
        g_keyboard_device = env_on(L"GULFSTREAM_KEYBOARD");
        std::wstring script = env(L"GULFSTREAM_PAD_SCRIPT");
        if (!script.empty()) {
            bool ok = false;
            std::string text = read_file(script, &ok);
            std::string errors;
            if (!ok) {
                xl::log("pad script: cannot read '%ls': no script", script.c_str());
            } else if (!script_parse(text.c_str(), &g_script, &errors)) {
                xl::log("pad script: '%ls' has errors, not used:\n%s", script.c_str(), errors.c_str());
            } else {
                g_script_on = true;
                g_host_pads = env_on(L"GULFSTREAM_INPUT_HOST");
                g_kbm = g_host_pads && g_kbm;
                xl::log("pad script: '%ls': %zu events in %zu segment(s); the pad is the script's%s", script.c_str(), g_script.events.size(),
                        g_script.segments.size(), g_host_pads ? " and the host's (GULFSTREAM_INPUT_HOST=1)" : " alone");
            }
        }
        g_pad.init(Kind::Pad, 1, g_script_on ? "gulfstream pad (script)" : "gulfstream pad");
        g_devices[g_device_count++] = &g_pad;
        if (g_keyboard_device) {
            g_keyboard.init(Kind::Keyboard, 2, "gulfstream keyboard");
            g_devices[g_device_count++] = &g_keyboard;
        }
        if (g_script_on) {
            g_pad.player.start(&g_script);
            g_log_path = env(L"GULFSTREAM_LOG");
            if (g_log_path.empty()) g_log_path = L"gulfstream.log";
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExW(g_log_path.c_str(), GetFileExInfoStandard, &fa)) g_log_offset = uint64_t(fa.nFileSizeHigh) << 32 | fa.nFileSizeLow;
        }
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE th = CreateThread(nullptr, 64 * 1024, module_thread, nullptr, 0, nullptr);  // runs once the loader lets go
        if (th) CloseHandle(th);
    } else if (reason == DLL_PROCESS_DETACH) {
        exit_report("exit");
    }
    return TRUE;
}
