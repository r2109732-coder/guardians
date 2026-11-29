// winrt_coll.cpp - see winrt_coll.h
#include "winrt_coll.h"
#include <bcrypt.h>
#include <map>
#include <mutex>

// ---- parameterized IIDs
GUID piid(const std::string &signature) {
    static const uint8_t ns[16] = {0x11, 0xf4, 0x7a, 0xd5, 0x7b, 0x73, 0x42, 0xc0, 0xab, 0xae, 0x87, 0x8b, 0x1e, 0x16, 0xad, 0xee};
    std::string data((const char *)ns, 16);
    data += signature;
    uint8_t h[20] = {};
    BCryptHash(BCRYPT_SHA1_ALG_HANDLE, NULL, 0, (PUCHAR)data.data(), (ULONG)data.size(), h, 20);
    GUID g;
    g.Data1 = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | h[3];
    g.Data2 = (uint16_t)((h[4] << 8) | h[5]);
    g.Data3 = (uint16_t)((((h[6] << 8) | h[7]) & 0x0fff) | 0x5000);
    g.Data4[0] = (uint8_t)((h[8] & 0x3f) | 0x80);
    for (int i = 1; i < 8; i++) g.Data4[i] = h[8 + i];
    return g;
}
std::string sig_guid(const GUID &g) { return "{" + wguid_str(g) + "}"; }
std::string sig_rc(const char *cls, const GUID &iid) { return std::string("rc(") + cls + ";" + sig_guid(iid) + ")"; }
std::string sig_vector_view(const std::string &e) { return "pinterface({bbe1fa4c-b0e3-4583-baef-1f1b2e483e56};" + e + ")"; }
std::string sig_iterable(const std::string &e) { return "pinterface({faa585ea-6214-4217-afda-7f46de5869b3};" + e + ")"; }
std::string sig_iterator(const std::string &e) { return "pinterface({6a79e863-4300-459a-9966-cbb660963ee1};" + e + ")"; }
std::string sig_async_op(const std::string &e) { return "pinterface({9fc2b0bb-e446-44e2-aa61-9cab8f636af2};" + e + ")"; }
void winrt_coll_selftest() {
    // known: IVectorView<UInt32> e5ce1a07-8d33-5007-ba64-7d2508ccf85c, IVectorView<String> 2f13c006-a03a-5f69-b090-75a43e33423e,
    // IIterable<String> e2fcc7c1-3bfc-5a0b-b2b0-72e769d1cb7e
    std::string a = wguid_str(piid(sig_vector_view("u4"))), b = wguid_str(piid(sig_vector_view("string"))), c = wguid_str(piid(sig_iterable("string")));
    bool ok = a == "e5ce1a07-8d33-5007-ba64-7d2508ccf85c" && b == "2f13c006-a03a-5f69-b090-75a43e33423e" && c == "e2fcc7c1-3bfc-5a0b-b2b0-72e769d1cb7e";
    hlog("winrt: parameterized IIDs %s (%s %s %s)", ok ? "match Windows'" : "DO NOT MATCH", a.c_str(), b.c_str(), c.c_str());
}
VecIids vec_iids(const std::string &e) { return {piid(sig_vector_view(e)), piid(sig_iterable(e)), piid(sig_iterator(e))}; }

// descriptions made at run time, one per IID
static WIfaceDesc *desc_for(const GUID &iid, const char *name, int methods, std::vector<std::pair<int, void *>> impl) {
    static std::map<std::string, WIfaceDesc *> m;
    static std::mutex lock;
    std::lock_guard<std::mutex> g(lock);
    std::string key = wguid_str(iid) + name;
    WIfaceDesc *&d = m[key];
    if (!d) {
        d = new WIfaceDesc{name, iid, methods};
        d->impl = std::move(impl);
    }
    return d;
}

// ---- vectors
struct Vec : WObject {
    ElemKind kind;
    std::vector<uint64_t> items;           // objects: AddRef'd pointers; strings: HSTRINGs we own
    VecIids ids;
    ~Vec() override {
        for (uint64_t v : items) {
            if (kind == ELEM_OBJECT && v) com_release((void *)v);
            if (kind == ELEM_STRING) hs_free((HSTRING)v);
        }
    }
};
static HRESULT hand_out(Vec *v, uint32_t i, void *out) {
    uint64_t x = v->items[i];
    switch (v->kind) {
    case ELEM_OBJECT: *(void **)out = (void *)x; if (x) com_addref((void *)x); break;
    case ELEM_U4: *(uint32_t *)out = (uint32_t)x; break;
    case ELEM_BOOL: *(uint8_t *)out = (uint8_t)x; break;
    case ELEM_U8: *(uint64_t *)out = x; break;
    case ELEM_STRING: {
        HSTRING d = NULL;
        static auto dup = (HRESULT (WINAPI *)(HSTRING, HSTRING *))(void *)GetProcAddress(LoadLibraryExW(L"combase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32), "WindowsDuplicateString");
        dup((HSTRING)x, &d);
        *(HSTRING *)out = d;
        break;
    }
    }
    return S_OK;
}
static size_t elem_size(ElemKind k) { return k == ELEM_U4 ? 4 : k == ELEM_BOOL ? 1 : 8; }
static HRESULT STDMETHODCALLTYPE vv_get_at(void *s, uint32_t i, void *out) {
    Vec *v = wobj<Vec>(s);
    if (!out) return E_POINTER;
    if (i >= v->items.size()) return E_BOUNDS;
    return hand_out(v, i, out);
}
static HRESULT STDMETHODCALLTYPE vv_get_size(void *s, uint32_t *n) { if (!n) return E_POINTER; *n = (uint32_t)wobj<Vec>(s)->items.size(); return S_OK; }
static HRESULT STDMETHODCALLTYPE vv_index_of(void *s, uint64_t value, uint32_t *index, boolean *found) {
    Vec *v = wobj<Vec>(s);
    *found = 0; *index = 0;
    for (size_t i = 0; i < v->items.size(); i++) {
        bool eq = v->kind == ELEM_STRING ? hs_str((HSTRING)v->items[i]) == hs_str((HSTRING)value)
                : v->kind == ELEM_U4 ? (uint32_t)v->items[i] == (uint32_t)value : v->items[i] == value;
        if (eq) { *found = 1; *index = (uint32_t)i; break; }
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE vv_get_many(void *s, uint32_t start, uint32_t cap, uint8_t *items, uint32_t *actual) {
    Vec *v = wobj<Vec>(s);
    uint32_t n = 0;
    for (uint32_t i = start; i < v->items.size() && n < cap; i++, n++) hand_out(v, i, items + n * elem_size(v->kind));
    *actual = n;
    return S_OK;
}
struct Iter : WObject {
    Vec *vec;
    uint32_t pos = 0;
    ~Iter() override { wrelease(vec); }
};
static HRESULT STDMETHODCALLTYPE it_current(void *s, void *out) {
    Iter *it = wobj<Iter>(s);
    if (it->pos >= it->vec->items.size()) return E_BOUNDS;
    return hand_out(it->vec, it->pos, out);
}
static HRESULT STDMETHODCALLTYPE it_has(void *s, boolean *v) { Iter *it = wobj<Iter>(s); *v = it->pos < it->vec->items.size(); return S_OK; }
static HRESULT STDMETHODCALLTYPE it_next(void *s, boolean *v) {
    Iter *it = wobj<Iter>(s);
    if (it->pos < it->vec->items.size()) it->pos++;
    *v = it->pos < it->vec->items.size();
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE it_get_many(void *s, uint32_t cap, uint8_t *items, uint32_t *actual) {
    Iter *it = wobj<Iter>(s);
    uint32_t n = 0;
    while (it->pos < it->vec->items.size() && n < cap) { hand_out(it->vec, it->pos, items + n * elem_size(it->vec->kind)); it->pos++; n++; }
    *actual = n;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE iter_first(void *s, void **out) {
    Vec *v = wobj<Vec>(s);
    Iter *it = new Iter();
    it->class_name = L"Windows.Foundation.Collections.IIterator`1";
    it->vec = v;
    waddref(v);
    wadd(it, *desc_for(v->ids.iterator, "IIterator`1", 4, {{0, (void *)it_current}, {1, (void *)it_has}, {2, (void *)it_next}, {3, (void *)it_get_many}}));
    *out = wdefault(it);
    return S_OK;
}
WObject *make_vector(const VecIids &ids, ElemKind kind, const std::vector<uint64_t> &items, const char *what) {
    Vec *v = new Vec();
    v->class_name = L"Windows.Foundation.Collections.IVectorView`1";
    v->kind = kind;
    v->ids = ids;
    v->items = items;
    if (kind == ELEM_OBJECT) for (uint64_t x : items) if (x) com_addref((void *)x);
    wadd(v, *desc_for(ids.view, "IVectorView`1", 4, {{0, (void *)vv_get_at}, {1, (void *)vv_get_size}, {2, (void *)vv_index_of}, {3, (void *)vv_get_many}}));
    wadd(v, *desc_for(ids.iterable, "IIterable`1", 1, {{0, (void *)iter_first}}));
    (void)what;
    return v;
}
WObject *make_string_vector(const std::vector<std::wstring> &items) {
    std::vector<uint64_t> hs;
    for (auto &s : items) hs.push_back((uint64_t)hs_make(s.c_str()));
    return make_vector(vec_iids("string"), ELEM_STRING, hs, "strings");
}

// ---- async operations and actions
static const GUID IID_IAsyncInfo_ = wguid("00000036-0000-0000-c000-000000000046");
static const GUID IID_IAsyncAction_ = wguid("5a648006-843a-4da9-865b-9d26e5dfad7b");
struct Async : WObject {
    volatile LONG status = 0;          // AsyncStatus: 0 Started, 1 Completed, 2 Canceled, 3 Error
    HRESULT error = S_OK;
    ElemKind kind = ELEM_OBJECT;
    uint64_t result = 0;
    void *completed = nullptr;         // the completion handler: Invoke(IAsyncX*, AsyncStatus) at slot 3
    uint32_t id;
    const char *what;
    SRWLOCK lock = SRWLOCK_INIT;
    ~Async() override {
        if (completed) com_release(completed);
        if (kind == ELEM_OBJECT && result) com_release((void *)result);
        if (kind == ELEM_STRING && result) hs_free((HSTRING)result);
    }
};
static void fire(Async *a) {
    AcquireSRWLockExclusive(&a->lock);
    void *h = a->completed;
    a->completed = nullptr;            // a handler runs once
    ReleaseSRWLockExclusive(&a->lock);
    if (h) {
        com_call(h, 3, wdefault(a), (int)a->status);
        com_release(h);
    }
}
static HRESULT STDMETHODCALLTYPE as_put_completed(void *s, void *h) {
    Async *a = wobj<Async>(s);
    if (h) com_addref(h);
    AcquireSRWLockExclusive(&a->lock);
    void *old = a->completed;
    a->completed = h;
    ReleaseSRWLockExclusive(&a->lock);
    if (old) com_release(old);
    if (a->status != 0) fire(a);       // already complete: the handler runs now
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE as_get_completed(void *s, void **h) {
    Async *a = wobj<Async>(s);
    *h = a->completed;
    if (*h) com_addref(*h);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE as_get_results(void *s, void *out) {
    Async *a = wobj<Async>(s);
    if (a->status == 3) return a->error;
    if (a->status != 1) return (HRESULT)0x8000000E;   // E_ILLEGAL_METHOD_CALL
    if (!out) return S_OK;             // IAsyncAction::GetResults has no out
    switch (a->kind) {
    case ELEM_OBJECT: *(void **)out = (void *)a->result; if (a->result) com_addref((void *)a->result); break;
    case ELEM_U4: *(uint32_t *)out = (uint32_t)a->result; break;
    case ELEM_BOOL: *(uint8_t *)out = (uint8_t)a->result; break;
    case ELEM_STRING: *(HSTRING *)out = hs_make(hs_str((HSTRING)a->result).c_str()); break;
    case ELEM_U8: *(uint64_t *)out = a->result; break;
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE action_get_results(void *s) { return as_get_results(s, NULL); }
static HRESULT STDMETHODCALLTYPE ai_get_id(void *s, uint32_t *v) { *v = wobj<Async>(s)->id; return S_OK; }
static HRESULT STDMETHODCALLTYPE ai_get_status(void *s, int *v) { *v = wobj<Async>(s)->status; return S_OK; }
static HRESULT STDMETHODCALLTYPE ai_get_error(void *s, HRESULT *v) { *v = wobj<Async>(s)->status == 3 ? wobj<Async>(s)->error : S_OK; return S_OK; }
static HRESULT STDMETHODCALLTYPE ai_cancel(void *s) { InterlockedCompareExchange(&wobj<Async>(s)->status, 2, 0); return S_OK; }
static HRESULT STDMETHODCALLTYPE ai_close(void *) { return S_OK; }
static Async *new_async(const char *what) {
    static volatile LONG ids;
    Async *a = new Async();
    a->id = (uint32_t)InterlockedIncrement(&ids);
    a->what = what;
    return a;
}
static void add_info(Async *a) {
    wadd(a, *desc_for(IID_IAsyncInfo_, "IAsyncInfo", 5, {{0, (void *)ai_get_id}, {1, (void *)ai_get_status}, {2, (void *)ai_get_error}, {3, (void *)ai_cancel}, {4, (void *)ai_close}}));
}
WObject *make_async_op(const GUID &op_iid, ElemKind kind, uint64_t result, HRESULT error, const char *what) {
    Async *a = new_async(what);
    a->class_name = L"Windows.Foundation.IAsyncOperation`1";
    a->kind = kind;
    a->result = result;
    if (kind == ELEM_OBJECT && result) com_addref((void *)result);
    a->error = error;
    a->status = FAILED(error) ? 3 : 1;
    wadd(a, *desc_for(op_iid, "IAsyncOperation`1", 3, {{0, (void *)as_put_completed}, {1, (void *)as_get_completed}, {2, (void *)as_get_results}}));
    add_info(a);
    if (FAILED(error)) hlog("winrt: %s fails with 0x%08lx", what, (unsigned long)error);
    return a;
}
static Async *action(const char *what) {
    Async *a = new_async(what);
    a->class_name = L"Windows.Foundation.IAsyncAction";
    a->kind = ELEM_U4;
    wadd(a, *desc_for(IID_IAsyncAction_, "IAsyncAction", 3, {{0, (void *)as_put_completed}, {1, (void *)as_get_completed}, {2, (void *)action_get_results}}));
    add_info(a);
    return a;
}
WObject *make_async_action(HRESULT error, const char *what) {
    Async *a = action(what);
    a->error = error;
    a->status = FAILED(error) ? 3 : 1;
    if (FAILED(error)) hlog("winrt: %s fails with 0x%08lx", what, (unsigned long)error);
    return a;
}
WObject *make_async_action_pending(const char *what) { return action(what); }
void async_action_complete(WObject *o, HRESULT error) {
    Async *a = (Async *)o;
    a->error = error;
    InterlockedExchange(&a->status, FAILED(error) ? 3 : 1);
    fire(a);
}
