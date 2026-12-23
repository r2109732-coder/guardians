// guardians-host - our own Guardians.exe: loads Halo 5 (the game's exe and its package DLLs) with our own loader and
// binds every import to Microsoft's own DLLs (System32) or to our code.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string>
#include <vector>

// log.cpp-style helpers (host.cpp)
void hlog(const char *fmt, ...);                 // data\logs\guardians-host.log: "<seconds> <text>", written at once
double now_s();
extern std::wstring g_dir;                       // the exe's folder, with a trailing backslash
extern std::wstring g_game;                      // the game's package folder (its exe, DLLs, AppxManifest.xml and data: the
                                                 // console's g:\), with a trailing backslash
extern std::wstring g_exe;                       // the game's exe file name in it, as the player has it
extern std::wstring g_sys;                       // the console system folder (EmbeddedXvd\Windows\System32\: xg_x.dll), with
                                                 // a trailing backslash; empty when it was not found
// The game's exe: [title-0d174c79] exe=, the file the player chose in the launcher (any name, any folder). An older
// folder= setting (the folder that holds Mount\game_Release.exe) still counts. Empty when neither names a file there.
std::wstring game_exe_setting();
// The console system files for the game in the package folder pkg: the folder with xg_x.dll, usually
// EmbeddedXvd\Windows\System32\ next to pkg; else xg_x.dll in pkg, else anywhere below pkg's parent folder. Empty when
// not found.
std::wstring find_system_files(const std::wstring &pkg);
std::string narrow(const std::wstring &w);
std::wstring widen(const std::string &s);

// loader.cpp
struct Image {
    std::string name;                            // lower case, as imported ("game_release.exe", "memory_release.dll")
    std::wstring path;
    uint8_t *base = nullptr;
    size_t size = 0;
    IMAGE_NT_HEADERS64 *nt = nullptr;
    bool dll = false, initialized = false;
    std::vector<Image *> deps;                   // game images it imports from (initialized first)
};
Image *load_image(const std::string &name);      // a game image by module name (from g_game or g_sys)
void *image_export(Image *im, const char *name, uint16_t ordinal);
void init_images(Image *root);                   // DllMain(PROCESS_ATTACH) of its DLLs, dependencies first
Image *find_image(uint64_t addr);

// binder.cpp: an import of a module that is not a game image; our implementations come from g_overrides (modules.cpp)
struct Override { const char *module, *name; void *fn; };
extern const Override g_overrides[];
void *bind_import(const std::string &module, const char *name, uint16_t ordinal);
void binder_summary();

// tls.cpp: static TLS for an image we mapped ourselves (a generated DLL whose TLS template is the image's)
bool setup_tls(Image *im);
std::wstring setting(const wchar_t *section, const wchar_t *key, const wchar_t *def);   // data\guardians.ini (host.cpp)
// xbox_input.cpp: the pad recording of a play session (data\logs\inputs) and its replay in test runs
void input_rec_start();                          // as the game starts: the recording opened, the saves copied beside it
void input_rec_flush();                          // before the process ends
void input_rec_marker();                         // F8: a marker line and a screenshot
extern volatile LONG64 g_presents;               // frames presented (modules.cpp)

// kbm.cpp: the keyboard and mouse as the game's controller (keys and mouse buttons press its buttons, WASD and the mouse
// move its sticks), and the in-game menu's hotkeys (F1, or Back + Start held on a controller)
struct KbmPad { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };    // XInput's layout and button bits
enum : uint8_t { KT_BUTTON, KT_LT, KT_RT, KT_MOVE_F, KT_MOVE_B, KT_MOVE_L, KT_MOVE_R };
enum : uint16_t { KC_WHEEL_UP = 0x101, KC_WHEEL_DOWN = 0x102 };                // codes past the virtual keys
struct KbmAction {
    const wchar_t *id;                           // its key in guardians.ini [controls]
    const wchar_t *label;                        // what it does in the game's Default controller layout
    const wchar_t *pad;                          // the controller's button or stick it works
    uint8_t target;
    uint16_t button;                             // XINPUT_GAMEPAD_* (target KT_BUTTON)
    uint16_t def[2];                             // the default keys
};
extern const KbmAction g_kbm_actions[];
extern const int g_kbm_count;
uint16_t kbm_key(int action, int slot);          // slot 0 the key, 1 the alternate (0: none)
std::wstring kbm_bind(int action, int slot, uint16_t code);   // 0 clears; a key bound elsewhere moves here (returns a note)
void kbm_reset();
int kbm_sensitivity();                           // 1-20
void kbm_set_sensitivity(int v);
bool kbm_invert_y();
void kbm_set_invert_y(bool on);
std::wstring kbm_key_name(uint16_t code);
uint16_t kbm_code_from_key(WPARAM vk, LPARAM lp);  // WM_KEYDOWN's key, left and right Shift / Ctrl / Alt told apart
bool kbm_reserved(uint16_t code);                // F1 and F8 stay ours
void kbm_start(HWND game);                       // the input thread (raw mouse, the menu's hotkeys); not in test runs
bool kbm_read(KbmPad *out);                      // the keyboard and mouse now, as a controller; false when not in play
bool kbm_hides_cursor();                         // the game window hides the cursor (in play, in front, menu closed)
std::wstring kbm_label(int action);              // what a key row does (follows the controller layout)
std::wstring kbm_pad(int action);                // the controller button that does it (follows the controller layout)
// xbox_input.cpp: the controller layout - 0 the game's own (Halo 5's presets), 1 Halo Infinite's
int controller_layout();
void set_controller_layout(int v);
uint16_t layout_xinput_button(uint16_t b);       // a game action's XInput button under the layout in use
void layout_prompts_start(Image *game);          // the game's button prompts follow the layout (before its entry point)
void game_log_start(Image *game);                // game_log.cpp: the game's own log in ours (GUARDIANS_GAME_LOG=0: off)
// detail.cpp: how far away the game keeps its detailed models - 0 its own distances, 1 high, 2 ultra
int model_detail();
void set_model_detail(int v);                    // applies at once; past either end it goes around
void model_detail_start(Image *game);            // before the game's entry point
// launcher.cpp: a window of ours in front of the others, where Windows would leave it behind (what: for the log)
bool bring_to_front(HWND h, const char *what);
void launcher_done(HWND game, bool front);                        // launcher.cpp: the game's window in front, the start screen gone
// launcher.cpp: the menu over the game (Resume, the settings, Controls, Quit)
void menu_open_in_game();
bool menu_is_open();
LONG menu_closed_count();                        // goes up each time the in-game menu closes
HWND game_window();                              // appmodel.cpp
void clockfind_start();                          // clockfind.cpp: GUARDIANS_FIND_CLOCK (diagnostic)
void winrt_coll_selftest();                                  // winrt_coll.cpp
