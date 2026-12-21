// The Guardians engine: what engine.cpp (log, settings, the d3d11_x exports) shares with the device (gx.cpp).
#pragma once
#include <windows.h>
#include <stdint.h>

extern wchar_t g_dir[MAX_PATH];          // Guardians.exe's folder, with a trailing backslash
extern uint64_t g_game_lo, g_game_hi;    // the game image (game_Release.exe, mapped at 0x140000000)
double now_s();                          // seconds since the engine started
void hlog(const char *fmt, ...);         // data\logs\guardians-engine.log
bool env_get(const char *key, char *out, size_t cap);   // environment, else data\guardians-engine-env.txt
void game_range();
bool is_code(const void *p);
bool readable(const void *p, size_t n);
void where(uint64_t a, char *out, size_t cap);         // "game+0x..." / "module+0x..." / absolute

// gx.cpp: our own D3D11.X device
HRESULT gx_create_device(const void *params, void **device, void **context);
uint64_t gx_present_array(uint64_t sync, uint64_t threshold, uint64_t flags, uint64_t planes, uint64_t swapchains,
                          uint64_t params, uint64_t a7, uint64_t a8);
uint64_t gx_frame_statistics(uint64_t count, uint64_t stats);
uint64_t gx_set_vline(uint64_t a, uint64_t b, uint64_t c);
void gx_shot_request(const wchar_t *dir, const char *name);   // the next presented picture as <dir>\000-<name>-*.png
int gx_memory_leaving(uint64_t base, uint64_t size);           // the game frees [base, base + size): our heaps over it go
