// The Guardians engine - our own graphics runtime for Halo 5 on PC: the D3D11.X device the game draws with (gx.cpp,
// over D3D12), the console's shader ops rewritten into standard SM5 (shader_rewrite.c), and the d3d11_x exports our
// host (Guardians.exe, runtime\guardians-host) hands the game: guardians_create_device, guardians_present_array,
// guardians_set_vline, guardians_frame_statistics. Halo 5 only: the layouts and game addresses here are this game's.
// Interface layouts: gx_vt.h (the D3D11.X / DXGI interfaces as vtables of stubs; our functions fill the slots).
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "engine.h"

// ---------------------------------------------------------------------------------------------------------------
// log: data\logs\guardians-engine.log next to Guardians.exe; every line has the seconds since the engine started.
static HANDLE g_log = INVALID_HANDLE_VALUE;
static LARGE_INTEGER g_t0, g_freq;
static std::mutex g_log_lock;
wchar_t g_dir[MAX_PATH];          // the exe's folder, with a trailing backslash

static void dir_init() {
    if (g_dir[0]) return;
    DWORD n = GetModuleFileNameW(NULL, g_dir, MAX_PATH);
    if (!n || n >= MAX_PATH) { g_dir[0] = 0; return; }
    wchar_t *s = wcsrchr(g_dir, L'\\');
    if (s) s[1] = 0;
}
double now_s() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - g_t0.QuadPart) / (double)g_freq.QuadPart;
}
void hlog(const char *fmt, ...) {
    char line[2048];
    int n = snprintf(line, sizeof line, "%9.3f ", now_s());
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof line - n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    if (n > 0 && line[n - 1] != '\n') line[n++] = '\n';
    std::lock_guard<std::mutex> g(g_log_lock);
    if (g_log == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(g_log, line, (DWORD)n, &w, NULL);
}
static void log_open() {
    dir_init();
    wchar_t p[MAX_PATH + 32];
    swprintf(p, sizeof p / sizeof *p, L"%lsdata\\logs\\guardians-engine.log", g_dir);
    g_log = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

// Switches: the environment wins, else data\guardians-engine-env.txt (KEY=VALUE lines, '#' comments) for Steam launches.
bool env_get(const char *key, char *out, size_t cap) {
    DWORD n = GetEnvironmentVariableA(key, out, (DWORD)cap);
    if (n && n < cap) return true;
    wchar_t p[MAX_PATH + 32];
    swprintf(p, sizeof p / sizeof *p, L"%lsdata\\guardians-engine-env.txt", g_dir);
    FILE *f = _wfopen(p, L"rb");
    if (!f) return false;
    char line[512];
    size_t kl = strlen(key);
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == ';' || strncmp(s, key, kl) || s[kl] != '=') continue;
        s += kl + 1;
        size_t l = strcspn(s, "\r\n");
        if (l >= cap) l = cap - 1;
        memcpy(out, s, l);
        out[l] = 0;
        found = true;
    }
    fclose(f);
    return found;
}

// ---------------------------------------------------------------------------------------------------------------
// The game image (mapped by the engine at its preferred base).
static const uint64_t GAME_BASE = 0x140000000ull;
uint64_t g_game_lo, g_game_hi;
void game_range() {
    if (g_game_hi) return;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)GAME_BASE, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return;
    const uint8_t *b = (const uint8_t *)GAME_BASE;
    if (b[0] != 'M' || b[1] != 'Z') return;
    uint32_t lfa = *(const uint32_t *)(b + 0x3c);
    uint32_t size = *(const uint32_t *)(b + lfa + 0x50);
    g_game_lo = GAME_BASE;
    g_game_hi = GAME_BASE + size;
}
bool is_code(const void *p) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
bool readable(const void *p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    const uint8_t *a = (const uint8_t *)p;
    while (n) {
        if (!VirtualQuery(a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mbi.Protect & 0xee)) return false;
        size_t room = (const uint8_t *)mbi.BaseAddress + mbi.RegionSize - a;
        if (room >= n) return true;
        a += room; n -= room;
    }
    return true;
}
// "game+0x1234" / "Guardians.exe+0x1234" / absolute
void where(uint64_t a, char *out, size_t cap) {
    if (a >= g_game_lo && a < g_game_hi) { snprintf(out, cap, "game+0x%llx", (unsigned long long)(a - g_game_lo)); return; }
    HMODULE m = NULL;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(uintptr_t)a, &m) && m) {
        wchar_t p[MAX_PATH];
        char name[MAX_PATH];
        GetModuleFileNameW(m, p, MAX_PATH);
        const wchar_t *s = wcsrchr(p, L'\\');
        WideCharToMultiByte(CP_UTF8, 0, s ? s + 1 : p, -1, name, sizeof name, NULL, NULL);
        snprintf(out, cap, "%s+0x%llx", name, (unsigned long long)(a - (uint64_t)m));
        return;
    }
    snprintf(out, cap, "0x%llx", (unsigned long long)a);
}

// ---------------------------------------------------------------------------------------------------------------
// ---------------------------------------------------------------------------------------------------------------
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_once(PINIT_ONCE, PVOID, PVOID *) {
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_t0);
    log_open();
    hlog("Guardians engine: Halo 5 on the Guardians engine's own device");
    return TRUE;
}

extern "C" __declspec(dllexport) HRESULT guardians_create_device(const void *params, void **device, void **context, void *) {
    InitOnceExecuteOnce(&g_once, init_once, NULL, NULL);
    game_range();                                 // "game+0x..." in logs (where()) and the game-range checks
    HRESULT hr = gx_create_device(params, device, context);
    hlog("D3D11XCreateDeviceX: hr=0x%08lx device %p context %p", (unsigned long)hr, device ? *device : NULL, context ? *context : NULL);
    return hr;
}
extern "C" __declspec(dllexport) uint64_t guardians_present_array(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                                             uint64_t f, uint64_t g, uint64_t h) {
    InitOnceExecuteOnce(&g_once, init_once, NULL, NULL);
    return gx_present_array(a, b, c, d, e, f, g, h);
}
extern "C" __declspec(dllexport) uint64_t guardians_set_vline(uint64_t a, uint64_t b, uint64_t c, uint64_t, uint64_t, uint64_t, uint64_t,
                                                         uint64_t) {
    InitOnceExecuteOnce(&g_once, init_once, NULL, NULL);
    return gx_set_vline(a, b, c);
}
extern "C" __declspec(dllexport) uint64_t guardians_frame_statistics(uint64_t a, uint64_t b, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                                                uint64_t) {
    InitOnceExecuteOnce(&g_once, init_once, NULL, NULL);
    return gx_frame_statistics(a, b);
}

// draws in the last presented frame (the host's input recordings: menus, videos and play apart)
extern volatile uint64_t g_frame_draws;
extern "C" __declspec(dllexport) uint64_t guardians_frame_draws() { return g_frame_draws; }
// the host's F8 marker (input recordings): the next presented picture beside the recording
extern "C" __declspec(dllexport) void guardians_shot_request(const wchar_t *dir, const char *name) {
    if (dir && name) gx_shot_request(dir, name);
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) dir_init();
    return TRUE;
}
