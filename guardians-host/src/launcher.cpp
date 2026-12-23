// launcher.cpp - our start screen, and the same menu over the game.
// Before the game loads, a window over the game's own splash art (the player's copy: SplashScreen_release.png next to
// the game's exe) lists Play, the settings our host and engine use, Controls, the game's exe and Quit. In the game, F1
// or Back + Start held for a second (kbm.cpp) opens it over the game with Resume, Controls, the settings and Quit game;
// the game reads an idle controller while it is open (xbox_input.cpp). The Controls page picks the controller layout
// (the game's own, or Halo Infinite's: xbox_input.cpp) and binds the keyboard and mouse to the controller's buttons
// (kbm.cpp): a key and an alternate per action, mouse sensitivity, invert Y.
// It runs on its own thread (COM there, so the game's threads stay clean) and is driven by controller (XInput: D-pad /
// left stick, A, B, X, Start), mouse (hover, click, wheel; the cursor hides after 10 s without moving) or keyboard
// (arrows, Enter, Esc, Delete). The game starts only from Play; "--play" on the command line, launcher=skip in the ini
// or a test run skips the screen. Settings go to data\guardians.ini (set_setting, host.cpp).
#include "host.h"
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <shobjidl.h>
#include <xinput.h>
#include <cmath>
#include <functional>

void set_setting(const wchar_t *section, const wchar_t *key, const std::wstring &value);   // host.cpp
void reread_settings();                                                                       // host.cpp

// Windows lets a program bring its window in front only in some cases - among them, when the program in front started it.
// Started from Steam, the start screen and then the game opened behind the window in front: Steam's own process starts the
// game, not the window the player clicked in. The start screen also reads the controller only while it is in front, so
// nothing answered until it was clicked. So: SetForegroundWindow; if Windows refuses, again with this thread's input joined
// to the window in front (AttachThreadInput); if it still refuses, an Alt press and release first (after one Windows lets any
// program bring its window in front). Test runs (GUARDIANS_BACKGROUND=1) never come here.
// All three can be refused (2026-12-22: the start screen was in front, but it closed at Play, half a second before the
// game's window was there; Windows put another program in front meanwhile and kept it there). Windows never refuses the
// program that is in front already, so the start screen now stays until the game's window has taken over (hand_over).
bool bring_to_front(HWND h, const char *what) {
    if (!h) return false;
    ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
    int how = 0;
    if (GetForegroundWindow() != h) {
        how = 1;
        SetForegroundWindow(h);
    }
    if (GetForegroundWindow() != h) {
        how = 2;
        HWND fg = GetForegroundWindow();
        const DWORD them = fg ? GetWindowThreadProcessId(fg, NULL) : 0, me = GetCurrentThreadId();
        const bool joined = them && them != me && AttachThreadInput(me, them, TRUE);
        BringWindowToTop(h);
        SetForegroundWindow(h);
        if (joined) AttachThreadInput(me, them, FALSE);
    }
    if (GetForegroundWindow() != h) {
        how = 3;
        INPUT in[2] = {};
        in[0].type = in[1].type = INPUT_KEYBOARD;
        in[0].ki.wVk = in[1].ki.wVk = VK_MENU;
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
        BringWindowToTop(h);
        SetForegroundWindow(h);
    }
    const bool ok = GetForegroundWindow() == h;
    static const char *const way[4] = {"already", "at once", "with the input of the window in front joined", "after an Alt press"};
    hlog("window: %s %s (%s)", what, ok ? "in front" : "NOT in front: Windows refused", way[how]);
    return ok;
}
namespace {

const wchar_t *const TITLE = L"title-0d174c79";

struct Row {
    const wchar_t *label;
    std::function<std::wstring()> value;           // empty for actions
    std::function<void(int)> change;               // -1 / +1 (left / right), 0 = activate
    const wchar_t *about;
    int action = -1;                               // Controls: the key binding it shows (g_kbm_actions), -1 none
};

struct L {
    HWND wnd = NULL;
    ID2D1Factory *d2d = NULL;
    ID2D1RenderTarget *rt = NULL;                 // the window's (hrt) or, for a test picture, a WIC bitmap's
    ID2D1HwndRenderTarget *hrt = NULL;
    float height = 0;                              // the test picture's height (0: the window's)
    IDWriteFactory *dw = NULL;
    IWICImagingFactory *wic = NULL;
    ID2D1Bitmap *art = NULL;
    IDWriteTextFormat *f_small = NULL, *f_big = NULL, *f_row = NULL, *f_value = NULL, *f_about = NULL, *f_hint = NULL,
                      *f_ctl = NULL, *f_ctl_light = NULL;
    std::vector<Row> rows;
    bool in_game = false;                          // over the game (Resume, Quit game) or before it (Play, Quit)
    int page = 0;                                  // 0 the main list, 1 Controls
    int sel = 0, hover = -1;
    int col = 0;                                   // Controls: 0 the key, 1 the alternate
    int top = 0, visible = 0;                      // Controls: the first row shown, how many fit
    int listening = -1;                            // Controls: the row waiting for a key (-1 none)
    DWORD listen_since = 0;
    int result = -1;                               // 1 play / resume, 0 quit
    DWORD mouse_moved = 0;
    bool cursor_shown = true;
    WORD pad_prev = 0;
    DWORD held_since = 0, last_repeat = 0;
    std::wstring display, hdr, peak, paper, exe, name, audio, res;
    std::wstring note;                             // a message under the list
    float row_y0 = 0, row_h = 0, row_x0 = 0, row_x1 = 0;
    float cx_key = 0, cx_alt = 0, cx_end = 0;      // Controls: the key columns
} S;

volatile LONG g_menu_open, g_menu_closed;

std::wstring get(const wchar_t *sec, const wchar_t *key, const wchar_t *def) { return setting(sec, key, def); }

// the game's exe is set and there (host.cpp game_exe_setting, which also reads the older folder= setting)
bool game_ok() { return !game_exe_setting().empty(); }
std::wstring exe_folder(const std::wstring &e) {
    size_t s = e.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring() : e.substr(0, s + 1);
}

void load_values() {
    S.display = get(L"launcher", L"display", L"fullscreen");
    S.hdr = get(TITLE, L"hdr", L"off");
    S.peak = get(L"launcher", L"hdr_peak", L"1000");
    S.paper = get(L"launcher", L"hdr_paper_white", L"200");
    S.exe = get(TITLE, L"exe", L"");
    if (S.exe.empty()) S.exe = game_exe_setting();        // from the older folder= setting
    S.name = get(L"launcher", L"player_name", L"Player 1");
    S.audio = get(TITLE, L"audio", L"stereo");
    S.res = get(TITLE, L"resolution", L"4k");
}

int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
void redraw() { if (S.wnd) InvalidateRect(S.wnd, NULL, FALSE); }

void load_art();
void open_page(int p);

int row_index(const wchar_t *label) {
    for (size_t i = 0; i < S.rows.size(); i++) if (!wcscmp(S.rows[i].label, label)) return (int)i;
    return 0;
}

// the message when the game can't start yet, with GAME EXE selected
void note_missing_game() {
    S.sel = row_index(L"GAME EXE");
    S.note = S.exe.empty() ? L"Choose your Halo 5: Guardians exe to play." : L"The game's exe is not there any more: choose it again.";
}

// a file picker (on this thread: STA) for the game's exe: any name, in any folder (the one with the game's DLLs and
// data). Whatever exe is chosen is taken.
void pick_exe() {
    IFileOpenDialog *d = NULL;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
    COMDLG_FILTERSPEC types[] = {{L"Programs (*.exe)", L"*.exe"}, {L"All files", L"*.*"}};
    d->SetFileTypes(2, types);
    d->SetTitle(L"The Halo 5: Guardians exe (in the folder with the game's DLLs and data)");
    if (!S.exe.empty()) {                              // start where the current one is
        IShellItem *at = NULL;
        if (SUCCEEDED(SHCreateItemFromParsingName(exe_folder(S.exe).c_str(), NULL, IID_PPV_ARGS(&at)))) { d->SetFolder(at); at->Release(); }
    }
    if (SUCCEEDED(d->Show(S.wnd))) {
        IShellItem *it = NULL;
        if (SUCCEEDED(d->GetResult(&it))) {
            PWSTR p = NULL;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                std::wstring f = p;
                CoTaskMemFree(p);
                set_setting(TITLE, L"exe", f);
                set_setting(L"launcher", L"game", L"0d174c79");
                S.exe = f;
                if (S.art) { S.art->Release(); S.art = nullptr; }
                load_art();                                         // the new copy's splash art
                std::wstring sys = find_system_files(exe_folder(f));
                S.note = sys.empty() ? L"Found no xg_x.dll (EmbeddedXvd\\Windows\\System32) near the game: textures will be missing." : L"";
                hlog("launcher: the game's exe set to %s (system files: %s)", narrow(f).c_str(),
                     sys.empty() ? "not found" : narrow(sys).c_str());
            }
            it->Release();
        }
    }
    d->Release();
}

// the main page: before the game Play ... Quit; over it Resume ... Quit game (the display settings then apply the next
// time the game starts)
void build_rows() {
    const bool g = S.in_game;
    S.rows.clear();
    if (g) S.rows.push_back({L"RESUME", nullptr, [](int) { S.result = 1; }, L"Back to the game."});
    else S.rows.push_back({L"PLAY", nullptr, [](int) {
        if (!game_ok()) { note_missing_game(); return; }
        S.result = 1;
    }, L"Start Halo 5: Guardians with these settings."});
    Row controls = {L"CONTROLS", nullptr, [](int) { open_page(1); },
                    L"The controller layout (the game's own or Halo Infinite's), and the keyboard and mouse: which key does what, and how fast the mouse turns the view."};
    if (g) S.rows.push_back(controls);
    S.rows.push_back({L"DISPLAY", [] { return std::wstring(_wcsicmp(S.display.c_str(), L"windowed") ? L"Fullscreen" : L"Windowed"); },
        [](int) {
            S.display = _wcsicmp(S.display.c_str(), L"windowed") ? L"windowed" : L"fullscreen";
            set_setting(L"launcher", L"display", S.display);
        }, g ? L"Fullscreen fills the main display. Windowed opens a 1920 x 1080 window.\nApplies the next time the game starts."
             : L"Fullscreen fills the main display. Windowed opens a 1920 x 1080 window."});
    S.rows.push_back({L"RESOLUTION", [] { return std::wstring(_wcsicmp(S.res.c_str(), L"1080p") ? L"4K (3840 x 2160)" : L"1080p (1920 x 1080)"); },
        [](int) {
            S.res = _wcsicmp(S.res.c_str(), L"1080p") ? L"1080p" : L"4k";
            set_setting(TITLE, L"resolution", S.res);
        }, g ? L"4K is the game's own Xbox One X mode (its 4K textures and render targets). 1080p is the Xbox One S game.\nApplies the next time the game starts."
             : L"4K is the game's own Xbox One X mode (its 4K textures and render targets). 1080p is the Xbox One S game."});
    S.rows.push_back({L"MODEL DETAIL", [] { return std::wstring(model_detail() == 0 ? L"Original" : model_detail() == 1 ? L"High (2x distance)" : L"Ultra (4x distance)"); },
        [](int d) { set_model_detail(model_detail() + (d < 0 ? -1 : 1)); },
        L"How far away rocks, buildings and objects keep their detailed models. Original is the console's: they switch to simpler ones close by."});
    S.rows.push_back({L"HDR", [] { return std::wstring(_wcsicmp(S.hdr.c_str(), L"on") ? L"Off" : L"On"); },
        [](int) {
            S.hdr = _wcsicmp(S.hdr.c_str(), L"on") ? L"on" : L"off";
            set_setting(TITLE, L"hdr", S.hdr);
        }, g ? L"HDR10 output. Turn HDR on in Windows' display settings too.\nApplies the next time the game starts."
             : L"HDR10 output. Turn HDR on in Windows' display settings too."});
    S.rows.push_back({L"HDR PEAK BRIGHTNESS", [] { return S.peak + L" nits"; },
        [](int d) {
            int v = clampi(_wtoi(S.peak.c_str()) + (d ? d : 1) * 100, 400, 4000);
            S.peak = std::to_wstring(v);
            set_setting(L"launcher", L"hdr_peak", S.peak);
        }, g ? L"The brightest your display can show (its peak luminance). Used with HDR on.\nApplies the next time the game starts."
             : L"The brightest your display can show (its peak luminance). Used with HDR on."});
    S.rows.push_back({L"HDR PAPER WHITE", [] { return S.paper + L" nits"; },
        [](int d) {
            int v = clampi(_wtoi(S.paper.c_str()) + (d ? d : 1) * 20, 80, 600);
            S.paper = std::to_wstring(v);
            set_setting(L"launcher", L"hdr_paper_white", S.paper);
        }, g ? L"How bright white menus and the HUD are. Used with HDR on.\nApplies the next time the game starts."
             : L"How bright white menus and the HUD are. Used with HDR on."});
    if (!g) {
        S.rows.push_back(controls);
        S.rows.push_back({L"GAME EXE", [] {
                if (S.exe.empty()) return std::wstring(L"Not set");
                size_t b = S.exe.find_last_of(L"\\/");
                return b == std::wstring::npos ? S.exe : S.exe.substr(b + 1);
            },
            [](int) { pick_exe(); },
            L"The exe of your copy of Halo 5: Guardians, in the folder with the game's DLLs and data. Press A to choose it."});
    }
    if (g) S.rows.push_back({L"QUIT GAME", nullptr, [](int) { S.result = 0; }, L"Close the game."});
    else S.rows.push_back({L"QUIT", nullptr, [](int) { S.result = 0; }, L"Close without playing."});
}

// the Controls page: the controller layout, one row per action (its key and alternate), then the mouse, the defaults
// and Back
void build_control_rows() {
    S.rows.clear();
    S.rows.push_back({L"Controller layout", [] { return std::wstring(controller_layout() ? L"Halo Infinite" : L"Halo 5 (the game's)"); },
        [](int) {
            set_controller_layout(!controller_layout());
            S.note = controller_layout()
                ? L"Halo Infinite: melee on the right stick click, crouch and slide on B, the Thruster Pack on RB. Keep the game's button layout on Default."
                : L"Halo 5: the button layout chosen in the game's own settings.";
        }, L""});
    for (int i = 0; i < g_kbm_count; i++) {
        Row r = {g_kbm_actions[i].label, nullptr, nullptr, L""};
        r.action = i;
        S.rows.push_back(r);
    }
    S.rows.push_back({L"Mouse sensitivity", [] { return std::to_wstring(kbm_sensitivity()); },
        [](int d) {
            int v = kbm_sensitivity() + (d ? d : 1);
            if (!d && v > 20) v = 1;
            kbm_set_sensitivity(v);
        }, L""});
    S.rows.push_back({L"Invert mouse Y", [] { return std::wstring(kbm_invert_y() ? L"On" : L"Off"); },
        [](int) { kbm_set_invert_y(!kbm_invert_y()); }, L""});
    S.rows.push_back({L"Reset to defaults", nullptr, [](int) { kbm_reset(); S.note = L"The keyboard and mouse are back to the defaults."; }, L""});
    S.rows.push_back({L"Back", nullptr, [](int) { open_page(0); }, L""});
}

void open_page(int p) {
    S.page = p;
    S.note.clear();
    S.listening = -1;
    S.top = 0;
    S.col = 0;
    S.hover = -1;
    if (p) { build_control_rows(); S.sel = 0; }
    else { build_rows(); S.sel = row_index(L"CONTROLS"); }
    redraw();
}

void release_all() {
    auto rel = [](auto *&p) { if (p) { p->Release(); p = nullptr; } };
    rel(S.f_small); rel(S.f_big); rel(S.f_row); rel(S.f_value); rel(S.f_about); rel(S.f_hint); rel(S.f_ctl); rel(S.f_ctl_light);
    rel(S.art); rel(S.hrt); S.rt = nullptr; rel(S.wic); rel(S.dw); rel(S.d2d);
}

IDWriteTextFormat *font(const wchar_t *family, float size, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH st = DWRITE_FONT_STRETCH_NORMAL) {
    IDWriteTextFormat *f = NULL;
    if (FAILED(S.dw->CreateTextFormat(family, NULL, w, DWRITE_FONT_STYLE_NORMAL, st, size, L"en-us", &f)))
        S.dw->CreateTextFormat(L"Segoe UI", NULL, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
    return f;
}

void load_art() {
    if (S.art || !S.rt || !S.wic || S.in_game) return;
    std::wstring pkg = exe_folder(game_exe_setting());
    if (pkg.empty()) return;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *fr = NULL;
    IWICFormatConverter *conv = NULL;
    if (SUCCEEDED(S.wic->CreateDecoderFromFilename((pkg + L"SplashScreen_release.png").c_str(), NULL, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(S.wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeMedianCut)))
        S.rt->CreateBitmapFromWicBitmap(conv, NULL, &S.art);
    if (conv) conv->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
}

void make_target() {
    if (S.rt) return;
    RECT rc;
    GetClientRect(S.wnd, &rc);
    // 96 DPI: its units are pixels, as the mouse's (the process is DPI aware; the layout scales with the window instead)
    S.d2d->CreateHwndRenderTarget(D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), 96.0f, 96.0f),
                                  D2D1::HwndRenderTargetProperties(S.wnd, D2D1::SizeU(rc.right, rc.bottom)), &S.hrt);
    S.rt = S.hrt;
    load_art();
}

D2D1_COLOR_F rgba(uint32_t rgb, float a = 1.0f) { return D2D1::ColorF(rgb, a); }

void text(const wchar_t *t, IDWriteTextFormat *f, D2D1_RECT_F r, D2D1_COLOR_F c, DWRITE_TEXT_ALIGNMENT al = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (!f || !t) return;
    ID2D1SolidColorBrush *b = NULL;
    S.rt->CreateSolidColorBrush(c, &b);
    f->SetTextAlignment(al);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    S.rt->DrawText(t, (UINT32)wcslen(t), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    b->Release();
}
void fill(D2D1_RECT_F r, D2D1_COLOR_F c) {
    ID2D1SolidColorBrush *b = NULL;
    S.rt->CreateSolidColorBrush(c, &b);
    S.rt->FillRectangle(r, b);
    b->Release();
}
void frame(D2D1_RECT_F r, D2D1_COLOR_F c, float w) {
    ID2D1SolidColorBrush *b = NULL;
    S.rt->CreateSolidColorBrush(c, &b);
    S.rt->DrawRectangle(r, b, w);
    b->Release();
}
// a button hint the way the game draws them: a filled circle with the letter, then the action
float hint(float x, float y, const wchar_t *letter, const wchar_t *what) {
    ID2D1SolidColorBrush *b = NULL;
    S.rt->CreateSolidColorBrush(rgba(0xe6e8ea), &b);
    S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 13, y), 13, 13), b);
    b->Release();
    text(letter, S.f_hint, D2D1::RectF(x, y - 13, x + 26, y + 13), rgba(0x1b2733), DWRITE_TEXT_ALIGNMENT_CENTER);
    text(what, S.f_hint, D2D1::RectF(x + 36, y - 14, x + 300, y + 14), rgba(0xd8dde2));
    return x + 36 + 10.5f * (float)wcslen(what) + 34;
}

void draw_main(D2D1_SIZE_F sz, float k, float x) {
    text(L"OPTIONS", S.f_small, D2D1::RectF(x, 345 * k, x + 600 * k, 385 * k), rgba(0x5aa9e6));
    S.row_x0 = x - 12 * k;
    S.row_x1 = x + 470 * k;
    S.row_y0 = 385 * k;
    S.row_h = 58 * k;
    for (size_t i = 0; i < S.rows.size(); i++) {
        float y = S.row_y0 + S.row_h * (float)i;
        bool on = (int)i == S.sel;
        if (on) {
            fill(D2D1::RectF(S.row_x0, y, S.row_x1, y + S.row_h - 2 * k), rgba(0xb4c3d2, 0.16f));
            fill(D2D1::RectF(S.row_x0, y, S.row_x0 + 8 * k, y + S.row_h - 2 * k), rgba(0xffffff));
        } else if ((int)i == S.hover) fill(D2D1::RectF(S.row_x0, y, S.row_x1, y + S.row_h - 2 * k), rgba(0xb4c3d2, 0.07f));
        fill(D2D1::RectF(x, y + S.row_h - 2 * k, S.row_x1, y + S.row_h - 1 * k), rgba(0x8899aa, 0.25f));
        text(S.rows[i].label, S.f_row, D2D1::RectF(x + 20 * k, y, S.row_x1, y + S.row_h - 2 * k), on ? rgba(0xffffff) : rgba(0xb9c2cb));
        if (S.rows[i].value) {
            std::wstring v = S.rows[i].value();
            text(v.c_str(), S.f_value, D2D1::RectF(x + 250 * k, y, S.row_x1 - 22 * k, y + S.row_h - 2 * k), on ? rgba(0xffffff) : rgba(0xb9c2cb),
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }
    if (S.sel >= 0 && S.sel < (int)S.rows.size()) {   // the selected item's description, as the game's right panel
        float ax = 720 * k;
        text(S.rows[S.sel].label, S.f_small, D2D1::RectF(ax, 640 * k, ax + 900 * k, 680 * k), rgba(0x5aa9e6));
        D2D1_RECT_F r = D2D1::RectF(ax, 690 * k, ax + 760 * k, 860 * k);
        ID2D1SolidColorBrush *b = NULL;
        S.rt->CreateSolidColorBrush(rgba(0xc9d1d9), &b);
        S.f_about->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        S.f_about->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        std::wstring about = S.rows[S.sel].about;
        if (!wcscmp(S.rows[S.sel].label, L"GAME EXE") && !S.exe.empty()) about += L"\n\n" + S.exe;
        S.rt->DrawText(about.c_str(), (UINT32)about.size(), S.f_about, r, b);
        b->Release();
    }
    if (!S.note.empty()) {
        float y = S.row_y0 + S.row_h * S.rows.size() + 14 * k;
        text(S.note.c_str(), S.f_about, D2D1::RectF(x, y, x + 1200 * k, y + 40 * k), rgba(0xf0b050));
    }
}

void draw_controls(D2D1_SIZE_F sz, float k, float x) {
    text(L"CONTROLLER, KEYBOARD AND MOUSE", S.f_small, D2D1::RectF(x, 345 * k, x + 600 * k, 385 * k), rgba(0x5aa9e6));
    float cx_pad = x + 500 * k;
    S.cx_key = x + 760 * k;
    S.cx_alt = x + 1040 * k;
    S.cx_end = x + 1320 * k;
    text(L"CONTROLLER", S.f_hint, D2D1::RectF(cx_pad, 388 * k, S.cx_key, 416 * k), rgba(0x5aa9e6));
    text(L"KEY", S.f_hint, D2D1::RectF(S.cx_key + 12 * k, 388 * k, S.cx_alt, 416 * k), rgba(0x5aa9e6));
    text(L"ALTERNATE", S.f_hint, D2D1::RectF(S.cx_alt + 12 * k, 388 * k, S.cx_end, 416 * k), rgba(0x5aa9e6));
    S.row_x0 = x - 12 * k;
    S.row_x1 = S.cx_end;
    S.row_y0 = 420 * k;
    S.row_h = 40 * k;
    int n = (int)S.rows.size();
    S.visible = std::max(1, (int)((930 * k - S.row_y0) / S.row_h));
    if (S.sel < S.top) S.top = S.sel;
    if (S.sel >= S.top + S.visible) S.top = S.sel - S.visible + 1;
    S.top = clampi(S.top, 0, std::max(0, n - S.visible));
    for (int j = 0; j < S.visible && S.top + j < n; j++) {
        int i = S.top + j;
        const Row &r = S.rows[i];
        float y = S.row_y0 + S.row_h * (float)j;
        bool on = i == S.sel;
        if (on) {
            fill(D2D1::RectF(S.row_x0, y, S.row_x1, y + S.row_h - 2 * k), rgba(0xb4c3d2, 0.12f));
            fill(D2D1::RectF(S.row_x0, y, S.row_x0 + 6 * k, y + S.row_h - 2 * k), rgba(0xffffff));
        } else if (i == S.hover) fill(D2D1::RectF(S.row_x0, y, S.row_x1, y + S.row_h - 2 * k), rgba(0xb4c3d2, 0.06f));
        fill(D2D1::RectF(x, y + S.row_h - 2 * k, S.row_x1, y + S.row_h - 1 * k), rgba(0x8899aa, 0.18f));
        std::wstring label = r.action >= 0 ? kbm_label(r.action) : std::wstring(r.label);
        text(label.c_str(), S.f_ctl, D2D1::RectF(x + 18 * k, y, cx_pad - 10 * k, y + S.row_h - 2 * k), on ? rgba(0xffffff) : rgba(0xb9c2cb));
        if (r.action >= 0) {
            text(kbm_pad(r.action).c_str(), S.f_ctl_light, D2D1::RectF(cx_pad, y, S.cx_key - 10 * k, y + S.row_h - 2 * k), rgba(0x8fa6bd));
            for (int c = 0; c < 2; c++) {
                float c0 = c ? S.cx_alt : S.cx_key, c1 = (c ? S.cx_end : S.cx_alt) - 16 * k;
                bool cell = on && S.col == c;
                bool wait = S.listening == i && S.col == c;
                D2D1_RECT_F box = D2D1::RectF(c0, y + 5 * k, c1, y + S.row_h - 7 * k);
                fill(box, wait ? rgba(0x5aa9e6, 0.35f) : cell ? rgba(0xffffff, 0.16f) : rgba(0x8899aa, 0.08f));
                if (cell) frame(box, rgba(0xffffff, 0.9f), 2 * k);
                std::wstring kn = wait ? std::wstring(L"Press a key") : kbm_key_name(kbm_key(r.action, c));
                bool none = kn.empty();
                if (none) kn = L"-";
                text(kn.c_str(), S.f_ctl, D2D1::RectF(c0 + 12 * k, y, c1 - 6 * k, y + S.row_h - 2 * k),
                     none ? rgba(0x6f7d8b) : on ? rgba(0xffffff) : rgba(0xd2d9e0));
            }
        } else if (r.value) {
            std::wstring v = r.value();
            text(v.c_str(), S.f_ctl, D2D1::RectF(S.cx_key + 12 * k, y, S.cx_end - 16 * k, y + S.row_h - 2 * k), on ? rgba(0xffffff) : rgba(0xd2d9e0));
        }
    }
    if (n > S.visible) {                               // where the list is scrolled to
        float t0 = S.row_y0, t1 = S.row_y0 + S.row_h * S.visible, bx = S.cx_end + 10 * k;
        fill(D2D1::RectF(bx, t0, bx + 4 * k, t1), rgba(0x8899aa, 0.2f));
        float a = t0 + (t1 - t0) * S.top / n, b = t0 + (t1 - t0) * (S.top + S.visible) / n;
        fill(D2D1::RectF(bx, a, bx + 4 * k, b), rgba(0xd8dde2, 0.8f));
    }
    std::wstring line = S.note;
    D2D1_COLOR_F c = rgba(0xf0b050);
    if (S.listening >= 0) {
        DWORD left = 5 - std::min<DWORD>(5, (GetTickCount() - S.listen_since) / 1000);
        line = std::wstring(L"Press the key or mouse button for ") + kbm_label(S.rows[S.listening].action) + L" (" + std::to_wstring(left) +
               L" s; B on a controller cancels).";
        c = rgba(0xd8dde2);
    } else if (line.empty())
        line = controller_layout() ? L"Names follow Halo Infinite's controller layout. These keys press the controller's buttons."
                                   : L"Names follow the game's Default controller layout. The controller works as always; these keys press its buttons.";
    if (line == S.note) c = rgba(0xf0b050);
    else if (S.listening < 0) c = rgba(0x8fa6bd);
    text(line.c_str(), S.f_ctl_light, D2D1::RectF(x, 940 * k, x + 1500 * k, 975 * k), c);
}

void draw() {
    if (!S.height) make_target();
    if (!S.rt) return;
    D2D1_SIZE_F sz = S.rt->GetSize();
    float k = sz.height / 1080.0f;                 // layout in 1080p units
    S.rt->BeginDraw();
    S.rt->Clear(rgba(0x06090d));
    if (S.art) {                                   // the art, covering the window
        D2D1_SIZE_F a = S.art->GetSize();
        float s = std::max(sz.width / a.width, sz.height / a.height);
        float w = a.width * s, h = a.height * s;
        S.rt->DrawBitmap(S.art, D2D1::RectF((sz.width - w) / 2, (sz.height - h) / 2, (sz.width + w) / 2, (sz.height + h) / 2), 1.0f,
                         D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    {   // the game's menu look: a dark blue veil, heavier on the left where the list is
        ID2D1LinearGradientBrush *g = NULL;
        ID2D1GradientStopCollection *stops = NULL;
        D2D1_GRADIENT_STOP st[3] = {{0.0f, rgba(0x050b14, 0.94f)}, {0.45f, rgba(0x08121f, 0.80f)}, {1.0f, rgba(0x0a1524, 0.35f)}};
        S.rt->CreateGradientStopCollection(st, 3, &stops);
        S.rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(sz.width, 0)), stops, &g);
        S.rt->FillRectangle(D2D1::RectF(0, 0, sz.width, sz.height), g);
        g->Release();
        stops->Release();
    }
    if (S.page) fill(D2D1::RectF(0, 0, sz.width, sz.height), rgba(0x05090f, 0.6f));   // Controls: the table over a darker art
    fill(D2D1::RectF(0, 0, 40 * k, sz.height), rgba(0x123a66, 0.55f));      // the blue edge the game's menus have
    float x = 160 * k;
    text(L"HALO 5: GUARDIANS", S.f_small, D2D1::RectF(x, 195 * k, x + 900 * k, 235 * k), rgba(0x5aa9e6));
    text(S.page ? L"CONTROLS" : S.in_game ? L"MENU" : L"START", S.f_big, D2D1::RectF(x - 4 * k, 225 * k, x + 1200 * k, 315 * k), rgba(0xd9dde1));
    if (S.page) draw_controls(sz, k, x);
    else draw_main(sz, k, x);
    float hx = 168 * k, hy = 1008 * k;
    if (S.page && S.listening >= 0) hint(hx, hy, L"B", L"Cancel");
    else if (S.page) {
        hx = hint(hx, hy, L"A", L"Change");
        hx = hint(hx, hy, L"X", L"Clear");
        hint(hx, hy, L"B", L"Back");
    } else {
        hx = hint(hx, hy, L"A", L"Select");
        hx = hint(hx, hy, L"B", S.in_game ? L"Resume" : L"Quit");
        if (!S.in_game) hint(hx, hy, L"≡", L"Play");
    }
    if (S.rt->EndDraw() == (HRESULT)D2DERR_RECREATE_TARGET && S.hrt) {
        if (S.art) { S.art->Release(); S.art = NULL; }
        S.hrt->Release();
        S.hrt = NULL;
        S.rt = NULL;
    }
}

void make_fonts() {
    float k = 1.0f;
    RECT rc = {0, 0, 0, (LONG)S.height};
    if (!S.height) GetClientRect(S.wnd, &rc);
    k = (float)(rc.bottom > 0 ? rc.bottom : 1080) / 1080.0f;
    auto rel = [](auto *&p) { if (p) { p->Release(); p = nullptr; } };
    rel(S.f_small); rel(S.f_big); rel(S.f_row); rel(S.f_value); rel(S.f_about); rel(S.f_hint); rel(S.f_ctl); rel(S.f_ctl_light);
    S.f_small = font(L"Bahnschrift", 21 * k, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    S.f_big = font(L"Bahnschrift", 84 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
    S.f_row = font(L"Bahnschrift", 23 * k, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    S.f_value = font(L"Bahnschrift", 21 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
    S.f_about = font(L"Bahnschrift", 21 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
    S.f_hint = font(L"Bahnschrift", 18 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
    S.f_ctl = font(L"Bahnschrift", 19 * k, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    S.f_ctl_light = font(L"Bahnschrift", 18 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
}

void move(int d) {
    S.sel = (S.sel + d + (int)S.rows.size()) % (int)S.rows.size();
    redraw();
}
// the main page: change (left / right) or activate (0) the selected row
void act(int d) {
    if (S.sel < 0 || S.sel >= (int)S.rows.size()) return;
    Row &r = S.rows[S.sel];
    if (d && !r.value) return;                     // left / right on an action: nothing
    if (r.change) r.change(d);
    redraw();
}
// Controls: on a key row left / right picks the key or the alternate and activate waits for a key; else as act
void start_listening() {
    S.listening = S.sel;
    S.listen_since = GetTickCount();
    S.note.clear();
    redraw();
}
void controls_act(int d) {
    if (S.sel < 0 || S.sel >= (int)S.rows.size()) return;
    Row &r = S.rows[S.sel];
    if (r.action >= 0) {
        if (d) S.col = d > 0 ? 1 : 0;
        else start_listening();
        redraw();
        return;
    }
    act(d);
}
void finish_listening(uint16_t code) {
    if (S.listening < 0) return;
    int a = S.rows[S.listening].action;
    S.listening = -1;
    if (kbm_reserved(code)) S.note = L"F1 opens this menu and F8 marks the input recording: choose another key.";
    else S.note = kbm_bind(a, S.col, code);
    redraw();
}
void clear_binding() {
    if (S.sel < 0 || S.sel >= (int)S.rows.size() || S.rows[S.sel].action < 0) return;
    kbm_bind(S.rows[S.sel].action, S.col, 0);
    S.note.clear();
    redraw();
}
// B / Esc: Controls back to the main page; the main page quits before the game and resumes over it
void back() {
    if (S.page) open_page(0);
    else S.result = S.in_game ? 1 : 0;
}
int row_at(int mx, int my) {
    if (mx < S.row_x0 || mx > S.row_x1 || my < S.row_y0) return -1;
    int j = (int)((my - S.row_y0) / S.row_h);
    if (S.page) {
        if (j >= S.visible) return -1;
        j += S.top;
    }
    return j >= 0 && j < (int)S.rows.size() ? j : -1;
}
int col_at(int mx) {
    if (mx >= S.cx_key && mx < S.cx_alt - 8) return 0;
    if (mx >= S.cx_alt && mx < S.cx_end) return 1;
    return -1;
}
void show_cursor(bool on) {
    if (on == S.cursor_shown) return;
    S.cursor_shown = on;
    ShowCursor(on ? TRUE : FALSE);
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (!S.d2d) return m == WM_CLOSE ? 0 : DefWindowProcW(h, m, wp, lp);   // Play was pressed (hand_over): only its last picture
    switch (m) {
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); draw(); EndPaint(h, &ps); return 0; }
    case WM_SIZE:
        if (S.hrt) S.hrt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
        make_fonts();
        redraw();
        return 0;
    case WM_MOUSEMOVE: {
        S.mouse_moved = GetTickCount();
        show_cursor(true);
        if (S.listening >= 0) return 0;
        int i = row_at((short)LOWORD(lp), (short)HIWORD(lp));
        int c = S.page ? col_at((short)LOWORD(lp)) : -1;
        if (i != S.hover || (i >= 0 && c >= 0 && c != S.col)) {
            S.hover = i;
            if (i >= 0) { S.sel = i; if (c >= 0) S.col = c; }
            redraw();
        }
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
        if (S.listening >= 0) {
            finish_listening(m == WM_LBUTTONDOWN ? VK_LBUTTON : m == WM_RBUTTONDOWN ? VK_RBUTTON : m == WM_MBUTTONDOWN ? VK_MBUTTON
                             : HIWORD(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2);
            S.hover = -2;                          // the button's release that follows does nothing
        }
        return m == WM_XBUTTONDOWN ? TRUE : 0;
    case WM_LBUTTONUP: case WM_RBUTTONUP: {
        if (S.listening >= 0) return 0;
        if (S.hover == -2) { S.hover = -1; return 0; }
        int i = row_at((short)LOWORD(lp), (short)HIWORD(lp));
        if (i < 0) return 0;
        S.sel = i;
        Row &r = S.rows[i];
        if (S.page && r.action >= 0) {
            int c = col_at((short)LOWORD(lp));
            if (c >= 0) {
                S.col = c;
                if (m == WM_LBUTTONUP) start_listening();
                else clear_binding();                  // right click: no key
            }
            redraw();
        } else if (S.page) controls_act(r.value && m == WM_RBUTTONUP ? -1 : (r.value ? 1 : 0));
        else act(r.value && m == WM_RBUTTONUP ? -1 : (r.value && wcscmp(r.label, L"GAME EXE") ? 1 : 0));
        return 0;
    }
    case WM_MOUSEWHEEL: {
        short d = (short)HIWORD(wp);
        if (S.listening >= 0) { if (d) finish_listening(d > 0 ? KC_WHEEL_UP : KC_WHEEL_DOWN); return 0; }
        if (S.page && d) move(d > 0 ? -1 : 1);
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (S.listening >= 0) { if (!(lp & (1 << 30))) finish_listening(kbm_code_from_key(wp, lp)); return 0; }
        if (m == WM_SYSKEYDOWN) {
            if (wp == VK_F4) { S.result = S.in_game ? 1 : 0; return 0; }
            break;
        }
        if (wp == VK_F1 && S.in_game && !(lp & (1 << 30))) { S.result = 1; return 0; }
        switch (wp) {
        case VK_UP: move(-1); break;
        case VK_DOWN: move(1); break;
        case VK_PRIOR: if (S.page) move(-std::min(S.sel, std::max(1, S.visible - 1))); break;
        case VK_NEXT: if (S.page) move(std::min((int)S.rows.size() - 1 - S.sel, std::max(1, S.visible - 1))); break;
        case VK_LEFT: if (S.page) controls_act(-1); else act(-1); break;
        case VK_RIGHT: if (S.page) controls_act(1); else act(1); break;
        case VK_RETURN: case VK_SPACE: if (S.page) controls_act(0); else act(0); break;
        case VK_DELETE: case VK_BACK: if (S.page) clear_binding(); break;
        case VK_ESCAPE: back(); break;
        }
        return 0;
    case WM_CLOSE: S.result = S.in_game ? 1 : 0; return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// controller: XInput (Steam Input presents every pad as one); edges with repeat after 400 ms every 120 ms
typedef DWORD (WINAPI *xget_t)(DWORD, XINPUT_STATE *);
xget_t x_get;
WORD pad_buttons() {
    WORD b = 0;
    if (!x_get) return 0;
    for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE s = {};
        if (x_get(i, &s) != ERROR_SUCCESS) continue;
        b |= s.Gamepad.wButtons;
        if (s.Gamepad.sThumbLY > 16000) b |= XINPUT_GAMEPAD_DPAD_UP;
        if (s.Gamepad.sThumbLY < -16000) b |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (s.Gamepad.sThumbLX > 16000) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
        if (s.Gamepad.sThumbLX < -16000) b |= XINPUT_GAMEPAD_DPAD_LEFT;
    }
    return b;
}
void poll_pad() {
    if (!x_get) return;
    WORD b = pad_buttons();
    WORD down = b & ~S.pad_prev;
    DWORD now = GetTickCount();
    const WORD dirs = XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT;
    if (down & dirs) { S.held_since = now; S.last_repeat = now; }
    else if ((b & dirs) && now - S.held_since > 400 && now - S.last_repeat > 120) { down |= b & dirs; S.last_repeat = now; }
    S.pad_prev = b;
    if (down) show_cursor(false);
    if (S.listening >= 0) {                        // waiting for a key: the controller only cancels
        if (down & XINPUT_GAMEPAD_B) { S.listening = -1; redraw(); }
        return;
    }
    if (down & XINPUT_GAMEPAD_DPAD_UP) move(-1);
    if (down & XINPUT_GAMEPAD_DPAD_DOWN) move(1);
    if (down & XINPUT_GAMEPAD_DPAD_LEFT) { if (S.page) controls_act(-1); else act(-1); }
    if (down & XINPUT_GAMEPAD_DPAD_RIGHT) { if (S.page) controls_act(1); else act(1); }
    if (down & XINPUT_GAMEPAD_A) { if (S.page) controls_act(0); else act(0); }
    if ((down & XINPUT_GAMEPAD_X) && S.page) clear_binding();
    if (down & XINPUT_GAMEPAD_B) back();
    if ((down & XINPUT_GAMEPAD_START) && !S.page) {
        if (S.in_game) S.result = 1;
        else { S.sel = 0; act(0); }
    }
}

// the menu's state for a new showing
void reset(bool in_game) {
    S.in_game = in_game;
    S.page = 0;
    S.result = -1;
    S.hover = -1;
    S.listening = -1;
    S.top = 0;
    S.col = 0;
    S.height = 0;
    S.note.clear();
    S.cursor_shown = true;
    load_values();
    build_rows();
    S.sel = 0;
    if (!in_game && !game_ok()) note_missing_game();
}

// Play: the start screen's window stays as it is (its last picture, no input) until the game's window is in front, so that
// this program is the one in front all the way. Its Direct2D objects go first: the game gets the memory as before.
HANDLE g_played, g_game_front;                     // Play was pressed (launcher_run goes on); the game's window is in front
void hand_over() {
    release_all();
    SetEvent(g_played);
    const double t0 = now_s();
    while (now_s() - t0 < 20) {
        if (MsgWaitForMultipleObjects(1, &g_game_front, FALSE, 1000, QS_ALLINPUT) == WAIT_OBJECT_0) break;
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    }
    hlog("launcher: closed %.2f s after Play", now_s() - t0);
}

// the window: before the game a window of its own (fullscreen or 1600 x 900); over the game a window over the game's,
// owned by it, slightly see-through
DWORD WINAPI launcher_thread(void *param) {
    const bool in_game = param != NULL;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    reset(in_game);
    HMODULE xm = LoadLibraryExW(L"xinput1_4.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    x_get = xm ? (xget_t)(void *)GetProcAddress(xm, "XInputGetState") : NULL;
    S.pad_prev = pad_buttons();                    // buttons held as it opens (Back + Start) are not presses
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &S.d2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&S.dw);
    CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&S.wic));
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"GuardiansLauncher";
    wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);                         // (the second time: already there)
    HWND game = in_game ? game_window() : NULL;
    wchar_t tv[8];
    // a test run's menu (GUARDIANS_MENU_AT): behind every other window, never focused, closed again after
    // GUARDIANS_MENU_FOR seconds (default 6) as Resume
    const bool test = GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", tv, 8) && tv[0] == L'1';
    double test_for = GetEnvironmentVariableW(L"GUARDIANS_MENU_FOR", tv, 8) ? _wtof(tv) : 6.0;
    // GUARDIANS_LAUNCHER_PLAY=<seconds> in a test run: the start screen too, behind every other window, Play after that time
    if (test && !game) test_for = GetEnvironmentVariableW(L"GUARDIANS_LAUNCHER_PLAY", tv, 8) ? _wtof(tv) : 1.0;
    if (game) {
        RECT r;
        GetClientRect(game, &r);
        MapWindowPoints(game, NULL, (POINT *)&r, 2);
        S.wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | (test ? WS_EX_NOACTIVATE : 0), L"GuardiansLauncher", L"Halo 5: Guardians",
                                WS_POPUP | (test ? 0 : WS_VISIBLE), r.left, r.top, r.right - r.left, r.bottom - r.top, test ? NULL : game, NULL,
                                GetModuleHandleW(NULL), NULL);
        SetLayeredWindowAttributes(S.wnd, 0, 228, LWA_ALPHA);
        if (test) SetWindowPos(S.wnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        bool full = _wcsicmp(S.display.c_str(), L"windowed") != 0;
        HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(mon, &mi);
        RECT r = full ? mi.rcMonitor : RECT{0, 0, 1600, 900};
        DWORD style = full ? WS_POPUP : WS_OVERLAPPEDWINDOW;
        if (!full) {
            AdjustWindowRect(&r, style, FALSE);
            int w = r.right - r.left, h = r.bottom - r.top;
            r.left = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
            r.top = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;
            r.right = r.left + w;
            r.bottom = r.top + h;
        }
        S.wnd = CreateWindowExW(test ? WS_EX_NOACTIVATE : 0, L"GuardiansLauncher", L"Halo 5: Guardians", style | (test ? 0 : WS_VISIBLE), r.left, r.top,
                                r.right - r.left, r.bottom - r.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
        if (test) SetWindowPos(S.wnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    make_fonts();
    if (!test) bring_to_front(S.wnd, game ? "the menu" : "the start screen");
    S.mouse_moved = GetTickCount();
    const double opened = now_s();
    hlog("launcher: shown (%s); settings from data\\guardians.ini", in_game ? "over the game" : _wcsicmp(S.display.c_str(), L"windowed") ? "fullscreen" : "windowed");
    DWORD tick = 0;
    while (S.result < 0) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (GetForegroundWindow() == S.wnd) poll_pad();
        if (S.cursor_shown && GetTickCount() - S.mouse_moved > 10000) show_cursor(false);
        if (S.listening >= 0) {                    // the countdown, and giving up after 5 s
            if (GetTickCount() - S.listen_since > 5000) { S.listening = -1; redraw(); }
            else if (GetTickCount() - tick >= 250) { tick = GetTickCount(); redraw(); }
        }
        if (test && now_s() - opened >= test_for) S.result = 1;
        MsgWaitForMultipleObjects(0, NULL, FALSE, 16, QS_ALLINPUT);
    }
    if (game || S.result != 1) show_cursor(true);
    if (game) {
        if (S.result == 0) PostMessageW(game, WM_CLOSE, 0, 0);
        else if (!test) bring_to_front(game, "the game, after the menu");
    } else if (S.result == 1) {
        hlog("launcher: Play");
        hand_over();
    }
    DestroyWindow(S.wnd);
    S.wnd = NULL;
    release_all();
    if (xm) FreeLibrary(xm);
    CoUninitialize();
    if (in_game) hlog("menu: %s", S.result == 1 ? "Resume" : "Quit game");
    else if (S.result != 1) hlog("launcher: Quit");
    if (in_game) {
        InterlockedIncrement(&g_menu_closed);
        InterlockedExchange(&g_menu_open, 0);
    }
    return 0;
}

// GUARDIANS_LAUNCHER_SHOT=<file.png>: the start screen drawn once into a 1920 x 1080 picture (no window, no input);
// GUARDIANS_LAUNCHER_SEL=<row>, GUARDIANS_LAUNCHER_PAGE=controls, GUARDIANS_LAUNCHER_INGAME=1 pick what it shows
void shot(const wchar_t *path) {
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    wchar_t v[16];
    reset(GetEnvironmentVariableW(L"GUARDIANS_LAUNCHER_INGAME", v, 16) && v[0] == L'1');
    if (GetEnvironmentVariableW(L"GUARDIANS_LAUNCHER_PAGE", v, 16) && !_wcsicmp(v, L"controls")) open_page(1);
    if (GetEnvironmentVariableW(L"GUARDIANS_LAUNCHER_SEL", v, 16)) S.sel = clampi(_wtoi(v), 0, (int)S.rows.size() - 1);
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &S.d2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&S.dw);
    CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&S.wic));
    IWICBitmap *bmp = NULL;
    if (S.wic && SUCCEEDED(S.wic->CreateBitmap(1920, 1080, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)) &&
        SUCCEEDED(S.d2d->CreateWicBitmapRenderTarget(bmp, D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), 96.0f, 96.0f), &S.rt))) {
        S.height = 1080;
        make_fonts();
        load_art();
        draw();
        IWICStream *st = NULL;
        IWICBitmapEncoder *enc = NULL;
        IWICBitmapFrameEncode *fr = NULL;
        if (SUCCEEDED(S.wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path, GENERIC_WRITE)) &&
            SUCCEEDED(S.wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(&fr, NULL)) && SUCCEEDED(fr->Initialize(NULL))) {
            fr->SetSize(1920, 1080);
            WICPixelFormatGUID f = GUID_WICPixelFormat32bppPBGRA;
            fr->SetPixelFormat(&f);
            fr->WriteSource(bmp, NULL);
            fr->Commit();
            enc->Commit();
            hlog("launcher: test picture written to %s", narrow(path).c_str());
        }
        if (fr) fr->Release();
        if (enc) enc->Release();
        if (st) st->Release();
        S.rt->Release();
        S.rt = NULL;
    }
    if (bmp) bmp->Release();
    release_all();
    CoUninitialize();
}
DWORD WINAPI shot_thread(void *p) { shot((const wchar_t *)p); return 0; }

}   // namespace

// true = play, false = quit. Skipped (true) with --play, launcher=skip, or a test run (GUARDIANS_BACKGROUND).
bool launcher_run() {
    const wchar_t *cl = GetCommandLineW();
    wchar_t v[8];
    static wchar_t shot_path[MAX_PATH];
    if (GetEnvironmentVariableW(L"GUARDIANS_LAUNCHER_SHOT", shot_path, MAX_PATH)) {
        HANDLE t = CreateThread(NULL, 0, shot_thread, shot_path, 0, NULL);
        if (t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
        return false;
    }
    if ((cl && (wcsstr(cl, L"--play") || wcsstr(cl, L"-play"))) ||
        (GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", v, 8) && !GetEnvironmentVariableW(L"GUARDIANS_LAUNCHER_PLAY", v, 8)) ||
        !_wcsicmp(setting(L"launcher", L"launcher", L"show").c_str(), L"skip")) {
        hlog("launcher: skipped");
        return true;
    }
    g_played = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_game_front = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, launcher_thread, NULL, 0, NULL);
    if (!t) return true;
    const HANDLE either[2] = {g_played, t};
    WaitForMultipleObjects(2, either, FALSE, INFINITE);
    CloseHandle(t);
    reread_settings();
    return S.result == 1;
}

// the game's window is there and shown: in front, then the start screen goes (appmodel.cpp)
void launcher_done(HWND game, bool front) {
    if (front) bring_to_front(game, "the game");
    if (g_game_front) SetEvent(g_game_front);
}

// the menu over the game (F1, or Back + Start held: kbm.cpp); one at a time
void menu_open_in_game() {
    if (!game_window() || InterlockedCompareExchange(&g_menu_open, 1, 0) != 0) return;
    HANDLE t = CreateThread(NULL, 0, launcher_thread, (void *)1, 0, NULL);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_menu_open, 0);
}
bool menu_is_open() { return g_menu_open != 0; }
LONG menu_closed_count() { return g_menu_closed; }
