// Keyboard + mouse as one gamepad: the table (input_map.txt) and the mapping of one sample to a pad state.
//
// The sample comes from the host's GameInput (gameinput.cpp): the keys held and the mouse's raw counts, so the
// mapping never asks Windows per key and the mouse keeps moving the camera when the cursor stands at a screen
// edge. Everything here runs on the title's polling thread: no allocation, a few dozen instructions per key held.
#include "input.h"
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace xin {

namespace {

struct Name {
    const char* name;
    uint32_t bits;
};
const Name kTargets[] = {
    {"a", GameInputGamepadA}, {"b", GameInputGamepadB}, {"x", GameInputGamepadX}, {"y", GameInputGamepadY},
    {"lb", GameInputGamepadLeftShoulder}, {"rb", GameInputGamepadRightShoulder},
    {"ls", GameInputGamepadLeftThumbstick}, {"rs", GameInputGamepadRightThumbstick},
    {"menu", GameInputGamepadMenu}, {"view", GameInputGamepadView},
    {"dpad_up", GameInputGamepadDPadUp}, {"dpad_down", GameInputGamepadDPadDown},
    {"dpad_left", GameInputGamepadDPadLeft}, {"dpad_right", GameInputGamepadDPadRight},
    {"up", GameInputGamepadDPadUp}, {"down", GameInputGamepadDPadDown},
    {"left", GameInputGamepadDPadLeft}, {"right", GameInputGamepadDPadRight},
    {"lt", kLeftTrigger}, {"rt", kRightTrigger},
    {"left_up", kLeftUp}, {"left_down", kLeftDown}, {"left_left", kLeftLeft}, {"left_right", kLeftRight},
    {"right_up", kRightUp}, {"right_down", kRightDown}, {"right_left", kRightLeft}, {"right_right", kRightRight},
    {"walk", kWalk}, {"none", 0},
};

struct Key {
    const char* name;
    uint8_t vk[3];  // a name may stand for several codes (Shift: the generic and both sides)
};
const Key kKeys[] = {
    {"space", {VK_SPACE}}, {"enter", {VK_RETURN}}, {"return", {VK_RETURN}}, {"escape", {VK_ESCAPE}}, {"esc", {VK_ESCAPE}},
    {"tab", {VK_TAB}}, {"backspace", {VK_BACK}}, {"capslock", {VK_CAPITAL}}, {"insert", {VK_INSERT}}, {"delete", {VK_DELETE}},
    {"home", {VK_HOME}}, {"end", {VK_END}}, {"pageup", {VK_PRIOR}}, {"pagedown", {VK_NEXT}},
    {"shift", {VK_SHIFT, VK_LSHIFT, VK_RSHIFT}}, {"lshift", {VK_LSHIFT}}, {"rshift", {VK_RSHIFT}},
    {"ctrl", {VK_CONTROL, VK_LCONTROL, VK_RCONTROL}}, {"lctrl", {VK_LCONTROL}}, {"rctrl", {VK_RCONTROL}},
    {"alt", {VK_MENU, VK_LMENU, VK_RMENU}}, {"lalt", {VK_LMENU}}, {"ralt", {VK_RMENU}},
    {"up", {VK_UP}}, {"down", {VK_DOWN}}, {"left", {VK_LEFT}}, {"right", {VK_RIGHT}},
};
const char* const kMouseNames[kMouseSources] = {"mouse1", "mouse2", "mouse3", "mouse4", "mouse5", "wheelup", "wheeldown", "wheelleft", "wheelright"};

bool equal_nocase(const char* a, const char* b) { return _stricmp(a, b) == 0; }

// A key name -> up to three virtual keys; 0 when unknown.
int key_codes(const char* name, uint8_t out[3]) {
    size_t n = strlen(name);
    if (n == 1 && (isalpha(uint8_t(name[0])) || isdigit(uint8_t(name[0])))) {
        out[0] = uint8_t(toupper(uint8_t(name[0])));  // VK_A..VK_Z, VK_0..VK_9 are the characters
        return 1;
    }
    if ((name[0] == 'f' || name[0] == 'F') && n <= 3 && isdigit(uint8_t(name[1]))) {
        int f = atoi(name + 1);
        if (f >= 1 && f <= 24) {
            out[0] = uint8_t(VK_F1 + f - 1);
            return 1;
        }
    }
    if (n == 7 && !_strnicmp(name, "numpad", 6) && isdigit(uint8_t(name[6]))) {
        out[0] = uint8_t(VK_NUMPAD0 + name[6] - '0');
        return 1;
    }
    for (const Key& k : kKeys) {
        if (!equal_nocase(k.name, name)) continue;
        int c = 0;
        for (uint8_t vk : k.vk)
            if (vk) out[c++] = vk;
        return c;
    }
    return 0;
}

float parse_float(const char* s, bool* ok) {
    char* end = nullptr;
    float v = strtof(s, &end);
    *ok = end && end != s && *end == 0;
    return v;
}

void add_error(std::string* errors, int line, const char* what, const char* text) {
    if (!errors) return;
    char b[256];
    _snprintf_s(b, sizeof b, _TRUNCATE, "line %d: %s '%s'\n", line, what, text);
    *errors += b;
}

float clamp1(float v) { return v > 1.f ? 1.f : v < -1.f ? -1.f : v; }

}  // namespace

uint32_t target_from_name(const char* name) {
    for (const Name& t : kTargets)
        if (equal_nocase(t.name, name)) return t.bits;
    return 0;
}

static bool target_known(const char* name) {
    for (const Name& t : kTargets)
        if (equal_nocase(t.name, name)) return true;
    return false;
}

bool keymap_parse(const char* text, Keymap* out, std::string* errors) {
    *out = Keymap{};
    bool clean = true;
    int line_no = 0;
    const char* p = text;
    while (*p) {
        line_no++;
        const char* eol = p;
        while (*eol && *eol != '\n') eol++;
        char line[512];
        size_t len = size_t(eol - p) < sizeof line - 1 ? size_t(eol - p) : sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        p = *eol ? eol + 1 : eol;
        if (char* hash = strchr(line, '#')) *hash = 0;
        char* eq = strchr(line, '=');
        // tokens: left of '=' one name, right of it one or more
        char* left = line;
        while (*left == ' ' || *left == '\t') left++;
        if (!*left || *left == '\r') continue;
        if (!eq) {
            add_error(errors, line_no, "no '=' in", left);
            clean = false;
            continue;
        }
        *eq = 0;
        char* end = eq - 1;
        while (end >= left && (*end == ' ' || *end == '\t')) *end-- = 0;
        char* right = eq + 1;

        // settings
        char* value = right;
        while (*value == ' ' || *value == '\t') value++;
        char* vend = value + strlen(value);
        while (vend > value && (vend[-1] == ' ' || vend[-1] == '\t' || vend[-1] == '\r')) *--vend = 0;
        bool ok = true;
        if (equal_nocase(left, "mouse")) {
            if (equal_nocase(value, "right_stick")) out->mouse_to_right_stick = true;
            else if (equal_nocase(value, "off") || equal_nocase(value, "none")) out->mouse_to_right_stick = false;
            else add_error(errors, line_no, "mouse is right_stick or off, not", value), clean = false;
            continue;
        }
        float* setting = equal_nocase(left, "mouse_sensitivity")    ? &out->mouse_sensitivity
                         : equal_nocase(left, "mouse_min")          ? &out->mouse_min
                         : equal_nocase(left, "mouse_exponent")     ? &out->mouse_exponent
                         : equal_nocase(left, "mouse_smoothing_ms") ? &out->mouse_smoothing_ms
                         : equal_nocase(left, "walk_scale")         ? &out->walk_scale
                                                                    : nullptr;
        bool* flag = equal_nocase(left, "mouse_invert_y") ? &out->mouse_invert_y : equal_nocase(left, "mouse_capture") ? &out->mouse_capture : nullptr;
        if (setting || flag) {
            float v = parse_float(value, &ok);
            if (!ok) {
                add_error(errors, line_no, "not a number:", value);
                clean = false;
            } else if (setting) {
                *setting = v;
            } else {
                *flag = v != 0;
            }
            continue;
        }

        // a binding
        uint32_t bits = 0;
        char* context = nullptr;
        for (char* t = strtok_s(right, " \t\r,", &context); t; t = strtok_s(nullptr, " \t\r,", &context)) {
            if (!target_known(t)) {
                add_error(errors, line_no, "unknown target", t);
                clean = false;
                continue;
            }
            bits |= target_from_name(t);
        }
        uint8_t vks[3] = {};
        int count = key_codes(left, vks);
        if (count) {
            for (int i = 0; i < count; i++) out->key[vks[i]] = bits;
            continue;
        }
        bool mouse = false;
        for (uint32_t m = 0; m < kMouseSources; m++)
            if (equal_nocase(left, kMouseNames[m])) out->mouse[m] = bits, mouse = true;
        if (!mouse) {
            add_error(errors, line_no, "unknown key", left);
            clean = false;
        }
    }
    return clean;
}

// The shipped table without its comments: what applies when input_map.txt is missing. input_test checks that the
// shipped file parses to exactly this.
const char* keymap_default_text() {
    return "W = left_up\nS = left_down\nA = left_left\nD = left_right\nAlt = walk\n"
           "I = right_up\nK = right_down\nJ = right_left\nL = right_right\n"
           "Shift = a\nSpace = x\nR = b\nF = y\nQ = rb\nTab = lb\nCtrl = ls\nC = rs\nMouse1 = rt\nMouse2 = lt\nMouse3 = rs\n"
           "Escape = menu\nV = view\nEnter = a\nBackspace = b\nUp = dpad_up\nDown = dpad_down\nLeft = dpad_left\nRight = dpad_right\n"
           "mouse = right_stick\nmouse_sensitivity = 0.25\nmouse_min = 0.15\nmouse_exponent = 1.0\nmouse_smoothing_ms = 15\n"
           "mouse_invert_y = 0\nmouse_capture = 0\nwalk_scale = 0.4\n";
}

void kbm_to_pad(const Keymap& map, const KbmSample& s, KbmFilter* filter, GameInputGamepadState* out) {
    uint32_t bits = 0;
    for (uint32_t i = 0; i < s.key_count && i < 16; i++) bits |= map.key[s.keys[i]];
    static const uint32_t kButtons[5] = {GameInputMouseLeftButton, GameInputMouseRightButton, GameInputMouseMiddleButton, GameInputMouseButton4,
                                         GameInputMouseButton5};
    for (int m = 0; m < 5; m++)
        if (s.mouse_buttons & kButtons[m]) bits |= map.mouse[m];
    if (s.wheel_y > 0) bits |= map.mouse[kWheelUp];
    if (s.wheel_y < 0) bits |= map.mouse[kWheelDown];
    if (s.wheel_x < 0) bits |= map.mouse[kWheelLeft];
    if (s.wheel_x > 0) bits |= map.mouse[kWheelRight];

    GameInputGamepadState p{};
    p.buttons = GameInputGamepadButtons(bits & kButtonMask);
    p.leftTrigger = (bits & kLeftTrigger) ? 1.f : 0.f;
    p.rightTrigger = (bits & kRightTrigger) ? 1.f : 0.f;
    float lx = float(!!(bits & kLeftRight)) - float(!!(bits & kLeftLeft));
    float ly = float(!!(bits & kLeftUp)) - float(!!(bits & kLeftDown));
    if (lx != 0 && ly != 0) lx *= 0.70710678f, ly *= 0.70710678f;  // a diagonal on the unit circle, as a real stick
    if (bits & kWalk) lx *= map.walk_scale, ly *= map.walk_scale;
    p.leftThumbstickX = lx;
    p.leftThumbstickY = ly;
    float rx = float(!!(bits & kRightRight)) - float(!!(bits & kRightLeft));
    float ry = float(!!(bits & kRightUp)) - float(!!(bits & kRightDown));
    if (rx != 0 && ry != 0) rx *= 0.70710678f, ry *= 0.70710678f;

    if (map.mouse_to_right_stick && s.dt_us > 0) {
        // Mouse velocity in counts per second -> deflection; screen y grows downwards, the stick's upwards.
        float scale = map.mouse_sensitivity * 1000.f / float(s.dt_us);  // = sens * (counts/s) / 1000
        float vx = float(s.dx) * scale;
        float vy = float(-s.dy) * scale * (map.mouse_invert_y ? -1.f : 1.f);
        float alpha = map.mouse_smoothing_ms > 0 ? 1.f - expf(-float(s.dt_us) / (map.mouse_smoothing_ms * 1000.f)) : 1.f;
        filter->rx += (vx - filter->rx) * alpha;
        filter->ry += (vy - filter->ry) * alpha;
        float m = sqrtf(filter->rx * filter->rx + filter->ry * filter->ry);
        float mx = 0, my = 0;
        if (m > 0.002f) {  // below: the mouse stands (the filter's tail)
            float shaped = m > 1.f ? 1.f : m;
            if (map.mouse_exponent != 1.f) shaped = powf(shaped, map.mouse_exponent);
            shaped = map.mouse_min + (1.f - map.mouse_min) * shaped;
            if (shaped > 1.f) shaped = 1.f;
            mx = filter->rx / m * shaped;
            my = filter->ry / m * shaped;
        } else {
            filter->rx = filter->ry = 0;
        }
        if (fabsf(mx) > fabsf(rx)) rx = mx;
        if (fabsf(my) > fabsf(ry)) ry = my;
    }
    p.rightThumbstickX = clamp1(rx);
    p.rightThumbstickY = clamp1(ry);
    *out = p;
}

void pad_merge(GameInputGamepadState* into, const GameInputGamepadState& o) {
    into->buttons = GameInputGamepadButtons(into->buttons | o.buttons);
    auto further = [](float& a, float b) {
        if (fabsf(b) > fabsf(a)) a = b;
    };
    further(into->leftTrigger, o.leftTrigger);
    further(into->rightTrigger, o.rightTrigger);
    further(into->leftThumbstickX, o.leftThumbstickX);
    further(into->leftThumbstickY, o.leftThumbstickY);
    further(into->rightThumbstickX, o.rightThumbstickX);
    further(into->rightThumbstickY, o.rightThumbstickY);
}

bool pad_equal(const GameInputGamepadState& a, const GameInputGamepadState& b) {
    return a.buttons == b.buttons && a.leftTrigger == b.leftTrigger && a.rightTrigger == b.rightTrigger &&
           a.leftThumbstickX == b.leftThumbstickX && a.leftThumbstickY == b.leftThumbstickY && a.rightThumbstickX == b.rightThumbstickX &&
           a.rightThumbstickY == b.rightThumbstickY;
}

}  // namespace xin
