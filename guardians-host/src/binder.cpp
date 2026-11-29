// binder.cpp - imports of modules that are not game images. Microsoft's own DLLs from System32 (the C/C++ runtimes
// msvcp110 / msvcr110 / msvcp140 / vcruntime140 / concrt140 / ucrtbase, the C++/CX runtimes vccorlib110 / vccorlib140,
// combase, ws2_32, bcrypt, ntdll, msvcrt, mmdevapi, d3dcompiler_47), kernelx.dll as kernel32 / kernelbase by name plus
// the console functions Windows does not have (ours), d3d11_x.dll as our graphics (guardians-engine.dll and our
// graphics memory), acphal.dll / etwplus.dll ours. Our overrides of any module come first. Whatever has no
// implementation yet gets a stub that logs "module!function" and its caller the first times and returns 0.
#include "host.h"
#include <map>
#include <mutex>


// ---- stubs
struct Stub { std::string what; volatile LONG calls; };
static std::vector<Stub *> g_stubs;
static uint8_t *g_stub_mem, *g_stub_end;
static std::mutex g_stub_lock;
extern "C" uint64_t stub_called(uint64_t id, uint64_t ra) {
    Stub *s = g_stubs[id];
    LONG n = InterlockedIncrement(&s->calls);
    if (n <= 3 || (n & (n - 1)) == 0) {
        Image *im = find_image(ra);
        hlog("unimplemented: %s called (call %ld) from %s+0x%llx", s->what.c_str(), n, im ? im->name.c_str() : "?",
             (unsigned long long)(im ? ra - (uint64_t)im->base : ra));
    }
    return 0;
}
// the stub: rdx = return address, rcx = id, then stub_called (the caller's arguments are dropped; it returns 0)
static void *make_stub(const std::string &what) {
    std::lock_guard<std::mutex> g(g_stub_lock);
    if (!g_stub_mem || g_stub_mem + 32 > g_stub_end) {
        g_stub_mem = (uint8_t *)VirtualAlloc(NULL, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        g_stub_end = g_stub_mem + (1 << 20);
    }
    uint64_t id = g_stubs.size();
    g_stubs.push_back(new Stub{what, 0});
    uint8_t *p = g_stub_mem;
    // mov rdx, [rsp]
    *p++ = 0x48; *p++ = 0x8b; *p++ = 0x14; *p++ = 0x24;
    // mov rcx, imm64
    *p++ = 0x48; *p++ = 0xb9; memcpy(p, &id, 8); p += 8;
    // mov rax, imm64
    uint64_t fn = (uint64_t)&stub_called;
    *p++ = 0x48; *p++ = 0xb8; memcpy(p, &fn, 8); p += 8;
    // jmp rax
    *p++ = 0xff; *p++ = 0xe0;
    void *r = g_stub_mem;
    g_stub_mem = (uint8_t *)(((uintptr_t)p + 15) & ~(uintptr_t)15);
    return r;
}

// ---- modules
static std::map<std::string, HMODULE> g_mods;
static HMODULE system_module(const std::string &m) {
    auto it = g_mods.find(m);
    if (it != g_mods.end()) return it->second;
    HMODULE h = LoadLibraryExW(widen(m).c_str(), NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) hlog("binder: %s is not in System32 (error %lu)", m.c_str(), GetLastError());
    g_mods[m] = h;
    return h;
}
struct Count { size_t ours = 0, windows = 0, stub = 0; };
static std::map<std::string, Count> g_count;

void *title_memory_override(const char *name);        // title_memory.cpp
void *files_override(const char *name);               // files.cpp
void *pageheap_override(const std::string &m, const char *name);    // pageheap.cpp (GUARDIANS_PAGEHEAP=1)
void *apu_override(const std::string &m, const char *name);         // apu.cpp
void *xaudio_override(const std::string &m, const char *name);      // xaudio.cpp
LPTOP_LEVEL_EXCEPTION_FILTER WINAPI game_set_unhandled_filter(LPTOP_LEVEL_EXCEPTION_FILTER f);   // host.cpp
static void *find_override(const std::string &m, const char *name) {
    if (!name) return NULL;
    if (void *p = pageheap_override(m, name)) return p;
    if (void *p = apu_override(m, name)) return p;
    if (void *p = xaudio_override(m, name)) return p;
    if (!strcmp(name, "SetUnhandledExceptionFilter")) return (void *)game_set_unhandled_filter;     // host.cpp: ours stays first
    if (!_stricmp(m.c_str(), "kernelx.dll")) if (void *p = title_memory_override(name)) return p;
    if (!_stricmp(m.c_str(), "kernelx.dll")) if (void *p = files_override(name)) return p;
    for (const Override *o = g_overrides; o->module; o++)
        if (!_stricmp(o->module, m.c_str()) && !strcmp(o->name, name)) return o->fn;
    return NULL;
}
static void *bind_import2(const std::string &m, const char *name, uint16_t ordinal) {
    std::string what = m + "!" + (name ? std::string(name) : "#" + std::to_string(ordinal));
    if (void *p = find_override(m, name)) { g_count[m].ours++; return p; }
    void *p = NULL;
    if (m == "kernelx.dll") {
        // the console's kernel: Windows has most of it under the same names
        const char *mods[] = {"kernelbase.dll", "kernel32.dll", "ntdll.dll", "advapi32.dll"};
        for (const char *k : mods) if (name && (p = (void *)GetProcAddress(system_module(k), name))) break;
    } else if (m != "<missing>" && m != "d3d11_x.dll" && m != "acphal.dll" && m != "etwplus.dll") {
        HMODULE h = system_module(m);
        if (h) p = (void *)GetProcAddress(h, name ? name : (LPCSTR)(uintptr_t)ordinal);
    }
    if (p) { g_count[m].windows++; return p; }
    g_count[m].stub++;
    return make_stub(what);
}
void *trace_wrap(const std::string &what, void *target);        // trace.cpp (GUARDIANS_TRACE=1)
void *bind_import(const std::string &m, const char *name, uint16_t ordinal) {
    return trace_wrap(m + "!" + (name ? std::string(name) : "#" + std::to_string(ordinal)), bind_import2(m, name, ordinal));
}
void binder_summary() {
    for (auto &kv : g_count)
        hlog("binder: %-40s ours %4zu  Microsoft %4zu  not implemented yet %4zu", kv.first.c_str(), kv.second.ours, kv.second.windows, kv.second.stub);
    std::string names;
    for (Stub *s : g_stubs) names += " " + s->what;
    if (!names.empty()) hlog("binder: not implemented yet:%s", names.c_str());
}
