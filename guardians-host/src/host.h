// guardians-host - our own Guardians.exe: loads Halo 5 (game_Release.exe and its package DLLs) with our own loader and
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
extern std::wstring g_game;                      // the game folder (holds Mount\ and EmbeddedXvd\), with a trailing backslash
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
Image *load_image(const std::string &name);      // a game image by module name (Mount\ or EmbeddedXvd\Windows\System32\)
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
void clockfind_start();                          // clockfind.cpp: GUARDIANS_FIND_CLOCK (diagnostic)
void winrt_coll_selftest();                                  // winrt_coll.cpp
