// xaudio.cpp - XAudio2 for the game (the cinematics' sound: Bink plays through it). The game loads xaudio2_9.dll at
// run time (kernelx LoadLibraryExW) and asks for the console's entry point CreateXAudio2Object(out, flags, processor,
// reserved); Windows' xaudio2_9.dll has XAudio2Create instead. The console's IXAudio2 and voice interfaces have the
// layout of Windows' XAudio2 2.9, so the game gets Windows' XAudio2 object behind a thin wrapper: every method goes
// straight through, the first calls of each are logged, and CreateMasteringVoice falls back to the device's own
// channel count when Windows refuses the console's.
#include "host.h"
#include <xaudio2.h>

static HMODULE g_xa_module;                       // Windows' xaudio2_9.dll, as the game loaded it

struct XA {
    void **vtbl;
    IXAudio2 *real;
    volatile LONG refs;
};
static bool first(int slot) {
    static volatile LONG n[16];
    return slot >= 0 && slot < 16 && InterlockedIncrement(&n[slot]) <= 3;
}
#define REAL(s) (((XA *)(s))->real)
static HRESULT STDMETHODCALLTYPE xa_qi(void *s, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, __uuidof(IUnknown)) || IsEqualGUID(iid, __uuidof(IXAudio2))) {
        InterlockedIncrement(&((XA *)s)->refs);
        *out = s;
        return S_OK;
    }
    HRESULT hr = REAL(s)->QueryInterface(iid, out);
    if (first(0)) hlog("xaudio2: QueryInterface(%08lx-...) -> 0x%08lx", (unsigned long)iid.Data1, (unsigned long)hr);
    return hr;
}
static ULONG STDMETHODCALLTYPE xa_addref(void *s) { return (ULONG)InterlockedIncrement(&((XA *)s)->refs); }
static ULONG STDMETHODCALLTYPE xa_release(void *s) {
    XA *x = (XA *)s;
    LONG n = InterlockedDecrement(&x->refs);
    if (!n) {
        x->real->Release();
        delete x;
        hlog("xaudio2: the game released its XAudio2");
    }
    return (ULONG)n;
}
static HRESULT STDMETHODCALLTYPE xa_register(void *s, IXAudio2EngineCallback *c) { return REAL(s)->RegisterForCallbacks(c); }
static void STDMETHODCALLTYPE xa_unregister(void *s, IXAudio2EngineCallback *c) { REAL(s)->UnregisterForCallbacks(c); }
static HRESULT STDMETHODCALLTYPE xa_source(void *s, IXAudio2SourceVoice **v, const WAVEFORMATEX *f, UINT32 flags, float ratio,
                                          IXAudio2VoiceCallback *cb, const XAUDIO2_VOICE_SENDS *sends, const XAUDIO2_EFFECT_CHAIN *fx) {
    HRESULT hr = REAL(s)->CreateSourceVoice(v, f, flags, ratio, cb, sends, fx);
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 8 || FAILED(hr))
        hlog("xaudio2: CreateSourceVoice(format %#x, %u channel(s), %lu Hz, %u bits, flags %#x, ratio %g, sends %u) -> 0x%08lx",
             f ? f->wFormatTag : 0, f ? f->nChannels : 0, f ? (unsigned long)f->nSamplesPerSec : 0, f ? f->wBitsPerSample : 0, flags, ratio,
             sends ? sends->SendCount : 0, (unsigned long)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE xa_submix(void *s, IXAudio2SubmixVoice **v, UINT32 ch, UINT32 rate, UINT32 flags, UINT32 stage,
                                          const XAUDIO2_VOICE_SENDS *sends, const XAUDIO2_EFFECT_CHAIN *fx) {
    HRESULT hr = REAL(s)->CreateSubmixVoice(v, ch, rate, flags, stage, sends, fx);
    if (first(6) || FAILED(hr)) hlog("xaudio2: CreateSubmixVoice(%u channel(s), %u Hz, flags %#x, stage %u) -> 0x%08lx", ch, rate, flags, stage, (unsigned long)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE xa_master(void *s, IXAudio2MasteringVoice **v, UINT32 ch, UINT32 rate, UINT32 flags, LPCWSTR device,
                                          const XAUDIO2_EFFECT_CHAIN *fx, AUDIO_STREAM_CATEGORY cat) {
    HRESULT hr = REAL(s)->CreateMasteringVoice(v, ch, rate, flags, device, fx, cat);
    hlog("xaudio2: CreateMasteringVoice(%u channel(s), %u Hz, flags %#x, device %s, category %d) -> 0x%08lx", ch, rate, flags,
         device ? narrow(device).c_str() : "default", (int)cat, (unsigned long)hr);
    if (FAILED(hr)) {                             // the console's layout or device name: the default device as it is
        hr = REAL(s)->CreateMasteringVoice(v, XAUDIO2_DEFAULT_CHANNELS, rate, 0, NULL, fx, cat);
        hlog("xaudio2: CreateMasteringVoice with this PC's default output instead -> 0x%08lx", (unsigned long)hr);
    }
    if (SUCCEEDED(hr) && v && *v) {
        XAUDIO2_VOICE_DETAILS d = {};
        (*v)->GetVoiceDetails(&d);
        DWORD mask = 0;
        (*v)->GetChannelMask(&mask);
        hlog("xaudio2: the mastering voice: %u channel(s) at %u Hz, channel mask %#lx", d.InputChannels, d.InputSampleRate, (unsigned long)mask);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE xa_start(void *s) { HRESULT hr = REAL(s)->StartEngine(); if (first(8)) hlog("xaudio2: StartEngine -> 0x%08lx", (unsigned long)hr); return hr; }
static void STDMETHODCALLTYPE xa_stop(void *s) { if (first(9)) hlog("xaudio2: StopEngine"); REAL(s)->StopEngine(); }
static HRESULT STDMETHODCALLTYPE xa_commit(void *s, UINT32 op) { return REAL(s)->CommitChanges(op); }
static void STDMETHODCALLTYPE xa_perf(void *s, XAUDIO2_PERFORMANCE_DATA *p) { REAL(s)->GetPerformanceData(p); }
static void STDMETHODCALLTYPE xa_debug(void *s, const XAUDIO2_DEBUG_CONFIGURATION *c, void *r) { REAL(s)->SetDebugConfiguration(c, r); }
static HRESULT STDMETHODCALLTYPE xa_extra(void *) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 5) hlog("xaudio2: the game called a console-only XAudio2 method (slot 13 or later): not here");
    return E_NOTIMPL;
}
static void *g_xa_vtbl[16] = {(void *)xa_qi, (void *)xa_addref, (void *)xa_release, (void *)xa_register, (void *)xa_unregister, (void *)xa_source,
                              (void *)xa_submix, (void *)xa_master, (void *)xa_start, (void *)xa_stop, (void *)xa_commit, (void *)xa_perf,
                              (void *)xa_debug, (void *)xa_extra, (void *)xa_extra, (void *)xa_extra};

// the console's entry point: (out, flags, processor, reserved)
static HRESULT WINAPI create_xaudio2_object(void **out, UINT32 flags, UINT32 processor, void *reserved) {
    if (!out) return E_POINTER;
    *out = NULL;
    typedef HRESULT (WINAPI *create_t)(IXAudio2 **, UINT32, XAUDIO2_PROCESSOR);
    create_t create = g_xa_module ? (create_t)(void *)GetProcAddress(g_xa_module, "XAudio2Create") : NULL;
    if (!create) { hlog("xaudio2: Windows' xaudio2_9.dll has no XAudio2Create"); return E_FAIL; }
    IXAudio2 *x = NULL;
    HRESULT hr = create(&x, 0, XAUDIO2_DEFAULT_PROCESSOR);
    hlog("xaudio2: CreateXAudio2Object(flags %#x, processor %#x%s) -> Windows' XAudio2 2.9: 0x%08lx", flags, processor,
         reserved ? ", reserved set" : "", (unsigned long)hr);
    if (FAILED(hr) || !x) return FAILED(hr) ? hr : E_FAIL;
    XA *w = new XA{g_xa_vtbl, x, 1};
    *out = w;
    return S_OK;
}

// kernelx LoadLibraryExW / LoadLibraryW / GetProcAddress for the game: xaudio2_9.dll (and its debug name) is Windows'
// own, remembered, and asking it for CreateXAudio2Object gets ours
static bool is_xaudio(const wchar_t *name) {
    if (!name) return false;
    const wchar_t *b = name;
    for (const wchar_t *p = name; *p; p++) if (*p == L'\\' || *p == L'/') b = p + 1;
    return !_wcsicmp(b, L"xaudio2_9.dll") || !_wcsicmp(b, L"xaudio2_9d.dll") || !_wcsicmp(b, L"xaudio2_9") || !_wcsicmp(b, L"xaudio2_9d");
}
static HMODULE WINAPI xa_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    if (is_xaudio(name)) {
        HMODULE h = LoadLibraryExW(L"xaudio2_9.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (h) g_xa_module = h;
        hlog("xaudio2: the game loads %s: Windows' xaudio2_9.dll %s", narrow(name).c_str(), h ? "(CreateXAudio2Object is ours)" : "is missing");
        return h;
    }
    return LoadLibraryExW(name, file, flags);
}
static HMODULE WINAPI xa_LoadLibraryW(LPCWSTR name) { return xa_LoadLibraryExW(name, NULL, 0); }
static FARPROC WINAPI xa_GetProcAddress(HMODULE h, LPCSTR name) {
    if (h && h == g_xa_module && (uintptr_t)name > 0xffff) {
        if (!strcmp(name, "CreateXAudio2Object")) return (FARPROC)(void *)create_xaudio2_object;
        FARPROC p = GetProcAddress(h, name);
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 12) hlog("xaudio2: the game asks for %s: %s", name, p ? "Windows'" : "not there");
        return p;
    }
    return GetProcAddress(h, name);
}

void *xaudio_override(const std::string &m, const char *name) {
    if (!name || _stricmp(m.c_str(), "kernelx.dll")) return NULL;
    if (!strcmp(name, "LoadLibraryExW")) return (void *)xa_LoadLibraryExW;
    if (!strcmp(name, "LoadLibraryW")) return (void *)xa_LoadLibraryW;
    if (!strcmp(name, "GetProcAddress")) return (void *)xa_GetProcAddress;
    return NULL;
}
