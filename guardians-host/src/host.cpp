// guardians-host: our own Guardians.exe (see host.h). Startup: log, settings (the game folder), the game images (our
// loader), their DLL entry points, then the game's own entry point on this thread.
#include "host.h"
#include <algorithm>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <mutex>

std::wstring g_dir, g_game, g_exe, g_sys;
static HANDLE g_log = INVALID_HANDLE_VALUE;
static LARGE_INTEGER g_t0, g_freq;
static std::mutex g_log_lock;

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
    DWORD w;
    if (g_log != INVALID_HANDLE_VALUE) WriteFile(g_log, line, (DWORD)n, &w, NULL);
}
std::string narrow(const std::wstring &w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
    return s;
}
std::wstring widen(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// "module+0x..." for an address: a game image of ours, a loaded module, or the absolute value
static std::string where(uint64_t a) {
    char b[300];
    if (Image *im = find_image(a)) { snprintf(b, sizeof b, "%s+0x%llx", im->name.c_str(), (unsigned long long)(a - (uint64_t)im->base)); return b; }
    HMODULE m = NULL;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)(uintptr_t)a, &m) && m) {
        wchar_t p[MAX_PATH];
        GetModuleFileNameW(m, p, MAX_PATH);
        const wchar_t *s = wcsrchr(p, L'\\');
        snprintf(b, sizeof b, "%s+0x%llx", narrow(s ? s + 1 : p).c_str(), (unsigned long long)(a - (uint64_t)m));
        return b;
    }
    snprintf(b, sizeof b, "0x%llx", (unsigned long long)a);
    return b;
}
static void crash_filter_log(EXCEPTION_POINTERS *e) {
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    const CONTEXT *c = e->ContextRecord;
    hlog("CRASH: exception 0x%08lx at %s (flags %lx, %lu parameters: %llx %llx)", (unsigned long)r->ExceptionCode,
         where((uint64_t)r->ExceptionAddress).c_str(), (unsigned long)r->ExceptionFlags, (unsigned long)r->NumberParameters,
         (unsigned long long)(r->NumberParameters > 0 ? r->ExceptionInformation[0] : 0),
         (unsigned long long)(r->NumberParameters > 1 ? r->ExceptionInformation[1] : 0));
    hlog("CRASH: rax %llx rbx %llx rcx %llx rdx %llx rsi %llx rdi %llx rsp %llx rbp %llx r8 %llx r9 %llx", c->Rax, c->Rbx, c->Rcx,
         c->Rdx, c->Rsi, c->Rdi, c->Rsp, c->Rbp, c->R8, c->R9);
    const uint64_t *sp = (const uint64_t *)c->Rsp;
    std::string chain;
    for (int i = 0, found = 0; i < 2048 && found < 16; i++) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
        uint64_t v = sp[i];
        if (find_image(v)) { chain += " " + where(v); found++; }
    }
    hlog("CRASH: game return addresses on the stack:%s", chain.c_str());
    // the real call chain: unwound frame by frame (the game's function tables are registered)
    CONTEXT ctx = *c;
    std::string calls;
    for (int i = 0; i < 24 && ctx.Rip; i++) {
        calls += " " + where(ctx.Rip);
        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, NULL);
        if (!fn) {                                   // a leaf: the return address is at rsp
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery((void *)ctx.Rsp, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
            ctx.Rip = *(DWORD64 *)ctx.Rsp;
            ctx.Rsp += 8;
            continue;
        }
        void *handler_data = NULL;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx, &handler_data, &establisher, NULL);
    }
    hlog("CRASH: call chain:%s", calls.c_str());
}
// a crash dump for bug reports: data\logs\crash-<date>.dmp (threads, stacks, the memory they point at; the newest 5 kept)
static void write_dump(EXCEPTION_POINTERS *e) {
    typedef BOOL (WINAPI *mdwd_t)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);
    HMODULE dh = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    mdwd_t mdwd = dh ? (mdwd_t)(void *)GetProcAddress(dh, "MiniDumpWriteDump") : NULL;
    if (!mdwd) return;
    std::vector<std::wstring> old;                 // the oldest go first (names sort by date)
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW((g_dir + L"data\\logs\\crash-*.dmp").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do old.push_back(fd.cFileName); while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    std::sort(old.begin(), old.end());
    for (size_t i = 0; i + 4 < old.size(); i++) DeleteFileW((g_dir + L"data\\logs\\" + old[i]).c_str());
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[64];
    swprintf(name, 64, L"crash-%04u%02u%02u-%02u%02u%02u.dmp", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring path = g_dir + L"data\\logs\\" + name;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    struct { DWORD tid; EXCEPTION_POINTERS *e; BOOL client; } info = {GetCurrentThreadId(), e, FALSE};
    // MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithHandleData
    BOOL ok = mdwd(GetCurrentProcess(), GetCurrentProcessId(), f, 0x40 | 0x1000 | 0x20 | 0x4, &info, NULL, NULL);
    CloseHandle(f);
    hlog("CRASH: dump %s %s", narrow(name).c_str(), ok ? "written" : "FAILED");
}
static LPTOP_LEVEL_EXCEPTION_FILTER g_game_filter;      // the game's own (its CRT sets one); called after ours
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *e) {
    static volatile LONG once;
    if (InterlockedIncrement(&once) == 1) {
        crash_filter_log(e);
        input_rec_flush();
        write_dump(e);
        hlog("session ended: crash");
        if (g_game_filter) g_game_filter(e);      // its crash report (logged and dumped already if it fails)
    }
    TerminateProcess(GetCurrentProcess(), 0xdead);
    return EXCEPTION_EXECUTE_HANDLER;
}
// kernelx SetUnhandledExceptionFilter for the game: ours stays in front, the game's runs after it
LPTOP_LEVEL_EXCEPTION_FILTER WINAPI game_set_unhandled_filter(LPTOP_LEVEL_EXCEPTION_FILTER f) {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = g_game_filter;
    g_game_filter = f;
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 3) hlog("crash: the game's unhandled-exception filter %p is called after ours", (void *)f);
    return prev;
}

// first chance: the first access violations / illegal instructions are logged with where they happened (the game's CRT
// puts its own unhandled-exception filter over ours); then the search goes on as usual
// a C++ exception's type (MSVC: ExceptionInformation = magic, object, ThrowInfo RVA, image base): its first catchable
// type's decorated name (".?AVException@Platform@@" ...)
static std::string cxx_type(const EXCEPTION_RECORD *r) {
    if (r->NumberParameters < 4) return "?";
    uint64_t base = r->ExceptionInformation[3];
    const uint32_t *ti = (const uint32_t *)r->ExceptionInformation[2];
    auto ok = [](const void *p, size_t n) {
        MEMORY_BASIC_INFORMATION mbi;
        if ((uint64_t)p < 0x10000 || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        return (uint64_t)p + n <= (uint64_t)mbi.BaseAddress + mbi.RegionSize;
    };
    if (!base) return "? (no image base)";
    if (!ok(ti, 16)) return "?";
    const int32_t *cta = (const int32_t *)(base + ti[3]);               // CatchableTypeArray
    if (!ok(cta, 8) || cta[0] < 1) return "?";
    const uint32_t *ct = (const uint32_t *)(base + (uint32_t)cta[1]);   // CatchableType: properties, type descriptor RVA
    if (!ok(ct, 8)) return "?";
    const char *name = (const char *)(base + ct[1] + 16);              // TypeDescriptor: vftable, spare, name
    if (!ok(name, 1)) return "?";
    return std::string(name, strnlen(name, 120));
}
static LONG CALLBACK first_chance(EXCEPTION_POINTERS *e) {
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    DWORD code = r->ExceptionCode;
    if (code == 0x406d1388 || code == DBG_PRINTEXCEPTION_C || code == 0x4001000a) return EXCEPTION_CONTINUE_SEARCH;   // thread names, debug text
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (code == 0xc0000374 && r->NumberParameters >= 1) {     // heap corruption: Windows' failure record (heap, block, stack)
        const uint8_t *fi = (const uint8_t *)r->ExceptionInformation[0];
        MEMORY_BASIC_INFORMATION mbi;
        if (fi && VirtualQuery(fi, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
            std::string st;
            for (int i = 0; i < 32; i++) {
                uint64_t a = *(const uint64_t *)(fi + 0x68 + 8 * i);
                if (!a) break;
                st += " " + where(a);
            }
            hlog("heap corruption: type %lu, heap %llx, block %llx, params %llx %llx %llx, previous %llx, next %llx; stack:%s",
                 (unsigned long)*(const uint32_t *)(fi + 8), (unsigned long long)*(const uint64_t *)(fi + 0x10), (unsigned long long)*(const uint64_t *)(fi + 0x18),
                 (unsigned long long)*(const uint64_t *)(fi + 0x20), (unsigned long long)*(const uint64_t *)(fi + 0x28), (unsigned long long)*(const uint64_t *)(fi + 0x30),
                 (unsigned long long)*(const uint64_t *)(fi + 0x38), (unsigned long long)*(const uint64_t *)(fi + 0x40), st.c_str());
            // the bytes around the damaged block and the one before it (hex + text), to see whose they are
            for (int w = 0; w < 2; w++) {
                const uint8_t *b = (const uint8_t *)*(const uint64_t *)(fi + (w ? 0x38 : 0x18));
                if (!b) continue;
                for (int row = -2; row < 10; row++) {
                    const uint8_t *q = b + 16 * row;
                    if (!VirtualQuery(q, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) continue;
                    char hex[64], txt[20];
                    int n = 0;
                    for (int i = 0; i < 16; i++) { n += snprintf(hex + n, sizeof hex - n, "%02x", q[i]); txt[i] = q[i] >= 32 && q[i] < 127 ? (char)q[i] : '.'; }
                    txt[16] = 0;
                    hlog("heap corruption: %s %+4d: %s %s", w ? "previous" : "block   ", 16 * row, hex, txt);
                }
            }
        }
    }
    std::string chain;
    if (k <= 60) {
        const uint64_t *sp = (const uint64_t *)e->ContextRecord->Rsp;
        for (int i = 0, found = 0; i < 4096 && found < 8; i++) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
            if (find_image(sp[i])) { chain += " " + where(sp[i]); found++; }
        }
        if (code != 0xe06d7363) {      // also frames in any module (code pages only): our host, Windows
            chain += " | all:";
            for (int i = 0, found = 0; i < 2048 && found < 14; i++) {
                MEMORY_BASIC_INFORMATION mbi;
                if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
                MEMORY_BASIC_INFORMATION c;
                if (sp[i] < 0x10000 || !VirtualQuery((void *)sp[i], &c, sizeof c) || c.State != MEM_COMMIT || c.Type != MEM_IMAGE) continue;
                if (!(c.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) continue;
                chain += " " + where(sp[i]);
                found++;
            }
        }
    }
    if (code == 0xe06d7363) {
        if (k <= 60) hlog("exception: C++ %s thrown at %s; game frames:%s", cxx_type(r).c_str(), where((uint64_t)r->ExceptionAddress).c_str(), chain.c_str());
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_PRIV_INSTRUCTION &&
        code != STATUS_STACK_BUFFER_OVERRUN && code != EXCEPTION_STACK_OVERFLOW) {
        if (k <= 60) {
            std::string params;
            for (DWORD i = 0; i < r->NumberParameters && i < 8; i++) {
                char b[24];
                snprintf(b, sizeof b, " %llx", (unsigned long long)r->ExceptionInformation[i]);
                params += b;
            }
            hlog("exception: 0x%08lx at %s (parameters:%s); game frames:%s", (unsigned long)code, where((uint64_t)r->ExceptionAddress).c_str(),
                 params.c_str(), chain.c_str());
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    static volatile LONG faults;
    if (InterlockedIncrement(&faults) <= 24) crash_filter_log(e);
    return EXCEPTION_CONTINUE_SEARCH;
}

// settings: data\guardians.ini (UTF-16), read once (and again after each change). Locked: the in-game menu writes them
// while the game's threads read them.
static std::vector<std::pair<std::wstring, std::wstring>> g_ini;    // ("section/key" lower case, value)
static std::recursive_mutex g_ini_lock;
void reread_settings();
static void read_ini() {
    std::wstring ini = g_dir + L"data\\guardians.ini";
    HANDLE f = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    std::vector<uint8_t> b(GetFileSize(f, NULL));
    DWORD got = 0;
    ReadFile(f, b.data(), (DWORD)b.size(), &got, NULL);
    CloseHandle(f);
    std::wstring t;
    if (got >= 2 && b[0] == 0xff && b[1] == 0xfe) t.assign((const wchar_t *)(b.data() + 2), (got - 2) / 2);
    else t = widen(std::string(b.begin(), b.begin() + got));
    std::wstring section;
    size_t p = 0;
    while (p < t.size()) {
        size_t e = t.find(L'\n', p);
        std::wstring line = t.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
        p = e == std::wstring::npos ? t.size() : e + 1;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
        if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
        if (line[0] == L'[') { section = line.substr(1, line.find(L']') - 1); _wcslwr(&section[0]); continue; }
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = section + L"/" + line.substr(0, eq);
        _wcslwr(&key[0]);
        g_ini.push_back({key, line.substr(eq + 1)});
    }
}
std::wstring setting(const wchar_t *section, const wchar_t *key, const wchar_t *def) {
    std::wstring k = std::wstring(section) + L"/" + key;
    _wcslwr(&k[0]);
    std::lock_guard<std::recursive_mutex> g(g_ini_lock);
    for (auto &kv : g_ini) if (kv.first == k) return kv.second;
    return def;
}
// writing a setting: the file's own lines are kept (comments, order, unknown keys); the key is replaced in its
// section, or added at the section's end (a new section at the file's end). UTF-16 LE with a BOM, as it was.
static std::wstring ini_text() {
    std::wstring ini = g_dir + L"data\\guardians.ini";
    HANDLE f = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return L"";
    std::vector<uint8_t> b(GetFileSize(f, NULL));
    DWORD got = 0;
    ReadFile(f, b.data(), (DWORD)b.size(), &got, NULL);
    CloseHandle(f);
    if (got >= 2 && b[0] == 0xff && b[1] == 0xfe) return std::wstring((const wchar_t *)(b.data() + 2), (got - 2) / 2);
    return widen(std::string(b.begin(), b.begin() + got));
}
void set_setting(const wchar_t *section, const wchar_t *key, const std::wstring &value) {
    std::lock_guard<std::recursive_mutex> g(g_ini_lock);
    std::wstring t = ini_text();
    std::vector<std::wstring> lines;
    for (size_t p = 0; p < t.size();) {
        size_t e = t.find(L'\n', p);
        std::wstring line = t.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
        p = e == std::wstring::npos ? t.size() : e + 1;
        while (!line.empty() && line.back() == L'\r') line.pop_back();
        lines.push_back(line);
    }
    while (!lines.empty() && lines.back().empty()) lines.pop_back();
    std::wstring want = std::wstring(L"[") + section + L"]";
    int sec = -1, end = -1;
    bool done = false;
    for (size_t i = 0; i < lines.size() && !done; i++) {
        const std::wstring &l = lines[i];
        if (!l.empty() && l[0] == L'[') {
            if (sec >= 0 && end < 0) end = (int)i;
            if (!_wcsicmp(l.substr(0, l.find(L']') + 1).c_str(), want.c_str())) { sec = (int)i; end = -1; }
            continue;
        }
        size_t eq = l.find(L'=');
        if (sec >= 0 && end < 0 && eq != std::wstring::npos && !_wcsicmp(l.substr(0, eq).c_str(), key)) {
            lines[i] = std::wstring(key) + L"=" + value;
            done = true;
        }
    }
    if (!done) {
        if (sec < 0) {
            if (!lines.empty()) lines.push_back(L"");
            lines.push_back(want);
            lines.push_back(std::wstring(key) + L"=" + value);
        } else {
            int at = end < 0 ? (int)lines.size() : end;
            while (at > sec + 1 && lines[at - 1].empty()) at--;
            lines.insert(lines.begin() + at, std::wstring(key) + L"=" + value);
        }
    }
    std::wstring out;
    for (auto &l : lines) out += l + L"\r\n";
    std::wstring ini = g_dir + L"data\\guardians.ini";
    HANDLE f = CreateFileW(ini.c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { hlog("settings: data\\guardians.ini could not be written (error %lu)", GetLastError()); return; }
    DWORD w;
    WriteFile(f, "\xff\xfe", 2, &w, NULL);
    WriteFile(f, out.data(), (DWORD)(out.size() * 2), &w, NULL);
    CloseHandle(f);
    hlog("settings: [%s] %s=%s", narrow(section).c_str(), narrow(key).c_str(), narrow(value).c_str());
    reread_settings();
}
void reread_settings() {
    std::lock_guard<std::recursive_mutex> g(g_ini_lock);
    g_ini.clear();
    read_ini();
}
// ---- the game's files: its exe as the player chose it, and the system files near it (host.h)
static bool file_exists(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::wstring with_slash(std::wstring d) {
    if (!d.empty() && d.back() != L'\\' && d.back() != L'/') d += L'\\';
    return d;
}
// the shallowest folder at or below base that holds the file `name`: breadth first, at most `depth` levels down and
// at most 4000 folders listed, so a game kept at the top of a drive stays quick
static std::wstring find_below(const std::wstring &base, const wchar_t *name, int depth) {
    std::vector<std::wstring> level{with_slash(base)}, next;
    int listed = 0;
    for (int d = 0; d <= depth && !level.empty(); d++) {
        for (const std::wstring &dir : level) {
            if (file_exists(dir + name)) return dir;
            if (d == depth || listed >= 4000) continue;
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileExW((dir + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, NULL,
                                        FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                if (++listed > 4000) break;
                next.push_back(dir + fd.cFileName + L"\\");
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        level.swap(next);
        next.clear();
    }
    return std::wstring();
}
std::wstring game_exe_setting() {
    std::wstring e = setting(L"title-0d174c79", L"exe", L"");
    if (!e.empty()) return file_exists(e) ? e : std::wstring();
    std::wstring f = with_slash(setting(L"title-0d174c79", L"folder", L""));   // the older setting
    if (f.empty()) return std::wstring();
    for (const wchar_t *p : {L"Mount\\game_Release.exe", L"game_Release.exe"})
        if (file_exists(f + p)) return f + p;
    return std::wstring();
}
std::wstring find_system_files(const std::wstring &pkg_in) {
    static std::mutex lock;                      // the launcher's thread and the main thread (one after the other)
    static std::wstring last_pkg, last_sys;
    std::lock_guard<std::mutex> g(lock);
    std::wstring pkg = with_slash(pkg_in);
    if (pkg.empty()) return std::wstring();
    if (!_wcsicmp(pkg.c_str(), last_pkg.c_str()) && !last_sys.empty() && file_exists(last_sys + L"xg_x.dll")) return last_sys;
    last_pkg = pkg;
    size_t up = pkg.size() > 3 ? pkg.find_last_of(L'\\', pkg.size() - 2) : std::wstring::npos;
    std::wstring parent = up == std::wstring::npos ? pkg : pkg.substr(0, up + 1);    // a drive root: itself
    const wchar_t *emb = L"EmbeddedXvd\\Windows\\System32\\";
    if (file_exists(parent + emb + L"xg_x.dll")) last_sys = parent + emb;
    else if (file_exists(pkg + emb + L"xg_x.dll")) last_sys = pkg + emb;
    else if (file_exists(pkg + L"xg_x.dll")) last_sys = pkg;
    else last_sys = find_below(parent, L"xg_x.dll", 3);
    return last_sys;
}

// the game: its exe (game_exe_setting), the package folder it is in and the system files next to it
static bool read_game() {
    reread_settings();
    std::wstring exe = game_exe_setting();
    if (exe.empty()) return false;
    size_t s = exe.find_last_of(L"\\/");
    g_game = exe.substr(0, s + 1);
    g_exe = exe.substr(s + 1);
    g_sys = find_system_files(g_game);
    // the engine loads xg_x.dll itself: it gets the path found here, unless one is set already (GUARDIANS_XG)
    if (!g_sys.empty() && !GetEnvironmentVariableW(L"GUARDIANS_XG", NULL, 0))
        SetEnvironmentVariableW(L"GUARDIANS_XG", (g_sys + L"xg_x.dll").c_str());
    return true;
}
// GUARDIANS_STACKS_AT=<seconds> (diagnostic): once, the call stack of every thread (suspended for the moment)
static void stacks_once();
static DWORD WINAPI stacks_thread(void *p) {
    Sleep((DWORD)(uintptr_t)p * 1000);
    wchar_t v[8];
    int n = GetEnvironmentVariableW(L"GUARDIANS_STACKS_N", v, 8) ? _wtoi(v) : 1;
    int ms = GetEnvironmentVariableW(L"GUARDIANS_STACKS_MS", v, 8) ? _wtoi(v) : 700;   // between samples
    if (ms < 1) ms = 700;
    for (int i = 0; i < n; i++) { stacks_once(); if (i + 1 < n) Sleep((DWORD)ms); }
    return 0;
}
static void stacks_once() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = {sizeof te};
    int n = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) == (DWORD)-1) { CloseHandle(th); continue; }
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_FULL;
        std::string calls;
        bool game = false;
        if (GetThreadContext(th, &c)) {
            for (int i = 0; i < 28 && c.Rip; i++) {
                if (find_image(c.Rip)) game = true;
                calls += " " + where(c.Rip);
                DWORD64 base = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &base, NULL);
                if (!fn) {
                    MEMORY_BASIC_INFORMATION mbi;
                    if (!VirtualQuery((void *)c.Rsp, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
                    c.Rip = *(DWORD64 *)c.Rsp; c.Rsp += 8;
                    continue;
                }
                void *hd = NULL; DWORD64 est = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &hd, &est, NULL);
            }
        }
        ResumeThread(th);
        CloseHandle(th);
        static int all = -1;
        if (all < 0) { wchar_t v2[8]; all = GetEnvironmentVariableW(L"GUARDIANS_STACKS_ALL", v2, 8) && v2[0] == L'1'; }
        if (game || all) { hlog("stacks: thread %lu:%s", te.th32ThreadID, calls.c_str()); n++; }
    }
    CloseHandle(snap);
    hlog("stacks: %d threads with game code", n);
}

// GUARDIANS_AUDIO_PROBE=1 (diagnostic): the game's audio-device sequence, done by us on a thread of ours
#include <mmdeviceapi.h>
#include <audioclient.h>
static DWORD WINAPI audio_probe(void *) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *e = NULL;
    HRESULT h1 = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&e);
    IMMDevice *d = NULL;
    HRESULT h2 = e ? e->GetDefaultAudioEndpoint(eRender, eConsole, &d) : E_FAIL;
    IAudioClient *c = NULL;
    HRESULT h3 = d ? d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&c) : E_FAIL;
    hlog("audio probe: CoInitializeEx 0x%08lx, enumerator 0x%08lx, default endpoint 0x%08lx, Activate 0x%08lx", (unsigned long)hr, (unsigned long)h1,
         (unsigned long)h2, (unsigned long)h3);
    if (c) { c->Release(); c = NULL; }
    // the game's way: every render endpoint in any state (0x1f), the one whose id is the default's
    LPWSTR def_id = NULL;
    if (d) d->GetId(&def_id);
    IMMDeviceCollection *col = NULL;
    HRESULT h4 = e ? e->EnumAudioEndpoints(eRender, 0x1f, &col) : E_FAIL;
    UINT n = 0;
    if (col) col->GetCount(&n);
    IMMDevice *found = NULL;
    for (UINT i = 0; i < n; i++) {
        IMMDevice *x = NULL;
        col->Item(i, &x);
        LPWSTR id = NULL;
        DWORD state = 0;
        if (x) { x->GetId(&id); x->GetState(&state); }
        hlog("audio probe: endpoint %u: state %#lx, %s", i, state, id && def_id && !wcscmp(id, def_id) ? "the default" : "");
        if (x && id && def_id && !wcscmp(id, def_id) && !found) { found = x; x = NULL; }
        if (id) CoTaskMemFree(id);
        if (x) x->Release();
    }
    if (col) col->Release();
    if (e) { e->Release(); e = NULL; }
    HRESULT h5 = found ? found->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&c) : E_FAIL;
    hlog("audio probe: EnumAudioEndpoints 0x%08lx (%u), the default found %d, its Activate after the enumerator went 0x%08lx", (unsigned long)h4, n, found != NULL,
         (unsigned long)h5);
    if (c) c->Release();
    if (found) found->Release();
    if (def_id) CoTaskMemFree(def_id);
    if (d) d->Release();
    if (e) e->Release();
    return 0;
}

// RtlPcToFileHeader for the game's images: Windows knows only the modules it loaded, and the C++ runtime
// (_CxxThrowException) asks it for the image base of every throw - without it the game's own exceptions carry no
// base, their type information cannot be read and no catch block matches them. The C++ runtimes' import tables get
// this one, which knows our images and asks Windows for the rest.
typedef PVOID (NTAPI *pc_to_header_t)(PVOID, PVOID *);
static pc_to_header_t g_real_pc_to_header;
static PVOID NTAPI our_pc_to_header(PVOID pc, PVOID *base) {
    if (Image *im = find_image((uint64_t)pc)) { if (base) *base = im->base; return im->base; }
    return g_real_pc_to_header(pc, base);
}
static int patch_iat(HMODULE m, const char *fn, void *to) {
    if (!m) return 0;
    uint8_t *b = (uint8_t *)m;
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    const IMAGE_DATA_DIRECTORY &d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!d.VirtualAddress) return 0;
    int n = 0;
    for (IMAGE_IMPORT_DESCRIPTOR *id = (IMAGE_IMPORT_DESCRIPTOR *)(b + d.VirtualAddress); id->Name; id++) {
        IMAGE_THUNK_DATA64 *names = (IMAGE_THUNK_DATA64 *)(b + (id->OriginalFirstThunk ? id->OriginalFirstThunk : id->FirstThunk));
        IMAGE_THUNK_DATA64 *iat = (IMAGE_THUNK_DATA64 *)(b + id->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const char *name = (const char *)((IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData))->Name;
            if (strcmp(name, fn)) continue;
            DWORD old;
            VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &old);
            iat->u1.Function = (ULONGLONG)to;
            VirtualProtect(&iat->u1.Function, 8, old, &old);
            n++;
        }
    }
    return n;
}
void audio_mute_start();                                // audio_out.cpp
bool launcher_run();                                    // launcher.cpp
static void cxx_runtimes_know_our_images() {
    g_real_pc_to_header = (pc_to_header_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlPcToFileHeader");
    const wchar_t *mods[] = {L"vcruntime140.dll", L"vcruntime140_1.dll", L"vccorlib140.dll", L"msvcp140.dll", L"concrt140.dll", L"ucrtbase.dll",
                             L"vccorlib110.dll", L"msvcr110.dll", L"msvcp110.dll"};
    std::string done;
    for (const wchar_t *m : mods) {
        int n = patch_iat(GetModuleHandleW(m), "RtlPcToFileHeader", (void *)our_pc_to_header);
        if (n) done += " " + narrow(m);
    }
    hlog("C++ runtimes that now know the game's images (RtlPcToFileHeader):%s", done.empty() ? " none" : done.c_str());
}

// data\guardians-engine-env.txt (KEY=VALUE lines, # comments): switches for a session started from Steam or a shortcut,
// where no environment can be set. The engine reads that file itself; the host's own switches (GUARDIANS_GAME_LOG, ...)
// come from it too: each one not already in the environment is put there, for the host and the engine.
static void load_env_file() {
    FILE *f = _wfopen((g_dir + L"data\\guardians-engine-env.txt").c_str(), L"rt");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || !*p) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *v = eq + 1, *e = v + strlen(v);
        while (e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        char *k = eq;
        while (k > p && k[-1] == ' ') *--k = 0;
        std::wstring key = widen(p), val = widen(v);
        if (key.empty() || GetEnvironmentVariableW(key.c_str(), NULL, 0)) continue;
        SetEnvironmentVariableW(key.c_str(), val.c_str());
        hlog("settings: %s=%s (data\\guardians-engine-env.txt)", p, v);
    }
    fclose(f);
}

// The last session's logs are kept: data\logs\guardians-host.log and guardians-engine.log move into data\logs\previous
// as <the session's start, local time>-guardians-host.log / -engine.log, and the newest 10 sessions stay there - so a
// problem seen in one session can still be read after the game was started again.
static void keep_previous_logs() {
    const std::wstring logs = g_dir + L"data\\logs\\", prev = logs + L"previous\\";
    const std::wstring host = logs + L"guardians-host.log";
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(host.c_str(), GetFileExInfoStandard, &a)) return;
    // the session's start, from its first line ("... session began YYYY-MM-DD HH:MM:SS UTC"), else the log's last write
    SYSTEMTIME utc = {}, local = {};
    bool known = false;
    if (FILE *f = _wfopen(host.c_str(), L"rb")) {
        char first[256] = {};
        fread(first, 1, sizeof first - 1, f);
        fclose(f);
        const char *b = strstr(first, "session began ");
        unsigned y, mo, d, h, mi, s;
        if (b && sscanf(b + 14, "%u-%u-%u %u:%u:%u", &y, &mo, &d, &h, &mi, &s) == 6) {
            utc.wYear = (WORD)y; utc.wMonth = (WORD)mo; utc.wDay = (WORD)d; utc.wHour = (WORD)h; utc.wMinute = (WORD)mi; utc.wSecond = (WORD)s;
            known = SystemTimeToTzSpecificLocalTime(NULL, &utc, &local) != 0;
        }
    }
    if (!known) {
        FILETIME lf;
        FileTimeToLocalFileTime(&a.ftLastWriteTime, &lf);
        FileTimeToSystemTime(&lf, &local);
    }
    wchar_t stamp[32];
    swprintf(stamp, 32, L"%04u%02u%02u-%02u%02u%02u", local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond);
    CreateDirectoryW(prev.c_str(), NULL);
    MoveFileExW(host.c_str(), (prev + stamp + L"-guardians-host.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExW((logs + L"guardians-engine.log").c_str(), (prev + stamp + L"-guardians-engine.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    // the newest 10 sessions stay (the names start with the time, so they sort by it)
    std::vector<std::wstring> stamps;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((prev + L"*-guardians-host.log").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do stamps.push_back(std::wstring(fd.cFileName).substr(0, 15)); while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(stamps.begin(), stamps.end());
    for (size_t i = 0; i + 10 < stamps.size(); i++) {
        DeleteFileW((prev + stamps[i] + L"-guardians-host.log").c_str());
        DeleteFileW((prev + stamps[i] + L"-guardians-engine.log").c_str());
    }
}

// In play the game comes before background programs (a build, an encoder): its threads are pinned to seven cores as on
// the console, so whatever else Windows puts on those cores takes time straight out of the frame. Above normal, not high:
// the game's render thread spins on fences and must not starve Windows' own threads. Windows 11 is also told not to
// slow the process down or ignore its timer. Test runs (GUARDIANS_BACKGROUND) stay at normal priority.
// GUARDIANS_PRIORITY=normal|above|high overrides it.
static void play_priority() {
    wchar_t v[16] = L"", bg[8] = L"";
    GetEnvironmentVariableW(L"GUARDIANS_PRIORITY", v, 16);
    bool test = GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", bg, 8) && bg[0] == L'1';
    DWORD cls = !_wcsicmp(v, L"high") ? HIGH_PRIORITY_CLASS : !_wcsicmp(v, L"above") ? ABOVE_NORMAL_PRIORITY_CLASS
              : !_wcsicmp(v, L"normal") || test ? NORMAL_PRIORITY_CLASS : ABOVE_NORMAL_PRIORITY_CLASS;
    BOOL ok = SetPriorityClass(GetCurrentProcess(), cls);
    struct { ULONG version, control, state; } pt = {1, 1 | 4, 0};   // PROCESS_POWER_THROTTLING_STATE: execution speed, timer resolution: never
    BOOL ok2 = SetProcessInformation(GetCurrentProcess(), (PROCESS_INFORMATION_CLASS)4 /* ProcessPowerThrottling */, &pt, sizeof pt);
    hlog("priority: %s%s; Windows' power throttling %s", cls == HIGH_PRIORITY_CLASS ? "high" : cls == ABOVE_NORMAL_PRIORITY_CLASS ? "above normal" : "normal",
         ok ? "" : " (refused)", ok2 ? "off" : "left as it is");
}
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Per-monitor DPI aware: the window, the swap chain and the launcher in the display's real pixels. Without it a
    // scaled display (a 4K screen at 225%) gave a 1707x960 fullscreen window: the 4K picture shrunk, then stretched.
    {
        typedef BOOL(WINAPI * dpi_t)(HANDLE);
        dpi_t set = (dpi_t)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
        if (!set || !set((HANDLE)-4)) SetProcessDPIAware();          // -4: DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    }
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_t0);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    g_dir = exe;
    g_dir.resize(g_dir.rfind(L'\\') + 1);
    CreateDirectoryW((g_dir + L"data").c_str(), NULL);
    CreateDirectoryW((g_dir + L"data\\logs").c_str(), NULL);
    keep_previous_logs();
    g_log = CreateFileW((g_dir + L"data\\logs\\guardians-host.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    SYSTEMTIME st;
    GetSystemTime(&st);
    hlog("Guardians host: session began %04u-%02u-%02u %02u:%02u:%02u UTC", st.wYear, st.wMonth, st.wDay,
         st.wHour, st.wMinute, st.wSecond);
    load_env_file();
    SetUnhandledExceptionFilter(crash_filter);
    AddVectoredExceptionHandler(1, first_chance);
    SetEnvironmentVariableW(L"GUARDIANS_HOST", L"own");
    {
        wchar_t v[16];
        if (GetEnvironmentVariableW(L"GUARDIANS_STACKS_AT", v, 16)) {
            HANDLE t = CreateThread(NULL, 0, stacks_thread, (void *)(uintptr_t)_wtoi(v), 0, NULL);
            if (t) CloseHandle(t);
        }
    }
    SetCurrentDirectoryW(g_dir.c_str());
    reread_settings();
    if (!launcher_run()) {                                  // our start screen: Play, the settings, Quit
        hlog("session ended: quit from the launcher");
        return 0;
    }
    if (!read_game()) {
        std::wstring exe = setting(L"title-0d174c79", L"exe", L"");
        if (exe.empty()) {
            hlog("no game: data\\guardians.ini has no [title-0d174c79] exe=");
            MessageBoxW(NULL, L"Choose the game's exe in the launcher (GAME EXE) first.", L"Guardians", MB_ICONERROR);
        } else {
            hlog("the game's exe is not there: %s", narrow(exe).c_str());
            MessageBoxW(NULL, (L"The game's exe is not there any more:\n" + exe + L"\n\nChoose it again in the launcher (GAME EXE).").c_str(),
                        L"Guardians", MB_ICONERROR);
        }
        return 1;
    }
    hlog("game: %s in %s", narrow(g_exe).c_str(), narrow(g_game).c_str());
    play_priority();
    if (g_sys.empty()) hlog("system files: xg_x.dll was not found next to the game's folder or below the folder above it");
    else hlog("system files: %s", narrow(g_sys).c_str());
    audio_mute_start();                                     // the output streams measured (test runs: silent) before the game opens its audio
    {
        wchar_t v[8];
        if (GetEnvironmentVariableW(L"GUARDIANS_AUDIO_PROBE", v, 8)) {
            HANDLE t = CreateThread(NULL, 0, audio_probe, NULL, 0, NULL);
            if (t) { WaitForSingleObject(t, 5000); CloseHandle(t); }
        }
    }
    input_rec_start();                                      // the pad recording (and the saves as they are now)
    clockfind_start();
    Image *game = load_image(narrow(g_exe));               // by its file name, whatever the player named it
    if (!game) { hlog("the game could not be loaded"); return 1; }
    game_log_start(game);
    layout_prompts_start(game);
    model_detail_start(game);
    binder_summary();
    cxx_runtimes_know_our_images();
    winrt_coll_selftest();
    init_images(game);
    typedef int (*entry_t)(void);
    entry_t entry = (entry_t)(game->base + game->nt->OptionalHeader.AddressOfEntryPoint);
    hlog("calling the game's entry point at %p", (void *)entry);
    int r = entry();
    input_rec_flush();
    hlog("the game's entry point returned %d", r);
    hlog("session ended: entry point returned");
    return r;
}
