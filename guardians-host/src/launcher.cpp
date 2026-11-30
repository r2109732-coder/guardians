// launcher.cpp - our start screen. Before the game loads, a window over the game's own splash art (the player's copy:
// SplashScreen_release.png next to the game's exe) lists Play, the settings our host and engine use, and Quit. It runs on its own
// thread (COM there, so the game's main thread starts clean) and is driven by controller (XInput: D-pad / left stick,
// A, B, Start), mouse (hover, click; hidden after 10 s without moving) or keyboard (arrows, Enter, Esc). The game
// starts only from Play; "--play" on the command line, launcher=skip in the ini or a test run skips the screen.
// Settings go to data\guardians.ini (set_setting, host.cpp).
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

namespace {

const wchar_t *const TITLE = L"title-0d174c79";

struct Row {
    const wchar_t *label;
    std::function<std::wstring()> value;           // empty for actions
    std::function<void(int)> change;               // -1 / +1 (left / right), 0 = activate
    const wchar_t *about;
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
    IDWriteTextFormat *f_small = NULL, *f_big = NULL, *f_row = NULL, *f_value = NULL, *f_about = NULL, *f_hint = NULL;
    std::vector<Row> rows;
    int sel = 0, hover = -1;
    int result = -1;                               // 1 play, 0 quit
    DWORD mouse_moved = 0;
    bool cursor_shown = true;
    std::wstring display, hdr, peak, paper, exe, name, audio, res;
    std::wstring note;                             // a message under the list (problems with the game's exe)
    float row_y0 = 0, row_h = 0, row_x0 = 0, row_x1 = 0;
} S;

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

void load_art();

// the message when the game can't start yet, with GAME EXE selected
void note_missing_game() {
    S.sel = 5;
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

void build_rows() {
    S.rows.clear();
    S.rows.push_back({L"PLAY", nullptr, [](int) {
        if (!game_ok()) { note_missing_game(); return; }
        S.result = 1;
    }, L"Start Halo 5: Guardians with these settings."});
    S.rows.push_back({L"DISPLAY", [] { return std::wstring(_wcsicmp(S.display.c_str(), L"windowed") ? L"Fullscreen" : L"Windowed"); },
        [](int) {
            S.display = _wcsicmp(S.display.c_str(), L"windowed") ? L"windowed" : L"fullscreen";
            set_setting(L"launcher", L"display", S.display);
        }, L"Fullscreen fills the main display. Windowed opens a 1920 x 1080 window."});
    S.rows.push_back({L"RESOLUTION", [] { return std::wstring(_wcsicmp(S.res.c_str(), L"1080p") ? L"4K (3840 x 2160)" : L"1080p (1920 x 1080)"); },
        [](int) {
            S.res = _wcsicmp(S.res.c_str(), L"1080p") ? L"1080p" : L"4k";
            set_setting(TITLE, L"resolution", S.res);
        }, L"4K is the game's own Xbox One X mode (its 4K textures and render targets). 1080p is the Xbox One S game."});
    S.rows.push_back({L"HDR", [] { return std::wstring(_wcsicmp(S.hdr.c_str(), L"on") ? L"Off" : L"On"); },
        [](int) {
            S.hdr = _wcsicmp(S.hdr.c_str(), L"on") ? L"on" : L"off";
            set_setting(TITLE, L"hdr", S.hdr);
        }, L"HDR10 output. Turn HDR on in Windows' display settings too."});
    S.rows.push_back({L"HDR PEAK BRIGHTNESS", [] { return S.peak + L" nits"; },
        [](int d) {
            int v = clampi(_wtoi(S.peak.c_str()) + (d ? d : 1) * 100, 400, 4000);
            S.peak = std::to_wstring(v);
            set_setting(L"launcher", L"hdr_peak", S.peak);
        }, L"The brightest your display can show (its peak luminance). Used with HDR on."});
    S.rows.push_back({L"HDR PAPER WHITE", [] { return S.paper + L" nits"; },
        [](int d) {
            int v = clampi(_wtoi(S.paper.c_str()) + (d ? d : 1) * 20, 80, 600);
            S.paper = std::to_wstring(v);
            set_setting(L"launcher", L"hdr_paper_white", S.paper);
        }, L"How bright white menus and the HUD are. Used with HDR on."});
    S.rows.push_back({L"GAME EXE", [] {
            if (S.exe.empty()) return std::wstring(L"Not set");
            size_t b = S.exe.find_last_of(L"\\/");
            return b == std::wstring::npos ? S.exe : S.exe.substr(b + 1);
        },
        [](int) { pick_exe(); },
        L"The exe of your copy of Halo 5: Guardians, in the folder with the game's DLLs and data. Press A to choose it."});
    S.rows.push_back({L"QUIT", nullptr, [](int) { S.result = 0; }, L"Close without playing."});
}

void release_all() {
    auto rel = [](auto *&p) { if (p) { p->Release(); p = nullptr; } };
    rel(S.f_small); rel(S.f_big); rel(S.f_row); rel(S.f_value); rel(S.f_about); rel(S.f_hint);
    rel(S.art); rel(S.hrt); S.rt = nullptr; rel(S.wic); rel(S.dw); rel(S.d2d);
}

IDWriteTextFormat *font(const wchar_t *family, float size, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH st = DWRITE_FONT_STRETCH_NORMAL) {
    IDWriteTextFormat *f = NULL;
    if (FAILED(S.dw->CreateTextFormat(family, NULL, w, DWRITE_FONT_STYLE_NORMAL, st, size, L"en-us", &f)))
        S.dw->CreateTextFormat(L"Segoe UI", NULL, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
    return f;
}

void load_art() {
    if (S.art || !S.rt || !S.wic) return;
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
// a button hint the way the game draws them: a filled circle with the letter, then the action
float hint(float x, float y, const wchar_t *letter, const wchar_t *what) {
    ID2D1SolidColorBrush *b = NULL;
    S.rt->CreateSolidColorBrush(rgba(0xe6e8ea), &b);
    S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 13, y), 13, 13), b);
    b->Release();
    text(letter, S.f_hint, D2D1::RectF(x, y - 13, x + 26, y + 13), rgba(0x1b2733), DWRITE_TEXT_ALIGNMENT_CENTER);
    text(what, S.f_hint, D2D1::RectF(x + 36, y - 14, x + 200, y + 14), rgba(0xd8dde2));
    return x + 36 + 10.5f * (float)wcslen(what) + 34;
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
    fill(D2D1::RectF(0, 0, 40 * k, sz.height), rgba(0x123a66, 0.55f));      // the blue edge the game's menus have
    float x = 160 * k;
    text(L"HALO 5: GUARDIANS", S.f_small, D2D1::RectF(x, 195 * k, x + 900 * k, 235 * k), rgba(0x5aa9e6));
    text(L"START", S.f_big, D2D1::RectF(x - 4 * k, 225 * k, x + 900 * k, 315 * k), rgba(0xd9dde1));
    text(L"OPTIONS", S.f_small, D2D1::RectF(x, 345 * k, x + 600 * k, 385 * k), rgba(0x5aa9e6));
    S.row_x0 = x - 12 * k;
    S.row_x1 = x + 470 * k;
    S.row_y0 = 385 * k;
    S.row_h = 62 * k;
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
        D2D1_RECT_F r = D2D1::RectF(ax, 690 * k, ax + 760 * k, 820 * k);
        ID2D1SolidColorBrush *b = NULL;
        S.rt->CreateSolidColorBrush(rgba(0xc9d1d9), &b);
        S.f_about->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        S.f_about->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        std::wstring about = S.rows[S.sel].about;
        if (!wcscmp(S.rows[S.sel].label, L"GAME EXE") && !S.exe.empty()) about += L"\n\n" + S.exe;
        S.rt->DrawText(about.c_str(), (UINT32)about.size(), S.f_about, r, b);
        b->Release();
    }
    if (!S.note.empty())
        text(S.note.c_str(), S.f_about, D2D1::RectF(x, S.row_y0 + S.row_h * S.rows.size() + 20 * k, x + 1200 * k, S.row_y0 + S.row_h * S.rows.size() + 60 * k),
             rgba(0xf0b050));
    float hx = 168 * k, hy = 1008 * k;
    hx = hint(hx, hy, L"A", L"Select");
    hx = hint(hx, hy, L"B", L"Quit");
    hint(hx, hy, L"≡", L"Play");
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
    rel(S.f_small); rel(S.f_big); rel(S.f_row); rel(S.f_value); rel(S.f_about); rel(S.f_hint);
    S.f_small = font(L"Bahnschrift", 21 * k, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    S.f_big = font(L"Bahnschrift", 84 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
    S.f_row = font(L"Bahnschrift", 23 * k, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    S.f_value = font(L"Bahnschrift", 21 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
    S.f_about = font(L"Bahnschrift", 21 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
    S.f_hint = font(L"Bahnschrift", 18 * k, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
}

void move(int d) {
    S.sel = (S.sel + d + (int)S.rows.size()) % (int)S.rows.size();
    InvalidateRect(S.wnd, NULL, FALSE);
}
void act(int d) {
    if (S.sel < 0 || S.sel >= (int)S.rows.size()) return;
    Row &r = S.rows[S.sel];
    if (d && !r.value) return;                     // left / right on an action: nothing
    r.change(d);
    InvalidateRect(S.wnd, NULL, FALSE);
}
int row_at(int mx, int my) {
    if (mx < S.row_x0 || mx > S.row_x1 || my < S.row_y0) return -1;
    int i = (int)((my - S.row_y0) / S.row_h);
    return i >= 0 && i < (int)S.rows.size() ? i : -1;
}
void show_cursor(bool on) {
    if (on == S.cursor_shown) return;
    S.cursor_shown = on;
    ShowCursor(on ? TRUE : FALSE);
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); draw(); EndPaint(h, &ps); return 0; }
    case WM_SIZE:
        if (S.hrt) S.hrt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
        make_fonts();
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        S.mouse_moved = GetTickCount();
        show_cursor(true);
        int i = row_at((short)LOWORD(lp), (short)HIWORD(lp));
        if (i != S.hover) { S.hover = i; if (i >= 0) S.sel = i; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_LBUTTONUP: case WM_RBUTTONUP: {
        int i = row_at((short)LOWORD(lp), (short)HIWORD(lp));
        if (i >= 0) { S.sel = i; act(S.rows[i].value && m == WM_RBUTTONUP ? -1 : (S.rows[i].value && S.rows[i].label != std::wstring(L"GAME EXE") ? 1 : 0)); }
        return 0;
    }
    case WM_KEYDOWN:
        switch (wp) {
        case VK_UP: move(-1); break;
        case VK_DOWN: move(1); break;
        case VK_LEFT: act(-1); break;
        case VK_RIGHT: act(1); break;
        case VK_RETURN: case VK_SPACE: act(0); break;
        case VK_ESCAPE: S.result = 0; break;
        }
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_F4) { S.result = 0; return 0; }
        break;
    case WM_CLOSE: S.result = 0; return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// controller: XInput (Steam Input presents every pad as one); edges with repeat after 400 ms every 120 ms
typedef DWORD (WINAPI *xget_t)(DWORD, XINPUT_STATE *);
xget_t x_get;
void poll_pad() {
    static WORD prev;
    static DWORD held_since, last_repeat;
    if (!x_get) return;
    WORD b = 0;
    for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE s = {};
        if (x_get(i, &s) != ERROR_SUCCESS) continue;
        b |= s.Gamepad.wButtons;
        if (s.Gamepad.sThumbLY > 16000) b |= XINPUT_GAMEPAD_DPAD_UP;
        if (s.Gamepad.sThumbLY < -16000) b |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (s.Gamepad.sThumbLX > 16000) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
        if (s.Gamepad.sThumbLX < -16000) b |= XINPUT_GAMEPAD_DPAD_LEFT;
    }
    WORD down = b & ~prev;
    DWORD now = GetTickCount();
    const WORD dirs = XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT;
    if (down & dirs) { held_since = now; last_repeat = now; }
    else if ((b & dirs) && now - held_since > 400 && now - last_repeat > 120) { down |= b & dirs; last_repeat = now; }
    prev = b;
    if (down) show_cursor(false);
    if (down & XINPUT_GAMEPAD_DPAD_UP) move(-1);
    if (down & XINPUT_GAMEPAD_DPAD_DOWN) move(1);
    if (down & XINPUT_GAMEPAD_DPAD_LEFT) act(-1);
    if (down & XINPUT_GAMEPAD_DPAD_RIGHT) act(1);
    if (down & XINPUT_GAMEPAD_A) act(0);
    if (down & XINPUT_GAMEPAD_B) S.result = 0;
    if (down & XINPUT_GAMEPAD_START) { S.sel = 0; act(0); }
}

DWORD WINAPI launcher_thread(void *) {
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    load_values();
    build_rows();
    if (!game_ok()) note_missing_game();
    HMODULE xm = LoadLibraryExW(L"xinput1_4.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    x_get = xm ? (xget_t)(void *)GetProcAddress(xm, "XInputGetState") : NULL;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &S.d2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&S.dw);
    CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&S.wic));
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"GuardiansLauncher";
    wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);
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
    S.wnd = CreateWindowExW(0, L"GuardiansLauncher", L"Halo 5: Guardians", style | WS_VISIBLE, r.left, r.top, r.right - r.left,
                            r.bottom - r.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
    make_fonts();
    SetForegroundWindow(S.wnd);
    S.mouse_moved = GetTickCount();
    hlog("launcher: shown (%s); settings from data\\guardians.ini", full ? "fullscreen" : "windowed");
    while (S.result < 0) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (GetForegroundWindow() == S.wnd) poll_pad();
        if (S.cursor_shown && GetTickCount() - S.mouse_moved > 10000) show_cursor(false);
        MsgWaitForMultipleObjects(0, NULL, FALSE, 16, QS_ALLINPUT);
    }
    show_cursor(true);
    DestroyWindow(S.wnd);
    release_all();
    if (xm) FreeLibrary(xm);
    CoUninitialize();
    hlog("launcher: %s", S.result == 1 ? "Play" : "Quit");
    return 0;
}

// GUARDIANS_LAUNCHER_SHOT=<file.png>: the start screen drawn once into a 1920 x 1080 picture (no window, no input)
void shot(const wchar_t *path) {
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    load_values();
    build_rows();
    if (!game_ok()) note_missing_game();
    wchar_t sv[8];
    if (GetEnvironmentVariableW(L"GUARDIANS_LAUNCHER_SEL", sv, 8)) S.sel = clampi(_wtoi(sv), 0, (int)S.rows.size() - 1);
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
    if ((cl && (wcsstr(cl, L"--play") || wcsstr(cl, L"-play"))) || GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", v, 8) ||
        !_wcsicmp(setting(L"launcher", L"launcher", L"show").c_str(), L"skip")) {
        hlog("launcher: skipped");
        return true;
    }
    HANDLE t = CreateThread(NULL, 0, launcher_thread, NULL, 0, NULL);
    if (!t) return true;
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    reread_settings();
    return S.result == 1;
}
