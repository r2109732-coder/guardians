// game_log.cpp - the game's own release log, in data\logs\guardians-host.log ("game log:" lines). Always on (every
// session's log should answer what went wrong in it); GUARDIANS_GAME_LOG=0 turns it off.
// The shipped game keeps its log calls (file, line, level, category, format, arguments) behind a release-log shim: a
// flag (game+0x52cf040, off) and a sink pointer (game+0x61b2728, which the game points at an ETW-only writer as it
// starts). With this on, the flag is set and the sink is ours: each message is formatted by the game's own formatter
// (game+0x6d98c8: dst, size, format, va_list) after its "%[tag]" prefixes are removed, string arguments checked first
// (these messages were never formatted in the shipped game, so some of their pointers are bad). Per format string: the
// first 16, then powers of two. Only for the build of the game these addresses belong to (its image size is checked).
#include "host.h"
#include <stdio.h>
#include <string.h>

namespace {

const uint64_t BASE = 0x140000000ull;
const size_t GAME_SIZE = 107188224;                  // game_Release.exe's SizeOfImage in the build these addresses fit
typedef int (*game_fmt_t)(char *, size_t, const char *, char *);

bool readable(const void *p, size_t n) {
    // a byte of each page through ReadProcessMemory, which fails instead of faulting (VirtualQuery walks the rest of the
    // region: milliseconds for a pointer into the title's memory, on the game's own thread)
    const char *a = (const char *)p, *end = a + n;
    while (a < end) {
        char c;
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), a, &c, 1, &got) || got != 1) return false;
        a = (const char *)(((uint64_t)a | 0xfff) + 1);
    }
    return true;
}
bool str_readable(const void *p, bool wide) {
    uint64_t a = (uint64_t)p;
    if (a < 0x10000 || !readable(p, wide ? 2 : 1)) return false;
    uint64_t page_end = (a | 0xfff) + 1;
    if (readable((const void *)page_end, 1)) return true;
    if (wide) { for (const wchar_t *w = (const wchar_t *)p; (uint64_t)(w + 1) <= page_end; w++) if (!*w) return true; }
    else { for (const char *c = (const char *)p; (uint64_t)c < page_end; c++) if (!*c) return true; }
    return false;
}
// up to 32 argument slots copied, unreadable strings (and %n targets) replaced: a Windows x64 va_list is a pointer to
// consecutive 8-byte slots, so the copy is a valid va_list for the formatter
int sanitize(const char *f, const char *va, uint64_t *slots) {
    static const char bad[] = "<bad ptr>";
    static const wchar_t wbad[] = L"<bad ptr>";
    static const uint64_t empty_ansi_string[2] = {0, 0};
    static int n_sink;
    int n = 0;
    for (const char *p = f; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        while (*p && strchr("-+ #0", *p)) p++;
        if (*p == '*') { if (n < 32) { slots[n] = ((const uint64_t *)va)[n]; n++; } p++; } else while (*p >= '0' && *p <= '9') p++;
        if (*p == '.') { p++; if (*p == '*') { if (n < 32) { slots[n] = ((const uint64_t *)va)[n]; n++; } p++; } else while (*p >= '0' && *p <= '9') p++; }
        bool wide = false;
        int longs = 0;
        for (;;) {
            if (*p == 'h' || *p == 'z' || *p == 'j' || *p == 't' || *p == 'L') p++;
            else if (*p == 'l') { longs++; p++; }
            else if (*p == 'w') { wide = true; p++; }
            else if (p[0] == 'I' && ((p[1] == '6' && p[2] == '4') || (p[1] == '3' && p[2] == '2'))) p += 3;
            else if (*p == 'I') p++;
            else break;
        }
        if (!*p) break;
        if (n >= 32) return -1;
        uint64_t v = ((const uint64_t *)va)[n];
        char c = *p;
        if (c == 's' || c == 'S' || c == 'Z') {
            bool w = c == 'S' || wide || longs;
            if (c == 'Z') v = (uint64_t)empty_ansi_string;
            else if (!str_readable((const void *)v, w)) v = w ? (uint64_t)wbad : (uint64_t)bad;
        } else if (c == 'n') v = (uint64_t)&n_sink;
        slots[n++] = v;
    }
    return n;
}

const int SLOTS = 8192;
struct { const char *volatile fmt; volatile LONG64 n; } g_seen[SLOTS];

void sink(const char *file, int line, int level, int cat, const char *fmt, char *va) {
    if (!fmt || !str_readable(fmt, false)) return;
    uint32_t s = (uint32_t)(((uintptr_t)fmt >> 3) * 2654435761u) & (SLOTS - 1);
    LONG64 n = 0;
    int k;
    for (k = 0; k < 64; k++) {
        uint32_t j = (s + k) & (SLOTS - 1);
        const char *cur = g_seen[j].fmt;
        if (cur == fmt) { n = InterlockedIncrement64(&g_seen[j].n); break; }
        if (!cur && (!InterlockedCompareExchangePointer((void *volatile *)&g_seen[j].fmt, (void *)fmt, NULL) || g_seen[j].fmt == fmt)) {
            n = InterlockedIncrement64(&g_seen[j].n);
            break;
        }
    }
    if (k == 64 || (n > 16 && (n & (n - 1)))) return;
    char f[1024], msg[1600];
    size_t o = 0;
    for (const char *p = fmt; *p && o < sizeof f - 1;) {
        if (p[0] == '%' && p[1] == '[') { const char *e = strchr(p, ']'); if (e) { p = e + 1; continue; } }
        f[o++] = *p++;
    }
    f[o] = 0;
    uint64_t slots[32];
    msg[0] = 0;
    if (sanitize(f, va, slots) < 0) snprintf(msg, sizeof msg, "(over 32 arguments) %s", f);
    else ((game_fmt_t)(BASE + 0x6d98c8))(msg, sizeof msg, f, (char *)slots);
    msg[sizeof msg - 1] = 0;
    size_t len = strlen(msg);
    while (len && (msg[len - 1] == '\n' || msg[len - 1] == '\r')) msg[--len] = 0;
    const char *fn = file && str_readable(file, false) ? file : "?";
    if (const char *bs = strrchr(fn, '\\')) fn = bs + 1;
    char rep[32] = "";
    if (n > 16) snprintf(rep, sizeof rep, " (x%lld)", (long long)n);
    hlog("game log: L%d/%d %s:%d%s: %s", level, cat, fn, line, rep, msg);
}

// the game points the sink at its own writer as it starts: ours replaces it once it is set (and the flag is kept on)
DWORD WINAPI install(void *) {
    volatile uint64_t *ptr = (volatile uint64_t *)(BASE + 0x61b2728);
    volatile uint8_t *flag = (volatile uint8_t *)(BASE + 0x52cf040);
    for (int i = 0;; i++) {
        uint64_t cur = *ptr;
        if (cur && cur != (uint64_t)sink) {
            *ptr = (uint64_t)sink;
            *flag = 1;
            hlog("game log: on (its sink was game+%llx)", (unsigned long long)(cur - BASE));
        } else if (cur == (uint64_t)sink && !*flag) {
            *flag = 1;
        }
        Sleep(i < 1200 ? 100 : 1000);
    }
    return 0;
}

}   // namespace

void game_log_start(Image *game) {
    wchar_t v[8];
    if ((GetEnvironmentVariableW(L"GUARDIANS_GAME_LOG", v, 8) && v[0] == L'0') || !game) return;
    if ((uint64_t)game->base != BASE || game->size != GAME_SIZE) {
        hlog("game log: not for this build of the game (mapped at %p, %zu bytes)", (void *)game->base, game->size);
        return;
    }
    HANDLE t = CreateThread(NULL, 0, install, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
