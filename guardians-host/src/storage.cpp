// storage.cpp - the console's saves: Windows.Xbox.Storage connected storage, kept in files:
//   data\titles\<title>\saves\<player-1 | machine>\<container>\<blob>
// A container is a folder, a blob a file; names may hold '/' and '\' (the game uses them)
// and other characters files cannot, which become their fullwidth look-alikes on disk and turn back in listings.
// Writes go to a temporary file first and replace the blob only when every blob of the update is written.
//
// The console's interfaces (slots after IInspectable's six; from the game's wrapper library):
//   IConnectedStorageSpaceStatics {07020414}: 0 GetForUserAsync(user, &op), 1 GetSyncOnDemandForUserAsync(user, &op),
//     2 GetForMachineAsync(&op), 3 GetForMachineAsync(scid, &op)
//   IConnectedStorageSpace {b48eea29}: 0 User, 1 ServiceConfigurationId, 2 IsSyncOnDemand, 3 CreateContainer(name, &c),
//     4 DeleteContainerAsync(name, &action), 5 CreateContainerInfoQuery(prefix, &query), 6 GetRemainingBytesInQuotaAsync
//   IConnectedStorageContainer {885c65fe}: 0 Name, 1 OwningSpace, 2 SubmitUpdatesAsync(IMapView<String, IBuffer> writes,
//     IIterable<String> deletes, &action), 3 ReadAsync(IMapView<String, IBuffer> reads, &action), 4 GetAsync(
//     IIterable<String> names, &IAsyncOperation<IMapView<String, IBuffer>>), 5 SubmitPropertySetUpdatesAsync
//   IContainerInfoQueryResult2 {f8a8cdfe}: 0 GetContainerInfo2Async(start, max, &op), 1 GetContainerInfo2Async(&op),
//     2 GetItemCountAsync(&op); ContainerInfo2 = {String Name, UInt64 TotalSize, String DisplayName,
//     DateTime LastModifiedTime, Boolean NeedsSync}
//   IContainerInfoQueryResult, the first version and the query's default interface (what CreateContainerInfoQuery hands
//     back; version 2 is asked for by its IID): the same three methods, but ContainerInfo = {String Name, UInt32 TotalSize}.
//     The game lists "Save/ControlsComponent.gs" with it, into 16 bytes of its stack.
// A blob that is not there: 0x80830008 (as on the console).
#include "winrt_coll.h"
#include <map>
#include <mutex>

static const HRESULT BLOB_NOT_FOUND = (HRESULT)0x80830008;
static const GUID IID_IBuffer = wguid("905a0fe0-bc53-11df-8c49-001e4fc686da");
static const GUID IID_IBufferByteAccess = wguid("905a0fef-bc53-11df-8c49-001e4fc686da");
static const GUID IID_IIterableString = wguid("e2fcc7c1-3bfc-5a0b-b2b0-72e769d1cb7e");
static const GUID IID_ISpace = wguid("b48eea29-8323-41bc-bbad-2c26e27bda22");
static const char *SIG_BUFFER = "{905a0fe0-bc53-11df-8c49-001e4fc686da}";
static std::string sig_kvp() { return std::string("pinterface({02b51929-c1c4-4a7e-8940-0312b5c18500};string;") + SIG_BUFFER + ")"; }
static std::string sig_mapview() { return std::string("pinterface({e480ce40-a338-4ada-adcf-272272e48cb9};string;") + SIG_BUFFER + ")"; }
static const char *SIG_CI2 = "struct(Windows.Xbox.Storage.ContainerInfo2;string;u8;string;struct(Windows.Foundation.DateTime;i8);b1)";
void *xbox_user();
static std::recursive_mutex g_lock;

// ---- names on disk
static std::wstring to_disk(const std::wstring &n) {
    std::wstring o;
    for (wchar_t c : n) {
        switch (c) {
        case L'/': o += (wchar_t)0xFF0F; break;
        case L'\\': o += (wchar_t)0xFF3C; break;
        case L':': o += (wchar_t)0xFF1A; break;
        case L'*': o += (wchar_t)0xFF0A; break;
        case L'?': o += (wchar_t)0xFF1F; break;
        case L'"': o += (wchar_t)0xFF02; break;
        case L'<': o += (wchar_t)0xFF1C; break;
        case L'>': o += (wchar_t)0xFF1E; break;
        case L'|': o += (wchar_t)0xFF5C; break;
        default: o += c;
        }
    }
    return o;
}
static std::wstring from_disk(const std::wstring &n) {
    std::wstring o;
    for (wchar_t c : n) {
        switch (c) {
        case 0xFF0F: o += L'/'; break;
        case 0xFF3C: o += L'\\'; break;
        case 0xFF1A: o += L':'; break;
        case 0xFF0A: o += L'*'; break;
        case 0xFF1F: o += L'?'; break;
        case 0xFF02: o += L'"'; break;
        case 0xFF1C: o += L'<'; break;
        case 0xFF1E: o += L'>'; break;
        case 0xFF5C: o += L'|'; break;
        default: o += c;
        }
    }
    return o;
}
static std::wstring saves_root() {
    std::wstring id = setting(L"launcher", L"game", L"0d174c79");
    for (auto &c : id) c = towupper(c);
    return g_dir + L"data\\titles\\" + id + L"\\saves\\";
}
std::wstring storage_saves_root() { return saves_root(); }   // (the input recordings copy the saves)
static void make_dirs(const std::wstring &path) {
    for (size_t p = path.find(L'\\', 3); p != std::wstring::npos; p = path.find(L'\\', p + 1)) CreateDirectoryW(path.substr(0, p).c_str(), NULL);
    CreateDirectoryW(path.c_str(), NULL);
}
static bool read_file(const std::wstring &path, std::vector<uint8_t> &out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    bool ok = !out.size() || (ReadFile(f, out.data(), (DWORD)out.size(), &got, NULL) && got == out.size());
    CloseHandle(f);
    return ok;
}
static bool write_file(const std::wstring &path, const uint8_t *p, size_t n) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = !n || (WriteFile(f, p, (DWORD)n, &w, NULL) && w == n);
    FlushFileBuffers(f);
    CloseHandle(f);
    return ok;
}

// ---- our IBuffer (+ IBufferByteAccess)
struct Buffer : WObject { std::vector<uint8_t> bytes; uint32_t length = 0; };
static WIfaceDesc d_buf = {"IBuffer", IID_IBuffer, 3};
static HRESULT STDMETHODCALLTYPE buf_cap(void *s, uint32_t *v) { if (!v) return E_POINTER; *v = (uint32_t)wobj<Buffer>(s)->bytes.size(); return S_OK; }
static HRESULT STDMETHODCALLTYPE buf_len(void *s, uint32_t *v) { if (!v) return E_POINTER; *v = wobj<Buffer>(s)->length; return S_OK; }
static HRESULT STDMETHODCALLTYPE buf_set_len(void *s, uint32_t v) {
    Buffer *b = wobj<Buffer>(s);
    if (v > b->bytes.size()) return E_INVALIDARG;
    b->length = v;
    return S_OK;
}
// IBufferByteAccess derives from IUnknown: Buffer(&bytes) is slot 3 (a hand-made table: IUnknown + Buffer)
static HRESULT STDMETHODCALLTYPE ba_qi(WIface *s, REFIID iid, void **out) { return wquery(s->owner, iid, out); }
static ULONG STDMETHODCALLTYPE ba_addref(WIface *s) { return waddref(s->owner); }
static ULONG STDMETHODCALLTYPE ba_release(WIface *s) { return wrelease(s->owner); }
static HRESULT STDMETHODCALLTYPE ba_buffer(WIface *s, uint8_t **p) { if (!p) return E_POINTER; *p = static_cast<Buffer *>(s->owner)->bytes.data(); return S_OK; }
static void *g_ba_vtbl[4] = {(void *)ba_qi, (void *)ba_addref, (void *)ba_release, (void *)ba_buffer};
static Buffer *make_buffer(std::vector<uint8_t> &&data) {
    Buffer *b = new Buffer();
    b->class_name = L"Windows.Storage.Streams.Buffer";
    b->bytes = std::move(data);
    b->length = (uint32_t)b->bytes.size();
    if (b->bytes.empty()) b->bytes.reserve(1);
    wadd(b, d_buf);
    b->ifaces.push_back(new WIface{g_ba_vtbl, b, &IID_IBufferByteAccess, "IBufferByteAccess"});
    return b;
}
// the game's buffers: their bytes (IBufferByteAccess) and length
static uint8_t *buffer_bytes(void *buf, uint32_t *len, uint32_t *cap) {
    if (len) com_call(buf, 7, len);
    if (cap) com_call(buf, 6, cap);
    void *ba = NULL;
    if (FAILED(com_qi(buf, IID_IBufferByteAccess, &ba)) || !ba) return NULL;
    uint8_t *p = NULL;
    com_call(ba, 3, &p);
    com_release(ba);
    return p;
}

// ---- our IMapView<String, IBuffer> (+ IIterable<IKeyValuePair<String, IBuffer>>, its iterator and pairs)
struct Map : WObject { std::vector<std::pair<std::wstring, WObject *>> items; ~Map() override { for (auto &i : items) wrelease(i.second); } };
struct MapIter : WObject { Map *map; size_t pos = 0; ~MapIter() override { wrelease(map); } };
struct Pair : WObject { std::wstring key; WObject *value; ~Pair() override { wrelease(value); } };
static WIfaceDesc d_map = {"IMapView<String, IBuffer>", piid(sig_mapview()), 4};
static WIfaceDesc d_mapiter = {"IIterable<IKeyValuePair<String, IBuffer>>", piid(sig_iterable(sig_kvp())), 1};
static WIfaceDesc d_iter = {"IIterator<IKeyValuePair<String, IBuffer>>", piid(sig_iterator(sig_kvp())), 4};
static WIfaceDesc d_pair = {"IKeyValuePair<String, IBuffer>", piid(sig_kvp()), 2};
static HRESULT STDMETHODCALLTYPE map_lookup(void *s, HSTRING key, void **v) {
    if (!v) return E_POINTER;
    *v = NULL;
    std::wstring k = hs_str(key);
    for (auto &i : wobj<Map>(s)->items) if (i.first == k) { *v = wdefault(i.second); waddref(i.second); return S_OK; }
    return E_BOUNDS;
}
static HRESULT STDMETHODCALLTYPE map_size(void *s, uint32_t *v) { if (!v) return E_POINTER; *v = (uint32_t)wobj<Map>(s)->items.size(); return S_OK; }
static HRESULT STDMETHODCALLTYPE map_has(void *s, HSTRING key, boolean *v) {
    if (!v) return E_POINTER;
    *v = 0;
    std::wstring k = hs_str(key);
    for (auto &i : wobj<Map>(s)->items) if (i.first == k) *v = 1;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE map_split(void *, void **a, void **b) { if (a) *a = NULL; if (b) *b = NULL; return S_OK; }
static WObject *make_kvp(const std::wstring &k, WObject *v);
static HRESULT STDMETHODCALLTYPE it_current(void *s, void **v) {
    MapIter *it = wobj<MapIter>(s);
    if (!v) return E_POINTER;
    if (it->pos >= it->map->items.size()) return E_BOUNDS;
    *v = wdefault(make_kvp(it->map->items[it->pos].first, it->map->items[it->pos].second));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE it_has(void *s, boolean *v) { MapIter *it = wobj<MapIter>(s); *v = it->pos < it->map->items.size(); return S_OK; }
static HRESULT STDMETHODCALLTYPE it_next(void *s, boolean *v) {
    MapIter *it = wobj<MapIter>(s);
    if (it->pos < it->map->items.size()) it->pos++;
    *v = it->pos < it->map->items.size();
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE it_many(void *s, uint32_t cap, void **items, uint32_t *got) {
    MapIter *it = wobj<MapIter>(s);
    uint32_t n = 0;
    while (it->pos < it->map->items.size() && n < cap) { it_current(s, &items[n]); it->pos++; n++; }
    *got = n;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE map_first(void *s, void **v) {
    Map *m = wobj<Map>(s);
    MapIter *it = new MapIter();
    it->class_name = L"Windows.Foundation.Collections.IIterator`1";
    it->map = m;
    waddref(m);
    wadd(it, d_iter);
    *v = wdefault(it);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE pair_key(void *s, HSTRING *v) { *v = hs_make(wobj<Pair>(s)->key.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE pair_value(void *s, void **v) { Pair *p = wobj<Pair>(s); *v = wdefault(p->value); waddref(p->value); return S_OK; }
static WObject *make_kvp(const std::wstring &k, WObject *v) {
    Pair *p = new Pair();
    p->class_name = L"Windows.Foundation.Collections.IKeyValuePair`2";
    p->key = k;
    p->value = v;
    waddref(v);
    wadd(p, d_pair);
    return p;
}
static Map *make_map() {
    Map *m = new Map();
    m->class_name = L"Windows.Foundation.Collections.IMapView`2";
    wadd(m, d_map);
    wadd(m, d_mapiter);
    return m;
}
// the game's IMapView<String, IBuffer>: each (name, buffer)
static HRESULT each_pair(void *map, std::vector<std::pair<std::wstring, void *>> &out) {
    void *iterable = NULL, *it = NULL;
    HRESULT hr = com_qi(map, d_mapiter.iid, &iterable);
    if (SUCCEEDED(hr)) hr = com_call(iterable, 6, &it);
    if (iterable) com_release(iterable);
    if (FAILED(hr) || !it) return FAILED(hr) ? hr : E_FAIL;
    boolean has = 0;
    com_call(it, 7, &has);
    while (has) {
        void *kvp = NULL;
        if (FAILED(com_call(it, 6, &kvp)) || !kvp) break;
        HSTRING key = NULL;
        void *buf = NULL;
        com_call(kvp, 6, &key);
        com_call(kvp, 7, &buf);
        com_release(kvp);
        out.push_back({hs_str(key), buf});
        hs_free(key);
        if (FAILED(com_call(it, 8, &has))) break;
    }
    com_release(it);
    return S_OK;
}
// the game's IIterable<String>
static void each_string(void *iterable, std::vector<std::wstring> &out) {
    if (!iterable) return;
    void *it = NULL, *q = NULL;
    if (FAILED(com_qi(iterable, IID_IIterableString, &q)) || !q) return;
    com_call(q, 6, &it);
    com_release(q);
    if (!it) return;
    boolean has = 0;
    com_call(it, 7, &has);
    while (has) {
        HSTRING s = NULL;
        if (FAILED(com_call(it, 6, &s))) break;
        out.push_back(hs_str(s));
        hs_free(s);
        if (FAILED(com_call(it, 8, &has))) break;
    }
    com_release(it);
}

// ---- space and container
struct Space : WObject { std::wstring dir; bool machine; };
struct Container : WObject { Space *space; std::wstring name; ~Container() override { wrelease(space); } };
static WIfaceDesc d_space = {"IConnectedStorageSpace", IID_ISpace, 7};
static WIfaceDesc d_cont = {"IConnectedStorageContainer", wguid("885c65fe-e884-4cff-ba58-fb82cc32b552"), 6};
static std::wstring cont_dir(Container *c) { return c->space->dir + to_disk(c->name) + L"\\"; }

static HRESULT STDMETHODCALLTYPE c_name(void *s, HSTRING *v) { if (!v) return E_POINTER; *v = hs_make(wobj<Container>(s)->name.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE c_space(void *s, void **v) { Container *c = wobj<Container>(s); *v = wdefault(c->space); waddref(c->space); return S_OK; }
// at exit: returns once no save is being written (and keeps others from starting)
void storage_quiesce() { g_lock.lock(); }
static HRESULT STDMETHODCALLTYPE c_submit(void *s, void *writes, void *deletes, void **action) {
    if (!action) return E_POINTER;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    Container *c = wobj<Container>(s);
    std::wstring dir = cont_dir(c);
    make_dirs(dir.substr(0, dir.size() - 1));
    std::vector<std::pair<std::wstring, void *>> w;
    if (writes) each_pair(writes, w);
    std::vector<std::wstring> del;
    each_string(deletes, del);
    HRESULT hr = S_OK;
    std::vector<std::wstring> written;
    uint64_t bytes = 0;
    for (auto &p : w) {                                   // every blob to a temporary file first
        uint32_t len = 0;
        uint8_t *data = p.second ? buffer_bytes(p.second, &len, NULL) : NULL;
        std::wstring tmp = dir + to_disk(p.first) + L".writing";
        if (!write_file(tmp, data, data ? len : 0)) { hr = E_FAIL; break; }
        written.push_back(p.first);
        bytes += len;
    }
    for (auto &p : w) if (p.second) com_release(p.second);
    if (SUCCEEDED(hr)) {
        for (auto &n : written)                           // then all of them into place
            if (!MoveFileExW((dir + to_disk(n) + L".writing").c_str(), (dir + to_disk(n)).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) hr = E_FAIL;
        for (auto &n : del) DeleteFileW((dir + to_disk(n)).c_str());
    } else {
        for (auto &n : written) DeleteFileW((dir + to_disk(n) + L".writing").c_str());
    }
    hlog("storage: %s: %zu blob(s) written (%llu bytes), %zu deleted -> 0x%08lx", narrow(c->name).c_str(), written.size(), (unsigned long long)bytes, del.size(),
         (unsigned long)hr);
    *action = wdefault(make_async_action(hr, "connected storage update"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE c_read(void *s, void *reads, void **action) {
    if (!action) return E_POINTER;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    Container *c = wobj<Container>(s);
    std::vector<std::pair<std::wstring, void *>> r;
    HRESULT hr = reads ? each_pair(reads, r) : E_INVALIDARG;
    for (auto &p : r) {
        std::vector<uint8_t> data;
        if (SUCCEEDED(hr) && !read_file(cont_dir(c) + to_disk(p.first), data)) hr = BLOB_NOT_FOUND;
        if (SUCCEEDED(hr) && p.second) {
            uint32_t cap = 0;
            uint8_t *dst = buffer_bytes(p.second, NULL, &cap);
            if (!dst || data.size() > cap) hr = E_NOT_SUFFICIENT_BUFFER;
            else { memcpy(dst, data.data(), data.size()); com_call(p.second, 8, (uint32_t)data.size()); }
        }
        if (p.second) com_release(p.second);
    }
    hlog("storage: %s: read %zu blob(s) -> 0x%08lx", narrow(c->name).c_str(), r.size(), (unsigned long)hr);
    *action = wdefault(make_async_action(hr, "connected storage read"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE c_get(void *s, void *names, void **op) {
    if (!op) return E_POINTER;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    Container *c = wobj<Container>(s);
    std::vector<std::wstring> n;
    each_string(names, n);
    Map *m = make_map();
    HRESULT hr = S_OK;
    for (auto &name : n) {
        std::vector<uint8_t> data;
        if (!read_file(cont_dir(c) + to_disk(name), data)) { hr = BLOB_NOT_FOUND; break; }
        m->items.push_back({name, make_buffer(std::move(data))});
    }
    hlog("storage: %s: get %zu blob(s) -> 0x%08lx", narrow(c->name).c_str(), n.size(), (unsigned long)hr);
    *op = wdefault(make_async_op(piid(sig_async_op(sig_mapview())), ELEM_OBJECT, SUCCEEDED(hr) ? (uint64_t)wdefault(m) : 0, hr, "connected storage get"));
    wrelease(m);
    return S_OK;
}
// IConnectedStorageContainer2 {af964b72}: 0 SubmitUpdatesAsync(writes, deletes, display name, &action). The game's saves use
// this one, and the display name matters: it is a piece of JSON (mission, difficulty, ...) that the game reads back from the
// container list to fill in Resume and Load. Without it every save was "No save game found". Kept in the container's folder.
static const wchar_t *const DISPLAY_FILE = L".displayname";      // UTF-16; not a blob (the listing leaves it out)
static std::wstring display_name(const std::wstring &dir, const std::wstring &name) {
    std::vector<uint8_t> d;
    if (!read_file(dir + DISPLAY_FILE, d) || d.size() < 2) return name;
    return std::wstring((const wchar_t *)d.data(), d.size() / 2);
}
static WIfaceDesc d_cont2 = {"IConnectedStorageContainer2", wguid("af964b72-ec65-46de-935c-845ad0194f0d"), 1};
static HRESULT STDMETHODCALLTYPE c_submit2(void *s, void *writes, void *deletes, HSTRING display, void **action) {
    std::lock_guard<std::recursive_mutex> g(g_lock);
    HRESULT hr = c_submit(s, writes, deletes, action);
    std::wstring d = hs_str(display);
    if (SUCCEEDED(hr) && !d.empty()) {
        Container *c = wobj<Container>(s);
        std::wstring to = cont_dir(c) + DISPLAY_FILE, tmp = to + L".writing";
        bool ok = write_file(tmp, (const uint8_t *)d.data(), (uint32_t)(d.size() * 2)) && MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
        hlog("storage: %s: display name %s: %s", narrow(c->name).c_str(), ok ? "kept" : "NOT kept", narrow(d).c_str());
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE c_props(void *, void *, void **action) {
    hlog("storage: property-set updates are not kept");
    if (action) *action = wdefault(make_async_action(S_OK, "connected storage property sets"));
    return S_OK;
}

// ContainerInfo2 list (the query's result)
struct Info { std::wstring name, display; uint64_t size; int64_t modified; };
struct InfoVec : WObject { std::vector<Info> items; };
struct CI1 { HSTRING name; uint32_t size; };
static_assert(sizeof(CI1) == 16, "ContainerInfo");
struct CI2 { HSTRING name; uint64_t size; HSTRING display; int64_t modified; boolean needs_sync; };
static WIfaceDesc d_iv = {"IVectorView<ContainerInfo2>", piid(sig_vector_view(SIG_CI2)), 4};
static void ci2_out(const Info &i, CI2 *o) { *o = CI2{hs_make(i.name.c_str()), i.size, hs_make(i.display.c_str()), i.modified, 0}; }
static HRESULT STDMETHODCALLTYPE iv_at(void *s, uint32_t i, CI2 *o) {
    InfoVec *v = wobj<InfoVec>(s);
    if (!o) return E_POINTER;
    if (i >= v->items.size()) return E_BOUNDS;
    ci2_out(v->items[i], o);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE iv_size(void *s, uint32_t *n) { *n = (uint32_t)wobj<InfoVec>(s)->items.size(); return S_OK; }
static HRESULT STDMETHODCALLTYPE iv_index(void *, CI2, uint32_t *i, boolean *found) { *i = 0; *found = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE iv_many(void *s, uint32_t start, uint32_t cap, CI2 *items, uint32_t *got) {
    InfoVec *v = wobj<InfoVec>(s);
    uint32_t n = 0;
    for (uint32_t i = start; i < v->items.size() && n < cap; i++, n++) ci2_out(v->items[i], &items[n]);
    *got = n;
    return S_OK;
}
// the same list for the first version of the query: 16-byte entries
static const char *SIG_CI1 = "struct(Windows.Xbox.Storage.ContainerInfo;string;u4)";
static WIfaceDesc d_iv1 = {"IVectorView<ContainerInfo>", piid(sig_vector_view(SIG_CI1)), 4};
static void ci1_out(const Info &i, CI1 *o) { o->name = hs_make(i.name.c_str()); o->size = i.size > UINT32_MAX ? UINT32_MAX : (uint32_t)i.size; }
static HRESULT STDMETHODCALLTYPE iv1_at(void *s, uint32_t i, CI1 *o) {
    InfoVec *v = wobj<InfoVec>(s);
    if (!o) return E_POINTER;
    if (i >= v->items.size()) return E_BOUNDS;
    ci1_out(v->items[i], o);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE iv1_index(void *, CI1, uint32_t *i, boolean *found) { *i = 0; *found = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE iv1_many(void *s, uint32_t start, uint32_t cap, CI1 *items, uint32_t *got) {
    InfoVec *v = wobj<InfoVec>(s);
    uint32_t n = 0;
    for (uint32_t i = start; i < v->items.size() && n < cap; i++, n++) ci1_out(v->items[i], &items[n]);
    *got = n;
    return S_OK;
}
struct Query : WObject { Space *space; std::wstring prefix; ~Query() override { wrelease(space); } };
// version 1's IID is not known (the game never asks for it by IID): any unknown IID gets it, as the first interface
static WIfaceDesc d_query1 = {"IContainerInfoQueryResult", GUID{}, 3};
static WIfaceDesc d_query = {"IContainerInfoQueryResult2", wguid("f8a8cdfe-1d10-42a5-b01e-41718e183ca9"), 3};
static std::vector<Info> list_containers(Query *q) {
    std::vector<Info> v;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((q->space->dir + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return v;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        std::wstring name = from_disk(fd.cFileName);
        if (name.compare(0, q->prefix.size(), q->prefix)) continue;
        Info i{name, display_name(q->space->dir + fd.cFileName + L"\\", name), 0, ((int64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime};
        WIN32_FIND_DATAW bd;
        HANDLE hb = FindFirstFileW((q->space->dir + fd.cFileName + L"\\*").c_str(), &bd);
        if (hb != INVALID_HANDLE_VALUE) {
            do if (!(bd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && bd.cFileName[0] != L'.') i.size += ((uint64_t)bd.nFileSizeHigh << 32) | bd.nFileSizeLow;
            while (FindNextFileW(hb, &bd));
            FindClose(hb);
        }
        v.push_back(i);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return v;
}
static HRESULT query_list(void *s, uint32_t start, uint32_t max, void **op, int version) {
    if (!op) return E_POINTER;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    std::vector<Info> all = list_containers(wobj<Query>(s));
    InfoVec *v = new InfoVec();
    v->class_name = L"Windows.Foundation.Collections.IVectorView`1";
    v->any_iid = true;
    for (uint32_t i = start; i < all.size() && (max == 0 || v->items.size() < max); i++) v->items.push_back(all[i]);
    std::string names;
    for (auto &i : v->items) names += " " + narrow(i.name) + " (" + std::to_string(i.size) + " B)";
    hlog("storage: containers \"%s*\" asked for (version %d, from %u, at most %u): %zu of %zu:%s", narrow(wobj<Query>(s)->prefix).c_str(), version, start, max, v->items.size(), all.size(), names.c_str());
    wadd(v, version == 1 ? d_iv1 : d_iv);
    *op = wdefault(make_async_op(piid(sig_async_op(sig_vector_view(version == 1 ? SIG_CI1 : SIG_CI2))), ELEM_OBJECT, (uint64_t)wdefault(v), S_OK, "container query"));
    wrelease(v);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE q_get(void *s, uint32_t start, uint32_t max, void **op) { return query_list(s, start, max, op, 2); }
static HRESULT STDMETHODCALLTYPE q_get_all(void *s, void **op) { return query_list(s, 0, 0, op, 2); }
static HRESULT STDMETHODCALLTYPE q1_get(void *s, uint32_t start, uint32_t max, void **op) { return query_list(s, start, max, op, 1); }
static HRESULT STDMETHODCALLTYPE q1_get_all(void *s, void **op) { return query_list(s, 0, 0, op, 1); }
static HRESULT STDMETHODCALLTYPE q_count(void *s, void **op) {
    if (!op) return E_POINTER;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    uint32_t n = (uint32_t)list_containers(wobj<Query>(s)).size();
    hlog("storage: containers \"%s*\" counted: %u", narrow(wobj<Query>(s)->prefix).c_str(), n);
    *op = wdefault(make_async_op(piid(sig_async_op("u4")), ELEM_U4, n, S_OK, "container count"));
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sp_user(void *s, void **v) { if (!v) return E_POINTER; *v = wobj<Space>(s)->machine ? NULL : xbox_user(); if (*v) com_addref(*v); return S_OK; }
static HRESULT STDMETHODCALLTYPE sp_scid(void *, HSTRING *v) { if (!v) return E_POINTER; *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE sp_ondemand(void *, boolean *v) { if (!v) return E_POINTER; *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE sp_create(void *s, HSTRING name, void **v) {
    if (!v) return E_POINTER;
    std::wstring n = hs_str(name);
    if (n.empty()) { *v = NULL; return E_INVALIDARG; }
    Container *c = new Container();
    c->class_name = L"Windows.Xbox.Storage.ConnectedStorageContainer";
    c->space = wobj<Space>(s);
    waddref(c->space);
    c->name = n;
    wadd(c, d_cont);
    wadd(c, d_cont2);
    *v = wdefault(c);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sp_delete(void *s, HSTRING name, void **action) {
    if (!action) return E_POINTER;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    std::wstring dir = wobj<Space>(s)->dir + to_disk(hs_str(name));
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
    hlog("storage: container %s deleted", narrow(hs_str(name)).c_str());
    *action = wdefault(make_async_action(S_OK, "container delete"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sp_query(void *s, HSTRING prefix, void **v) {
    if (!v) return E_POINTER;
    Query *q = new Query();
    q->class_name = L"Windows.Xbox.Storage.ContainerInfoQueryResult";
    q->any_iid = true;
    q->space = wobj<Space>(s);
    waddref(q->space);
    q->prefix = hs_str(prefix);
    wadd(q, d_query1);                                   // first: the default interface
    wadd(q, d_query);
    *v = wdefault(q);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sp_quota(void *, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(piid(sig_async_op("u8")), ELEM_U8, 256ull << 20, S_OK, "storage quota"));
    return S_OK;
}
static Space *g_spaces[2];                               // the user's, the machine's
static Space *space_for(bool machine) {
    std::lock_guard<std::recursive_mutex> g(g_lock);
    Space *&sp = g_spaces[machine ? 1 : 0];
    if (!sp) {
        d_space.impl = {{0, (void *)sp_user}, {1, (void *)sp_scid}, {2, (void *)sp_ondemand}, {3, (void *)sp_create}, {4, (void *)sp_delete},
                        {5, (void *)sp_query}, {6, (void *)sp_quota}};
        d_cont.impl = {{0, (void *)c_name}, {1, (void *)c_space}, {2, (void *)c_submit}, {3, (void *)c_read}, {4, (void *)c_get}, {5, (void *)c_props}};
        d_cont2.impl = {{0, (void *)c_submit2}};
        d_query1.impl = {{0, (void *)q1_get}, {1, (void *)q1_get_all}, {2, (void *)q_count}};
        d_iv1.impl = {{0, (void *)iv1_at}, {1, (void *)iv_size}, {2, (void *)iv1_index}, {3, (void *)iv1_many}};
        d_query.impl = {{0, (void *)q_get}, {1, (void *)q_get_all}, {2, (void *)q_count}};
        d_iv.impl = {{0, (void *)iv_at}, {1, (void *)iv_size}, {2, (void *)iv_index}, {3, (void *)iv_many}};
        d_buf.impl = {{0, (void *)buf_cap}, {1, (void *)buf_len}, {2, (void *)buf_set_len}};
        d_map.impl = {{0, (void *)map_lookup}, {1, (void *)map_size}, {2, (void *)map_has}, {3, (void *)map_split}};
        d_mapiter.impl = {{0, (void *)map_first}};
        d_iter.impl = {{0, (void *)it_current}, {1, (void *)it_has}, {2, (void *)it_next}, {3, (void *)it_many}};
        d_pair.impl = {{0, (void *)pair_key}, {1, (void *)pair_value}};
        sp = new Space();
        sp->class_name = L"Windows.Xbox.Storage.ConnectedStorageSpace";
        sp->machine = machine;
        sp->dir = saves_root() + (machine ? L"machine\\" : L"player-1\\");
        make_dirs(sp->dir.substr(0, sp->dir.size() - 1));
        wadd(sp, d_space);
        hlog("storage: %s saves in %s", machine ? "machine" : "user", narrow(sp->dir).c_str());
    }
    return sp;
}

// ---- statics
static WIfaceDesc d_stat = {"IConnectedStorageSpaceStatics", wguid("07020414-b3e9-47c8-a36f-f24e2dc65573"), 4};
static GUID space_op() { return piid(sig_async_op(sig_rc("Windows.Xbox.Storage.ConnectedStorageSpace", IID_ISpace))); }
static HRESULT STDMETHODCALLTYPE st_user(void *, void *user, void **op) {
    if (!op) return E_POINTER;
    if (!user) { *op = NULL; return E_INVALIDARG; }
    *op = wdefault(make_async_op(space_op(), ELEM_OBJECT, (uint64_t)wdefault(space_for(false)), S_OK, "the user's storage"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE st_user_ondemand(void *s, void *user, void **op) { return st_user(s, user, op); }
static HRESULT STDMETHODCALLTYPE st_machine(void *, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(space_op(), ELEM_OBJECT, (uint64_t)wdefault(space_for(true)), S_OK, "the machine's storage"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE st_machine_scid(void *s, HSTRING, void **op) { return st_machine(s, op); }
static WObject *make_statics() {
    d_stat.impl = {{0, (void *)st_user}, {1, (void *)st_user_ondemand}, {2, (void *)st_machine}, {3, (void *)st_machine_scid}};
    WObject *o = new WObject();
    o->class_name = L"Windows.Xbox.Storage.ConnectedStorageSpace";
    wadd(o, d_stat);
    return o;
}
static struct Reg { Reg() { winrt_register(L"Windows.Xbox.Storage.ConnectedStorageSpace", make_statics); } } g_reg;
