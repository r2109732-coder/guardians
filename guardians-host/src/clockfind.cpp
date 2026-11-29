// clockfind.cpp - diagnostic for test runs: find the game's own clock in its memory, so pad recordings can be replayed
// on it. GUARDIANS_FIND_CLOCK=<t1>,<t2>,... (seconds of host time): at t1 every committed readable page of the title's
// range (0x1_0000_0000 up; Windows' own modules and uncached memory left out, and only while 8 GiB of RAM stay free)
// is copied; at t2 the values that rose by 20-300 a second (32-bit), or by about one a second (float / double
// seconds), stay candidates; at every later time the candidates are read again. Each value's rate uses the moments its
// own page was read. At the end each candidate whose rate held steady over the first two intervals is logged with its
// rate in every interval ("clock:" lines; "STOPS" = some later interval near 0, as a game clock does while paused).
#include "host.h"
#include <algorithm>
#include <cmath>
#include <string.h>
#include <stdio.h>

struct Snap { uint64_t base; double t; std::vector<uint32_t> v; };
struct Cand { uint64_t addr; int kind; uint64_t v[12]; double t[12]; };   // kind 0 int32, 1 float, 2 double
static std::vector<double> g_at;

static bool rpm(uint64_t a, void *out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (const void *)a, out, n, &got) && got == n;
}
static void wait_until(double t) {
    while (now_s() < t) Sleep(20);
}
static bool readable(DWORD p) {
    if (p & (PAGE_GUARD | PAGE_NOACCESS | PAGE_WRITECOMBINE | PAGE_NOCACHE)) return false;
    return (p & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
static bool windows_module(const void *a) {
    HMODULE m = NULL;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) && m;
}
static uint64_t ram_free() {
    MEMORYSTATUSEX ms = {sizeof ms};
    GlobalMemoryStatusEx(&ms);
    return ms.ullAvailPhys;
}
static double as_num(int kind, uint64_t v) {
    if (kind == 0) return (double)(uint32_t)v;
    if (kind == 1) { float f; uint32_t u = (uint32_t)v; memcpy(&f, &u, 4); return f; }
    double d; memcpy(&d, &v, 8); return d;
}
static DWORD WINAPI clock_thread(void *) {
    size_t n = g_at.size();
    if (n < 3 || n > 12) { hlog("clock: GUARDIANS_FIND_CLOCK needs 3-12 times"); return 0; }
    wait_until(g_at[0]);
    // 1: the copy
    std::vector<Snap> snaps;
    uint64_t total = 0, left_out = 0, by_type[3] = {};
    double t0 = now_s();
    for (uint64_t a = 0x100000000ull; a < 0x7ff000000000ull;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)a, &mi, sizeof mi)) break;
        uint64_t end = (uint64_t)mi.BaseAddress + mi.RegionSize;
        if (mi.State == MEM_COMMIT && readable(mi.Protect) && !(mi.Type == MEM_IMAGE && windows_module(mi.BaseAddress))) {
            if (ram_free() < (8ull << 30) + mi.RegionSize) left_out += mi.RegionSize;
            else {
                Snap s;
                s.base = (uint64_t)mi.BaseAddress;
                s.t = now_s();
                s.v.resize(mi.RegionSize / 4);
                if (rpm(s.base, s.v.data(), mi.RegionSize)) {
                    total += mi.RegionSize;
                    by_type[mi.Type == MEM_PRIVATE ? 0 : mi.Type == MEM_MAPPED ? 1 : 2] += mi.RegionSize;
                    snaps.push_back(std::move(s));
                }
            }
        }
        if (end <= a) break;
        a = end;
    }
    hlog("clock: copy 1 at %.1f s: %zu regions, %.0f MiB (private %.0f, mapped %.0f, image %.0f; %.0f MiB left out for RAM), took %.1f s", t0,
         snaps.size(), total / 1048576.0, by_type[0] / 1048576.0, by_type[1] / 1048576.0, by_type[2] / 1048576.0, left_out / 1048576.0, now_s() - t0);
    // 2: the candidates
    wait_until(g_at[1]);
    double dt = g_at[1] - g_at[0];
    std::vector<Cand> cands;
    std::vector<uint32_t> buf;
    t0 = now_s();
    for (Snap &s : snaps) {
        buf.resize(s.v.size());
        double t = now_s();
        if (!rpm(s.base, buf.data(), buf.size() * 4)) continue;
        double span = t - s.t;
        for (size_t i = 0; i < buf.size() && cands.size() < 4000000; i++) {
            uint32_t o = s.v[i], w = buf[i];
            if (o == w) continue;
            uint32_t d = w - o;
            int kind = -1;
            if (d >= 20 * span && d <= 300 * span) kind = 0;
            else {
                float fo, fw;
                memcpy(&fo, &o, 4); memcpy(&fw, &w, 4);
                if (std::isfinite(fo) && std::isfinite(fw) && fo >= 0 && fw - fo >= 0.8 * span && fw - fo <= 1.25 * span) kind = 1;
            }
            if (kind >= 0) {
                Cand c = {};
                c.addr = s.base + i * 4; c.kind = kind;
                c.v[0] = o; c.v[1] = w; c.t[0] = s.t; c.t[1] = t;
                cands.push_back(c);
            }
            if ((i & 1) == 0 && i + 1 < buf.size()) {      // doubles (seconds), 8-byte aligned
                uint64_t a8 = s.base + i * 4;
                if (a8 & 7) continue;
                uint64_t ov = (uint64_t)s.v[i] | (uint64_t)s.v[i + 1] << 32, wv = (uint64_t)buf[i] | (uint64_t)buf[i + 1] << 32;
                double od, wd;
                memcpy(&od, &ov, 8); memcpy(&wd, &wv, 8);
                if (std::isfinite(od) && std::isfinite(wd) && od >= 0 && wd - od >= 0.8 * span && wd - od <= 1.25 * span) {
                    Cand c = {};
                    c.addr = a8; c.kind = 2;
                    c.v[0] = ov; c.v[1] = wv; c.t[0] = s.t; c.t[1] = t;
                    cands.push_back(c);
                }
            }
        }
        std::vector<uint32_t>().swap(s.v);
    }
    std::vector<Snap>().swap(snaps);
    hlog("clock: copy 2 at %.1f s: %zu candidates (took %.1f s; dt %.1f)", t0, cands.size(), now_s() - t0, dt);
    // 3..: the candidates again (a page at a time)
    for (size_t k = 2; k < n; k++) {
        wait_until(g_at[k]);
        t0 = now_s();
        uint64_t page = ~0ull;
        uint8_t pg[4096 + 8];
        bool ok = false;
        for (Cand &c : cands) {
            uint64_t p = c.addr & ~4095ull;
            if (p != page) { page = p; ok = rpm(p, pg, 4096); }
            uint64_t v = c.v[k - 1];
            size_t off = c.addr & 4095;
            if (ok) {
                if (c.kind == 2) { if (off <= 4088) memcpy(&v, pg + off, 8); }
                else { uint32_t u; memcpy(&u, pg + off, 4); v = u; }
            }
            c.v[k] = v;
            c.t[k] = now_s();
        }
        hlog("clock: read %zu at %.1f s (took %.2f s)", k + 1, t0, now_s() - t0);
    }
    // the steady ones
    int shown = 0, stopping = 0;
    static const char *kinds[] = {"int", "float", "double"};
    for (Cand &c : cands) {
        double r[12];
        bool fine = true;
        for (size_t k = 1; k < n; k++) {
            double span = c.t[k] - c.t[k - 1];
            double a = as_num(c.kind, c.v[k - 1]), b = as_num(c.kind, c.v[k]);
            if (!std::isfinite(a) || !std::isfinite(b) || span <= 0) { fine = false; break; }
            r[k] = c.kind == 0 ? (double)(uint32_t)((uint32_t)c.v[k] - (uint32_t)c.v[k - 1]) / span : (b - a) / span;
            if (c.kind == 0 && r[k] > 1e6) r[k] = -1;      // it went down
        }
        if (!fine) continue;
        bool lo = c.kind == 0 ? r[1] >= 20 && r[1] <= 300 : r[1] >= 0.8 && r[1] <= 1.25;
        if (!lo || fabs(r[2] - r[1]) > 0.02 * r[1]) continue;
        bool stops = false;
        for (size_t k = 3; k < n; k++) if (fabs(r[k]) < 0.05 * r[1]) stops = true;
        if (stops) stopping++;
        if (!stops && shown >= 300) continue;
        char line[512];
        int m = snprintf(line, sizeof line, "clock: %s%llx %s rates", stops ? "STOPS " : "", (unsigned long long)c.addr, kinds[c.kind]);
        for (size_t k = 1; k < n && m < 440; k++) m += snprintf(line + m, sizeof line - m, " %.3f", r[k]);
        m += snprintf(line + m, sizeof line - m, " (value %.9g)", as_num(c.kind, c.v[n - 1]));
        Image *im = find_image(c.addr);
        if (im) snprintf(line + m, sizeof line - m, " %s+0x%llx", im->name.c_str(), (unsigned long long)(c.addr - (uint64_t)im->base));
        hlog("%s", line);
        shown++;
    }
    hlog("clock: done (%d lines, %d that stop)", shown, stopping);
    return 0;
}
void clockfind_start() {
    wchar_t v[256];
    if (!GetEnvironmentVariableW(L"GUARDIANS_FIND_CLOCK", v, 256)) return;
    std::string t = narrow(v);
    for (char *p = strtok(&t[0], ","); p; p = strtok(NULL, ",")) g_at.push_back(atof(p));
    hlog("clock: looking for the game's clock at %zu times", g_at.size());
    HANDLE h = CreateThread(NULL, 0, clock_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
