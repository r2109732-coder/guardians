// kbm.cpp - the keyboard and mouse as the game's controller, and the in-game menu's hotkeys.
// The game only knows controllers. Keys and mouse buttons press the controller's buttons (bindings in
// data\guardians.ini [controls], set on the launcher's Controls page); WASD and the arrows move the left stick; the mouse
// moves the right stick, its speed becoming the stick's deflection. They count only while the game's window is in front
// and the in-game menu is closed; the cursor is then hidden and kept inside the window. F1, or Back + Start held for a
// second on a controller, opens the menu over the game. Test runs (GUARDIANS_BACKGROUND) never read the keyboard or
// mouse.
#include "host.h"
#include <xinput.h>
#include <mutex>
#include <cmath>
#include <algorithm>

void set_setting(const wchar_t *section, const wchar_t *key, const std::wstring &value);   // host.cpp

// the game's Default controller layout (LT Smart-Link, RT fire, LB grenade, RB melee, A jump, B thruster, X action and
// reload, Y switch weapon, sticks' clicks sprint and crouch, D-pad orders / tracking / grenades)
const KbmAction g_kbm_actions[] = {
    {L"move_forward", L"Move forward", L"Left stick", KT_MOVE_F, 0, {'W', VK_UP}},
    {L"move_back", L"Move back", L"Left stick", KT_MOVE_B, 0, {'S', VK_DOWN}},
    {L"move_left", L"Move left", L"Left stick", KT_MOVE_L, 0, {'A', VK_LEFT}},
    {L"move_right", L"Move right", L"Left stick", KT_MOVE_R, 0, {'D', VK_RIGHT}},
    {L"fire", L"Fire weapon", L"RT", KT_RT, 0, {VK_LBUTTON, 0}},
    {L"smart_link", L"Smart-Link (aim)", L"LT", KT_LT, 0, {VK_RBUTTON, 0}},
    {L"jump", L"Jump, clamber; menus: accept", L"A", KT_BUTTON, XINPUT_GAMEPAD_A, {VK_SPACE, VK_RETURN}},
    {L"thruster", L"Thruster Pack; menus: back", L"B", KT_BUTTON, XINPUT_GAMEPAD_B, {'Q', VK_BACK}},
    {L"action", L"Action, reload", L"X", KT_BUTTON, XINPUT_GAMEPAD_X, {'E', 'R'}},
    {L"switch_weapon", L"Switch weapon", L"Y", KT_BUTTON, XINPUT_GAMEPAD_Y, {KC_WHEEL_DOWN, KC_WHEEL_UP}},
    {L"grenade", L"Throw grenade", L"LB", KT_BUTTON, XINPUT_GAMEPAD_LEFT_SHOULDER, {'G', 0}},
    {L"melee", L"Melee, Spartan Charge", L"RB", KT_BUTTON, XINPUT_GAMEPAD_RIGHT_SHOULDER, {'F', 'V'}},
    {L"sprint", L"Sprint, zoom level", L"Left stick click", KT_BUTTON, XINPUT_GAMEPAD_LEFT_THUMB, {VK_LSHIFT, 0}},
    {L"crouch", L"Crouch, slide", L"Right stick click", KT_BUTTON, XINPUT_GAMEPAD_RIGHT_THUMB, {VK_LCONTROL, 'C'}},
    {L"orders", L"Issue orders", L"D-pad up", KT_BUTTON, XINPUT_GAMEPAD_DPAD_UP, {'1', 0}},
    {L"tracking", L"Tracking", L"D-pad down", KT_BUTTON, XINPUT_GAMEPAD_DPAD_DOWN, {'2', 0}},
    {L"grenade_prev", L"Previous grenade", L"D-pad left", KT_BUTTON, XINPUT_GAMEPAD_DPAD_LEFT, {'3', 0}},
    {L"grenade_next", L"Next grenade", L"D-pad right", KT_BUTTON, XINPUT_GAMEPAD_DPAD_RIGHT, {'4', 0}},
    {L"scoreboard", L"Scoreboard", L"View", KT_BUTTON, XINPUT_GAMEPAD_BACK, {VK_TAB, 0}},
    {L"pause", L"Pause menu", L"Menu", KT_BUTTON, XINPUT_GAMEPAD_START, {VK_ESCAPE, 0}},
};
const int g_kbm_count = sizeof g_kbm_actions / sizeof *g_kbm_actions;

namespace {

std::mutex g_lock;                               // the bindings, the mouse settings and the mouse's counts
uint16_t g_keys[sizeof g_kbm_actions / sizeof *g_kbm_actions][2];
int g_sens = 8;
bool g_invert;
bool g_loaded;
HWND g_game_wnd;
volatile bool g_capturing;                       // in play: the game's window in front, the menu closed
LONG g_mx, g_my;                                 // mouse counts not yet given to the game
DWORD g_wheel_up_until, g_wheel_down_until;      // a wheel notch holds its "key" down this long
double g_last_take;
float g_rx, g_ry;                                // the last right-stick reading made from the mouse

void load_locked() {
    if (g_loaded) return;
    g_loaded = true;
    for (int i = 0; i < g_kbm_count; i++) {
        g_keys[i][0] = g_kbm_actions[i].def[0];
        g_keys[i][1] = g_kbm_actions[i].def[1];
        std::wstring v = setting(L"controls", g_kbm_actions[i].id, L"");
        if (v.empty()) continue;
        wchar_t *end = NULL;
        g_keys[i][0] = (uint16_t)wcstoul(v.c_str(), &end, 0);
        g_keys[i][1] = end && *end == L',' ? (uint16_t)wcstoul(end + 1, NULL, 0) : 0;
    }
    g_sens = std::clamp(_wtoi(setting(L"controls", L"mouse_sensitivity", L"8").c_str()), 1, 20);
    g_invert = !_wcsicmp(setting(L"controls", L"invert_y", L"off").c_str(), L"on");
}
void save_locked(int i) {
    wchar_t v[32];
    swprintf(v, 32, L"%u,%u", g_keys[i][0], g_keys[i][1]);
    set_setting(L"controls", g_kbm_actions[i].id, v);
}

// the mouse's speed since the last reading as a stick deflection: counts per second times the sensitivity, starting
// past the stick's dead zone so slow moves still turn
void mouse_stick_locked(float *rx, float *ry) {
    double now = now_s(), dt = now - g_last_take;
    if (dt < 0.004) { *rx = g_rx; *ry = g_ry; return; }     // read again within 4 ms: the same reading
    if (dt > 0.1) dt = 0.1;
    float vx = (float)(g_mx / dt), vy = (float)(g_my / dt);
    g_mx = g_my = 0;
    g_last_take = now;
    float gain = (float)g_sens / 16000.0f;                     // sensitivity 8: 2000 counts per second turn at full speed
    auto f = [gain](float v) {
        float a = std::fabs(v) * gain;
        if (a < 1e-4f) return 0.0f;
        a = 0.12f + 0.88f * std::min(a, 1.0f);
        return v < 0 ? -a : a;
    };
    g_rx = f(vx);
    g_ry = f(g_invert ? vy : -vy);                             // the mouse moved up (negative counts): the stick up
    *rx = g_rx;
    *ry = g_ry;
}

LRESULT CALLBACK raw_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_INPUT) {
        RAWINPUT ri;
        UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1 && ri.header.dwType == RIM_TYPEMOUSE &&
            g_capturing) {
            const RAWMOUSE &mm = ri.data.mouse;
            std::lock_guard<std::mutex> g(g_lock);
            if (!(mm.usFlags & MOUSE_MOVE_ABSOLUTE)) { g_mx += mm.lLastX; g_my += mm.lLastY; }
            if (mm.usButtonFlags & RI_MOUSE_WHEEL) {
                short d = (short)mm.usButtonData;
                DWORD until = GetTickCount() + 90;
                if (d > 0) g_wheel_up_until = until;
                else if (d < 0) g_wheel_down_until = until;
            }
        }
    }
    return DefWindowProcW(h, m, wp, lp);
}

typedef DWORD (WINAPI *xget_t)(DWORD, XINPUT_STATE *);

// the input thread: raw mouse input (to a message-only window, also when another window has the focus), whether the
// game is in play (then the cursor is kept inside its window), and the menu's hotkeys
DWORD WINAPI kbm_thread(void *) {
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = raw_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"GuardiansInput";
    RegisterClassExW(&wc);
    HWND w = CreateWindowExW(0, L"GuardiansInput", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    RAWINPUTDEVICE d = {0x01, 0x02, RIDEV_INPUTSINK, w};     // generic desktop: mouse
    bool raw = w && RegisterRawInputDevices(&d, 1, sizeof d);
    HMODULE xm = LoadLibraryExW(L"xinput1_4.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    xget_t xget = xm ? (xget_t)(void *)GetProcAddress(xm, "XInputGetState") : NULL;
    hlog("controls: keyboard and mouse ready (raw mouse %s); F1 or Back + Start held opens the menu", raw ? "on" : "NOT available");
    bool f1_was = false, chord_fired = false, clipped = false, connected[4] = {};
    DWORD chord_since = 0, scan_at = 0, clip_at = 0;
    int cap_logs = 0;
    for (;;) {
        MsgWaitForMultipleObjects(0, NULL, FALSE, 15, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        DWORD now = GetTickCount();
        bool front = GetForegroundWindow() == g_game_wnd && !IsIconic(g_game_wnd);
        bool menu = menu_is_open();
        bool cap = front && !menu;
        if (cap != g_capturing) {
            {
                std::lock_guard<std::mutex> g(g_lock);
                g_mx = g_my = 0;
            }
            g_capturing = cap;
            if (!cap && clipped) { ClipCursor(NULL); clipped = false; }
            if (cap_logs++ < 200) hlog("controls: keyboard and mouse %s", cap ? "in play" : "paused (the game is not in front or the menu is open)");
        }
        if (cap && (!clipped || now - clip_at >= 250)) {     // the cursor kept inside the window (re-done: others may free it)
            RECT r;
            GetClientRect(g_game_wnd, &r);
            MapWindowPoints(g_game_wnd, NULL, (POINT *)&r, 2);
            ClipCursor(&r);
            clipped = true;
            clip_at = now;
        }
        bool f1 = front && (GetAsyncKeyState(VK_F1) & 0x8000);
        if (f1 && !f1_was && !menu) { hlog("menu: F1"); menu_open_in_game(); }
        f1_was = f1;
        if (!xget) continue;
        if (now - scan_at >= 1000) {                           // empty slots are slow to ask: once a second
            scan_at = now;
            for (int i = 0; i < 4; i++) { XINPUT_STATE s; connected[i] = xget((DWORD)i, &s) == ERROR_SUCCESS; }
        }
        bool chord = false;
        for (int i = 0; i < 4; i++) {
            if (!connected[i]) continue;
            XINPUT_STATE s;
            if (xget((DWORD)i, &s) != ERROR_SUCCESS) { connected[i] = false; continue; }
            const WORD both = XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START;
            if ((s.Gamepad.wButtons & both) == both) chord = true;
        }
        if (chord && front && !menu) {
            if (!chord_since) chord_since = now;
            else if (!chord_fired && now - chord_since >= 1000) { chord_fired = true; hlog("menu: Back + Start held"); menu_open_in_game(); }
        } else if (!chord) {
            chord_since = 0;
            chord_fired = false;
        }
    }
    return 0;
}

bool test_run() {
    wchar_t v[8];
    return GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", v, 8) && v[0] == L'1';
}

}   // namespace

uint16_t kbm_key(int a, int s) {
    std::lock_guard<std::mutex> g(g_lock);
    load_locked();
    return a >= 0 && a < g_kbm_count && (s == 0 || s == 1) ? g_keys[a][s] : 0;
}
std::wstring kbm_bind(int a, int s, uint16_t code) {
    if (a < 0 || a >= g_kbm_count || (s != 0 && s != 1)) return L"";
    std::lock_guard<std::mutex> g(g_lock);
    load_locked();
    std::wstring note;
    if (code)
        for (int i = 0; i < g_kbm_count; i++)
            for (int j = 0; j < 2; j++)
                if ((i != a || j != s) && g_keys[i][j] == code) {
                    g_keys[i][j] = 0;
                    save_locked(i);
                    std::wstring what = kbm_label(i);
                    what = what.substr(0, what.find(L';'));            // "Thruster Pack; menus: back" -> "Thruster Pack"
                    note = kbm_key_name(code) + L" moved here from " + what + L", which has no key there now.";
                }
    g_keys[a][s] = code;
    save_locked(a);
    hlog("controls: %s%s = %s", narrow(g_kbm_actions[a].id).c_str(), s ? " (alternate)" : "", narrow(code ? kbm_key_name(code) : L"none").c_str());
    return note;
}
void kbm_reset() {
    std::lock_guard<std::mutex> g(g_lock);
    load_locked();
    for (int i = 0; i < g_kbm_count; i++) {
        g_keys[i][0] = g_kbm_actions[i].def[0];
        g_keys[i][1] = g_kbm_actions[i].def[1];
        save_locked(i);
    }
    g_sens = 8;
    g_invert = false;
    set_setting(L"controls", L"mouse_sensitivity", L"8");
    set_setting(L"controls", L"invert_y", L"off");
    hlog("controls: reset to the defaults");
}
int kbm_sensitivity() { std::lock_guard<std::mutex> g(g_lock); load_locked(); return g_sens; }
void kbm_set_sensitivity(int v) {
    std::lock_guard<std::mutex> g(g_lock);
    load_locked();
    g_sens = std::clamp(v, 1, 20);
    set_setting(L"controls", L"mouse_sensitivity", std::to_wstring(g_sens));
}
bool kbm_invert_y() { std::lock_guard<std::mutex> g(g_lock); load_locked(); return g_invert; }
void kbm_set_invert_y(bool on) {
    std::lock_guard<std::mutex> g(g_lock);
    load_locked();
    g_invert = on;
    set_setting(L"controls", L"invert_y", on ? L"on" : L"off");
}

std::wstring kbm_key_name(uint16_t c) {
    switch (c) {
    case 0: return L"";
    case VK_LBUTTON: return L"Left mouse";
    case VK_RBUTTON: return L"Right mouse";
    case VK_MBUTTON: return L"Middle mouse";
    case VK_XBUTTON1: return L"Mouse 4";
    case VK_XBUTTON2: return L"Mouse 5";
    case KC_WHEEL_UP: return L"Wheel up";
    case KC_WHEEL_DOWN: return L"Wheel down";
    case VK_LSHIFT: return L"Left Shift";
    case VK_RSHIFT: return L"Right Shift";
    case VK_LCONTROL: return L"Left Ctrl";
    case VK_RCONTROL: return L"Right Ctrl";
    case VK_LMENU: return L"Left Alt";
    case VK_RMENU: return L"Right Alt";
    case VK_UP: return L"Up";
    case VK_DOWN: return L"Down";
    case VK_LEFT: return L"Left";
    case VK_RIGHT: return L"Right";
    case VK_SPACE: return L"Space";
    case VK_RETURN: return L"Enter";
    case VK_BACK: return L"Backspace";
    case VK_TAB: return L"Tab";
    case VK_ESCAPE: return L"Esc";
    case VK_INSERT: return L"Insert";
    case VK_DELETE: return L"Delete";
    case VK_HOME: return L"Home";
    case VK_END: return L"End";
    case VK_PRIOR: return L"Page Up";
    case VK_NEXT: return L"Page Down";
    case VK_CAPITAL: return L"Caps Lock";
    }
    UINT sc = MapVirtualKeyW(c, MAPVK_VK_TO_VSC);
    wchar_t n[64];
    if (sc && GetKeyNameTextW((LONG)(sc << 16), n, 64) > 0) return n;
    wchar_t b[16];
    swprintf(b, 16, L"Key %u", c);
    return b;
}
uint16_t kbm_code_from_key(WPARAM vk, LPARAM lp) {
    UINT sc = (lp >> 16) & 0xff;
    bool ext = (lp >> 24) & 1;
    if (vk == VK_SHIFT) return (uint16_t)MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX);
    if (vk == VK_CONTROL) return ext ? VK_RCONTROL : VK_LCONTROL;
    if (vk == VK_MENU) return ext ? VK_RMENU : VK_LMENU;
    return (uint16_t)vk;
}
bool kbm_reserved(uint16_t c) { return c == VK_F1 || c == VK_F8; }

// GUARDIANS_MENU_AT=<s>,<s>,... (test runs): the menu opens over the game at those seconds (no keyboard, mouse or
// controller is read in a test run, so this stands in for F1)
static DWORD WINAPI menu_test_thread(void *) {
    wchar_t v[256];
    if (!GetEnvironmentVariableW(L"GUARDIANS_MENU_AT", v, 256)) return 0;
    for (wchar_t *ctx = NULL, *t = wcstok(v, L",", &ctx); t; t = wcstok(NULL, L",", &ctx)) {
        double at = _wtof(t);
        while (now_s() < at) Sleep(50);
        hlog("menu: test opens it at %.1f s", now_s());
        menu_open_in_game();
    }
    return 0;
}
void kbm_start(HWND game) {
    if (test_run()) {
        HANDLE t = CreateThread(NULL, 0, menu_test_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
        return;
    }
    g_game_wnd = game;
    HANDLE t = CreateThread(NULL, 0, kbm_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
bool kbm_hides_cursor() { return g_capturing; }
// a key row's action and the controller button that does it, in the controller layout in use (Halo Infinite's moves
// melee to the right stick click, crouch to B - which is also back in the menus - and the thruster to RB)
std::wstring kbm_label(int a) {
    if (a < 0 || a >= g_kbm_count) return L"";
    const KbmAction &k = g_kbm_actions[a];
    if (layout_xinput_button(XINPUT_GAMEPAD_B) != XINPUT_GAMEPAD_B) {
        if (!wcscmp(k.id, L"thruster")) return L"Thruster Pack";
        if (!wcscmp(k.id, L"crouch")) return L"Crouch, slide; menus: back";
    }
    return k.label;
}
std::wstring kbm_pad(int a) {
    if (a < 0 || a >= g_kbm_count) return L"";
    const KbmAction &k = g_kbm_actions[a];
    if (k.target != KT_BUTTON) return k.pad;
    switch (layout_xinput_button(k.button)) {
    case XINPUT_GAMEPAD_B: return L"B";
    case XINPUT_GAMEPAD_RIGHT_SHOULDER: return L"RB";
    case XINPUT_GAMEPAD_RIGHT_THUMB: return L"Right stick click";
    default: return k.pad;
    }
}

bool kbm_read(KbmPad *o) {
    *o = KbmPad();
    if (!g_capturing) return false;
    std::lock_guard<std::mutex> g(g_lock);
    load_locked();
    DWORD now = GetTickCount();
    auto down = [now](uint16_t c) -> bool {
        if (!c) return false;
        if (c == KC_WHEEL_UP) return (LONG)(g_wheel_up_until - now) > 0;
        if (c == KC_WHEEL_DOWN) return (LONG)(g_wheel_down_until - now) > 0;
        return (GetAsyncKeyState(c) & 0x8000) != 0;
    };
    int f = 0, b = 0, l = 0, r = 0;
    for (int i = 0; i < g_kbm_count; i++) {
        if (!down(g_keys[i][0]) && !down(g_keys[i][1])) continue;
        const KbmAction &a = g_kbm_actions[i];
        switch (a.target) {
        case KT_BUTTON: o->buttons |= layout_xinput_button(a.button); break;   // the game's action: its button in the layout in use
        case KT_LT: o->lt = 255; break;
        case KT_RT: o->rt = 255; break;
        case KT_MOVE_F: f = 1; break;
        case KT_MOVE_B: b = 1; break;
        case KT_MOVE_L: l = 1; break;
        case KT_MOVE_R: r = 1; break;
        }
    }
    int x = r - l, y = f - b;
    float k = x && y ? 0.7071f : 1.0f;                         // diagonals on the stick's circle
    o->lx = (int16_t)(x * k * 32767);
    o->ly = (int16_t)(y * k * 32767);
    float rx, ry;
    mouse_stick_locked(&rx, &ry);
    o->rx = (int16_t)(rx * 32767);
    o->ry = (int16_t)(ry * 32767);
    return true;
}
