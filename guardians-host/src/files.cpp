// files.cpp - the game's file system: the console's paths on this PC. The game opens its files by console paths
// (drive letters of the title's package and storage); here each is mapped to the game folder / our data folders and
// the call goes to Windows. Every call that fails is logged (and the first ones that work), so missing mappings show.
#include "host.h"
#include <mutex>
#include <algorithm>
#include <stdarg.h>

static volatile LONG g_ok_logged, g_fail_logged;
static std::string caller_of(void *ra) {
    Image *im = find_image((uint64_t)ra);
    char b[96];
    if (im) snprintf(b, sizeof b, "%s+0x%llx", im->name.c_str(), (unsigned long long)((uint64_t)ra - (uint64_t)im->base));
    else snprintf(b, sizeof b, "%p", ra);
    return b;
}
static void note(const char *fn, const wchar_t *path, bool ok, DWORD err, void *ra) {
    if (ok ? InterlockedIncrement(&g_ok_logged) <= 40 : InterlockedIncrement(&g_fail_logged) <= 300)
        hlog("files: %s(%s) %s%s from %s", fn, narrow(path ? path : L"(null)").c_str(), ok ? "ok" : "FAILED, error ",
             ok ? "" : std::to_string(err).c_str(), caller_of(ra).c_str());
}

// The mapping:
//   g:\  the title's package           -> the package folder (g_game: the game exe's folder)
//   t:\  the title's temporary storage -> data\titles\<title id>\tmp\
//   relative paths are the package's   -> <package folder>\<path>
// Other drive letters are this PC's own paths and stay as they are.
static std::wstring make_title_dir() {
    std::wstring d;
    {
        std::wstring id = setting(L"launcher", L"game", L"0d174c79");
        for (auto &c : id) c = towupper(c);
        d = g_dir + L"data\\titles\\" + id + L"\\";
        CreateDirectoryW((g_dir + L"data\\titles").c_str(), NULL);
        CreateDirectoryW(d.c_str(), NULL);
        CreateDirectoryW((d + L"tmp").c_str(), NULL);
        CreateDirectoryW((d + L"saves").c_str(), NULL);
        hlog("files: g:\\ is %s, t:\\ is %stmp\\", narrow(g_game).c_str(), narrow(d).c_str());
    }
    return d;
}
// no std::call_once in our code: it keeps its state in thread-local variables that sit inside the game's TLS block
static std::wstring title_dir() {
    static const std::wstring d = make_title_dir();
    return d;
}
std::wstring map_path(const wchar_t *p) {
    if (!p) return L"";
    if (!*p) return p;
    if (p[0] && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/' || p[2] == 0)) {
        wchar_t d = towlower(p[0]);
        const wchar_t *rest = p[2] ? p + 3 : p + 2;
        if (d == L'g') return g_game + rest;
        if (d == L't') return title_dir() + L"tmp\\" + rest;
        return p;
    }
    if (p[0] == L'\\' || p[0] == L'/') return p;             // \\server, \\?\ and rooted paths: as they are
    // named roots: GAME:\ is the package, UPDATE:\ a title update's package (none here: a folder that does not
    // exist, so lookups there fail as "not found" as on a console without an update)
    const wchar_t *colon = wcschr(p, L':');
    if (colon && (colon[1] == L'\\' || colon[1] == L'/') && colon - p > 1 && colon - p < 16) {
        std::wstring root(p, colon - p);
        for (auto &c : root) c = towupper(c);
        if (root == L"GAME") return g_game + (colon + 2);
        if (root == L"UPDATE") return title_dir() + L"update\\" + (colon + 2);
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 10) hlog("files: unknown root %s in %s", narrow(root).c_str(), narrow(p).c_str());
        return p;
    }
    return g_game + p;                            // relative: the package's
}

// every open for writing is logged (the first 400): saves, checkpoints and the game's own files
static void note_write(const char *fn, const wchar_t *path, DWORD access, DWORD disp, bool ok, DWORD err, void *ra) {
    if (!(access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) && disp != CREATE_ALWAYS && disp != CREATE_NEW) return;
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 400)
        hlog("files: %s for writing (disposition %lu): %s -> %s%s from %s", fn, disp, narrow(path ? path : L"").c_str(), ok ? "ok" : "FAILED, error ",
             ok ? "" : std::to_string(err).c_str(), caller_of(ra).c_str());
}
// ---- the read monitor (2026-11-27): what the game reads while it streams, how fast, and how long each read takes
// until it completes and until the game sees it complete. Every 10 s with reads (GUARDIANS_IO_TRACE=1: every second): an "io:" line (reads, MB, sync /
// async latency, still pending, the files read most). Reads that take over 50 ms are logged one by one (the first 200).
// GUARDIANS_IO_TRACE=1: every read and completion in data\logs\io-trace.txt. GUARDIANS_IO_LOG=0: no monitor at all.
#include <unordered_map>
#include <map>
static int io_mode() {
    static int m = -1;
    if (m < 0) {
        wchar_t v[8];
        int log = !(GetEnvironmentVariableW(L"GUARDIANS_IO_LOG", v, 8) && v[0] == L'0');
        int tr = GetEnvironmentVariableW(L"GUARDIANS_IO_TRACE", v, 8) && v[0] == L'1';
        m = log ? (tr ? 2 : 1) : 0;
    }
    return m;
}
struct IoPending { HANDLE h; uint64_t off; DWORD n; double t0; void *ra; DWORD tid; bool done; double t_done; };
struct IoWin {
    LONG64 reads = 0, bytes = 0, sync = 0, async = 0, done = 0, seen = 0, fails = 0;
    double sync_ms = 0, sync_max = 0, done_ms = 0, done_max = 0, seen_ms = 0, seen_max = 0;
    std::map<std::string, LONG64> files;         // bytes per file this window
    std::map<void *, LONG64> callers;            // reads per caller
};
static std::mutex g_io_lock;
static std::unordered_map<HANDLE, std::string> g_io_names;          // handle -> the file (package-relative)
static std::unordered_map<OVERLAPPED *, IoPending> g_io_pending;    // async reads not yet seen complete by the game
static IoWin g_io_win;
static LONG64 g_io_total_reads, g_io_total_bytes;
static FILE *g_io_trace;
static volatile LONG g_io_slow_logged;
static std::string io_short(const std::wstring &m) {
    const std::wstring &root = g_game;
    if (m.size() > root.size() && !_wcsnicmp(m.c_str(), root.c_str(), root.size())) return narrow(m.substr(root.size()));
    return narrow(m);
}
static void io_named(HANDLE h, const std::wstring &m) {
    if (!io_mode() || h == INVALID_HANDLE_VALUE) return;
    std::lock_guard<std::mutex> g(g_io_lock);
    g_io_names[h] = io_short(m);
}
static const std::string &io_name_locked(HANDLE h) {
    static const std::string unknown = "?";
    auto it = g_io_names.find(h);
    return it == g_io_names.end() ? unknown : it->second;
}
static void io_tracef(const char *fmt, ...) {
    if (!g_io_trace) {
        g_io_trace = _wfopen((g_dir + L"data\\logs\\io-trace.txt").c_str(), L"w");
        if (!g_io_trace) return;
        fprintf(g_io_trace, "# time thread kind file offset bytes ms caller (R = read issued, S = sync read done, D = async done, G = the game saw it done)\n");
    }
    va_list a;
    va_start(a, fmt);
    vfprintf(g_io_trace, fmt, a);
    va_end(a);
}
static void io_slow(const char *kind, const std::string &file, uint64_t off, DWORD n, double ms, void *ra) {
    if (ms < 50 || InterlockedIncrement(&g_io_slow_logged) > 200) return;
    hlog("io: slow read (%s): %s at %llu, %lu bytes, %.1f ms, from %s", kind, file.c_str(), (unsigned long long)off, n, ms, caller_of(ra).c_str());
}
static double io_period() { return io_mode() == 2 ? 1.0 : 10.0; }
// the monitor thread: notices async reads completing (OVERLAPPED.Internal leaves STATUS_PENDING; read with
// ReadProcessMemory, as the game may free it) and writes the line for each second
static DWORD WINAPI io_thread(void *) {
    double next = now_s() + io_period();
    for (;;) {
        Sleep(1);
        double t = now_s();
        std::lock_guard<std::mutex> g(g_io_lock);
        for (auto &kv : g_io_pending) {
            IoPending &p = kv.second;
            if (p.done) continue;
            ULONG_PTR st = 0x103;
            SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), &kv.first->Internal, &st, sizeof st, &got) || got != sizeof st) continue;
            if (st == 0x103) continue;
            p.done = true;
            p.t_done = t;
            double ms = (t - p.t0) * 1000;
            g_io_win.done++;
            g_io_win.done_ms += ms;
            if (ms > g_io_win.done_max) g_io_win.done_max = ms;
            if (g_io_trace) io_tracef("%.4f %lu D %s %llu %lu %.2f\n", t, p.tid, io_name_locked(p.h).c_str(), (unsigned long long)p.off, p.n, ms);
        }
        if (t < next) continue;
        next = t + io_period();
        IoWin &w = g_io_win;
        if (w.reads || w.done || w.seen) {
            // the files read most this second
            std::vector<std::pair<LONG64, std::string>> top;
            for (auto &f : w.files) top.push_back({f.second, f.first});
            std::sort(top.begin(), top.end(), [](auto &a, auto &b) { return a.first > b.first; });
            std::string tops;
            for (size_t i = 0; i < top.size() && i < 4; i++) {
                char b[200];
                snprintf(b, sizeof b, "%s%s %.2f MB", i ? ", " : "", top[i].second.c_str(), top[i].first / 1048576.0);
                tops += b;
            }
            size_t pend = 0;
            for (auto &kv : g_io_pending) if (!kv.second.done) pend++;
            hlog("io: %lld reads, %.2f MB (sync %lld avg %.2f max %.1f ms; async %lld, done %lld avg %.2f max %.1f ms, seen by the game "
                 "%lld avg %.2f max %.1f ms; %zu in flight, %lld failed) %zu files: %s", w.reads, w.bytes / 1048576.0, w.sync,
                 w.sync ? w.sync_ms / w.sync : 0.0, w.sync_max, w.async, w.done, w.done ? w.done_ms / w.done : 0.0, w.done_max, w.seen,
                 w.seen ? w.seen_ms / w.seen : 0.0, w.seen_max, pend, w.fails, w.files.size(), tops.c_str());
            if (g_io_trace) fflush(g_io_trace);
        }
        w = IoWin();
    }
    return 0;
}
static void io_start_thread() {
    static volatile LONG started;
    if (InterlockedExchange(&started, 1)) return;
    HANDLE t = CreateThread(NULL, 0, io_thread, NULL, 0, NULL);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t); }
    hlog("io: read monitor on%s", io_mode() == 2 ? " (every read in data\\logs\\io-trace.txt)" : "");
}
static BOOL WINAPI f_ReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov) {
    if (!io_mode()) return ReadFile(h, buf, n, got, ov);
    void *ra = __builtin_return_address(0);
    io_start_thread();
    uint64_t off = ov ? ((uint64_t)ov->OffsetHigh << 32 | ov->Offset) : 0;
    double t0 = now_s();
    BOOL r = ReadFile(h, buf, n, got, ov);
    DWORD e = GetLastError();
    double t1 = now_s();
    {
        std::lock_guard<std::mutex> g(g_io_lock);
        IoWin &w = g_io_win;
        const std::string &name = io_name_locked(h);
        w.reads++;
        w.bytes += n;
        w.files[name] += n;
        w.callers[ra]++;
        g_io_total_reads++;
        g_io_total_bytes += n;
        if (!r && e == ERROR_IO_PENDING && ov) {
            w.async++;
            g_io_pending[ov] = IoPending{h, off, n, t0, ra, GetCurrentThreadId(), false, 0};
            if (g_io_trace || io_mode() == 2) io_tracef("%.4f %lu R %s %llu %lu - %s -> %p\n", t0, GetCurrentThreadId(), name.c_str(), (unsigned long long)off, n, caller_of(ra).c_str(), buf);
        } else if (!r) {
            w.fails++;
        } else {
            double ms = (t1 - t0) * 1000;
            w.sync++;
            w.sync_ms += ms;
            if (ms > w.sync_max) w.sync_max = ms;
            if (ov) g_io_pending.erase(ov);
            if (io_mode() == 2) io_tracef("%.4f %lu S %s %llu %lu %.2f %s -> %p\n", t0, GetCurrentThreadId(), name.c_str(), (unsigned long long)off, n, ms, caller_of(ra).c_str(), buf);
            io_slow("sync", name, off, n, ms, ra);
        }
    }
    SetLastError(e);
    return r;
}
// the game asking whether an async read is done: the latency it sees
static void io_seen(LPOVERLAPPED ov) {
    std::lock_guard<std::mutex> g(g_io_lock);
    auto it = g_io_pending.find(ov);
    if (it == g_io_pending.end()) return;
    IoPending &p = it->second;
    double t = now_s(), ms = (t - p.t0) * 1000;
    if (!p.done) {   // done before the monitor noticed
        g_io_win.done++;
        g_io_win.done_ms += ms;
        if (ms > g_io_win.done_max) g_io_win.done_max = ms;
    }
    g_io_win.seen++;
    g_io_win.seen_ms += ms;
    if (ms > g_io_win.seen_max) g_io_win.seen_max = ms;
    if (g_io_trace) io_tracef("%.4f %lu G %s %llu %lu %.2f\n", t, GetCurrentThreadId(), io_name_locked(p.h).c_str(), (unsigned long long)p.off, p.n, ms);
    io_slow("async, seen by the game", io_name_locked(p.h), p.off, p.n, ms, p.ra);
    g_io_pending.erase(it);
}
static BOOL WINAPI f_GetOverlappedResult(HANDLE h, LPOVERLAPPED ov, LPDWORD got, BOOL wait) {
    BOOL r = GetOverlappedResult(h, ov, got, wait);
    DWORD e = GetLastError();
    if (io_mode() && (r || e != ERROR_IO_INCOMPLETE)) io_seen(ov);
    SetLastError(e);
    return r;
}

static HANDLE WINAPI f_CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tpl) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    HANDLE h = CreateFileW(m.c_str(), access, share, sa, disp, flags, tpl);
    DWORD e = GetLastError();
    io_named(h, m);
    note("CreateFileW", m.c_str(), h != INVALID_HANDLE_VALUE, e, ra);
    note_write("CreateFileW", m.c_str(), access, disp, h != INVALID_HANDLE_VALUE, e, ra);
    SetLastError(e);
    return h;
}
static HANDLE WINAPI f_CreateFile2(LPCWSTR path, DWORD access, DWORD share, DWORD disp, void *ex) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    HANDLE h = CreateFile2(m.c_str(), access, share, disp, (LPCREATEFILE2_EXTENDED_PARAMETERS)ex);
    DWORD e = GetLastError();
    io_named(h, m);
    note("CreateFile2", m.c_str(), h != INVALID_HANDLE_VALUE, e, ra);
    note_write("CreateFile2", m.c_str(), access, disp, h != INVALID_HANDLE_VALUE, e, ra);
    SetLastError(e);
    return h;
}
static HANDLE WINAPI f_CreateFileA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tpl) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(widen(path ? path : "").c_str());
    HANDLE h = CreateFileW(m.c_str(), access, share, sa, disp, flags, tpl);
    DWORD e = GetLastError();
    io_named(h, m);
    note("CreateFileA", m.c_str(), h != INVALID_HANDLE_VALUE, e, ra);
    SetLastError(e);
    return h;
}
static DWORD WINAPI f_GetFileAttributesW(LPCWSTR path) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    DWORD r = GetFileAttributesW(m.c_str());
    DWORD e = GetLastError();
    note("GetFileAttributesW", m.c_str(), r != INVALID_FILE_ATTRIBUTES, e, ra);
    SetLastError(e);
    return r;
}
static BOOL WINAPI f_GetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS lvl, LPVOID info) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    BOOL r = GetFileAttributesExW(m.c_str(), lvl, info);
    DWORD e = GetLastError();
    note("GetFileAttributesExW", m.c_str(), r, e, ra);
    SetLastError(e);
    return r;
}
static HANDLE WINAPI f_FindFirstFileExW(LPCWSTR path, FINDEX_INFO_LEVELS lvl, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    HANDLE h = FindFirstFileExW(m.c_str(), lvl, data, op, filter, flags);
    DWORD e = GetLastError();
    note("FindFirstFileExW", m.c_str(), h != INVALID_HANDLE_VALUE, e, ra);
    SetLastError(e);
    return h;
}
static HANDLE WINAPI f_FindFirstFileW(LPCWSTR path, LPWIN32_FIND_DATAW data) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    HANDLE h = FindFirstFileW(m.c_str(), data);
    DWORD e = GetLastError();
    note("FindFirstFileW", m.c_str(), h != INVALID_HANDLE_VALUE, e, ra);
    SetLastError(e);
    return h;
}
static BOOL WINAPI f_CreateDirectoryW(LPCWSTR path, LPSECURITY_ATTRIBUTES sa) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    BOOL r = CreateDirectoryW(m.c_str(), sa);
    DWORD e = GetLastError();
    note("CreateDirectoryW", m.c_str(), r || e == ERROR_ALREADY_EXISTS, e, ra);
    SetLastError(e);
    return r;
}
static BOOL WINAPI f_DeleteFileW(LPCWSTR path) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    BOOL r = DeleteFileW(m.c_str());
    DWORD e = GetLastError();
    note("DeleteFileW", m.c_str(), r, e, ra);
    SetLastError(e);
    return r;
}

static BOOL WINAPI f_DeleteFileA(LPCSTR path) { return f_DeleteFileW(widen(path ? path : "").c_str()); }
static BOOL WINAPI f_MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags) {
    void *ra = __builtin_return_address(0);
    std::wstring a = map_path(from), b = to ? map_path(to) : L"";
    BOOL r = MoveFileExW(a.c_str(), to ? b.c_str() : NULL, flags);
    DWORD e = GetLastError();
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 200)
        hlog("files: MoveFileExW(%s -> %s, %#lx) %s%s from %s", narrow(a).c_str(), narrow(b).c_str(), flags, r ? "ok" : "FAILED, error ",
             r ? "" : std::to_string(e).c_str(), caller_of(ra).c_str());
    SetLastError(e);
    return r;
}
static BOOL WINAPI f_RemoveDirectoryW(LPCWSTR path) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    BOOL r = RemoveDirectoryW(m.c_str());
    DWORD e = GetLastError();
    note("RemoveDirectoryW", m.c_str(), r, e, ra);
    SetLastError(e);
    return r;
}
static BOOL WINAPI f_SetFileAttributesW(LPCWSTR path, DWORD attr) {
    void *ra = __builtin_return_address(0);
    std::wstring m = map_path(path);
    BOOL r = SetFileAttributesW(m.c_str(), attr);
    DWORD e = GetLastError();
    note("SetFileAttributesW", m.c_str(), r, e, ra);
    SetLastError(e);
    return r;
}
// the A forms of the finds: through the W ones, the results converted back
static void find_data_a(const WIN32_FIND_DATAW &w, WIN32_FIND_DATAA *a) {
    memset(a, 0, sizeof *a);
    a->dwFileAttributes = w.dwFileAttributes;
    a->ftCreationTime = w.ftCreationTime;
    a->ftLastAccessTime = w.ftLastAccessTime;
    a->ftLastWriteTime = w.ftLastWriteTime;
    a->nFileSizeHigh = w.nFileSizeHigh;
    a->nFileSizeLow = w.nFileSizeLow;
    WideCharToMultiByte(CP_ACP, 0, w.cFileName, -1, a->cFileName, MAX_PATH, NULL, NULL);
    WideCharToMultiByte(CP_ACP, 0, w.cAlternateFileName, -1, a->cAlternateFileName, 14, NULL, NULL);
}
static HANDLE WINAPI f_FindFirstFileA(LPCSTR path, LPWIN32_FIND_DATAA data) {
    WIN32_FIND_DATAW w;
    HANDLE h = f_FindFirstFileW(widen(path ? path : "").c_str(), &w);
    if (h != INVALID_HANDLE_VALUE && data) find_data_a(w, data);
    return h;
}
static HANDLE WINAPI f_FindFirstFileExA(LPCSTR path, FINDEX_INFO_LEVELS lvl, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags) {
    WIN32_FIND_DATAW w;
    HANDLE h = f_FindFirstFileExW(widen(path ? path : "").c_str(), lvl, &w, op, filter, flags);
    if (h != INVALID_HANDLE_VALUE && data) find_data_a(w, (WIN32_FIND_DATAA *)data);
    return h;
}

// The C runtime's file calls (the game's fopen, _fsopen, fopen_s, _wfopen, rename, remove) get the console's paths too:
// g:\deploy\any\flavor.xml (without it the game can't read its flavor - "Ill-formed flavor file" - and its content
// path) and the UI's own files. They are mapped as CreateFileW's are, then Windows' ucrtbase does the call: the same C
// runtime the game's fread / fclose go to, so the FILE pointers it gets back stay valid.
// GUARDIANS_CRT_PATHS=0 (test): the paths go to the C runtime unmapped, as before this was added
static bool crt_paths() {
    static int on = -1;
    if (on < 0) { wchar_t v[8]; on = !(GetEnvironmentVariableW(L"GUARDIANS_CRT_PATHS", v, 8) && v[0] == L'0'); }
    return on == 1;
}
static std::wstring crt_map(const std::wstring &p) { return crt_paths() ? map_path(p.c_str()) : p; }
static HMODULE crt_dll() { static HMODULE h = LoadLibraryExW(L"ucrtbase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); return h; }
template <class T> static T crt_fn(const char *name) { return (T)(void *)GetProcAddress(crt_dll(), name); }
typedef int *(__cdecl *errno_fn)();
typedef FILE *(__cdecl *wfsopen_fn)(const wchar_t *, const wchar_t *, int);
typedef int (__cdecl *wfopen_s_fn)(FILE **, const wchar_t *, const wchar_t *);
typedef int (__cdecl *wrename_fn)(const wchar_t *, const wchar_t *);
typedef int (__cdecl *wremove_fn)(const wchar_t *);
static int crt_errno() { static errno_fn fn = crt_fn<errno_fn>("_errno"); return fn ? *fn() : 0; }
static FILE *crt_wfsopen(const std::wstring &path, const std::wstring &mode, int share) {
    static wfsopen_fn fn = crt_fn<wfsopen_fn>("_wfsopen");
    return fn ? fn(path.c_str(), mode.c_str(), share) : NULL;
}
FILE *__cdecl files_fopen(const char *path, const char *mode) {
    void *ra = __builtin_return_address(0);
    std::wstring m = crt_map(widen(path ? path : ""));
    FILE *f = crt_wfsopen(m, widen(mode ? mode : ""), 0x40);          // _SH_DENYNO, as fopen
    note("fopen", m.c_str(), f != NULL, f ? 0 : (DWORD)crt_errno(), ra);
    return f;
}
FILE *__cdecl files_fsopen(const char *path, const char *mode, int share) {
    void *ra = __builtin_return_address(0);
    std::wstring m = crt_map(widen(path ? path : ""));
    FILE *f = crt_wfsopen(m, widen(mode ? mode : ""), share);
    note("_fsopen", m.c_str(), f != NULL, f ? 0 : (DWORD)crt_errno(), ra);
    return f;
}
int __cdecl files_fopen_s(FILE **out, const char *path, const char *mode) {
    void *ra = __builtin_return_address(0);
    static wfopen_s_fn fn = crt_fn<wfopen_s_fn>("_wfopen_s");
    std::wstring m = crt_map(widen(path ? path : ""));
    int r = fn ? fn(out, m.c_str(), widen(mode ? mode : "").c_str()) : 22;
    note("fopen_s", m.c_str(), r == 0, (DWORD)r, ra);
    return r;
}
FILE *__cdecl files_wfopen(const wchar_t *path, const wchar_t *mode) {
    void *ra = __builtin_return_address(0);
    std::wstring m = crt_map(path ? path : L"");
    FILE *f = crt_wfsopen(m, mode ? mode : L"", 0x40);
    note("_wfopen", m.c_str(), f != NULL, f ? 0 : (DWORD)crt_errno(), ra);
    return f;
}
int __cdecl files_rename(const char *from, const char *to) {
    void *ra = __builtin_return_address(0);
    static wrename_fn fn = crt_fn<wrename_fn>("_wrename");
    std::wstring a = crt_map(widen(from ? from : "")), b = crt_map(widen(to ? to : ""));
    int r = fn ? fn(a.c_str(), b.c_str()) : -1;
    note("rename", b.c_str(), r == 0, r ? (DWORD)crt_errno() : 0, ra);
    return r;
}
int __cdecl files_remove(const char *path) {
    void *ra = __builtin_return_address(0);
    static wremove_fn fn = crt_fn<wremove_fn>("_wremove");
    std::wstring m = crt_map(widen(path ? path : ""));
    int r = fn ? fn(m.c_str()) : -1;
    note("remove", m.c_str(), r == 0, r ? (DWORD)crt_errno() : 0, ra);
    return r;
}

void *files_override(const char *name) {
    static const struct { const char *name; void *fn; } t[] = {
        {"CreateFileW", (void *)f_CreateFileW}, {"CreateFile2", (void *)f_CreateFile2}, {"CreateFileA", (void *)f_CreateFileA},
        {"GetFileAttributesW", (void *)f_GetFileAttributesW}, {"GetFileAttributesExW", (void *)f_GetFileAttributesExW},
        {"FindFirstFileExW", (void *)f_FindFirstFileExW}, {"FindFirstFileW", (void *)f_FindFirstFileW},
        {"CreateDirectoryW", (void *)f_CreateDirectoryW}, {"DeleteFileW", (void *)f_DeleteFileW}, {"DeleteFileA", (void *)f_DeleteFileA},
        {"MoveFileExW", (void *)f_MoveFileExW}, {"RemoveDirectoryW", (void *)f_RemoveDirectoryW},
        {"SetFileAttributesW", (void *)f_SetFileAttributesW}, {"FindFirstFileA", (void *)f_FindFirstFileA},
        {"FindFirstFileExA", (void *)f_FindFirstFileExA},
        {"ReadFile", (void *)f_ReadFile}, {"GetOverlappedResult", (void *)f_GetOverlappedResult},
    };
    if (!name) return NULL;
    for (auto &e : t) if (!strcmp(e.name, name)) return e.fn;
    return NULL;
}
