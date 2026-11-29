// winrt_obj.cpp - see winrt_obj.h
#include "winrt_obj.h"
#include <mutex>

static const GUID IID_IUnknown_ = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID IID_IInspectable_ = {0xaf86e2e0, 0xb12d, 0x4c6a, {0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90}};
static const GUID IID_IAgileObject_ = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

GUID wguid(const char *s) {
    GUID g = {};
    unsigned d[11] = {};
    sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], &d[9], &d[10]);
    g.Data1 = d[0]; g.Data2 = (uint16_t)d[1]; g.Data3 = (uint16_t)d[2];
    for (int i = 0; i < 8; i++) g.Data4[i] = (uint8_t)d[3 + i];
    return g;
}
std::string wguid_str(const GUID &g) {
    char b[48];
    snprintf(b, sizeof b, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1],
             g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return b;
}

ULONG waddref(WObject *o) { return (ULONG)InterlockedIncrement(&o->refs); }
ULONG wrelease(WObject *o) {
    LONG n = InterlockedDecrement(&o->refs);
    if (!n) delete o;
    return (ULONG)n;
}
HRESULT wquery(WObject *o, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (IsEqualGUID(iid, IID_IUnknown_) || IsEqualGUID(iid, IID_IInspectable_) || IsEqualGUID(iid, IID_IAgileObject_)) {
        *out = o->ifaces[0];
        waddref(o);
        return S_OK;
    }
    for (WIface *i : o->ifaces)
        if (IsEqualGUID(*i->iid, iid)) { *out = i; waddref(o); return S_OK; }
    if (o->any_iid) { *out = o->ifaces[0]; waddref(o); return S_OK; }
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 200)
        hlog("winrt: %s has no interface {%s}", narrow(o->class_name).c_str(), wguid_str(iid).c_str());
    return E_NOINTERFACE;
}

// IInspectable's six, the same for every interface
static HRESULT STDMETHODCALLTYPE i_qi(WIface *s, REFIID iid, void **out) { return wquery(s->owner, iid, out); }
static ULONG STDMETHODCALLTYPE i_addref(WIface *s) { return waddref(s->owner); }
static ULONG STDMETHODCALLTYPE i_release(WIface *s) { return wrelease(s->owner); }
static HRESULT STDMETHODCALLTYPE i_getiids(WIface *s, ULONG *n, IID **iids) {
    WObject *o = s->owner;
    if (!n || !iids) return E_POINTER;
    *n = (ULONG)o->ifaces.size();
    *iids = (IID *)CoTaskMemAlloc(sizeof(IID) * (o->ifaces.size() ? o->ifaces.size() : 1));
    for (size_t i = 0; i < o->ifaces.size(); i++) (*iids)[i] = *o->ifaces[i]->iid;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE i_classname(WIface *s, HSTRING *name) {
    if (!name) return E_POINTER;
    *name = hs_make(s->owner->class_name);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE i_trust(WIface *, int *level) {
    if (level) *level = 0;                   // BaseTrust
    return S_OK;
}

// stubs for slots with no function: they log the interface and slot (the first times) and return E_NOTIMPL
struct SlotInfo { const char *iface; int slot; volatile LONG calls; };
extern "C" HRESULT wslot_missing(SlotInfo *si, uint64_t ra) {
    LONG n = InterlockedIncrement(&si->calls);
    if (n <= 3 || (n & (n - 1)) == 0) {
        Image *im = find_image(ra);
        hlog("winrt: %s method %d (slot %d) not implemented (call %ld) from %s+0x%llx", si->iface, si->slot - 6, si->slot, n,
             im ? im->name.c_str() : "?", (unsigned long long)(im ? ra - (uint64_t)im->base : ra));
    }
    return E_NOTIMPL;
}
static void *missing_stub(const char *iface, int slot) {
    static uint8_t *mem, *end;
    static std::mutex lock;
    std::lock_guard<std::mutex> g(lock);
    if (!mem || mem + 32 > end) {
        mem = (uint8_t *)VirtualAlloc(NULL, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        end = mem + (1 << 20);
    }
    SlotInfo *si = new SlotInfo{iface, slot, 0};
    uint8_t *p = mem;
    *p++ = 0x48; *p++ = 0x8b; *p++ = 0x14; *p++ = 0x24;               // mov rdx, [rsp]
    *p++ = 0x48; *p++ = 0xb9; memcpy(p, &si, 8); p += 8;             // mov rcx, si
    uint64_t fn = (uint64_t)&wslot_missing;
    *p++ = 0x48; *p++ = 0xb8; memcpy(p, &fn, 8); p += 8;             // mov rax, wslot_missing
    *p++ = 0xff; *p++ = 0xe0;                                         // jmp rax
    void *r = mem;
    mem = (uint8_t *)(((uintptr_t)p + 15) & ~(uintptr_t)15);
    return r;
}
static void **build_vtable(WIfaceDesc &d) {
    static std::mutex lock;
    std::lock_guard<std::mutex> g(lock);
    if (d.vtbl) return d.vtbl;
    void **v = new void *[6 + d.methods];
    v[0] = (void *)i_qi; v[1] = (void *)i_addref; v[2] = (void *)i_release;
    v[3] = (void *)i_getiids; v[4] = (void *)i_classname; v[5] = (void *)i_trust;
    for (int i = 0; i < d.methods; i++) v[6 + i] = NULL;
    for (auto &m : d.impl) if (m.first >= 0 && m.first < d.methods) v[6 + m.first] = m.second;
    for (int i = 0; i < d.methods; i++) if (!v[6 + i]) v[6 + i] = missing_stub(d.name, 6 + i);
    d.vtbl = v;
    return v;
}
WIface *wadd(WObject *o, WIfaceDesc &d) {
    WIface *i = new WIface{build_vtable(d), o, &d.iid, d.name};
    o->ifaces.push_back(i);
    return i;
}

// ---- events
HRESULT WEvent::add(void *handler, EventRegistrationToken *token) {
    if (!handler || !token) return E_INVALIDARG;
    com_addref(handler);
    AcquireSRWLockExclusive(&lock);
    token->value = next++;
    handlers.push_back({token->value, handler});
    ReleaseSRWLockExclusive(&lock);
    return S_OK;
}
HRESULT WEvent::remove(EventRegistrationToken token) {
    void *h = NULL;
    AcquireSRWLockExclusive(&lock);
    for (size_t i = 0; i < handlers.size(); i++)
        if (handlers[i].first == token.value) { h = handlers[i].second; handlers.erase(handlers.begin() + i); break; }
    ReleaseSRWLockExclusive(&lock);
    if (h) com_release(h);
    return S_OK;
}
void WEvent::invoke(void *sender, void *args) {
    std::vector<void *> hs;
    AcquireSRWLockShared(&lock);
    for (auto &h : handlers) { com_addref(h.second); hs.push_back(h.second); }
    ReleaseSRWLockShared(&lock);
    for (void *h : hs) {
        HRESULT hr = com_call(h, 3, sender, args);
        if (FAILED(hr)) hlog("winrt: an event handler returned 0x%08lx", (unsigned long)hr);
        com_release(h);
    }
}

// ---- HSTRINGs (Windows' own)
typedef HRESULT (WINAPI *create_t)(LPCWSTR, UINT32, HSTRING *);
typedef HRESULT (WINAPI *delete_t)(HSTRING);
typedef PCWSTR (WINAPI *buffer_t)(HSTRING, UINT32 *);
static HMODULE combase() { static HMODULE h = LoadLibraryExW(L"combase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); return h; }
HSTRING hs_make(const wchar_t *s) {
    static create_t f = (create_t)(void *)GetProcAddress(combase(), "WindowsCreateString");
    HSTRING h = NULL;
    if (s && *s) f(s, (UINT32)wcslen(s), &h);
    return h;
}
void hs_free(HSTRING h) {
    static delete_t f = (delete_t)(void *)GetProcAddress(combase(), "WindowsDeleteString");
    if (h) f(h);
}
std::wstring hs_str(HSTRING h) {
    static buffer_t f = (buffer_t)(void *)GetProcAddress(combase(), "WindowsGetStringRawBuffer");
    UINT32 n = 0;
    PCWSTR p = h ? f(h, &n) : NULL;
    return p ? std::wstring(p, n) : std::wstring();
}
