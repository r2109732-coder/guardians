// Model detail: how far away the game keeps its detailed models (the launcher's MODEL DETAIL).
//
// Each model and each piece of a level has a few versions, and a list of distances where the next simpler one takes over.
// The game compares (distance to the camera) x (a scale) with that list: game+0x5a11f8 for the pieces of a level,
// game+0x64723c for objects. The scale is 1 / the "LOD modifier" of its performance throttles, with one of its own for
// height, both worked out in game+0x97f860 as 1.0 / modifier. That 1.0 is read from a constant; here it is read from a
// number of ours instead: 1 / factor. With 2, every switch (and the distance where a piece is no longer drawn at all) is
// twice as far.
// The clutter strewn over the ground (rocks, plants: "decorators") has distances of its own, very short ones - the rocks of
// mission 1 give way to simpler ones at 3-4, 6-7 and 9-10 units and are gone at 15-18 - and another throttle, which
// game+0x7192f8 reads as their scale. That read goes through a few bytes of ours that divide it by the same number.
#include "host.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

void set_setting(const wchar_t *section, const wchar_t *key, const std::wstring &value);   // host.cpp
static bool test_mode() { wchar_t v[8]; return GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", v, 8) && v[0] == L'1'; }

static float *g_scale;                                   // in the free end of the game's code section; null: not in use
static volatile LONG g_detail = -1;                      // 0 the game's own distances, 1 high, 2 ultra
static const float k_factor[3] = {1.0f, 2.0f, 4.0f};
static const wchar_t *const k_name[3] = {L"original", L"high", L"ultra"};

static void write_factor(float factor) {
    if (!g_scale) return;
    const float v = 1.0f / factor;
    DWORD old;
    if (!VirtualProtect(g_scale, 4, PAGE_EXECUTE_READWRITE, &old)) { hlog("detail: VirtualProtect failed (%lu)", GetLastError()); return; }
    *(volatile float *)g_scale = v;
    VirtualProtect(g_scale, 4, old, &old);
    hlog("detail: models switch to simpler ones at %gx the game's distances", factor);
}
int model_detail() {
    if (g_detail < 0) {
        std::wstring s = setting(L"title-0d174c79", L"model_detail", k_name[1]);
        int v = 1;
        for (int i = 0; i < 3; i++) if (!_wcsicmp(s.c_str(), k_name[i])) v = i;
        InterlockedExchange(&g_detail, v);
    }
    return g_detail;
}
void set_model_detail(int v) {
    v = v < 0 ? 2 : v > 2 ? 0 : v;
    InterlockedExchange(&g_detail, v);
    set_setting(L"title-0d174c79", L"model_detail", k_name[v]);
    write_factor(k_factor[v]);                           // at once: the game works its scale out again every frame
}
// (test runs) GUARDIANS_DETAIL=<factor>[,<seconds>:<factor>..]: that factor, then others from those times on
static DWORD WINAPI detail_plan(void *p) {
    char *s = (char *)p;
    for (char *q = strchr(s, ','); q; q = strchr(q + 1, ',')) {
        double t; float f;
        if (sscanf(q + 1, "%lf:%f", &t, &f) != 2 || !(f > 0)) continue;
        while (now_s() < t) Sleep(5);
        write_factor(f);
    }
    free(s);
    return 0;
}
void model_detail_start(Image *game) {
    static const uint8_t code[8] = {0xc5, 0xfa, 0x10, 0x15, 0x28, 0x98, 0xa5, 0x02};       // vmovss xmm2, [1.0]
    if (!game || (uint64_t)game->base != 0x140000000ull || game->size != 107188224) {
        hlog("detail: not the build of the game the option is for: the game's own distances");
        return;
    }
    uint8_t *at = (uint8_t *)0x14097f938ull, *room = (uint8_t *)0x142a1f840ull;            // (after xbox_input.cpp's stubs)
    float one;
    memcpy(&one, (void *)0x1433d9168ull, 4);
    if (memcmp(at, code, sizeof code) || one != 1.0f || *(uint32_t *)room) {
        hlog("detail: the game's code is not as expected: the game's own distances");
        return;
    }
    g_scale = (float *)room;
    char env[128];
    DWORD n = test_mode() ? GetEnvironmentVariableA("GUARDIANS_DETAIL", env, sizeof env) : 0;
    const bool plan = n && n < sizeof env && atof(env) > 0;
    write_factor(plan ? (float)atof(env) : k_factor[model_detail()]);
    if (*g_scale == 0.0f) { g_scale = nullptr; return; }
    DWORD old;
    if (!VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old)) { hlog("detail: VirtualProtect failed (%lu)", GetLastError()); g_scale = nullptr; return; }
    int32_t rel = (int32_t)(room - (at + 8));
    memcpy(at + 4, &rel, 4);
    VirtualProtect(at, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    // the clutter: vmovss xmm0, [its throttle] -> call: vmovss xmm0, [its throttle]; vdivss xmm0, xmm0, [our number]; ret
    static const uint8_t load[8] = {0xc5, 0xfa, 0x10, 0x05, 0x66, 0x06, 0x65, 0x04};
    uint8_t *use = (uint8_t *)0x1407193baull, *stub = (uint8_t *)0x142a1f850ull, none[17] = {};
    uint8_t code2[17] = {0xc5, 0xfa, 0x10, 0x05, 0, 0, 0, 0, 0xc5, 0xfa, 0x5e, 0x05, 0, 0, 0, 0, 0xc3};
    if (memcmp(use, load, sizeof load) || memcmp(stub, none, sizeof none)) hlog("detail: the clutter's code is not as expected: its own distances");
    else {
        rel = (int32_t)(0x144d69a28ll - (int64_t)(stub + 8)); memcpy(code2 + 4, &rel, 4);
        rel = (int32_t)(room - (stub + 16)); memcpy(code2 + 12, &rel, 4);
        uint8_t call[8] = {0xe8, 0, 0, 0, 0, 0x0f, 0x1f, 0x00};
        rel = (int32_t)(stub - (use + 5)); memcpy(call + 1, &rel, 4);
        DWORD old2;
        if (VirtualProtect(stub, sizeof code2, PAGE_EXECUTE_READWRITE, &old2)) {
            memcpy(stub, code2, sizeof code2);
            VirtualProtect(stub, sizeof code2, old2, &old2);
            FlushInstructionCache(GetCurrentProcess(), stub, sizeof code2);
            if (VirtualProtect(use, 8, PAGE_EXECUTE_READWRITE, &old2)) {
                memcpy(use, call, 8);
                VirtualProtect(use, 8, old2, &old2);
                FlushInstructionCache(GetCurrentProcess(), use, 8);
            }
        }
    }
    if (plan && strchr(env, ',')) {
        HANDLE t = CreateThread(NULL, 0, detail_plan, _strdup(env), 0, NULL);
        if (t) CloseHandle(t);
    }
}
