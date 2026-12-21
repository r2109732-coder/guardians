// xbox_input.cpp - the console's input: Windows.Xbox.Input.Gamepad / Controller (statics, the gamepads, their readings)
// over this PC's controllers (XInput: Xbox pads, and others through Steam Input) and its keyboard and mouse (kbm.cpp),
// as one pad. Test runs (GUARDIANS_BACKGROUND=1)
// never read the player's controllers: they get one virtual pad driven by GUARDIANS_INPUT
// ("<seconds>:<BUTTON>/<ms>,...", buttons A B X Y MENU VIEW UP DOWN LEFT RIGHT LB RB LS RS; sticks LX+ LX- LY+ LY- RX+
// RX- RY+ RY-; triggers LT RT).
//
// The console's layouts (no public headers; IIDs from the game's calls):
// IGamepad {082e402c-...}: 0 SetVibration(GamepadVibration*), 1 GetCurrentReading(&reading),
// 2 GetRawCurrentReading(&RawGamepadReading); IController {9776ff56-...}: 0 Id (uint64), 1 Type (string), 2 User;
// IGamepadReading: 0 Timestamp, 1 Buttons, 2-15 IsDPadUp / Down / Left / Right, Menu, View, LeftThumbstick,
// RightThumbstick, LeftShoulder, RightShoulder, A, B, X, Y pressed, 16-21 LeftTrigger, RightTrigger,
// LeftThumbstickX / Y, RightThumbstickX / Y. GamepadButtons: Menu 0x4, View 0x8, A 0x10, B 0x20, X 0x40, Y 0x80,
// DPad up / down / left / right 0x100-0x800, shoulders 0x1000 / 0x2000, thumbsticks 0x4000 / 0x8000.
#include "winrt_coll.h"
#include <xinput.h>
#include <mutex>
#include <algorithm>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void set_setting(const wchar_t *section, const wchar_t *key, const std::wstring &value);   // host.cpp
static const GUID IID_IGamepad = wguid("082e402c-07df-45e1-a5ab-a3127af197b5");
static const GUID IID_IController = wguid("9776ff56-9bfd-4581-ad45-b645bba526d6");
void *xbox_user();                                       // xbox_user.cpp

enum : uint32_t { B_MENU = 0x4, B_VIEW = 0x8, B_A = 0x10, B_B = 0x20, B_X = 0x40, B_Y = 0x80, B_UP = 0x100, B_DOWN = 0x200, B_LEFT = 0x400,
                  B_RIGHT = 0x800, B_LB = 0x1000, B_RB = 0x2000, B_LS = 0x4000, B_RS = 0x8000 };
// the game's values, and the raw ones they came from (XInput's: triggers 0-255, sticks -32768..32767; recordings keep these)
struct PadState { uint32_t buttons = 0; float lt = 0, rt = 0, lx = 0, ly = 0, rx = 0, ry = 0; uint8_t raw_t[2] = {0, 0}; int16_t raw_s[4] = {0, 0, 0, 0}; };

// ---- sources
static bool test_mode() {
    static int t = -1;
    if (t < 0) { wchar_t v[8]; t = GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", v, 8) && v[0] == L'1'; }
    return t == 1;
}
typedef DWORD (WINAPI *xget_t)(DWORD, XINPUT_STATE *);
typedef DWORD (WINAPI *xset_t)(DWORD, XINPUT_VIBRATION *);
static xget_t x_get;
static xset_t x_set;
static void load_xinput() {
    static bool done;
    if (done) return;
    done = true;
    HMODULE m = LoadLibraryExW(L"xinput1_4.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) m = LoadLibraryExW(L"xinput9_1_0.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    x_get = m ? (xget_t)(void *)GetProcAddress(m, "XInputGetState") : NULL;
    x_set = m ? (xset_t)(void *)GetProcAddress(m, "XInputSetState") : NULL;
    hlog("input: XInput %s", x_get ? "ready" : "NOT available");
}
static float stick(SHORT v) { float f = v / 32767.0f; return f < -1 ? -1 : f; }
static void from_raw(PadState *s) {
    s->lt = s->raw_t[0] / 255.0f; s->rt = s->raw_t[1] / 255.0f;
    s->lx = stick(s->raw_s[0]); s->ly = stick(s->raw_s[1]); s->rx = stick(s->raw_s[2]); s->ry = stick(s->raw_s[3]);
}
static void pad_from_xinput(const XINPUT_GAMEPAD &gp, PadState *s);
static bool read_xinput(int i, PadState *s) {
    load_xinput();
    XINPUT_STATE st = {};
    if (!x_get || x_get((DWORD)i, &st) != ERROR_SUCCESS) return false;
    pad_from_xinput(st.Gamepad, s);
    return true;
}
static void pad_from_xinput(const XINPUT_GAMEPAD &gp, PadState *s) {
    const WORD b = gp.wButtons;
    uint32_t o = 0;
    if (b & XINPUT_GAMEPAD_START) o |= B_MENU;
    if (b & XINPUT_GAMEPAD_BACK) o |= B_VIEW;
    if (b & XINPUT_GAMEPAD_A) o |= B_A;
    if (b & XINPUT_GAMEPAD_B) o |= B_B;
    if (b & XINPUT_GAMEPAD_X) o |= B_X;
    if (b & XINPUT_GAMEPAD_Y) o |= B_Y;
    if (b & XINPUT_GAMEPAD_DPAD_UP) o |= B_UP;
    if (b & XINPUT_GAMEPAD_DPAD_DOWN) o |= B_DOWN;
    if (b & XINPUT_GAMEPAD_DPAD_LEFT) o |= B_LEFT;
    if (b & XINPUT_GAMEPAD_DPAD_RIGHT) o |= B_RIGHT;
    if (b & XINPUT_GAMEPAD_LEFT_SHOULDER) o |= B_LB;
    if (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) o |= B_RB;
    if (b & XINPUT_GAMEPAD_LEFT_THUMB) o |= B_LS;
    if (b & XINPUT_GAMEPAD_RIGHT_THUMB) o |= B_RS;
    s->buttons = o;
    s->raw_t[0] = gp.bLeftTrigger; s->raw_t[1] = gp.bRightTrigger;
    s->raw_s[0] = gp.sThumbLX; s->raw_s[1] = gp.sThumbLY;
    s->raw_s[2] = gp.sThumbRX; s->raw_s[3] = gp.sThumbRY;
    from_raw(s);
}
// the keyboard and mouse (kbm.cpp) on top of the controller: buttons together, the further-pulled trigger, the sticks
// added up
static void add_kbm(PadState *s) {
    KbmPad k;
    if (!kbm_read(&k)) return;
    XINPUT_GAMEPAD gp = {k.buttons, k.lt, k.rt, k.lx, k.ly, k.rx, k.ry};
    PadState m;
    pad_from_xinput(gp, &m);
    s->buttons |= m.buttons;
    for (int i = 0; i < 2; i++) s->raw_t[i] = std::max(s->raw_t[i], m.raw_t[i]);
    for (int i = 0; i < 4; i++) s->raw_s[i] = (int16_t)std::clamp((int)s->raw_s[i] + m.raw_s[i], -32768, 32767);
    from_raw(s);
}
// the in-game menu (launcher.cpp): the game reads an idle controller while it is open, and after it closes until every
// button and trigger is let go, so the press that closed it doesn't reach the game
static void hold_for_menu(PadState *s) {
    static LONG seen_closed;
    static bool waiting;
    LONG c = menu_closed_count();
    if (c != seen_closed) { seen_closed = c; waiting = true; }
    if (menu_is_open()) { *s = PadState(); return; }
    if (!waiting) return;
    if (s->buttons || s->raw_t[0] > 30 || s->raw_t[1] > 30) *s = PadState();
    else waiting = false;
}
// The game's one pad reads whichever XInput controller is connected, in any slot: the one it read last while that
// stays connected, and another one as soon as that one is used while the last one sits idle. Slots that read as empty
// are asked again once a second (XInputGetState on an empty slot is slow). So a controller turned on after the game
// started works too: the game takes its pads when it starts and does not look for new ones.
static volatile LONG g_xslot = -1;                       // the XInput slot the pad reads now (-1: none connected)
static bool pad_idle(const PadState &s) {
    auto moved = [](int16_t v) { return v > 8000 || v < -8000; };
    return !s.buttons && s.raw_t[0] < 40 && s.raw_t[1] < 40 && !moved(s.raw_s[0]) && !moved(s.raw_s[1]) && !moved(s.raw_s[2]) && !moved(s.raw_s[3]);
}
static void read_any_xinput(PadState *out) {
    static std::mutex m;
    static bool connected[4];
    static DWORD last_scan;
    static bool scanned;
    std::lock_guard<std::mutex> g(m);
    DWORD now = GetTickCount();
    bool scan = !scanned || now - last_scan >= 1000;
    if (scan) { scanned = true; last_scan = now; }
    int cur = g_xslot;
    PadState s[4];
    bool here[4] = {};
    for (int i = 0; i < 4; i++) {
        if (i != cur && !connected[i] && !scan) continue;
        here[i] = read_xinput(i, &s[i]);
        if (here[i] != connected[i]) {
            connected[i] = here[i];
            hlog("input: XInput controller %d %s", i, here[i] ? "connected" : "disconnected");
        }
    }
    int next = cur >= 0 && here[cur] ? cur : -1;
    for (int i = 0; i < 4; i++)
        if (here[i] && i != next && (next < 0 || (!pad_idle(s[i]) && pad_idle(s[next])))) next = i;
    if (next != cur) {
        g_xslot = next;
        if (next >= 0) hlog("input: the game's pad now reads XInput controller %d", next);
        else hlog("input: no XInput controller connected: the game's pad reads as idle until one is");
    }
    *out = next >= 0 ? s[next] : PadState();
}
// the test pad's script
// sticks and triggers too: LX+ LX- LY+ LY- RX+ RX- RY+ RY- (full deflection), LT RT (full pull)
struct Press { double at, until; uint32_t button; int axis; float value; };
static std::vector<Press> &script() {
    static std::vector<Press> s;
    static bool parsed;
    if (parsed) return s;
    parsed = true;
    wchar_t v[4096];
    if (!GetEnvironmentVariableW(L"GUARDIANS_INPUT", v, 4096)) return s;
    std::string t = narrow(v);
    static const struct { const char *n; uint32_t b; } names[] = {{"A", B_A}, {"B", B_B}, {"X", B_X}, {"Y", B_Y}, {"MENU", B_MENU}, {"START", B_MENU},
        {"VIEW", B_VIEW}, {"BACK", B_VIEW}, {"UP", B_UP}, {"DOWN", B_DOWN}, {"LEFT", B_LEFT}, {"RIGHT", B_RIGHT}, {"LB", B_LB}, {"RB", B_RB},
        {"LS", B_LS}, {"RS", B_RS}};
    size_t p = 0;
    while (p < t.size()) {
        size_t e = t.find(',', p);
        std::string item = t.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = e == std::string::npos ? t.size() : e + 1;
        double at = atof(item.c_str());
        size_t c = item.find(':'), sl = item.find('/');
        if (c == std::string::npos) continue;
        std::string name = item.substr(c + 1, (sl == std::string::npos ? item.size() : sl) - c - 1);
        double ms = sl == std::string::npos ? 150 : atof(item.c_str() + sl + 1);
        for (auto &n : names) if (name == n.n) s.push_back({at, at + ms / 1000.0, n.b, -1, 0});
        static const char *axes[] = {"LX", "LY", "RX", "RY"};
        for (int a = 0; a < 4; a++)
            if (name.size() == 3 && !name.compare(0, 2, axes[a]) && (name[2] == '+' || name[2] == '-'))
                s.push_back({at, at + ms / 1000.0, 0, a, name[2] == '+' ? 1.0f : -1.0f});
        if (name == "LT") s.push_back({at, at + ms / 1000.0, 0, 4, 1.0f});
        if (name == "RT") s.push_back({at, at + ms / 1000.0, 0, 5, 1.0f});
    }
    hlog("input: test pad script with %zu presses", s.size());
    return s;
}
static void read_script(PadState *s) {
    double t = now_s();
    s->buttons = 0;
    s->lx = s->ly = s->rx = s->ry = s->lt = s->rt = 0;
    for (auto &p : script()) {
        if (t < p.at || t >= p.until) continue;
        s->buttons |= p.button;
        if (p.axis >= 0 && p.axis < 4) s->raw_s[p.axis] = p.value > 0 ? 32767 : -32768;
        if (p.axis >= 4) s->raw_t[p.axis - 4] = 255;
    }
    from_raw(s);
}

// ---- recording (play sessions) and replay (test runs)
// A play session records what the game read from the pads: data\logs\inputs\input-<local date>-<time>.txt (the newest
// 10 sessions kept), with the saves as they were at the start (<name>-saves\, the replay starts from them) and an F8
// marker's screenshots (<name>-marks\). Lines:
//   c <wall> <active> <polls> <frames> <slot> <buttons> <lt> <rt> <lx> <ly> <rx> <ry>   a pad's reading changed (raw
//       XInput values: triggers 0-255, sticks -32768..32767; buttons as GamepadButtons, hex)
//   s <wall> <active> <polls> <frames>   about once a second
//   g <wall> <active> <seconds>          the game read no pad for that long (0.1 s or more)
//   m <wall> <active> <n>                F8 was pressed (marker n)
//   p <wall> <active> <phase> <n>        the n-th phase change: from then on (for 0.5 s or more) the frames were a video
//                                        (1: 16 draws or fewer - the cinematics) or a scene (2: menus, play)
// wall = seconds since the game started; active = the same, but a pause between two reads counts at most 0.1 s, so a
// load that took longer or shorter on another run does not shift what follows; polls = readings the game took of that
// pad (s lines: of all pads); frames = frames presented. A test run replays one: GUARDIANS_INPUT_REPLAY=<file>
// [GUARDIANS_REPLAY_CLOCK=active (default) | wall | polls | frames]; the recorded pad that changed most drives the
// virtual pad. On the active clock the phase changes anchor it: when the run makes its n-th change the replay jumps to
// where the recording made it, and a replay that gets there first waits (up to 30 s) for the run. Play itself is not
// deterministic (frame times differ), so a long replay drifts; the anchors keep its start of play right.
// GUARDIANS_INPUT_RECORD=1 records a test run too (its scripted pad); =0 (or [input] record=off) none.
struct ClockNow { double wall, active; uint64_t polls, frames; };
static const double READ_GAP = 0.1;
static std::mutex g_rec_lock;                            // everything below; held through a whole read_pad
static HANDLE g_rec = INVALID_HANDLE_VALUE;
static std::wstring g_rec_dir, g_rec_base;               // data\logs\inputs, input-<date>-<time>
static std::string g_rec_buf;
static uint64_t g_rec_bytes;
static double g_t0 = -1, g_last_read = -1, g_active, g_next_s, g_flushed;
static uint64_t g_polls, g_slot_polls[4];
static PadState g_rec_last[4];
static bool g_rec_seen[4];
static int g_marks;
static const uint64_t REC_CAP = 256ull << 20;

static void rec_write_locked() {
    if (g_rec == INVALID_HANDLE_VALUE || g_rec_buf.empty()) { g_rec_buf.clear(); return; }
    DWORD w = 0;
    WriteFile(g_rec, g_rec_buf.data(), (DWORD)g_rec_buf.size(), &w, NULL);
    g_rec_bytes += w;
    g_rec_buf.clear();
    g_flushed = now_s();
    if (g_rec_bytes >= REC_CAP) {
        static const char end[] = "# stopped here: the recording reached 256 MB\n";
        WriteFile(g_rec, end, sizeof end - 1, &w, NULL);
        CloseHandle(g_rec);
        g_rec = INVALID_HANDLE_VALUE;
        hlog("input: the recording reached 256 MB and stopped");
    }
}
static void rec_put(const char *fmt, ...) {
    if (g_rec == INVALID_HANDLE_VALUE) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) g_rec_buf.append(line, n < (int)sizeof line ? n : (int)sizeof line - 1);
}
// the phase of the frames (video / scene, from the engine's draw count), each change confirmed after 0.5 s
typedef uint64_t (*draws_fn_t)();
static draws_fn_t g_draws_fn;
static double g_draws_looked;
static int g_phase, g_pending_phase, g_phase_changes;
static double g_pending_wall, g_pending_active;
static void replay_phase(int n, int phase, double active);
static void phase_tick(double t, double wall, double active) {
    if (!g_draws_fn) {
        if (t - g_draws_looked < 1) return;
        g_draws_looked = t;
        HMODULE m = GetModuleHandleW(L"guardians-engine.dll");
        g_draws_fn = m ? (draws_fn_t)(void *)GetProcAddress(m, "guardians_frame_draws") : NULL;
        if (!g_draws_fn) return;
    }
    if (g_presents < 2) return;
    int ph = g_draws_fn() <= 16 ? 1 : 2;
    if (ph == g_phase) { g_pending_phase = 0; return; }
    if (ph != g_pending_phase) { g_pending_phase = ph; g_pending_wall = wall; g_pending_active = active; return; }
    if (wall - g_pending_wall < 0.5) return;
    g_phase = ph;
    g_pending_phase = 0;
    g_phase_changes++;
    rec_put("p %.4f %.4f %d %d\n", g_pending_wall, g_pending_active, ph, g_phase_changes);
    hlog("input: phase change %d at %.1f s of play: %s", g_phase_changes, g_pending_wall, ph == 1 ? "a video" : "a scene");
    replay_phase(g_phase_changes, ph, g_pending_active);
}
// one read by the game: the clocks move on (gap and once-a-second lines written)
static ClockNow clock_tick(int slot) {
    double t = now_s();
    if (g_t0 < 0) g_t0 = t;
    if (g_last_read >= 0) {
        double dt = t - g_last_read;
        g_active += dt < READ_GAP ? dt : READ_GAP;
        if (dt >= READ_GAP) rec_put("g %.4f %.4f %.3f\n", t - g_t0, g_active, dt);
    }
    g_last_read = t;
    g_polls++;
    g_slot_polls[slot & 3]++;
    phase_tick(t, t - g_t0, g_active);
    ClockNow c = {t - g_t0, g_active, g_slot_polls[slot & 3], (uint64_t)g_presents};
    if (c.wall >= g_next_s) {
        g_next_s = floor(c.wall) + 1;
        rec_put("s %.4f %.4f %llu %llu\n", c.wall, c.active, (unsigned long long)g_polls, (unsigned long long)c.frames);
    }
    return c;
}
static bool same_reading(const PadState &a, const PadState &b) {
    return a.buttons == b.buttons && !memcmp(a.raw_t, b.raw_t, sizeof a.raw_t) && !memcmp(a.raw_s, b.raw_s, sizeof a.raw_s);
}
static void rec_reading(int slot, const ClockNow &c, const PadState &s) {
    slot &= 3;
    if (g_rec_seen[slot] && same_reading(g_rec_last[slot], s)) {
        if (now_s() - g_flushed > 0.5) rec_write_locked();
        return;
    }
    g_rec_seen[slot] = true;
    g_rec_last[slot] = s;
    rec_put("c %.4f %.4f %llu %llu %d %x %u %u %d %d %d %d\n", c.wall, c.active, (unsigned long long)c.polls, (unsigned long long)c.frames, slot,
            s.buttons, s.raw_t[0], s.raw_t[1], s.raw_s[0], s.raw_s[1], s.raw_s[2], s.raw_s[3]);
    if (g_rec_buf.size() > 65536 || now_s() - g_flushed > 0.5) rec_write_locked();
}

// the replay: the main pad's readings, each with its four clock values
struct RecRow { double key[4]; PadState s; };
static std::vector<RecRow> g_rows;
static double g_rows_end[4];                             // the recording's last moment on each clock
static size_t g_row;
static int g_clock_kind;                                 // 0 active, 1 wall, 2 polls, 3 frames
static bool g_replay_on, g_replay_end_logged;
struct PhaseMark { double active; int phase; };
static std::vector<PhaseMark> g_rec_phases;              // the recording's phase changes, in order
static double g_replay_shift;                            // active clock: the replay's time = the run's + this
static double g_hold_since = -1;                         // waiting for the run's next phase change since (wall)
static std::vector<double> g_rec_marks;                  // the recording's F8 markers (active time): taken again when reached
static size_t g_next_mark;
static int g_hold_given_up;                              // the change index the replay stopped waiting for
// the run made its n-th phase change (its start at the run's active time): the replay jumps to the recording's n-th
static void replay_phase(int n, int phase, double active) {
    if (!g_replay_on || g_clock_kind != 0) return;
    g_hold_since = -1;
    if (n > (int)g_rec_phases.size()) { hlog("input: replay: the run's phase change %d is not in the recording", n); return; }
    const PhaseMark &m = g_rec_phases[n - 1];
    if (m.phase != phase) { hlog("input: replay: phase change %d differs from the recording's (%d, recorded %d): not aligned", n, phase, m.phase); return; }
    double was = g_replay_shift;
    g_replay_shift = m.active - active;
    hlog("input: replay aligned at phase change %d (%s): recording %.2f s active, run %.2f s; shift %+.2f s (was %+.2f)", n,
         phase == 1 ? "video" : "scene", m.active, active, g_replay_shift, was);
}
static void replay_load() {
    wchar_t v[1024];
    if (!GetEnvironmentVariableW(L"GUARDIANS_INPUT_REPLAY", v, 1024)) return;
    if (!test_mode()) { hlog("input: GUARDIANS_INPUT_REPLAY ignored: replays are for test runs (GUARDIANS_BACKGROUND=1)"); return; }
    FILE *f = _wfopen(v, L"rb");
    if (!f) { hlog("input: replay %s: cannot open it", narrow(v).c_str()); return; }
    wchar_t k[16] = L"active";
    GetEnvironmentVariableW(L"GUARDIANS_REPLAY_CLOCK", k, 16);
    g_clock_kind = !_wcsicmp(k, L"wall") ? 1 : !_wcsicmp(k, L"polls") ? 2 : !_wcsicmp(k, L"frames") ? 3 : 0;
    std::vector<std::pair<int, RecRow>> all;
    int per_slot[4] = {}, per_slot_pressed[4] = {};
    char line[512];
    while (fgets(line, sizeof line, f)) {
        double w = 0, a = 0;
        unsigned long long p = 0, fr = 0;
        if (line[0] == 'c') {
            int slot = 0;
            unsigned b = 0, lt = 0, rt = 0;
            int lx = 0, ly = 0, rx = 0, ry = 0;
            if (sscanf(line, "c %lf %lf %llu %llu %d %x %u %u %d %d %d %d", &w, &a, &p, &fr, &slot, &b, &lt, &rt, &lx, &ly, &rx, &ry) != 12) continue;
            RecRow r;
            r.key[0] = a; r.key[1] = w; r.key[2] = (double)p; r.key[3] = (double)fr;
            r.s.buttons = b;
            r.s.raw_t[0] = (uint8_t)lt; r.s.raw_t[1] = (uint8_t)rt;
            r.s.raw_s[0] = (int16_t)lx; r.s.raw_s[1] = (int16_t)ly; r.s.raw_s[2] = (int16_t)rx; r.s.raw_s[3] = (int16_t)ry;
            from_raw(&r.s);
            all.push_back({slot & 3, r});
            per_slot[slot & 3]++;
            if (b) per_slot_pressed[slot & 3]++;
            p = 0;                                       // (a pad's poll count: not the recording's end on that clock)
        } else if (line[0] == 'p') {
            int ph = 0, num = 0;
            if (sscanf(line, "p %lf %lf %d %d", &w, &a, &ph, &num) != 4) continue;
            g_rec_phases.push_back({a, ph});
            fr = 0;
        } else if (line[0] == 's') {
            if (sscanf(line, "s %lf %lf %llu %llu", &w, &a, &p, &fr) != 4) continue;
        } else if (line[0] == 'g' || line[0] == 'm') {
            if (sscanf(line + 1, " %lf %lf", &w, &a) != 2) continue;
            if (line[0] == 'm') g_rec_marks.push_back(a);
            fr = 0;
        } else continue;
        double e[4] = {a, w, (double)p, (double)fr};
        for (int i = 0; i < 4; i++) if (e[i] > g_rows_end[i]) g_rows_end[i] = e[i];
    }
    fclose(f);
    // the player's pad: the one whose buttons were pressed most (recordings from several connected pads: a drifting
    // stick on an idle one makes the most lines); with no presses, the one with the most readings
    int main_slot = 0;
    for (int i = 1; i < 4; i++)
        if (per_slot_pressed[i] > per_slot_pressed[main_slot] || (per_slot_pressed[i] == per_slot_pressed[main_slot] && per_slot[i] > per_slot[main_slot]))
            main_slot = i;
    for (auto &r : all) if (r.first == main_slot) g_rows.push_back(r.second);
    for (auto &r : g_rows) for (int i = 0; i < 4; i++) if (r.key[i] > g_rows_end[i]) g_rows_end[i] = r.key[i];
    static const char *kinds[] = {"active", "wall", "polls", "frames"};
    hlog("input: replaying %s: %zu readings of recorded pad %d (%zu lines of other pads skipped), %.0f s of play (%.0f s active), on the %s clock, "
         "%zu phase changes to align on", narrow(v).c_str(), g_rows.size(), main_slot, all.size() - g_rows.size(), g_rows_end[1], g_rows_end[0],
         kinds[g_clock_kind], g_clock_kind == 0 ? g_rec_phases.size() : (size_t)0);
    g_replay_on = !g_rows.empty();
}
static bool replay_read(const ClockNow &c, PadState *s) {
    if (!g_replay_on) return false;
    double now[4] = {c.active + g_replay_shift, c.wall, (double)c.polls, (double)c.frames};
    double k = now[g_clock_kind];
    // the recording's next phase change comes before the run's: the replay waits there (its pad as it was) - up to 30 s
    if (g_clock_kind == 0 && g_phase_changes < (int)g_rec_phases.size() && g_hold_given_up != g_phase_changes + 1 &&
        g_pending_phase != g_rec_phases[g_phase_changes].phase) {             // (the run's change has begun: no wait)
        double at = g_rec_phases[g_phase_changes].active - 0.05;
        if (k >= at) {
            if (g_hold_since < 0) { g_hold_since = c.wall; hlog("input: replay waits for the run's phase change %d (%.1f s of play)", g_phase_changes + 1, c.wall); }
            if (c.wall - g_hold_since < 30) {
                // the recording's last 1.5 s before its change, over and over: the press that made the change (a skip
                // that came too early here: the run's cinematic took its skip later than the player's) comes again
                const double win = 1.5;
                g_replay_shift = at - c.active;
                k = at - win + fmod(c.wall - g_hold_since, win);
            }
            else {
                g_hold_given_up = g_phase_changes + 1;
                g_hold_since = -1;
                hlog("input: replay stopped waiting for phase change %d after 30 s: it goes on unaligned", g_phase_changes + 1);
            }
        }
    }
    if (g_clock_kind == 0 && g_next_mark < g_rec_marks.size() && k >= g_rec_marks[g_next_mark] && g_hold_since < 0) {
        hlog("input: replay reached the recording's marker %zu (%.1f s active): a screenshot", g_next_mark + 1, g_rec_marks[g_next_mark]);
        g_next_mark++;
        HANDLE t = CreateThread(NULL, 0, [](void *) -> DWORD { input_rec_marker(); return 0; }, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    while (g_row + 1 < g_rows.size() && g_rows[g_row + 1].key[g_clock_kind] <= k) g_row++;
    while (g_row > 0 && g_rows[g_row].key[g_clock_kind] > k) g_row--;     // (an alignment moved it back)
    if (k > g_rows_end[g_clock_kind]) {                  // past the recording's end: the pad lets go
        if (!g_replay_end_logged) { g_replay_end_logged = true; hlog("input: the replay reached the recording's end (%.1f s of play)", c.wall); }
        *s = PadState();
        return true;
    }
    if (g_rows[g_row].key[g_clock_kind] <= k) *s = g_rows[g_row].s;
    else *s = PadState();                                // before the first recorded reading
    return true;
}
static bool rec_wanted() {
    wchar_t v[8];
    if (GetEnvironmentVariableW(L"GUARDIANS_INPUT_RECORD", v, 8)) return v[0] == L'1';
    if (test_mode()) return false;
    return _wcsicmp(setting(L"input", L"record", L"on").c_str(), L"off") != 0;
}
static bool dot_name(const wchar_t *n) { return !wcscmp(n, L".") || !wcscmp(n, L".."); }
static int copy_tree(const std::wstring &from, const std::wstring &to) {
    CreateDirectoryW(to.c_str(), NULL);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((from + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (dot_name(fd.cFileName)) continue;
        std::wstring a = from + L"\\" + fd.cFileName, b = to + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) n += copy_tree(a, b); }
        else if (CopyFileW(a.c_str(), b.c_str(), FALSE)) n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}
static void remove_tree(const std::wstring &p) {      // (links are removed, never followed)
    DWORD at = GetFileAttributesW(p.c_str());
    if (at == INVALID_FILE_ATTRIBUTES) return;
    if (!(at & FILE_ATTRIBUTE_DIRECTORY)) { DeleteFileW(p.c_str()); return; }
    if (!(at & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((p + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do { if (!dot_name(fd.cFileName)) remove_tree(p + L"\\" + fd.cFileName); } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    RemoveDirectoryW(p.c_str());
}
// the oldest sessions go (each one's recording, saves and marker shots), so with the new one 10 are left
static void prune_recordings() {
    std::vector<std::wstring> bases;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_rec_dir + L"\\input-*.txt").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { std::wstring n = fd.cFileName; if (n.size() > 4) bases.push_back(n.substr(0, n.size() - 4)); } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(bases.begin(), bases.end());
    for (size_t i = 0; i + 9 < bases.size(); i++) {
        h = FindFirstFileW((g_rec_dir + L"\\" + bases[i] + L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        std::vector<std::wstring> mine;
        do { if (!dot_name(fd.cFileName)) mine.push_back(fd.cFileName); } while (FindNextFileW(h, &fd));
        FindClose(h);
        for (auto &n : mine) remove_tree(g_rec_dir + L"\\" + n);
    }
}
std::wstring storage_saves_root();                       // storage.cpp
void input_rec_start() {
    std::lock_guard<std::mutex> g(g_rec_lock);
    g_t0 = now_s();
    replay_load();
    if (!rec_wanted()) { hlog("input: no recording this session"); return; }
    g_rec_dir = g_dir + L"data\\logs\\inputs";
    CreateDirectoryW(g_rec_dir.c_str(), NULL);
    prune_recordings();
    SYSTEMTIME lt;
    GetLocalTime(&lt);
    wchar_t b[64];
    swprintf(b, 64, L"input-%04u%02u%02u-%02u%02u%02u", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute, lt.wSecond);
    g_rec_base = b;
    std::wstring saves = storage_saves_root();
    if (!saves.empty() && saves.back() == L'\\') saves.pop_back();
    int files = copy_tree(saves, g_rec_dir + L"\\" + g_rec_base + L"-saves");
    g_rec = CreateFileW((g_rec_dir + L"\\" + g_rec_base + L".txt").c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    if (g_rec == INVALID_HANDLE_VALUE) { hlog("input: cannot write the recording %s.txt", narrow(g_rec_base).c_str()); return; }
    rec_put("# Guardians input recording 1: what the game read from the pads in one play session (host built %s %s)\n", __DATE__, __TIME__);
    rec_put("# started %04u-%02u-%02u %02u:%02u:%02u local time; %s; display %s, resolution %s\n", lt.wYear, lt.wMonth, lt.wDay, lt.wHour,
            lt.wMinute, lt.wSecond, test_mode() ? "a test run (scripted pad)" : "played", narrow(setting(L"launcher", L"display", L"windowed")).c_str(),
            narrow(setting(L"title-0d174c79", L"resolution", L"4k")).c_str());
    rec_put("# the saves at the start: %s-saves\\ (%d files); F8 markers' screenshots: %s-marks\\\n", narrow(g_rec_base).c_str(), files, narrow(g_rec_base).c_str());
    rec_put("# c <wall> <active> <polls> <frames> <slot> <buttons> <lt> <rt> <lx> <ly> <rx> <ry> | s <wall> <active> <polls> <frames> | g <wall> <active> <gap> | m <wall> <active> <n>\n");
    rec_write_locked();
    hlog("input: recording the pads to data\\logs\\inputs\\%s.txt (the saves as they are now: %d files copied beside it; F8 = marker)",
         narrow(g_rec_base).c_str(), files);
    wchar_t at[256];                                     // test runs: GUARDIANS_MARK_AT=<s>,<s>,... markers as if F8 were pressed
    if (GetEnvironmentVariableW(L"GUARDIANS_MARK_AT", at, 256)) {
        static std::vector<double> times;
        std::string t = narrow(at);
        for (char *p = strtok(&t[0], ","); p; p = strtok(NULL, ",")) times.push_back(atof(p));
        HANDLE h = CreateThread(NULL, 0, [](void *) -> DWORD {
            for (double x : times) { while (now_s() < x) Sleep(20); input_rec_marker(); }
            return 0;
        }, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }
}
void input_rec_flush() {                                 // before the process ends (a crash: only if the lock is free)
    if (!g_rec_lock.try_lock()) return;
    rec_write_locked();
    g_rec_lock.unlock();
}
typedef void (*shot_req_t)(const wchar_t *dir, const char *name);
void input_rec_marker() {
    int n;
    double wall;
    {
        std::lock_guard<std::mutex> g(g_rec_lock);
        if (g_rec == INVALID_HANDLE_VALUE) return;
        double t = now_s();
        wall = t - g_t0;
        double since = g_last_read >= 0 ? t - g_last_read : 0;
        n = ++g_marks;
        rec_put("m %.4f %.4f %d\n", wall, g_active + (since < READ_GAP ? since : READ_GAP), n);
        rec_write_locked();
    }
    std::wstring marks = g_rec_dir + L"\\" + g_rec_base + L"-marks";
    CreateDirectoryW(marks.c_str(), NULL);
    static shot_req_t shot = (shot_req_t)(void *)GetProcAddress(GetModuleHandleW(L"guardians-engine.dll"), "guardians_shot_request");
    char name[32];
    snprintf(name, sizeof name, "mark%d", n);
    if (shot) shot(marks.c_str(), name);
    hlog("input: marker %d (F8) at %.1f s of play%s", n, wall, shot ? "; screenshot asked for" : "");
}

// ---- the controller layout: the game's own (Halo 5's presets) or Halo Infinite's ([controls] controller_layout =
// halo5 | infinite in data\guardians.ini, the launcher's Controls page; GUARDIANS_LAYOUT overrides it in test runs)
// The game keeps a button mapping per controller (game+0x4f314d0, 8 blocks of 0xdc bytes) that its chosen preset fills
// (its controller-mapping tag: game+0xfb5280 -> 0xfcbdc0 -> 0xa2b168) and that gameplay reads every frame
// (game+0x82726c). At +8: 47 ints, one per action in the tag's order, each the button that does it (0 LT, 1 RT, 2-5
// D-pad up / down / left / right, 6 Menu, 7 View, 8 left stick click, 9 right stick click, 10 A, 11 B, 12 X, 13 Y,
// 14 LB, 15 RB). Halo Infinite's default layout is Halo 5's Default with three buttons moved: melee on the right stick
// click, crouch / slide on B, the equipment (here the Thruster Pack) on RB; its vehicles keep RB / LB (ascend /
// descend). So the Infinite layout moves the Spartan's own actions that way (RB -> right stick click -> B -> RB): melee
// and ground pound ("hold melee in the air") to the right stick, crouch to B, the thruster to RB, and the Mantis's melee
// and crouch with them. Vehicles, the menus' accept and cancel (A / B: the game's menus keep B to go back), Start and
// Back stay as the game's preset has them. The game's Default preset (2026-12-01 log): jump A, switch weapon Y,
// contextual action X, melee RB, equipment B, grenade LB, fire RT, crouch RS, zoom LT, ground pound RB, sprint LS. It
// is written over the game's mapping each time the game writes one (a preset picked, a profile loaded) and the game's
// own is put back when the option is turned off.
// Only for the build of the game these addresses belong to (its image size is checked, as game_log.cpp does).
static const char *const k_map_names[47] = {"jump", "switch weapon", "contextual action", "melee attack", "equipment", "throw grenade",
    "primary fire", "crouch", "zoom", "ground pound", "switch grenade prev", "switch grenade next", "secondary fire", "tertiary fire",
    "vehicle trick primary", "vehicle trick secondary", "vehicle VTOL lift", "vehicle VTOL drop", "spartan tracking",
    "secondary contextual action", "navpoint signal", "start", "back", "lean left", "lean right", "night vision", "accept", "cancel",
    "machinima lower weapon", "machinima camera enable", "machinima camera control", "machinima camera debug", "lift editor",
    "drop editor", "push to talk", "cinematic skip", "fireteam", "regroup", "activate minimap", "loadout menu", "sprint",
    "skip killcam", "mantis fire primary", "mantis fire secondary", "mantis melee attack", "mantis crouch", "change zoom level"};
static volatile LONG g_layout = -1;                      // 0 Halo 5 (the game's presets), 1 Halo Infinite
int controller_layout() {
    if (g_layout < 0) {
        wchar_t v[32] = {};
        std::wstring s = test_mode() && GetEnvironmentVariableW(L"GUARDIANS_LAYOUT", v, 32) ? std::wstring(v) : setting(L"controls", L"controller_layout", L"halo5");
        InterlockedExchange(&g_layout, !_wcsicmp(s.c_str(), L"infinite") ? 1 : 0);
        hlog("input: controller layout %s", g_layout ? "Halo Infinite" : "Halo 5 (the game's own presets)");
    }
    return g_layout;
}
void set_controller_layout(int v) {
    v = v ? 1 : 0;
    InterlockedExchange(&g_layout, v);
    set_setting(L"controls", L"controller_layout", v ? L"infinite" : L"halo5");
    hlog("input: controller layout set to %s", v ? "Halo Infinite" : "Halo 5 (the game's own presets)");
}
// the game build the mapping's address belongs to (before the game is loaded - the start screen - it is taken as fitting)
static bool layout_game_ok() {
    static int ok = -1;
    if (ok < 0) {
        Image *im = find_image(0x140000000ull);
        if (!im) return true;
        ok = (uint64_t)im->base == 0x140000000ull && im->size == 107188224;
        if (!ok) hlog("input: the controller layout option is not for this build of the game: the game's own layout stays");
    }
    return ok == 1;
}
static int layout_move(int b) { return b == 15 ? 9 : b == 9 ? 11 : b == 11 ? 15 : b; }   // RB -> RS click -> B -> RB
// the actions the Infinite layout moves: melee, equipment, crouch, ground pound, the Mantis's melee and crouch
static bool layout_moves(int action) { return action == 3 || action == 4 || action == 7 || action == 9 || action == 44 || action == 45; }
// a game action's controller button under the layout in use (XInput bits): the keyboard's keys follow it
uint16_t layout_xinput_button(uint16_t b) {
    if (controller_layout() != 1 || !layout_game_ok()) return b;
    if (b == XINPUT_GAMEPAD_RIGHT_SHOULDER) return XINPUT_GAMEPAD_RIGHT_THUMB;
    if (b == XINPUT_GAMEPAD_RIGHT_THUMB) return XINPUT_GAMEPAD_B;
    if (b == XINPUT_GAMEPAD_B) return XINPUT_GAMEPAD_RIGHT_SHOULDER;
    return b;
}
static void layout_tick() {
    static int32_t game_map[8][47], ours[8][47];
    static bool written[8];
    static double next_look;
    static int logs;
    double t = now_s();
    if (t < next_look) return;                           // a few times a second is enough
    next_look = t + 0.25;
    if (!find_image(0x140000000ull) || !layout_game_ok()) return;
    int want = controller_layout();
    for (int c = 0; c < 8; c++) {
        int32_t *m = (int32_t *)(0x144f314d0ull + (uint64_t)c * 0xdc + 8);
        int32_t cur[47];
        memcpy(cur, m, sizeof cur);
        bool is_ours = written[c] && !memcmp(cur, ours[c], sizeof cur);
        if (want == 1) {
            if (is_ours) continue;
            // the game wrote a mapping (or this is the first look): it is the game's own from now on (logged when new)
            if (logs < 24 && memcmp(cur, game_map[c], sizeof cur)) {
                logs++;
                std::string s;
                for (int i = 0; i < 47; i++) { char b[48]; snprintf(b, sizeof b, "%s%s %d", i ? ", " : "", k_map_names[i], cur[i]); s += b; }
                hlog("input: the game's button mapping for controller %d: %s", c, s.c_str());
            }
            memcpy(game_map[c], cur, sizeof cur);
            int moved = 0;
            for (int i = 0; i < 47; i++) {
                ours[c][i] = layout_moves(i) ? layout_move(cur[i]) : cur[i];
                if (ours[c][i] != cur[i]) moved++;
            }
            memcpy(m, ours[c], sizeof cur);
            written[c] = true;
            if (logs < 48 && moved) { logs++; hlog("input: Halo Infinite layout on controller %d (%d actions moved: melee %d, crouch %d, equipment %d)", c, moved, ours[c][3], ours[c][7], ours[c][4]); }
        } else if (written[c]) {
            if (is_ours) {
                memcpy(m, game_map[c], sizeof cur);
                if (logs < 48) { logs++; hlog("input: the game's own layout back on controller %d", c); }
            }
            written[c] = false;
        }
    }
}

// ---- button prompts under the Halo Infinite layout
// The game's prompts name actions ("Hold {controller_img: button_action_melee_attack} ..." in its strings) and draw the
// button the player's preset gives that action, read from the preset's controller-mapping tag, not from the mapping
// layout_tick rewrites: without this the prompts kept Halo 5's buttons. Two places turn an action into its button
// picture: the HUD's (game+0xac3220: its token table gives the action, the 'cnmp' tag's 16-bit word at +0x18 + action * 2
// the button, game+0xac2f50 the picture) and the menus' and text's (game+0xf3a630: the same, picture at game+0xf39ad0).
// Both tables number actions as the mapping does (melee 3, equipment 4, crouch 7) and buttons too (9 right stick click,
// 11 B, 15 RB). At the call that turns the button into a picture the action is still in eax: that call goes through a
// stub that hands the action to ours, which moves the button as layout_tick moves the mapping while the Infinite
// layout is on and passes it through unchanged otherwise. The stubs sit in the unused end of the game's code section
// (game+0x2a1f800: past .text's VirtualSize 0x2a1e28e, so zero and executable as the loader maps it), within a call's
// reach. Only for the build of the game these addresses belong to; each place's bytes are checked before it is changed.
static const char *const k_button_names[16] = {"LT", "RT", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Menu", "View",
    "the left stick click", "the right stick click", "A", "B", "X", "Y", "LB", "RB"};
static int prompt_button(int b, int action, int where) {
    static volatile LONG asked[2][48];
    if (test_mode() && action >= 0 && action < 48 && !InterlockedExchange(&asked[where][action], 1))   // which prompts a test meets
        hlog("input: (test) the game asks for the %s prompt picture of %s (button %d)", where ? "menu" : "HUD",
             action < 47 ? k_map_names[action] : "an unknown action", b);
    if (controller_layout() != 1 || !layout_moves(action)) return b;
    int m = layout_move(b);
    static volatile LONG seen[2][47];
    if (m != b && !InterlockedExchange(&seen[where][action], 1))
        hlog("input: the %s prompt for %s shows %s instead of %s (Halo Infinite layout)", where ? "menu" : "HUD", k_map_names[action],
             m >= 0 && m < 16 ? k_button_names[m] : "?", b >= 0 && b < 16 ? k_button_names[b] : "?");
    return m;
}
typedef void *(*hud_picture_t)(void *helper, void *out, int button);
typedef void *(*menu_picture_t)(void *out, int button);
// (test runs, GUARDIANS_PROMPT_CHECK=1) at the HUD's first prompt: the game's own lookup (game+0xac3220: a token's action,
// its button, the picture) asked for some tokens, and the picture it gives matched against each button's
static void prompt_check(void *helper) {
    typedef void *(*hud_token_t)(void *helper, int *out, const char *token, int user);
    int pics[16];
    for (int b = 0; b < 16; b++) { pics[b] = -1; ((hud_picture_t)(uintptr_t)0x140ac2f50ull)(helper, &pics[b], b); }
    static const char *const tokens[5] = {"button_action_jump", "button_action_melee_attack", "button_action_crouch",
                                          "button_action_equipment", "button_action_throw_grenade"};
    for (const char *t : tokens) {
        int pic = -1;
        ((hud_token_t)(uintptr_t)0x140ac3220ull)(helper, &pic, t, 0);
        int b = -1;
        for (int i = 0; i < 16 && b < 0; i++) if (pics[i] == pic && pic != -1) b = i;
        hlog("input: (test) the HUD's picture for {controller_img: %s} is %s's (picture %#x; layout %s)", t, b >= 0 ? k_button_names[b] : "no button",
             pic, controller_layout() ? "Halo Infinite" : "Halo 5");
    }
}
static void *prompt_hud(void *helper, void *out, int button, int action) {
    static volatile LONG checked;
    static int want = -1;
    if (want < 0) { wchar_t v[8]; want = test_mode() && GetEnvironmentVariableW(L"GUARDIANS_PROMPT_CHECK", v, 8) && v[0] == L'1'; }
    if (want && !InterlockedExchange(&checked, 1)) prompt_check(helper);
    return ((hud_picture_t)(uintptr_t)0x140ac2f50ull)(helper, out, prompt_button(button, action, 0));
}
static void *prompt_menu(void *out, int button, int action) {
    return ((menu_picture_t)(uintptr_t)0x140f39ad0ull)(out, prompt_button(button, action, 1));
}
// The game's Settings > Controls diagram labels each button with a string of the preset's tag (+0x80 + button * 4),
// through its UI's "ControllerMapping" binding StringIdForButton (game+0x124c790: the bound object's first int is the
// preset, the argument the button). Under the Infinite layout the label of the button whose melee, crouch or Thruster
// Pack moved goes with them: the right stick click shows RB's label, B the right stick's, RB B's, each only when the
// preset has one of those actions on that button. The preset's buttons per action come from its 'cnmp' tag, found as
// the game finds it (the preset list: game+0x4d69288, game+0x71e778; the tag: game+0x87a7c0).
static const int16_t *preset_buttons(int preset) {
    uint8_t *list = *(uint8_t **)(uintptr_t)0x144d69288ull;
    if (!list) return nullptr;
    uint8_t *presets = (uint8_t *)((void *(*)(void *))(uintptr_t)0x14071e778ull)(list);
    if (!presets || preset < 0 || preset >= *(int32_t *)(presets + 0x10)) return nullptr;
    int32_t tag = *(int32_t *)(*(uint8_t **)presets + (uint64_t)preset * 32 + 0x1c);
    if (tag == -1) return nullptr;
    uint8_t *t = (uint8_t *)((void *(*)(int32_t *, uint32_t))(uintptr_t)0x14087a7c0ull)(&tag, 0x636e6d70);   // 'cnmp'
    return t ? (const int16_t *)(t + 0x18) : nullptr;
}
typedef void *(*controls_label_t)(int32_t *preset, void *out, int button);
static void *controls_label(int32_t *preset, void *out, int button) {
    int from = button;
    if (controller_layout() == 1 && (button == 9 || button == 11 || button == 15)) {
        int src = button == 9 ? 15 : button == 11 ? 9 : 11;           // the button whose moved actions now sit here
        const int16_t *w = preset_buttons(*preset);
        if (w && (w[3] == src || w[4] == src || w[7] == src)) from = src;   // melee, equipment, crouch
        static volatile LONG seen[16];
        if (!InterlockedExchange(&seen[button], 1))
            hlog("input: the game's Controls diagram labels %s with %s's label (preset %d; Halo Infinite layout)", k_button_names[button],
                 k_button_names[from], *preset);
    }
    return ((controls_label_t)(uintptr_t)0x14124c790ull)(preset, out, from);
}
void layout_prompts_start(Image *game) {
    if (!game || (uint64_t)game->base != 0x140000000ull || game->size != 107188224) {
        hlog("input: button prompts keep the game's buttons: not the build of the game the layout option is for");
        return;
    }
    // the instructions up to and including each call (movsxd rcx, eax; the button from the tag; the call)
    static const uint8_t hud_code[20] = {0x48, 0x63, 0xc8, 0x48, 0x8b, 0xd6, 0x44, 0x0f, 0xbf, 0x44, 0x4f, 0x18, 0x48, 0x8b, 0xcd,
                                         0xe8, 0x38, 0xfc, 0xff, 0xff};
    static const uint8_t menu_code[16] = {0x48, 0x63, 0xc8, 0x0f, 0xbf, 0x54, 0x4e, 0x18, 0x48, 0x8b, 0xcf, 0xe8, 0xc2, 0xf3, 0xff, 0xff};
    static const uint8_t label_code[7] = {0x48, 0x8d, 0x05, 0x88, 0x10, 0x00, 0x00};   // lea rax, StringIdForButton (the binding's function)
    uint8_t *hud = (uint8_t *)0x140ac3304ull, *menu = (uint8_t *)0x140f3a6feull, *label = (uint8_t *)0x14124b701ull,
            *stubs = (uint8_t *)0x142a1f800ull;
    bool zero = true;
    for (int i = 0; i < 64; i++) zero = zero && !stubs[i];
    if (memcmp(hud, hud_code, sizeof hud_code) || memcmp(menu, menu_code, sizeof menu_code) || memcmp(label, label_code, sizeof label_code) || !zero) {
        hlog("input: button prompts keep the game's buttons: the game's code is not as expected");
        return;
    }
    // mov r9d, eax (the HUD's call has three arguments) or mov r8d, eax (the menus' has two); mov rax, ours; jmp rax.
    // The diagram's label function: mov rax, ours; jmp rax (its arguments are passed on as they are)
    uint8_t s[48] = {0x41, 0x89, 0xc1, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0, 0xcc,
                     0x41, 0x89, 0xc0, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0, 0xcc,
                     0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0, 0xcc, 0xcc, 0xcc, 0xcc};
    uint64_t a = (uint64_t)(uintptr_t)&prompt_hud, b = (uint64_t)(uintptr_t)&prompt_menu, c = (uint64_t)(uintptr_t)&controls_label;
    memcpy(s + 5, &a, 8);
    memcpy(s + 21, &b, 8);
    memcpy(s + 34, &c, 8);
    DWORD old;
    if (!VirtualProtect(stubs, sizeof s, PAGE_EXECUTE_READWRITE, &old)) { hlog("input: button prompts: VirtualProtect failed (%lu)", GetLastError()); return; }
    memcpy(stubs, s, sizeof s);
    VirtualProtect(stubs, sizeof s, old, &old);
    struct { uint8_t *call, *stub; } sites[2] = {{hud + 15, stubs}, {menu + 11, stubs + 16}};
    for (auto &x : sites) {
        int32_t rel = (int32_t)((int64_t)(uintptr_t)x.stub - (int64_t)(uintptr_t)(x.call + 5));
        if (!VirtualProtect(x.call, 5, PAGE_EXECUTE_READWRITE, &old)) { hlog("input: button prompts: VirtualProtect failed (%lu)", GetLastError()); return; }
        memcpy(x.call + 1, &rel, 4);
        VirtualProtect(x.call, 5, old, &old);
    }
    {   // the binding's function pointer: lea rax, [rip + disp32] -> the third stub
        int32_t rel = (int32_t)((int64_t)(uintptr_t)(stubs + 32) - (int64_t)(uintptr_t)(label + 7));
        if (!VirtualProtect(label, 7, PAGE_EXECUTE_READWRITE, &old)) { hlog("input: button prompts: VirtualProtect failed (%lu)", GetLastError()); return; }
        memcpy(label + 3, &rel, 4);
        VirtualProtect(label, 7, old, &old);
    }
    FlushInstructionCache(GetCurrentProcess(), (void *)0x140000000ull, 0x2a20000);
    hlog("input: button prompts follow the controller layout (the HUD's and the menus' button pictures, the Controls diagram's labels)");
}

// ---- objects
struct Pad;
static std::mutex g_lock;
static std::vector<Pad *> g_pads;                        // the game's one pad (read_any_xinput; test mode: a virtual one)
static WIfaceDesc d_gamepad = {"IGamepad", IID_IGamepad, 3};
static WIfaceDesc d_controller = {"IController", IID_IController, 3};
static WIfaceDesc d_reading = {"IGamepadReading", wguid("00000000-0000-0000-0000-000000000001"), 22};
struct Pad : WObject { int slot; uint64_t id; };
struct Reading : WObject { PadState s; int64_t ts; };
static PadState read_pad(Pad *p) {
    PadState s;
    {
        std::lock_guard<std::mutex> g(g_rec_lock);
        ClockNow c = clock_tick(p->slot);
        if (test_mode()) { if (!replay_read(c, &s)) read_script(&s); }
        else {
            read_any_xinput(&s);
            add_kbm(&s);
        }
        hold_for_menu(&s);
        rec_reading(p->slot, c, s);
        layout_tick();
    }
    static uint32_t last[4];
    static volatile LONG changes;
    if (p->slot >= 0 && p->slot < 4 && s.buttons != last[p->slot]) {
        last[p->slot] = s.buttons;
        if (InterlockedIncrement(&changes) <= 200) hlog("input: pad %d buttons %#x (read by the game)", p->slot, s.buttons);
    }
    return s;
}
static int64_t now_filetime() { FILETIME f; GetSystemTimePreciseAsFileTime(&f); return ((int64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; }

// IGamepadReading (each method's first use is logged: which ones the game reads)
static void used(int slot) {
    static volatile LONG seen[22];
    if (slot >= 0 && slot < 22 && !InterlockedExchange(&seen[slot], 1)) hlog("input: the game reads reading method %d", slot);
}
static HRESULT STDMETHODCALLTYPE rd_ts(void *s, int64_t *v) { used(0); if (!v) return E_POINTER; *v = wobj<Reading>(s)->ts; return S_OK; }
static HRESULT STDMETHODCALLTYPE rd_buttons(void *s, uint32_t *v) { used(1); if (!v) return E_POINTER; *v = wobj<Reading>(s)->s.buttons; return S_OK; }
static int bit_slot(uint32_t m) {
    static const uint32_t order[14] = {B_UP, B_DOWN, B_LEFT, B_RIGHT, B_MENU, B_VIEW, B_LS, B_RS, B_LB, B_RB, B_A, B_B, B_X, B_Y};
    for (int i = 0; i < 14; i++) if (order[i] == m) return 2 + i;
    return -1;
}
#define RD_BIT(NAME, MASK) static HRESULT STDMETHODCALLTYPE rd_##NAME(void *s, boolean *v) { used(bit_slot(MASK)); if (!v) return E_POINTER; *v = (wobj<Reading>(s)->s.buttons & MASK) != 0; return S_OK; }
RD_BIT(up, B_UP) RD_BIT(down, B_DOWN) RD_BIT(left, B_LEFT) RD_BIT(right, B_RIGHT) RD_BIT(menu, B_MENU) RD_BIT(view, B_VIEW) RD_BIT(ls, B_LS)
RD_BIT(rs, B_RS) RD_BIT(lb, B_LB) RD_BIT(rb, B_RB) RD_BIT(a, B_A) RD_BIT(b, B_B) RD_BIT(x, B_X) RD_BIT(y, B_Y)
#define RD_F(NAME, F, SLOT) static HRESULT STDMETHODCALLTYPE rd_##NAME(void *s, float *v) { used(SLOT); if (!v) return E_POINTER; *v = wobj<Reading>(s)->s.F; return S_OK; }
RD_F(lt, lt, 16) RD_F(rt, rt, 17) RD_F(lx, lx, 18) RD_F(ly, ly, 19) RD_F(rx, rx, 20) RD_F(ry, ry, 21)

// IGamepad
struct Vibration { float left, right, left_trigger, right_trigger; };
static HRESULT STDMETHODCALLTYPE gp_vibrate(void *s, const Vibration *v) {
    if (!v) return E_INVALIDARG;
    if (test_mode() || !x_set) return S_OK;
    int slot = g_xslot;                                  // the controller the game's pad reads
    if (slot < 0) return S_OK;
    auto lvl = [](float f) { return (WORD)(f <= 0 ? 0 : f >= 1 ? 65535 : f * 65535.0f); };
    XINPUT_VIBRATION xv = {lvl(v->left > v->left_trigger ? v->left : v->left_trigger), lvl(v->right > v->right_trigger ? v->right : v->right_trigger)};
    x_set((DWORD)slot, &xv);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE gp_reading(void *s, void **out) {
    if (!out) return E_POINTER;
    Reading *r = new Reading();
    r->class_name = L"Windows.Xbox.Input.GamepadReading";
    r->any_iid = true;
    r->s = read_pad(wobj<Pad>(s));
    r->ts = now_filetime();
    wadd(r, d_reading);
    *out = wdefault(r);
    return S_OK;
}
struct RawReading { int64_t ts; uint32_t buttons; float lt, rt, lx, ly, rx, ry; };
static HRESULT STDMETHODCALLTYPE gp_raw(void *s, RawReading *out) {
    if (!out) return E_POINTER;
    PadState st = read_pad(wobj<Pad>(s));
    *out = RawReading{now_filetime(), st.buttons, st.lt, st.rt, st.lx, st.ly, st.rx, st.ry};
    return S_OK;
}
// IController
static HRESULT STDMETHODCALLTYPE ct_id(void *s, uint64_t *v) { if (!v) return E_POINTER; *v = wobj<Pad>(s)->id; return S_OK; }
static HRESULT STDMETHODCALLTYPE ct_type(void *, HSTRING *v) { if (!v) return E_POINTER; *v = hs_make(L"Windows.Xbox.Input.Gamepad"); return S_OK; }
static HRESULT STDMETHODCALLTYPE ct_user(void *, void **v) { if (!v) return E_POINTER; *v = xbox_user(); com_addref(*v); return S_OK; }

static void init_descs() {
    static bool done;
    if (done) return;
    done = true;
    d_gamepad.impl = {{0, (void *)gp_vibrate}, {1, (void *)gp_reading}, {2, (void *)gp_raw}};
    d_controller.impl = {{0, (void *)ct_id}, {1, (void *)ct_type}, {2, (void *)ct_user}};
    d_reading.impl = {{0, (void *)rd_ts}, {1, (void *)rd_buttons}, {2, (void *)rd_up}, {3, (void *)rd_down}, {4, (void *)rd_left}, {5, (void *)rd_right},
                      {6, (void *)rd_menu}, {7, (void *)rd_view}, {8, (void *)rd_ls}, {9, (void *)rd_rs}, {10, (void *)rd_lb}, {11, (void *)rd_rb},
                      {12, (void *)rd_a}, {13, (void *)rd_b}, {14, (void *)rd_x}, {15, (void *)rd_y}, {16, (void *)rd_lt}, {17, (void *)rd_rt},
                      {18, (void *)rd_lx}, {19, (void *)rd_ly}, {20, (void *)rd_rx}, {21, (void *)rd_ry}};
}
static Pad *make_pad(int slot) {
    init_descs();
    Pad *p = new Pad();
    p->class_name = L"Windows.Xbox.Input.Gamepad";
    p->slot = slot;
    p->id = 0x100 + (uint64_t)slot;
    wadd(p, d_gamepad);
    wadd(p, d_controller);
    return p;
}
// the pads: one, there from the game's start, connected controller or not (test mode: a virtual one; else it reads
// whichever XInput controller is connected, read_any_xinput). Halo 5 here has one player.
static void refresh_pads() {
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_pads.empty()) return;
    g_pads.push_back(make_pad(0));
    if (test_mode()) { hlog("input: test mode: one virtual pad (no real controller is read)"); return; }
    hlog("input: the game's pad reads whichever XInput controller is connected (also one turned on later)");
    PadState s;
    read_any_xinput(&s);                                 // logs the controllers connected now
}
static std::vector<uint64_t> pads_now() {
    refresh_pads();
    std::lock_guard<std::mutex> g(g_lock);
    std::vector<uint64_t> v;
    for (Pad *p : g_pads) if (p) v.push_back((uint64_t)p->ifaces[0]);
    return v;
}
static std::vector<uint64_t> controllers_now() {
    refresh_pads();
    std::lock_guard<std::mutex> g(g_lock);
    std::vector<uint64_t> v;
    for (Pad *p : g_pads) if (p) v.push_back((uint64_t)p->ifaces[1]);
    return v;
}
WObject *xbox_input_controllers_for_user() { return make_vector(vec_iids(sig_guid(IID_IController)), ELEM_OBJECT, controllers_now(), "controllers"); }

// ---- statics
struct Statics : WObject { WEvent ev[4]; };
#define ST_EVENT(N)                                                                                                         \
    static HRESULT STDMETHODCALLTYPE st_add##N(void *s, void *h, EventRegistrationToken *t) { return wobj<Statics>(s)->ev[N].add(h, t); } \
    static HRESULT STDMETHODCALLTYPE st_remove##N(void *s, EventRegistrationToken t) { return wobj<Statics>(s)->ev[N].remove(t); }
ST_EVENT(0) ST_EVENT(1) ST_EVENT(2) ST_EVENT(3)
// IGamepadStatics: 0 Gamepads, 1/2 GamepadAdded, 3/4 GamepadRemoved
static WIfaceDesc d_gpstat = {"IGamepadStatics", wguid("8c4c1bcd-fdab-4bf8-bde9-abb2b1d6fdd3"), 5};
static HRESULT STDMETHODCALLTYPE gps_pads(void *, void **v) {
    if (!v) return E_POINTER;
    *v = wdefault(make_vector(vec_iids(sig_guid(IID_IGamepad)), ELEM_OBJECT, pads_now(), "gamepads"));
    return S_OK;
}
// IControllerStatics: 0 Controllers, 1-8 four events (added, removed, pairing changed, order changed), 9 a controller by
// its id, 10 metadata, 11 the ordered list
static WIfaceDesc d_ctstat = {"IControllerStatics", wguid("7400624f-144b-47fc-9f3b-1dcafb482873"), 12};
static HRESULT STDMETHODCALLTYPE cts_list(void *, void **v) {
    if (!v) return E_POINTER;
    *v = wdefault(make_vector(vec_iids(sig_guid(IID_IController)), ELEM_OBJECT, controllers_now(), "controllers"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE cts_by_id(void *, uint64_t id, void **v) {
    if (!v) return E_POINTER;
    *v = NULL;
    for (uint64_t c : controllers_now()) if (((Pad *)wowner((void *)c))->id == id) { *v = (void *)c; com_addref(*v); return S_OK; }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE cts_ordered(void *s, void *, void **v) { return cts_list(s, v); }
static WObject *make_gamepad_statics() {
    init_descs();
    d_gpstat.impl = {{0, (void *)gps_pads}, {1, (void *)st_add0}, {2, (void *)st_remove0}, {3, (void *)st_add1}, {4, (void *)st_remove1}};
    Statics *o = new Statics();
    o->class_name = L"Windows.Xbox.Input.Gamepad";
    wadd(o, d_gpstat);
    refresh_pads();
    return o;
}
static WObject *make_controller_statics() {
    init_descs();
    d_ctstat.impl = {{0, (void *)cts_list}, {1, (void *)st_add0}, {2, (void *)st_remove0}, {3, (void *)st_add1}, {4, (void *)st_remove1},
                     {5, (void *)st_add2}, {6, (void *)st_remove2}, {7, (void *)st_add3}, {8, (void *)st_remove3}, {9, (void *)cts_by_id},
                     {11, (void *)cts_ordered}};
    Statics *o = new Statics();
    o->class_name = L"Windows.Xbox.Input.Controller";
    wadd(o, d_ctstat);
    refresh_pads();
    return o;
}
static struct Reg {
    Reg() {
        winrt_register(L"Windows.Xbox.Input.Gamepad", make_gamepad_statics);
        winrt_register(L"Windows.Xbox.Input.Controller", make_controller_statics);
    }
} g_reg;
