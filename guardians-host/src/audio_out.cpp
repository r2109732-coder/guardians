// audio_out.cpp - the game's audio output devices (MMDevice API) on Windows. The game makes the device enumerator
// with CoCreateInstance; it gets ours, which forwards to Windows' and fixes what the console does differently:
// EnumAudioEndpoints takes the console's state mask 0x1f (Windows' widest is 0xf and refuses more; the game then
// used a device it had already released). The console's own extra enumerator methods are logged if called.
#include "host.h"
#include <mmdeviceapi.h>
#include <propsys.h>
#include <propvarutil.h>
// PKEY_Device_FriendlyName (functiondiscoverykeys_devpkey.h), defined here so no GUID library is needed
static const PROPERTYKEY k_friendly_name = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
// a device's name and whether it is Windows' default playback device (role eConsole)
static std::string device_text(IMMDevice *d) {
    std::string name = "?";
    IPropertyStore *ps = NULL;
    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && ps) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(k_friendly_name, &v)) && v.vt == VT_LPWSTR && v.pwszVal) name = narrow(v.pwszVal);
        PropVariantClear(&v);
        ps->Release();
    }
    bool def = false;
    LPWSTR id = NULL, did = NULL;
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dd = NULL;
    if (SUCCEEDED(d->GetId(&id)) && SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&en)) &&
        SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dd)) && SUCCEEDED(dd->GetId(&did)))
        def = id && did && !wcscmp(id, did);
    if (id) CoTaskMemFree(id);
    if (did) CoTaskMemFree(did);
    if (dd) dd->Release();
    if (en) en->Release();
    return "\"" + name + "\"" + (def ? " (Windows' default playback device)" : " (NOT the default playback device)");
}

struct Enumerator : IMMDeviceEnumerator {
    volatile LONG refs = 1;
    IMMDeviceEnumerator *real;
    explicit Enumerator(IMMDeviceEnumerator *r) : real(r) {}
    virtual ~Enumerator() { real->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        if (IsEqualGUID(iid, __uuidof(IUnknown)) || IsEqualGUID(iid, __uuidof(IMMDeviceEnumerator))) { *out = this; AddRef(); return S_OK; }
        return real->QueryInterface(iid, out);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return (ULONG)n;
    }
    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow flow, DWORD mask, IMMDeviceCollection **out) override {
        if (mask & ~DEVICE_STATEMASK_ALL) {
            static volatile LONG n;
            if (InterlockedIncrement(&n) <= 3) hlog("audio: device states %#lx asked (the console's); Windows takes %#x", mask, DEVICE_STATEMASK_ALL);
            mask &= DEVICE_STATEMASK_ALL;
        }
        HRESULT hr = real->EnumAudioEndpoints(flow, mask, out);
        static volatile LONG k;
        if (SUCCEEDED(hr) && out && *out && InterlockedIncrement(&k) <= 2) {   // what the game chooses from
            UINT n = 0;
            (*out)->GetCount(&n);
            hlog("audio: the game lists the %s devices (states %#lx): %u", flow == eRender ? "playback" : flow == eCapture ? "recording" : "audio", mask, n);
            for (UINT i = 0; i < n && i < 16; i++) {
                IMMDevice *d = NULL;
                DWORD st = 0;
                if (SUCCEEDED((*out)->Item(i, &d)) && d) {
                    d->GetState(&st);
                    hlog("audio:   %u: %s, state %#lx", i, device_text(d).c_str(), st);
                    d->Release();
                }
            }
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice **out) override {
        HRESULT hr = real->GetDefaultAudioEndpoint(flow, role, out);
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 4) hlog("audio: default %s endpoint (role %d) -> 0x%08lx", flow == eRender ? "render" : "capture", (int)role, (unsigned long)hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice **out) override { return real->GetDevice(id, out); }
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient *c) override { return real->RegisterEndpointNotificationCallback(c); }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient *c) override { return real->UnregisterEndpointNotificationCallback(c); }
    // the console's extra methods (slots 8-10): logged; nothing calls them so far
    virtual HRESULT STDMETHODCALLTYPE ConsoleMethod8(void *, void *, void *) { hlog("audio: the console enumerator's method 8 (default output and its channels) is not here yet"); return E_NOTIMPL; }
    virtual HRESULT STDMETHODCALLTYPE ConsoleMethod9(void *, void *, void *) { hlog("audio: the console enumerator's method 9 is not here yet"); return E_NOTIMPL; }
    virtual HRESULT STDMETHODCALLTYPE ConsoleMethod10(void *, void *, void *) { hlog("audio: the console enumerator's method 10 is not here yet"); return E_NOTIMPL; }
};

// CoCreateInstance for the game: the device enumerator is ours
HRESULT audio_create_instance(REFCLSID clsid, IUnknown *outer, DWORD ctx, REFIID iid, void **out, bool *handled) {
    *handled = false;
    if (!IsEqualGUID(clsid, __uuidof(MMDeviceEnumerator))) return E_NOTIMPL;
    *handled = true;
    if (!out) return E_POINTER;
    *out = NULL;
    IMMDeviceEnumerator *real = NULL;
    HRESULT hr = CoCreateInstance(clsid, outer, ctx, __uuidof(IMMDeviceEnumerator), (void **)&real);
    if (FAILED(hr)) return hr;
    Enumerator *e = new Enumerator(real);
    hr = e->QueryInterface(iid, out);
    e->Release();
    return hr;
}


// ---- the game's output streams, in every run: IAudioClient::Initialize / Start / Stop / GetService (slots 3, 10, 11,
// 14) and IAudioRenderClient::GetBuffer / ReleaseBuffer (slots 3 / 4) of the class tables all clients in the process
// share are ours. Each stream's format, Windows' answers and its level (peak / RMS of what the game wrote) are logged,
// so a session's log shows whether the game made sound and whether Windows took it. Muted test runs
// (GUARDIANS_BACKGROUND=1 or GUARDIANS_MUTE=1) also send every buffer out as silence (AUDCLNT_BUFFERFLAGS_SILENT); a test
// run that cannot be silenced within 15 s ends itself rather than play sound.
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <cmath>
typedef HRESULT (STDMETHODCALLTYPE *release_buffer_t)(IAudioRenderClient *, UINT32, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *get_buffer_t)(IAudioRenderClient *, UINT32, BYTE **);
typedef HRESULT (STDMETHODCALLTYPE *initialize_t)(IAudioClient *, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX *, LPCGUID);
typedef HRESULT (STDMETHODCALLTYPE *start_t)(IAudioClient *);
typedef HRESULT (STDMETHODCALLTYPE *get_service_t)(IAudioClient *, REFIID, void **);
typedef HRESULT (STDMETHODCALLTYPE *activate_t)(IMMDevice *, REFIID, DWORD, PROPVARIANT *, void **);
static HRESULT STDMETHODCALLTYPE meter_activate(IMMDevice *d, REFIID iid, DWORD ctx, PROPVARIANT *pv, void **out);
// The hooked class tables, each with its own original functions by slot: Windows' routed default-device clients (below)
// may be other classes than the plain ones.
static struct HookedVt { void **vt; void *orig[16]; } g_hvt[12];
static int g_nhvt;
static SRWLOCK g_hvt_lock = SRWLOCK_INIT;
static void *orig_fn(void *obj, int slot) {
    void **vt = *(void ***)obj;
    void *f = NULL;
    AcquireSRWLockShared(&g_hvt_lock);
    for (int i = 0; i < g_nhvt && !f; i++) if (g_hvt[i].vt == vt) f = g_hvt[i].orig[slot];
    ReleaseSRWLockShared(&g_hvt_lock);
    return f ? f : vt[slot];
}
static bool hook_slot(void **vt, int slot, void *fn) {
    bool ok = false;
    AcquireSRWLockExclusive(&g_hvt_lock);
    HookedVt *h = NULL;
    for (int i = 0; i < g_nhvt && !h; i++) if (g_hvt[i].vt == vt) h = &g_hvt[i];
    if (!h && g_nhvt < 12) { h = &g_hvt[g_nhvt++]; memset((void *)h, 0, sizeof *h); h->vt = vt; }
    if (h) {
        DWORD old;
        if (vt[slot] == fn) ok = true;
        else if (VirtualProtect(&vt[slot], 8, PAGE_READWRITE, &old)) {
            h->orig[slot] = vt[slot];
            vt[slot] = fn;
            VirtualProtect(&vt[slot], 8, old, &old);
            ok = vt[slot] == fn;
        }
    }
    ReleaseSRWLockExclusive(&g_hvt_lock);
    return ok;
}
static HRESULT STDMETHODCALLTYPE meter_initialize(IAudioClient *c, AUDCLNT_SHAREMODE mode, DWORD flags, REFERENCE_TIME dur, REFERENCE_TIME per,
                                                  const WAVEFORMATEX *f, LPCGUID session);
static HRESULT STDMETHODCALLTYPE meter_start(IAudioClient *c);
static HRESULT STDMETHODCALLTYPE meter_stop(IAudioClient *c);
static HRESULT STDMETHODCALLTYPE meter_get_service(IAudioClient *c, REFIID iid, void **out);
static HRESULT STDMETHODCALLTYPE meter_get_buffer(IAudioRenderClient *c, UINT32 n, BYTE **data);
static HRESULT STDMETHODCALLTYPE meter_release_buffer(IAudioRenderClient *c, UINT32 n, DWORD flags);
static bool hook_client(void *ac) {
    void **vt = *(void ***)ac;
    bool a = hook_slot(vt, 3, (void *)meter_initialize), b = hook_slot(vt, 10, (void *)meter_start), c = hook_slot(vt, 11, (void *)meter_stop),
         d = hook_slot(vt, 14, (void *)meter_get_service);
    return a && b && c && d;
}
static bool hook_render(void *rc) {
    void **vt = *(void ***)rc;
    bool a = hook_slot(vt, 3, (void *)meter_get_buffer), b = hook_slot(vt, 4, (void *)meter_release_buffer);
    return a && b;
}
static bool g_silence;                          // muted run
static volatile LONG64 g_buffers;
static SRWLOCK g_meter_lock = SRWLOCK_INIT;
struct Fmt { int channels, bits; bool is_float; unsigned rate; };
static Fmt g_mix = {2, 32, true, 48000};        // the device's mix format (streams made before ours was seen)
// each stream: its audio client and render client, format, the level since the last line
static struct Stream {
    IAudioClient *ac; IAudioRenderClient *rc; Fmt f; BYTE *pending;
    double peak, sum2; uint64_t count, buffers, silent_flagged; bool started, held;
} g_st[8];
static int g_nst;
static Stream *stream_of_ac(IAudioClient *c, bool make) {    // (meter lock held)
    for (int i = 0; i < g_nst; i++) if (g_st[i].ac == c) return &g_st[i];
    if (!make || g_nst == 8) return NULL;
    Stream *s = &g_st[g_nst++];
    memset((void *)s, 0, sizeof *s);
    s->ac = c; s->f = g_mix;
    return s;
}
static Stream *stream_of_rc(IAudioRenderClient *c) {         // (meter lock held)
    for (int i = 0; i < g_nst; i++) if (g_st[i].rc == c) return &g_st[i];
    if (g_nst == 8) return NULL;                              // (a client made through another path: the mix format)
    Stream *s = &g_st[g_nst++];
    memset((void *)s, 0, sizeof *s);
    s->rc = c; s->f = g_mix;
    return s;
}
static wchar_t g_capture_path[MAX_PATH];         // GUARDIANS_AUDIO_CAPTURE: one file per output stream (<path>.<n>)
static HANDLE g_capture[8];
static HANDLE capture_for(int i) {                // (meter lock held)
    if (!g_capture_path[0] || i < 0 || i >= 8) return INVALID_HANDLE_VALUE;
    if (!g_capture[i]) {
        wchar_t p[MAX_PATH + 8];
        swprintf(p, MAX_PATH + 8, L"%ls.%d", g_capture_path, i);
        g_capture[i] = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        hlog("audio: output stream %d captured to %s", i, narrow(p).c_str());
    }
    return g_capture[i];
}
static Fmt fmt_of(const WAVEFORMATEX *f) {
    bool fl = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) fl = ((const WAVEFORMATEXTENSIBLE *)f)->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT;
    return {f->nChannels, f->wBitsPerSample, fl, (unsigned)f->nSamplesPerSec};
}
static HRESULT STDMETHODCALLTYPE meter_initialize(IAudioClient *c, AUDCLNT_SHAREMODE mode, DWORD flags, REFERENCE_TIME dur, REFERENCE_TIME per,
                                                  const WAVEFORMATEX *f, LPCGUID session) {
    // the game's own shared streams: Windows converts the format when it differs from the device's (a routed stream can move to
    // a device with another mix format)
    if (mode == AUDCLNT_SHAREMODE_SHARED && find_image((uint64_t)__builtin_return_address(0)))
        flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    HRESULT hr = ((initialize_t)orig_fn(c, 3))(c, mode, flags, dur, per, f, session);
    int n = -1;
    if (f) {
        AcquireSRWLockExclusive(&g_meter_lock);
        if (Stream *s = stream_of_ac(c, true)) {
            s->f = fmt_of(f); n = (int)(s - g_st);
            if (SUCCEEDED(hr) && !s->held) { c->AddRef(); s->held = true; }   // (kept for the volume lines)
        }
        ReleaseSRWLockExclusive(&g_meter_lock);
        Fmt x = fmt_of(f);
        char sess[48] = "the process's own session";
        if (session && !IsEqualGUID(*session, GUID_NULL))
            snprintf(sess, sizeof sess, "session {%08lx-%04x-%04x-...}", (unsigned long)session->Data1, session->Data2, session->Data3);
        hlog("audio: output stream %d (client %p): %u channel(s), %u Hz, %u-bit %s, %s mode, flags %#lx, buffer %.1f ms, %s -> Initialize 0x%08lx%s", n, (void *)c,
             x.channels, x.rate, x.bits, x.is_float ? "float" : "integer", mode == AUDCLNT_SHAREMODE_EXCLUSIVE ? "exclusive" : "shared",
             (unsigned long)flags, dur / 10000.0, sess, (unsigned long)hr, FAILED(hr) ? " (Windows refused it: this stream plays nothing)" : "");
    }
    return hr;
}
// The game's sound follows Windows' default playback device. A console's output never changes, so the game opens the
// default device once and keeps it; on a PC the default moves (headphones connected or switched off, a controller or a
// display that becomes the default) and the game's sound stayed on the old device while XAudio2 (the cinematics) moved
// on: the user heard the cinematics only. The game's audio client on the default device is ours (GameClient): it
// forwards to a plain client on the current default device and, when Windows names another default (or the device
// goes away), opens the new one with the game's own settings (format, flags, buffer, event, properties) and carries on
// there, at the game's next padding / buffer call. (Windows' own routed default-device stream made the game write
// silence: its clients answer differently.) GUARDIANS_AUDIO_FOLLOW=0: the device as the game opened it;
// GUARDIANS_AUDIO_SWAP_AT=<s> (test): one move at that time, to the same default device.
static volatile LONG g_default_changed;           // set by the notification client, taken by GameClient
struct DefaultWatch : IMMNotificationClient {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **o) override {
        if (!o) return E_POINTER;
        if (IsEqualGUID(iid, __uuidof(IUnknown)) || IsEqualGUID(iid, __uuidof(IMMNotificationClient))) { *o = this; return S_OK; }
        *o = NULL;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR id) override {
        if (flow == eRender && role == eConsole) {
            InterlockedExchange(&g_default_changed, 1);
            hlog("audio: Windows' default playback device changed%s", id ? "" : " (none now)");
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
static DefaultWatch g_watch;
static void watch_default_start() {               // (once; the enumerator is kept for the process's life)
    static volatile LONG once;
    if (InterlockedExchange(&once, 1)) return;
    IMMDeviceEnumerator *en = NULL;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&en)))
        en->RegisterEndpointNotificationCallback(&g_watch);
}
static const GUID k_iac2 = {0x726778cd, 0xf60a, 0x4eda, {0x82, 0xde, 0xe4, 0x76, 0x10, 0xcd, 0x78, 0xaa}};
static const GUID k_iac3 = {0x7ed4ee07, 0x8e67, 0x4cd4, {0x8c, 0x1a, 0x2b, 0x7a, 0x59, 0x87, 0xad, 0x42}};
struct GameClient;
struct GameRender : IAudioRenderClient {
    GameClient *owner;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **o) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT32 n, BYTE **data) override;
    HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 n, DWORD flags) override;
};
struct GameClient : IAudioClient3 {
    volatile LONG refs = 1;
    SRWLOCK lock = SRWLOCK_INIT;
    IMMDevice *dev = NULL;                        // the device in use
    IAudioClient *in = NULL;                      // its client, and its render client once asked for
    IAudioRenderClient *rin = NULL;
    GameRender render;
    // the game's settings, applied again on a new device
    bool inited = false, shared_init = false, started = false, props_set = false;
    AUDCLNT_SHAREMODE mode = AUDCLNT_SHAREMODE_SHARED;
    DWORD flags = 0;
    REFERENCE_TIME dur = 0, per = 0;
    UINT32 period_frames = 0;
    std::vector<uint8_t> fmt;
    GUID session = {};
    bool has_session = false;
    HANDLE event = NULL;
    AudioClientProperties props = {};
    UINT32 game_size = 0;                         // the buffer size the game was told first (padding is reported against it)
    UINT32 used = 0;                              // methods the game has called (logged the first time)
    double next_try = 0;
    explicit GameClient(IMMDevice *d, IAudioClient *c) : dev(d), in(c) { dev->AddRef(); render.owner = this; }
    virtual ~GameClient() {
        if (rin) rin->Release();
        if (in) in->Release();
        if (dev) dev->Release();
    }
    void first(int bit, const char *name) {
        if (!(used & (1u << bit))) { used |= 1u << bit; hlog("audio: the game's stream: %s", name); }
    }
    // a new default device (or this one gone): the stream opened there with the game's settings (lock held)
    bool move(bool invalidated) {
        LARGE_INTEGER t, f;
        QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
        double now = (double)t.QuadPart / f.QuadPart;
        if (!inited || now < next_try) return false;
        next_try = now + 1.0;
        IMMDeviceEnumerator *en = NULL;
        IMMDevice *nd = NULL;
        IAudioClient *nc = NULL;
        IAudioRenderClient *nr = NULL;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&en);
        if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &nd);
        if (SUCCEEDED(hr) && !invalidated) {      // the same device still: nothing to do (unless the test asks for it)
            LPWSTR a = NULL, b = NULL;
            bool same = SUCCEEDED(dev->GetId(&a)) && SUCCEEDED(nd->GetId(&b)) && !wcscmp(a, b);
            if (a) CoTaskMemFree(a);
            if (b) CoTaskMemFree(b);
            if (same && !g_swap_test) { nd->Release(); en->Release(); next_try = 0; return false; }
        }
        if (SUCCEEDED(hr)) hr = ((activate_t)orig_fn(nd, 3))(nd, __uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&nc);
        if (SUCCEEDED(hr) && props_set) {
            IAudioClient2 *c2 = NULL;
            if (SUCCEEDED(nc->QueryInterface(k_iac2, (void **)&c2)) && c2) { c2->SetClientProperties(&props); c2->Release(); }
        }
        if (SUCCEEDED(hr)) {
            if (shared_init) {
                IAudioClient3 *c3 = NULL;
                hr = nc->QueryInterface(k_iac3, (void **)&c3);
                if (SUCCEEDED(hr)) { hr = c3->InitializeSharedAudioStream(flags, period_frames, (const WAVEFORMATEX *)fmt.data(), has_session ? &session : NULL); c3->Release(); }
            } else hr = nc->Initialize(mode, flags, dur, per, (const WAVEFORMATEX *)fmt.data(), has_session ? &session : NULL);
        }
        if (SUCCEEDED(hr) && event) hr = nc->SetEventHandle(event);
        if (SUCCEEDED(hr) && rin) hr = nc->GetService(__uuidof(IAudioRenderClient), (void **)&nr);
        if (SUCCEEDED(hr) && started) hr = nc->Start();
        if (SUCCEEDED(hr)) {
            if (started && in) in->Stop();
            if (rin) rin->Release();
            in->Release();
            dev->Release();
            in = nc; rin = nr; dev = nd;
            nd = NULL; nc = NULL; nr = NULL;
            hlog("audio: the game's sound moved to %s%s", device_text(dev).c_str(), invalidated ? " (the old device went away)" : "");
        } else hlog("audio: the game's sound could not move to the new default device (0x%08lx): it stays where it was", (unsigned long)hr);
        if (nr) nr->Release();
        if (nc) nc->Release();
        if (nd) nd->Release();
        if (en) en->Release();
        return SUCCEEDED(hr);
    }
    bool check(HRESULT last) {                    // (lock held) at the game's padding / buffer calls
        bool inv = last == AUDCLNT_E_DEVICE_INVALIDATED;
        bool moved = (inv || InterlockedExchange(&g_default_changed, 0) || g_swap_test) && move(inv);
        g_swap_test = false;
        return moved;
    }
    static volatile bool g_swap_test;
    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **o) override {
        if (!o) return E_POINTER;
        if (IsEqualGUID(iid, __uuidof(IUnknown)) || IsEqualGUID(iid, __uuidof(IAudioClient)) || IsEqualGUID(iid, k_iac2) || IsEqualGUID(iid, k_iac3)) {
            if (!IsEqualGUID(iid, __uuidof(IUnknown)) && !IsEqualGUID(iid, __uuidof(IAudioClient))) first(20, IsEqualGUID(iid, k_iac3) ? "IAudioClient3 asked for" : "IAudioClient2 asked for");
            *o = (IAudioClient3 *)this; AddRef(); return S_OK;
        }
        AcquireSRWLockShared(&lock);
        HRESULT hr = in->QueryInterface(iid, o);  // (other interfaces: the current device's client's)
        ReleaseSRWLockShared(&lock);
        return hr;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override { LONG n = InterlockedDecrement(&refs); if (!n) delete this; return (ULONG)n; }
    // IAudioClient
    HRESULT STDMETHODCALLTYPE Initialize(AUDCLNT_SHAREMODE m, DWORD fl, REFERENCE_TIME d, REFERENCE_TIME p, const WAVEFORMATEX *f, LPCGUID s) override {
        AcquireSRWLockExclusive(&lock);
        first(0, "Initialize");
        if (m == AUDCLNT_SHAREMODE_SHARED) fl |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        HRESULT hr = in->Initialize(m, fl, d, p, f, s);
        if (SUCCEEDED(hr) && f) {
            inited = true; mode = m; flags = fl; dur = d; per = p;
            fmt.assign((const uint8_t *)f, (const uint8_t *)f + sizeof(WAVEFORMATEX) + f->cbSize);
            has_session = s && !IsEqualGUID(*s, GUID_NULL);
            if (has_session) session = *s;
        }
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32 *n) override {
        AcquireSRWLockShared(&lock);
        HRESULT hr = in->GetBufferSize(n);
        ReleaseSRWLockShared(&lock);
        if (SUCCEEDED(hr) && n && !game_size) game_size = *n;
        first(1, "GetBufferSize");
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetStreamLatency(REFERENCE_TIME *l) override {
        first(2, "GetStreamLatency");
        AcquireSRWLockShared(&lock); HRESULT hr = in->GetStreamLatency(l); ReleaseSRWLockShared(&lock); return hr;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32 *pad) override {
        AcquireSRWLockExclusive(&lock);
        first(3, "GetCurrentPadding");
        HRESULT hr = in->GetCurrentPadding(pad);
        if (check(hr)) hr = in->GetCurrentPadding(pad);   // (after a move: the new device's)
        if (SUCCEEDED(hr) && pad && game_size) {    // against the size the game was told
            UINT32 size = 0;
            if (SUCCEEDED(in->GetBufferSize(&size)) && size != game_size) {
                int64_t p = (int64_t)*pad + (int64_t)game_size - (int64_t)size;
                *pad = (UINT32)(p < 0 ? 0 : p > (int64_t)game_size ? game_size : p);
            }
        }
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE IsFormatSupported(AUDCLNT_SHAREMODE m, const WAVEFORMATEX *f, WAVEFORMATEX **closest) override {
        first(4, "IsFormatSupported");
        AcquireSRWLockShared(&lock); HRESULT hr = in->IsFormatSupported(m, f, closest); ReleaseSRWLockShared(&lock); return hr;
    }
    HRESULT STDMETHODCALLTYPE GetMixFormat(WAVEFORMATEX **f) override {
        first(5, "GetMixFormat");
        AcquireSRWLockShared(&lock); HRESULT hr = in->GetMixFormat(f); ReleaseSRWLockShared(&lock); return hr;
    }
    HRESULT STDMETHODCALLTYPE GetDevicePeriod(REFERENCE_TIME *d, REFERENCE_TIME *m) override {
        first(6, "GetDevicePeriod");
        AcquireSRWLockShared(&lock); HRESULT hr = in->GetDevicePeriod(d, m); ReleaseSRWLockShared(&lock); return hr;
    }
    HRESULT STDMETHODCALLTYPE Start() override {
        AcquireSRWLockExclusive(&lock);
        first(7, "Start");
        HRESULT hr = in->Start();
        if (SUCCEEDED(hr)) started = true;
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Stop() override {
        AcquireSRWLockExclusive(&lock);
        first(8, "Stop");
        HRESULT hr = in->Stop();
        started = false;
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Reset() override {
        first(9, "Reset");
        AcquireSRWLockShared(&lock); HRESULT hr = in->Reset(); ReleaseSRWLockShared(&lock); return hr;
    }
    HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE e) override {
        AcquireSRWLockExclusive(&lock);
        first(10, "SetEventHandle");
        HRESULT hr = in->SetEventHandle(e);
        if (SUCCEEDED(hr)) event = e;
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetService(REFIID iid, void **o) override {
        AcquireSRWLockExclusive(&lock);
        HRESULT hr;
        if (IsEqualGUID(iid, __uuidof(IAudioRenderClient))) {
            first(11, "its render client");
            if (!rin) hr = in->GetService(iid, (void **)&rin);
            else hr = S_OK;
            if (SUCCEEDED(hr) && o) { *o = &render; AddRef(); }
        } else {                                  // (the volume / clock interfaces: the current device's; they do not move)
            first(12, IsEqualGUID(iid, __uuidof(IAudioClock)) ? "IAudioClock (stays with the first device)" : "another service (stays with the first device)");
            hr = in->GetService(iid, o);
        }
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    // IAudioClient2
    HRESULT STDMETHODCALLTYPE IsOffloadCapable(AUDIO_STREAM_CATEGORY c, BOOL *o) override {
        first(13, "IsOffloadCapable");
        IAudioClient2 *c2 = NULL;
        AcquireSRWLockShared(&lock);
        HRESULT hr = in->QueryInterface(k_iac2, (void **)&c2);
        if (SUCCEEDED(hr)) { hr = c2->IsOffloadCapable(c, o); c2->Release(); }
        ReleaseSRWLockShared(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetClientProperties(const AudioClientProperties *p) override {
        first(14, "SetClientProperties");
        IAudioClient2 *c2 = NULL;
        AcquireSRWLockExclusive(&lock);
        HRESULT hr = in->QueryInterface(k_iac2, (void **)&c2);
        if (SUCCEEDED(hr)) { hr = c2->SetClientProperties(p); c2->Release(); }
        if (SUCCEEDED(hr) && p) { props = *p; props_set = true; }
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBufferSizeLimits(const WAVEFORMATEX *f, BOOL ev, REFERENCE_TIME *mn, REFERENCE_TIME *mx) override {
        first(15, "GetBufferSizeLimits");
        IAudioClient2 *c2 = NULL;
        AcquireSRWLockShared(&lock);
        HRESULT hr = in->QueryInterface(k_iac2, (void **)&c2);
        if (SUCCEEDED(hr)) { hr = c2->GetBufferSizeLimits(f, ev, mn, mx); c2->Release(); }
        ReleaseSRWLockShared(&lock);
        return hr;
    }
    // IAudioClient3
    HRESULT STDMETHODCALLTYPE GetSharedModeEnginePeriod(const WAVEFORMATEX *f, UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d) override {
        first(16, "GetSharedModeEnginePeriod");
        IAudioClient3 *c3 = NULL;
        AcquireSRWLockShared(&lock);
        HRESULT hr = in->QueryInterface(k_iac3, (void **)&c3);
        if (SUCCEEDED(hr)) { hr = c3->GetSharedModeEnginePeriod(f, a, b, c, d); c3->Release(); }
        ReleaseSRWLockShared(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentSharedModeEnginePeriod(WAVEFORMATEX **f, UINT32 *p) override {
        first(17, "GetCurrentSharedModeEnginePeriod");
        IAudioClient3 *c3 = NULL;
        AcquireSRWLockShared(&lock);
        HRESULT hr = in->QueryInterface(k_iac3, (void **)&c3);
        if (SUCCEEDED(hr)) { hr = c3->GetCurrentSharedModeEnginePeriod(f, p); c3->Release(); }
        ReleaseSRWLockShared(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE InitializeSharedAudioStream(DWORD fl, UINT32 pf, const WAVEFORMATEX *f, LPCGUID s) override {
        first(18, "InitializeSharedAudioStream");
        IAudioClient3 *c3 = NULL;
        AcquireSRWLockExclusive(&lock);
        fl |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        HRESULT hr = in->QueryInterface(k_iac3, (void **)&c3);
        if (SUCCEEDED(hr)) { hr = c3->InitializeSharedAudioStream(fl, pf, f, s); c3->Release(); }
        if (SUCCEEDED(hr) && f) {
            inited = true; shared_init = true; flags = fl; period_frames = pf;
            fmt.assign((const uint8_t *)f, (const uint8_t *)f + sizeof(WAVEFORMATEX) + f->cbSize);
            has_session = s && !IsEqualGUID(*s, GUID_NULL);
            if (has_session) session = *s;
        }
        ReleaseSRWLockExclusive(&lock);
        return hr;
    }
};
volatile bool GameClient::g_swap_test;
HRESULT STDMETHODCALLTYPE GameRender::QueryInterface(REFIID iid, void **o) {
    if (!o) return E_POINTER;
    if (IsEqualGUID(iid, __uuidof(IUnknown)) || IsEqualGUID(iid, __uuidof(IAudioRenderClient))) { *o = this; AddRef(); return S_OK; }
    *o = NULL;
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE GameRender::AddRef() { return owner->AddRef(); }
ULONG STDMETHODCALLTYPE GameRender::Release() { return owner->Release(); }
HRESULT STDMETHODCALLTYPE GameRender::GetBuffer(UINT32 n, BYTE **data) {
    AcquireSRWLockExclusive(&owner->lock);
    HRESULT hr = owner->rin ? owner->rin->GetBuffer(n, data) : AUDCLNT_E_NOT_INITIALIZED;
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {    // the device went away: the stream moves, then the buffer from there
        if (owner->check(hr)) hr = owner->rin ? owner->rin->GetBuffer(n, data) : AUDCLNT_E_NOT_INITIALIZED;
    }
    ReleaseSRWLockExclusive(&owner->lock);
    return hr;
}
HRESULT STDMETHODCALLTYPE GameRender::ReleaseBuffer(UINT32 n, DWORD flags) {
    AcquireSRWLockShared(&owner->lock);
    HRESULT hr = owner->rin ? owner->rin->ReleaseBuffer(n, flags) : AUDCLNT_E_NOT_INITIALIZED;
    ReleaseSRWLockShared(&owner->lock);
    return hr;
}
static void swap_test_start() {                   // GUARDIANS_AUDIO_SWAP_AT=<s> (test): one move to the same device
    wchar_t v[16];
    if (!GetEnvironmentVariableW(L"GUARDIANS_AUDIO_SWAP_AT", v, 16)) return;
    static DWORD ms;
    ms = (DWORD)(_wtof(v) * 1000);
    HANDLE t = CreateThread(NULL, 0, [](void *) -> DWORD {
        Sleep(ms);
        hlog("audio: test: the game's stream moves now (GUARDIANS_AUDIO_SWAP_AT)");
        GameClient::g_swap_test = true;
        return 0;
    }, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
static bool is_default_render(IMMDevice *d) {
    LPWSTR id = NULL, did = NULL;
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dd = NULL;
    bool def = false;
    if (SUCCEEDED(d->GetId(&id)) && SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&en)) &&
        SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dd)) && SUCCEEDED(dd->GetId(&did)))
        def = id && did && !wcscmp(id, did);
    if (id) CoTaskMemFree(id);
    if (did) CoTaskMemFree(did);
    if (dd) dd->Release();
    if (en) en->Release();
    return def;
}
static HRESULT STDMETHODCALLTYPE meter_activate(IMMDevice *d, REFIID iid, DWORD ctx, PROPVARIANT *pv, void **out) {
    bool client_iid = IsEqualGUID(iid, __uuidof(IAudioClient)) || IsEqualGUID(iid, k_iac2) || IsEqualGUID(iid, k_iac3);
    static int follow = -1;
    if (follow < 0) { wchar_t v[8]; follow = !(GetEnvironmentVariableW(L"GUARDIANS_AUDIO_FOLLOW", v, 8) && v[0] == L'0'); }
    if (follow && client_iid && out && find_image((uint64_t)__builtin_return_address(0)) && is_default_render(d)) {   // the game's own call
        IAudioClient *c = NULL;
        HRESULT hr = ((activate_t)orig_fn(d, 3))(d, __uuidof(IAudioClient), ctx, pv, (void **)&c);
        if (FAILED(hr) || !c) return hr;
        watch_default_start();
        swap_test_start();
        GameClient *g = new GameClient(d, c);
        hr = g->QueryInterface(iid, out);
        g->Release();
        hlog("audio: the game's stream opened on %s; it follows Windows' default playback device", device_text(d).c_str());
        return hr;
    }
    HRESULT hr = ((activate_t)orig_fn(d, 3))(d, iid, ctx, pv, out);
    if (SUCCEEDED(hr) && out && *out && client_iid) {
        static volatile LONG k;
        if (InterlockedIncrement(&k) <= 16) hlog("audio: an audio client %p opened on %s", *out, device_text(d).c_str());
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE meter_get_service(IAudioClient *c, REFIID iid, void **out) {
    HRESULT hr = ((get_service_t)orig_fn(c, 14))(c, iid, out);
    if (SUCCEEDED(hr) && out && *out && IsEqualGUID(iid, __uuidof(IAudioRenderClient))) {
        AcquireSRWLockExclusive(&g_meter_lock);
        if (Stream *s = stream_of_ac(c, true)) s->rc = (IAudioRenderClient *)*out;
        ReleaseSRWLockExclusive(&g_meter_lock);
        if (!hook_render(*out) && g_silence) {
            hlog("audio: a muted run's render client could not be silenced: ending it");
            TerminateProcess(GetCurrentProcess(), 3);
        }
    } else if (!IsEqualGUID(iid, __uuidof(IAudioRenderClient)) && find_image((uint64_t)__builtin_return_address(0))) {   // the game's volume / clock / session interfaces (logged)
        static volatile LONG k;
        if (InterlockedIncrement(&k) <= 16) {
            const char *what = IsEqualGUID(iid, __uuidof(ISimpleAudioVolume)) ? "ISimpleAudioVolume (the session's volume)"
                             : IsEqualGUID(iid, __uuidof(IAudioStreamVolume)) ? "IAudioStreamVolume (this stream's channel volumes)"
                             : IsEqualGUID(iid, __uuidof(IChannelAudioVolume)) ? "IChannelAudioVolume (the session's channel volumes)"
                             : IsEqualGUID(iid, __uuidof(IAudioClock)) ? "IAudioClock" : IsEqualGUID(iid, __uuidof(IAudioSessionControl)) ? "IAudioSessionControl" : "another interface";
            AcquireSRWLockExclusive(&g_meter_lock);
            Stream *s = stream_of_ac(c, false);
            int n = s ? (int)(s - g_st) : -1;
            ReleaseSRWLockExclusive(&g_meter_lock);
            hlog("audio: output stream %d: the game asks for %s -> 0x%08lx", n, what, (unsigned long)hr);
        }
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE meter_start(IAudioClient *c) {
    HRESULT hr = ((start_t)orig_fn(c, 10))(c);
    AcquireSRWLockExclusive(&g_meter_lock);
    Stream *s = stream_of_ac(c, false);
    int n = s ? (int)(s - g_st) : -1;
    bool first = s && !s->started;
    if (s) s->started = true;
    ReleaseSRWLockExclusive(&g_meter_lock);
    if (first || FAILED(hr)) hlog("audio: output stream %d started -> 0x%08lx", n, (unsigned long)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE meter_stop(IAudioClient *c) {
    HRESULT hr = ((start_t)orig_fn(c, 11))(c);
    static volatile LONG k;
    if (InterlockedIncrement(&k) <= 8) {
        AcquireSRWLockExclusive(&g_meter_lock);
        Stream *s = stream_of_ac(c, false);
        int n = s ? (int)(s - g_st) : -1;
        ReleaseSRWLockExclusive(&g_meter_lock);
        hlog("audio: output stream %d stopped -> 0x%08lx", n, (unsigned long)hr);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE meter_get_buffer(IAudioRenderClient *c, UINT32 n, BYTE **data) {
    HRESULT hr = ((get_buffer_t)orig_fn(c, 3))(c, n, data);
    if (SUCCEEDED(hr) && data) {
        AcquireSRWLockExclusive(&g_meter_lock);
        if (Stream *s = stream_of_rc(c)) s->pending = *data;
        ReleaseSRWLockExclusive(&g_meter_lock);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE meter_release_buffer(IAudioRenderClient *c, UINT32 n, DWORD flags) {
    InterlockedIncrement64(&g_buffers);
    AcquireSRWLockExclusive(&g_meter_lock);
    if (Stream *s = stream_of_rc(c)) {
        BYTE *data = s->pending;
        s->pending = NULL;
        s->buffers++;
        size_t samples = (size_t)n * s->f.channels;
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) s->silent_flagged++;
        if (data && n && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
            const Fmt &f = s->f;
            for (size_t i = 0; i < samples; i++) {
                double v = f.is_float && f.bits == 32 ? ((const float *)data)[i] : f.bits == 16 ? ((const int16_t *)data)[i] / 32768.0 : 0.0;
                double a = v < 0 ? -v : v;
                if (a > s->peak) s->peak = a;
                s->sum2 += v * v;
            }
            HANDLE cf = capture_for((int)(s - g_st));
            if (cf != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(cf, data, (DWORD)(samples * (f.bits / 8)), &w, NULL); }
        }
        s->count += samples;                      // (silence counts towards the RMS)
    }
    ReleaseSRWLockExclusive(&g_meter_lock);
    return ((release_buffer_t)orig_fn(c, 4))(c, n, g_silence ? flags | AUDCLNT_BUFFERFLAGS_SILENT : flags);
}
static const char *hooks_try() {
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *ac = NULL;
    IAudioRenderClient *rc = NULL;
    WAVEFORMATEX *fmt = NULL;
    const char *why = "no audio device enumerator";
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&en))) {
        why = "no default playback device";
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) {
            why = "no audio client";
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&ac)) && SUCCEEDED(ac->GetMixFormat(&fmt))) {
                why = "the audio client did not start";
                g_mix = fmt_of(fmt);
                if (SUCCEEDED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 200000, 0, fmt, NULL)) &&
                    SUCCEEDED(ac->GetService(__uuidof(IAudioRenderClient), (void **)&rc))) {
                    bool ok = hook_slot(*(void ***)dev, 3, (void *)meter_activate);
                    ok = hook_client(ac) && ok;
                    ok = hook_render(rc) && ok;
                    why = ok ? NULL : "the clients' tables could not be written";
                    if (!why)
                        hlog("audio: the default playback device's mix format: %u channel(s), %u Hz, %u-bit %s", g_mix.channels, g_mix.rate, g_mix.bits,
                             g_mix.is_float ? "float" : "integer");
                }
            }
        }
    }
    if (rc) rc->Release();
    if (fmt) CoTaskMemFree(fmt);
    if (ac) ac->Release();
    if (dev) dev->Release();
    if (en) en->Release();
    return why;
}
static HANDLE g_hooked_event;
static DWORD WINAPI meter_thread(void *) {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    const char *why = NULL;
    for (int i = 0; i < 750 && (why = hooks_try()) != NULL; i++) {
        // (a muted run on a PC without a playback device plays nothing: it goes on, and is silenced once a device appears)
        if (g_silence && !strcmp(why, "no default playback device")) {
            if (i == 0) hlog("audio: muted run: no playback device now; looked for all the time, silenced as soon as there is one");
            i = 1;
        }
        Sleep(20);
    }
    if (!why) SetEvent(g_hooked_event);
    if (why) {
        if (g_silence) {
            hlog("audio: a muted run could not be silenced for 15 s (%s): ending it", why);
            TerminateProcess(GetCurrentProcess(), 3);
        } else hlog("audio: the output streams cannot be measured (%s)", why);
        return 0;
    }
    if (g_silence) hlog("audio: muted run: everything the game plays goes out as silence (its level is logged every 10 s)");
    wchar_t cap[MAX_PATH];
    if (GetEnvironmentVariableW(L"GUARDIANS_AUDIO_CAPTURE", cap, MAX_PATH)) {
        wcsncpy(g_capture_path, cap, MAX_PATH - 1);
        hlog("audio: the game's output streams are captured to %s.<n> (raw samples, one file per stream)", narrow(cap).c_str());
    }
    // a line per stream every 10 s (muted runs) / 30 s (play: only when a stream's level class changed - silent, quiet, sound)
    int every = g_silence ? 10 : 30;
    int last_class[8];
    for (int &k : last_class) k = -1;
    for (int tick = 1;; tick++) {
        Sleep(every * 1000);
        struct Line { int n; double peak, rms; uint64_t buffers, silent; Fmt f; IAudioClient *ac; } ln[8];
        int nl = 0;
        AcquireSRWLockExclusive(&g_meter_lock);
        for (int i = 0; i < g_nst; i++) {
            Stream &s = g_st[i];
            if (!s.buffers) continue;
            ln[nl++] = {i, s.peak, s.count ? sqrt(s.sum2 / (double)s.count) : 0, s.buffers, s.silent_flagged, s.f, s.held ? s.ac : NULL};
            s.peak = s.sum2 = 0;
            s.count = s.buffers = s.silent_flagged = 0;
        }
        ReleaseSRWLockExclusive(&g_meter_lock);
        for (int k = 0; k < nl; k++) {
            const Line &l = ln[k];
            int cls = l.peak < 1e-5 ? 0 : l.rms < 0.002 ? 1 : 2;
            if (!g_silence && cls == last_class[l.n] && tick % 10) continue;   // (play sessions: changes, and every 5 min)
            last_class[l.n] = cls;
            // what Windows applies after the game's samples: the session's volume / mute and this stream's channel volumes
            char vol[160] = "";
            if (l.ac) {
                get_service_t gs = (get_service_t)orig_fn(l.ac, 14);
                ISimpleAudioVolume *sv = NULL;
                IAudioStreamVolume *st = NULL;
                int o = 0;
                if (SUCCEEDED(gs(l.ac, __uuidof(ISimpleAudioVolume), (void **)&sv)) && sv) {
                    float m = -1; BOOL mute = FALSE;
                    sv->GetMasterVolume(&m); sv->GetMute(&mute);
                    o += snprintf(vol + o, sizeof vol - o, "; session volume %.2f%s", m, mute ? " MUTED" : "");
                    sv->Release();
                }
                if (SUCCEEDED(gs(l.ac, __uuidof(IAudioStreamVolume), (void **)&st)) && st) {
                    UINT32 nc = 0; float cv[8] = {};
                    if (SUCCEEDED(st->GetChannelCount(&nc)) && nc && nc <= 8 && SUCCEEDED(st->GetAllVolumes(nc, cv))) {
                        o += snprintf(vol + o, sizeof vol - o, ", stream volumes");
                        for (UINT32 c = 0; c < nc && o < (int)sizeof vol - 8; c++) o += snprintf(vol + o, sizeof vol - o, " %.2f", cv[c]);
                    }
                    st->Release();
                }
            }
            hlog("audio: output stream %d over %d s: peak %.4f, RMS %.5f, %llu buffers (%llu marked silent by the game)%s%s", l.n, every, l.peak, l.rms,
                 (unsigned long long)l.buffers, (unsigned long long)l.silent, vol, cls == 0 ? " - SILENT" : "");
        }
    }
    return 0;
}
bool audio_muted() {
    static int m = -1;
    if (m < 0) {
        wchar_t v[8];
        m = (GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", v, 8) && v[0] == L'1') || (GetEnvironmentVariableW(L"GUARDIANS_MUTE", v, 8) && v[0] == L'1');
    }
    return m == 1;
}
// at start-up, before the game runs: the hooks in place at once when the device is there (the thread keeps trying if not)
void audio_mute_start() {
    g_silence = audio_muted();
    g_hooked_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, meter_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    WaitForSingleObject(g_hooked_event, 2000);
}
