// The pad script (GULFSTREAM_PAD_SCRIPT): timed pad events for unattended runs. Format: README.md, section "Input", and the head of src\input\scripts\start.pad.
//
// Parsed once into a flat list of events sorted by (segment, time); `every` lines and the ends of `tap`/`for` are
// expanded at parse time, so playing the script is a cursor walking an array: nothing is allocated or parsed while
// the title runs. A segment is the part of the script after an `after "<text>"` line: its times count from the
// moment that text appeared in the log (gameinput.cpp watches the log); the first segment starts with the process.
#include "input.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace xin {

namespace {

constexpr size_t kMaxEvents = 1u << 20;  // a bound on `every` expansion (a 10-hour script at 30 events per second)

struct Line {
    const char* p;
    int number;
    std::string* errors;
    bool* clean;

    void error(const char* what) {
        char b[256];
        _snprintf_s(b, sizeof b, _TRUNCATE, "line %d: %s\n", number, what);
        if (errors) *errors += b;
        *clean = false;
    }
    void skip() {
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    }
    bool end() {
        skip();
        return !*p || *p == '#';
    }
    // next whitespace-separated word, lower case
    bool word(char* out, size_t size) {
        skip();
        size_t n = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#') {
            if (n + 1 < size) out[n++] = char(tolower(uint8_t(*p)));
            p++;
        }
        out[n] = 0;
        return n > 0;
    }
    bool number_(double* out) {
        skip();
        char* e = nullptr;
        double v = strtod(p, &e);
        if (e == p) return false;
        p = e;
        *out = v;
        return true;
    }
    bool seconds(uint64_t* out) {
        double v;
        if (!number_(&v) || v < 0 || v > 1e7) return false;
        *out = uint64_t(llround(v * 1e6));
        return true;
    }
    bool quoted(std::string* out) {
        skip();
        if (*p != '"') return false;
        const char* q = strchr(p + 1, '"');
        if (!q) return false;
        out->assign(p + 1, q);
        p = q + 1;
        return true;
    }
    std::string rest() {
        skip();
        const char* e = p + strlen(p);
        while (e > p && (e[-1] == ' ' || e[-1] == '\r' || e[-1] == '\t')) e--;
        std::string s(p, e);
        p = e;
        return s;
    }
};

// One action at relative time `at` (within its segment) -> one or two events.
bool parse_action(Line& l, uint64_t at, uint32_t segment, PadScript* out) {
    char verb[32];
    if (!l.word(verb, sizeof verb)) {
        l.error("an action is missing");
        return false;
    }
    ScriptEvent e{};
    e.at_us = at;
    e.segment = segment;
    e.line = uint32_t(l.number);
    auto push = [&](const ScriptEvent& ev) {
        if (out->events.size() >= kMaxEvents) {
            l.error("too many events (every ... expands to more than 1M)");
            return false;
        }
        out->events.push_back(ev);
        return true;
    };
    auto targets = [&](uint32_t* bits) {
        char w[32];
        *bits = 0;
        bool any = false;
        while (!l.end() && l.word(w, sizeof w)) {
            uint32_t b = target_from_name(w);
            if (!b) {
                l.error("unknown button or target");
                return false;
            }
            *bits |= b;
            any = true;
        }
        if (!any) l.error("no button named");
        return any;
    };
    if (!strcmp(verb, "press") || !strcmp(verb, "release")) {
        if (!strcmp(verb, "release")) {
            const char* save = l.p;
            char w[32];
            if (l.word(w, sizeof w) && !strcmp(w, "all") && l.end()) {
                e.op = ScriptEvent::kReleaseAll;
                return push(e);
            }
            l.p = save;
        }
        e.op = verb[0] == 'p' ? ScriptEvent::kPress : ScriptEvent::kRelease;
        if (!targets(&e.mask)) return false;
        return push(e);
    }
    if (!strcmp(verb, "tap") || !strcmp(verb, "hold")) {
        char w[32];
        if (!l.word(w, sizeof w) || !target_from_name(w)) {
            l.error("tap/hold needs a button");
            return false;
        }
        uint64_t d = 100000;
        if (!l.end() && !l.seconds(&d)) {
            l.error("tap/hold: the duration is not a number");
            return false;
        }
        if (verb[0] == 'h' && d == 0) d = 100000;
        e.op = ScriptEvent::kPress;
        e.mask = target_from_name(w);
        ScriptEvent r = e;
        r.op = ScriptEvent::kRelease;
        r.at_us = at + d;
        return push(e) && push(r);
    }
    if (!strcmp(verb, "stick") || !strcmp(verb, "trigger")) {
        bool stick = verb[0] == 's';
        char w[32];
        if (!l.word(w, sizeof w) || (strcmp(w, "left") && strcmp(w, "right"))) {
            l.error("stick/trigger: left or right");
            return false;
        }
        e.op = stick ? ScriptEvent::kStick : ScriptEvent::kTrigger;
        e.which = w[0] == 'r';
        double x = 0, y = 0;
        if (!l.number_(&x) || (stick && !l.number_(&y))) {
            l.error(stick ? "stick: x and y" : "trigger: a value");
            return false;
        }
        if (stick ? (x < -1 || x > 1 || y < -1 || y > 1) : (x < 0 || x > 1)) {
            l.error(stick ? "stick: x and y lie in -1..1" : "trigger: the value lies in 0..1");
            return false;
        }
        e.x = float(x);
        e.y = float(y);
        uint64_t d = 0;
        if (!l.end()) {
            if (!l.word(w, sizeof w) || strcmp(w, "for") || !l.seconds(&d)) {
                l.error("expected 'for <seconds>'");
                return false;
            }
        }
        if (!push(e)) return false;
        if (d) {
            ScriptEvent r = e;
            r.x = r.y = 0;
            r.at_us = at + d;
            return push(r);
        }
        return true;
    }
    if (!strcmp(verb, "log")) {
        e.op = ScriptEvent::kLog;
        e.text = uint32_t(out->texts.size());
        out->texts.push_back(l.rest());
        return push(e);
    }
    if (!strcmp(verb, "quit")) {
        e.op = ScriptEvent::kQuit;
        char w[16];
        if (!l.end()) {
            if (l.word(w, sizeof w) && !strcmp(w, "hard")) e.mask = 1;  // TerminateProcess instead of ExitProcess
            else l.error("quit: only 'hard' may follow");
        }
        return push(e);
    }
    l.error("unknown action (press release tap hold stick trigger log quit)");
    return false;
}

}  // namespace

bool script_parse(const char* text, PadScript* out, std::string* errors) {
    *out = PadScript{};
    out->segments.push_back(ScriptSegment{});
    bool clean = true;
    int number = 0;
    const char* p = text;
    std::string buffer;
    while (*p) {
        number++;
        const char* eol = p;
        while (*eol && *eol != '\n') eol++;
        buffer.assign(p, eol);
        p = *eol ? eol + 1 : eol;
        Line l{buffer.c_str(), number, errors, &clean};
        if (l.end()) continue;
        char verb[32];
        l.word(verb, sizeof verb);
        uint32_t segment = uint32_t(out->segments.size() - 1);
        if (!strcmp(verb, "at")) {
            uint64_t t;
            if (!l.seconds(&t)) {
                l.error("at: a time in seconds");
                continue;
            }
            parse_action(l, t, segment, out);
        } else if (!strcmp(verb, "every")) {
            uint64_t period, from, to;
            char w1[16], w2[16];
            if (!l.seconds(&period) || period == 0 || !l.word(w1, sizeof w1) || strcmp(w1, "from") || !l.seconds(&from) ||
                !l.word(w2, sizeof w2) || strcmp(w2, "to") || !l.seconds(&to) || to < from) {
                l.error("every <period> from <t0> to <t1> <action>");
                continue;
            }
            const char* action = l.p;
            for (uint64_t t = from; t <= to; t += period) {
                l.p = action;
                if (!parse_action(l, t, segment, out)) break;
            }
        } else if (!strcmp(verb, "after")) {
            ScriptSegment s;
            s.line = uint32_t(number);
            if (!l.quoted(&s.wait_for) || s.wait_for.empty()) {
                l.error("after \"<text in the log>\" [timeout <seconds> [quit]]");
                continue;
            }
            char w[16];
            if (!l.end()) {
                if (!l.word(w, sizeof w) || strcmp(w, "timeout") || !l.seconds(&s.timeout_us)) {
                    l.error("after: expected 'timeout <seconds>'");
                    continue;
                }
                if (!l.end()) {
                    if (l.word(w, sizeof w) && !strcmp(w, "quit")) s.quit_on_timeout = true;
                    else l.error("after: only 'quit' may follow the timeout");
                }
            }
            out->segments.push_back(s);
            continue;
        } else {
            l.error("a line starts with at, every or after");
            continue;
        }
        if (!l.end()) l.error("unexpected text at the end of the line");
    }
    std::stable_sort(out->events.begin(), out->events.end(), [](const ScriptEvent& a, const ScriptEvent& b) {
        if (a.segment != b.segment) return a.segment < b.segment;
        if (a.at_us != b.at_us) return a.at_us < b.at_us;
        return a.line < b.line;
    });
    return clean;
}

void ScriptPlayer::start(const PadScript* script) {
    script_ = script;
    size_t n = script->segments.size();
    cursor_.assign(n, 0);
    end_.assign(n, 0);
    origin_.assign(n, UINT64_MAX);
    for (size_t i = 0, s = 0; s < n; s++) {
        cursor_[s] = uint32_t(i);
        while (i < script->events.size() && script->events[i].segment == s) i++;
        end_[s] = uint32_t(i);
    }
    origin_[0] = 0;
    state_ = GameInputGamepadState{};
    held_ = 0;
    applied_ = 0;
    for (int i = 0; i < 2; i++) sx_[i] = sy_[i] = tv_[i] = 0;
}

void ScriptPlayer::start_segment(uint32_t segment, uint64_t at_us) {
    if (segment < origin_.size() && origin_[segment] == UINT64_MAX) origin_[segment] = at_us;
}

bool ScriptPlayer::segment_started(uint32_t segment) const { return segment < origin_.size() && origin_[segment] != UINT64_MAX; }

uint64_t ScriptPlayer::next_due() const {
    uint64_t best = UINT64_MAX;
    for (size_t s = 0; s < cursor_.size(); s++)
        if (origin_[s] != UINT64_MAX && cursor_[s] < end_[s]) best = std::min(best, origin_[s] + script_->events[cursor_[s]].at_us);
    return best;
}

bool ScriptPlayer::finished() const {
    for (size_t s = 0; s < cursor_.size(); s++)
        if (cursor_[s] < end_[s]) return false;
    return true;
}

void ScriptPlayer::apply(const ScriptEvent& e) {
    float* sx = sx_;
    float* sy = sy_;
    float* tv = tv_;
    switch (e.op) {
    case ScriptEvent::kPress: held_ |= e.mask; break;
    case ScriptEvent::kRelease: held_ &= ~e.mask; break;
    case ScriptEvent::kReleaseAll: held_ = 0, sx[0] = sx[1] = sy[0] = sy[1] = tv[0] = tv[1] = 0; break;
    case ScriptEvent::kStick: sx[e.which] = e.x, sy[e.which] = e.y; break;
    case ScriptEvent::kTrigger: tv[e.which] = e.x; break;
    default: break;
    }
    GameInputGamepadState s{};
    s.buttons = GameInputGamepadButtons(held_ & kButtonMask);
    s.leftTrigger = (held_ & kLeftTrigger) ? 1.f : tv[0];
    s.rightTrigger = (held_ & kRightTrigger) ? 1.f : tv[1];
    // held stick directions (press left_up ...) win over explicit values
    float hx = float(!!(held_ & kLeftRight)) - float(!!(held_ & kLeftLeft)), hy = float(!!(held_ & kLeftUp)) - float(!!(held_ & kLeftDown));
    s.leftThumbstickX = (held_ & (kLeftLeft | kLeftRight)) ? hx : sx[0];
    s.leftThumbstickY = (held_ & (kLeftUp | kLeftDown)) ? hy : sy[0];
    hx = float(!!(held_ & kRightRight)) - float(!!(held_ & kRightLeft)), hy = float(!!(held_ & kRightUp)) - float(!!(held_ & kRightDown));
    s.rightThumbstickX = (held_ & (kRightLeft | kRightRight)) ? hx : sx[1];
    s.rightThumbstickY = (held_ & (kRightUp | kRightDown)) ? hy : sy[1];
    state_ = s;
}

}  // namespace xin
