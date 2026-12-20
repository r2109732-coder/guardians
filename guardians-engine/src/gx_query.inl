// gx_query.inl - the game's occlusion queries, counted on the GPU. The game asks whether things are visible (Begin /
// End of OCCLUSION and OCCLUSION_PREDICATE queries around their depth-only draws) and reads the answers with GetData;
// before, GetData answered "visible" at once and the lights of distant ships (small glowing orbs) showed through
// rocks, drop pods and the player's gun - the game fades those lights by the counts it reads.
// Each query has a slot in one D3D12 occlusion query heap. Results are resolved into a buffer in video memory in
// batches (runs of slots) when the list closes (one resolve per End made the GPU wait for each query: ~2 ms a frame),
// and the used part is copied into a readback buffer: GetData answers once the GPU is past that submission, S_FALSE
// until then (as on the console). A query whose Begin and End fall into different command lists answers "visible".
// The game overlaps its queries (a count around a whole depth pass, a predicate per object inside it); overlapping
// D3D12 occlusion queries count wrong on this hardware, so they never overlap here: the ones counting end when another
// begins and answer "visible", the new (innermost) one counts alone.
// Only COUNT queries (OCCLUSION) get the GPU's answer; PREDICATES (OCCLUSION_PREDICATE) answer "visible" as before,
// and GPU predication (SetPredication: draws skipped when their predicate counted nothing) is built but OFF. Some of
// D3D12's counts are 0 where the console's are not: with predicates answered, terrain the game culls by them went
// missing (the snow floor at the bottom of the cliff, a patch under a rock arch) and with GPU predication half the
// helmet visor. The lights are faded by counts, so they stay hidden (checked twice at the same spots).
// 2026-11-30, compared with Halo 5: Forge's PC build and GUARDIANS_QUERY_SITES: the counts that hid terrain
// are the ~16000 per-instance box queries (qs_class 6); the lights and lens flares use the occlusion cache's counts
// (class 2); the pass-wide count is never read. GUARDIANS_QUERIES=3 (the default since): only class 2 is counted on
// the GPU (the orbs fade behind rocks, nothing overlaps); every other query is not issued and answers "visible".
// 0: the old answers (orbs); 6: all counts real; 1 (test): predicates real too; 5: + predication; 4: predication only;
// 2: overlapping ones uncounted; 7: counts 0. Included by gx_render.inl after gfx_submit.
static const UINT OQ_CAP = 1u << 16;
static struct OcclusionQueries {
    int on = -1;
    ID3D12QueryHeap *heap = NULL;
    ID3D12Resource *pred = NULL, *rb = NULL;     // video memory (predication) / readback (GetData), 8 bytes a slot
    const volatile uint64_t *rb_map = NULL;
    D3D12_RESOURCE_STATES pred_state = D3D12_RESOURCE_STATE_COPY_DEST;
    std::vector<uint32_t> free_slots;
    uint32_t next = 0;
    std::vector<GxQuery *> active;               // begun in the open list, not ended yet
    std::vector<std::pair<uint32_t, D3D12_QUERY_TYPE>> unresolved;   // ended in the open list, not resolved yet
    std::vector<uint8_t> pending = std::vector<uint8_t>(OQ_CAP);     // (by slot: in unresolved)
    uint64_t resolves = 0, flushes = 0;
    uint64_t begun = 0, ended = 0, split = 0, overlapped = 0, predicated = 0, get_ready = 0, get_pending = 0;
} OQ;
// GUARDIANS_QUERY_TRACE=<s> (diagnostic): one frame from that time on, every query event and draw in order, written to
// data\logs\query-trace.txt (B begin, E end, P predication set, G GetData answer, D draw)
static FILE *g_qt_file;
static uint64_t g_qt_frame = ~0ull;
static std::vector<std::pair<int32_t, int>> g_qt_slots;   // (slot, 1 = count query) ended in the traced frame
static const volatile uint64_t *g_qt_rb;
static volatile bool g_qt_now;                    // (diagnostic) arm the trace at the next frame (GUARDIANS_QUERY_TRACE=flare)
static bool qt_on() {
    static int armed = -1;
    static double at = 0;
    if (armed < 0) { char v[16]; armed = env_get("GUARDIANS_QUERY_TRACE", v, sizeof v) ? 1 : 0; if (armed) at = strcmp(v, "flare") ? atof(v) : 1e30; }
    if (armed == 1 && g_qt_now) at = 0;
    if (armed == 1 && now_s() >= at) {
        armed = 2;
        g_qt_frame = G.frames + 1;
        g_qt_file = _wfopen((std::wstring(g_dir) + L"data\\logs\\query-trace.txt").c_str(), L"w");
        hlog("own: query trace: frame %llu to data\\logs\\query-trace.txt", (unsigned long long)g_qt_frame);
    }
    if (armed == 2 && G.frames > g_qt_frame && g_qt_file) { fclose(g_qt_file); g_qt_file = NULL; armed = 3; hlog("own: query trace written"); }
    if (armed == 3 && G.frames > g_qt_frame + 6 && g_qt_rb) {   // the traced frame's results, once the GPU is well past it
        armed = 4;
        std::string t;
        int zero = 0;
        for (auto &x : g_qt_slots) {
            uint64_t v = g_qt_rb[x.first];
            if (!v) zero++;
            char b[48];
            snprintf(b, sizeof b, " %d%s=%llu", x.first, x.second ? "c" : "", (unsigned long long)v);
            if (t.size() < 1800) t += b;
        }
        hlog("own: query trace: the traced frame's %zu results (%d zero):%s", g_qt_slots.size(), zero, t.c_str());
    }
    return g_qt_file && G.frames == g_qt_frame;
}
static void qt(const char *fmt, ...) {
    if (!qt_on()) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_qt_file, fmt, ap);
    va_end(ap);
    fputc('\n', g_qt_file);
}
// Which query is which, by where the game keeps it (its out argument at CreateQuery / CreatePredicate). This build makes
// its fixed tables at start (game+0x2247ed0), the same scheme as Halo 5: Forge's PC build:
//   1 the pass-wide count around the light / flare / instance tests (game+0x948494): begun and ended, never read back
//   2 / 3 the occlusion cache's 2048 count / predicate pairs (game+0x642870): lights, lens flares; counts read at
//     game+0x717150 and fade the lights of distant ships (the orbs), predicates never begun
//   4 the 1024 per-object predicates (game+0x5a363c): Begin / End around a level instance's own depth draw,
//     SetPredication(FALSE) around its later passes in the same frame
//   6 (heap) the per-instance counts (made at game+0x84f914 when a BSP loads, ~16000): a 36-vertex box per level
//     instance (game+0x63cd30), read next frame at game+0x85e4bb - a count of 0 hides that instance (rocks, cliffs,
//     floors) until it is tested again. Forge does the same on D3D12.
static const uint64_t QS_PASS = 0x144d86710, QS_CACHE = 0x144d6a708, QS_OBJ = 0x144d84708;
static int qs_class(const GxQuery *q) {
    uint64_t h = q->home;
    if (h == QS_PASS) return 1;
    if (h >= QS_CACHE && h < QS_CACHE + 0x800 * 0x30) { uint64_t o = (h - QS_CACHE) % 0x30; return o == 0x10 ? 2 : o == 0x18 ? 3 : 7; }
    if (h >= QS_OBJ && h < QS_OBJ + 0x400 * 8) return 4;
    if (h >= g_game_lo && h < g_game_hi) return 5;
    return 6;
}
static bool oq_on() {
    if (OQ.on < 0) { char v[8]; OQ.on = env_get("GUARDIANS_QUERIES", v, sizeof v) && v[0] >= '0' && v[0] <= '7' ? v[0] - '0' : 3; }   // 3 (default): the occlusion cache's counts real; 0: the old answers; 6: all counts real; 1: all GetData real, 5: + predication, 4: predication only, 2: overlaps uncounted (tests)
    return OQ.on > 0;
}
// mode 3: only the occlusion cache's counts (lights, lens flares) are counted on the GPU; every other query (the
// instance boxes, the pass-wide count, the predicates) is not issued at all and answers as in mode 0
// The occlusion cache's tests by kind: the key's first number is view * 9 + kind (game+0x642870), 0 a lens flare, 3 a light.
static int cache_kind(const GxQuery *q) {
    uint64_t h = q->home;
    if (h < QS_CACHE || h >= QS_CACHE + 0x800 * 0x30) return -1;
    return *(const int32_t *)(h - (h - QS_CACHE) % 0x30 + 0x20) % 9;
}
static bool light_tests_on() {                    // GUARDIANS_LIGHT_TESTS=0: lights answer "visible", flares are still counted
    static int on = -1;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_LIGHT_TESTS", v, sizeof v) && v[0] == '0'); }
    return on == 1;
}
static bool oq_gpu(const GxQuery *q) { return OQ.on != 3 || (qs_class(q) == 2 && (light_tests_on() || cache_kind(q) != 3)); }
static bool oq_kind(const GxQuery *q) { return q->desc.Query == D3D11_QUERY_OCCLUSION || q->desc.Query == D3D11_QUERY_OCCLUSION_PREDICATE; }
static D3D12_QUERY_TYPE oq_type(const GxQuery *q) {
    return q->desc.Query == D3D11_QUERY_OCCLUSION ? D3D12_QUERY_TYPE_OCCLUSION : D3D12_QUERY_TYPE_BINARY_OCCLUSION;
}
static bool oq_init() {                          // (G.lock held)
    if (OQ.heap) return true;
    if (!oq_on() || !G.d3d) return false;
    D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, OQ_CAP, 0};
    if (FAILED(G.d3d->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&OQ.heap))) { OQ.heap = NULL; OQ.on = 0; return false; }
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (UINT64)OQ_CAP * 8; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES dh = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_HEAP_PROPERTIES rh = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    void *m = NULL;
    if (FAILED(G.d3d->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&OQ.pred)) ||
        FAILED(G.d3d->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&OQ.rb)) ||
        FAILED(OQ.rb->Map(0, NULL, &m)) || !m) {
        hlog("own: occlusion queries: the query heap's buffers could not be made: off");
        OQ.on = 0;
        return false;
    }
    OQ.rb_map = (const volatile uint64_t *)m;
    hlog("own: occlusion queries and predication on the GPU (%u slots)", OQ_CAP);
    return true;
}
static void oq_pred_state(DList *l, D3D12_RESOURCE_STATES want) {
    if (OQ.pred_state == want) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = OQ.pred;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = OQ.pred_state;
    b.Transition.StateAfter = want;
    l->ResourceBarrier(1, &b);
    OQ.pred_state = want;
}
// the ended queries' results into the predication buffer: sorted, in runs of neighbouring slots of one type
static void oq_resolve_pending(DList *l) {
    if (OQ.unresolved.empty()) return;
    std::sort(OQ.unresolved.begin(), OQ.unresolved.end());
    oq_pred_state(l, D3D12_RESOURCE_STATE_COPY_DEST);
    size_t i = 0, n = OQ.unresolved.size();
    while (i < n) {
        uint32_t start = OQ.unresolved[i].first;
        D3D12_QUERY_TYPE t = OQ.unresolved[i].second;
        size_t j = i + 1;
        while (j < n && OQ.unresolved[j].second == t && OQ.unresolved[j].first <= OQ.unresolved[j - 1].first + 1) j++;
        uint32_t end = OQ.unresolved[j - 1].first + 1;
        l->ResolveQueryData(OQ.heap, t, start, end - start, OQ.pred, (UINT64)start * 8);
        OQ.resolves++;
        i = j;
    }
    for (auto &u : OQ.unresolved) OQ.pending[u.first] = 0;
    OQ.unresolved.clear();
    OQ.flushes++;
}
// a submission is about to close the open list: queries still active there are ended in it (a D3D12 query lives in
// one list); their results count as visible
static bool oq_counting() {
    for (const GxQuery *q : OQ.active) if (q->oq_list == G.list_gen && q->oq_active) return true;
    return false;
}
static void oq_list_closing(DList *l) {
    for (GxQuery *q : OQ.active) {
        if (q->oq_list == G.list_gen && q->oq_active) {
            l->EndQuery(OQ.heap, oq_type(q), (UINT)q->oq_slot);
            q->oq_active = false;
            q->oq_split = true;
            OQ.split++;
        }
    }
    OQ.active.clear();
    oq_resolve_pending(l);
    if (OQ.next) {                                // the results for GetData (the predicate buffer's state carries over: lists are played in order)
        oq_pred_state(l, D3D12_RESOURCE_STATE_COPY_SOURCE);
        l->CopyBufferRegion(OQ.rb, 0, OQ.pred, 0, (UINT64)OQ.next * 8);
    }
}
static bool light_diag_on();
static void light_test_read(const GxQuery *q, uint64_t v);
static void rd_query_begin(GxContext *c, GxQuery *q) {
    if (!q || !oq_kind(q) || !ctx_live(c) || !oq_gpu(q)) return;
    const ParStop stop;
    lc_break(4);
    std::lock_guard<std::mutex> lk(G.lock);
    if (!oq_init()) return;
    if (q->oq_slot < 0) {
        if (!OQ.free_slots.empty()) { q->oq_slot = (int32_t)OQ.free_slots.back(); OQ.free_slots.pop_back(); }
        else if (OQ.next < OQ_CAP) q->oq_slot = (int32_t)OQ.next++;
        else return;                              // (all slots in use: this one stays "visible")
    }
    DList *l = gfx_list();
    if (q->oq_active && q->oq_list == G.list_gen) {   // begun twice: the first ends
        l->EndQuery(OQ.heap, oq_type(q), (UINT)q->oq_slot);
        q->oq_active = false;
        for (size_t i = 0; i < OQ.active.size(); i++) if (OQ.active[i] == q) { OQ.active[i] = OQ.active.back(); OQ.active.pop_back(); break; }
    }
    // Other queries may be counting: the game overlaps them (a count query around a whole depth pass, a predicate per
    // object inside it). Overlapping D3D12 occlusion queries count wrong on this hardware (the outer count read 0 after
    // hundreds of draws, most predicates 0: their objects' colour draws were skipped - the missing snow floor at the
    // bottom of the cliff). So they never overlap here: the ones counting end now and answer "visible" (as all did before
    // queries were counted), and the new one - the per-object predicate that decides what is drawn - counts alone.
    // GUARDIANS_QUERIES=2 (test): the new one is not counted instead.
    if (!OQ.active.empty()) {
        OQ.overlapped++;
        if (OQ.on == 2) { q->oq_active = false; q->oq_split = true; q->oq_issued = true; return; }
        for (GxQuery *o : OQ.active) {
            if (o->oq_list == G.list_gen && o->oq_active) l->EndQuery(OQ.heap, oq_type(o), (UINT)o->oq_slot);
            o->oq_active = false;
            o->oq_split = true;
            o->oq_issued = true;
        }
        OQ.active.clear();
    }
    const uint8_t *ce = q->home >= QS_CACHE && q->home < QS_CACHE + 0x800 * 0x30 ? (const uint8_t *)(q->home - (q->home - QS_CACHE) % 0x30) : NULL;
    qt("B %d %s active-others %zu ctx %p key %d %d %d", q->oq_slot, q->desc.Query == D3D11_QUERY_OCCLUSION ? "count" : "pred", OQ.active.size(), (void *)c,
       ce ? *(const int *)(ce + 0x20) : -1, ce ? *(const int *)(ce + 0x24) : -1, ce ? *(const int *)(ce + 0x28) : -1);
    l->BeginQuery(OQ.heap, oq_type(q), (UINT)q->oq_slot);
    q->oq_drew_not = false;
    q->oq_active = true;
    q->oq_list = G.list_gen;
    OQ.active.push_back(q);
    OQ.begun++;
}
static void rd_query_end(GxContext *c, GxQuery *q) {
    if (!q || !oq_kind(q) || !ctx_live(c) || !oq_gpu(q)) return;
    const ParStop stop;
    lc_break(5);
    std::lock_guard<std::mutex> lk(G.lock);
    if (!OQ.heap || q->oq_slot < 0) return;
    bool same = q->oq_active && q->oq_list == G.list_gen && G.open;
    qt("E %d%s", q->oq_slot, same ? "" : " (not counting: split)");
    if (qt_on() && same) { g_qt_slots.push_back({q->oq_slot, q->desc.Query == D3D11_QUERY_OCCLUSION}); g_qt_rb = OQ.rb_map; }
    q->oq_active = false;
    if (!same) {                                  // begun in an earlier list (ended there at its submission), or never begun
        q->oq_split = true;
        q->oq_issued = true;
        q->oq_fence = 0;
        return;
    }
    DList *l = gfx_list();
    D3D12_QUERY_TYPE t = oq_type(q);
    UINT s = (UINT)q->oq_slot;
    l->EndQuery(OQ.heap, t, s);
    if (!OQ.pending[s]) { OQ.pending[s] = 1; OQ.unresolved.push_back({s, t}); }   // (ended twice in this list: resolved once)
    q->oq_split = q->oq_drew_not;                 // (a draw inside it was left out: its count says nothing)
    q->oq_issued = true;
    q->oq_fence = G.submitted + 1;                // the open list's submission
    for (size_t i = 0; i < OQ.active.size(); i++) if (OQ.active[i] == q) { OQ.active[i] = OQ.active.back(); OQ.active.pop_back(); break; }
    OQ.ended++;
}
// GetData of an occlusion query: S_OK with the result once the GPU is past its End, S_FALSE until then (submitting the
// open list unless the game said DONOTFLUSH); never issued or split: visible
static HRESULT rd_query_get(GxQuery *q, void *data, UINT size, UINT flags) {
    uint64_t v = 1;
    if (OQ.on == 7) {                                 // (test) counts 0, predicates "visible": what the game hides by counts
        if (q->desc.Query == D3D11_QUERY_OCCLUSION) { if (size >= 8) *(UINT64 *)data = 0; } else if (size >= 4) *(BOOL *)data = TRUE;
        return S_OK;
    }
    if (OQ.on == 4 || (OQ.on == 6 && q->desc.Query != D3D11_QUERY_OCCLUSION) || !oq_gpu(q)) {   // (6: predicates answer "visible"; 3: all but the cache's counts)
        if (q->desc.Query == D3D11_QUERY_OCCLUSION) { if (size >= 8) *(UINT64 *)data = 1; } else if (size >= 4) *(BOOL *)data = TRUE;
        return S_OK;
    }
    bool flush = false, pending = false;
    {
        std::lock_guard<std::mutex> lk(G.lock);
        bool visible_answer = !OQ.heap || q->oq_slot < 0 || !q->oq_issued || q->oq_split;
        if (!visible_answer) {
            if (G.fence->GetCompletedValue() < q->oq_fence) {
                flush = !(flags & D3D11_ASYNC_GETDATA_DONOTFLUSH) && q->oq_fence > G.submitted;
                pending = true;
                OQ.get_pending++;
            } else {
                v = OQ.rb_map[q->oq_slot];
                OQ.get_ready++;
                if (light_diag_on()) light_test_read(q, v);
            }
        }
    }
    if (pending) {
        qt("G %d pending%s", q->oq_slot, flush ? " (flush)" : "");
        if (flush) rd_flush();
        return S_FALSE;
    }
    qt("G %d -> %llu", q->oq_slot, (unsigned long long)v);
    if (q->desc.Query == D3D11_QUERY_OCCLUSION) { if (size >= 8) *(UINT64 *)data = v; }
    else if (size >= 4) *(BOOL *)data = v != 0;
    return S_OK;
}
// the game's draw under SetPredication: predicated on the GPU (before the draw: set; after it: cleared)
static bool oq_predicate_begin(DList *l, const GxQuery *q, BOOL value) {

    if (!q || !OQ.heap || q->oq_slot < 0 || !q->oq_issued || q->oq_split || (OQ.on != 4 && OQ.on != 5)) return false;   // (GPU predication: tests only, see the top)
    if (q->oq_fence == G.submitted + 1 && q->oq_active) return false;   // (still being counted: draw)
    if (!OQ.unresolved.empty()) oq_resolve_pending(l);
    oq_pred_state(l, D3D12_RESOURCE_STATE_PREDICATION);
    // D3D11: skipped when the predicate's result equals PredicateValue (FALSE: skipped when nothing passed)
    l->SetPredication(OQ.pred, (UINT64)q->oq_slot * 8, value ? D3D12_PREDICATION_OP_NOT_EQUAL_ZERO : D3D12_PREDICATION_OP_EQUAL_ZERO);
    OQ.predicated++;
    return true;
}
static void oq_predicate_end(DList *l) { l->SetPredication(NULL, 0, D3D12_PREDICATION_OP_EQUAL_ZERO); }
static void oq_forget(GxQuery *q) {               // (the query object goes; its slot can be used again)
    if (q->oq_slot < 0) return;
    std::lock_guard<std::mutex> lk(G.lock);
    for (size_t i = 0; i < OQ.active.size(); i++) if (OQ.active[i] == q) { OQ.active[i] = OQ.active.back(); OQ.active.pop_back(); break; }
    OQ.free_slots.push_back((uint32_t)q->oq_slot);
    q->oq_slot = -1;
}
// GUARDIANS_QUERY_SITES=1 (diagnostic): which game code makes, begins, ends, reads and predicates on which queries,
// summed per call site and written every 10 s (the query classes: qs_class, above oq_on).
static bool qs_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = env_get("GUARDIANS_QUERY_SITES", v, sizeof v) && v[0] == '1' ? 1 : 0; }
    return on == 1;
}
static const char *const QS_CLASS[] = {"?", "pass-wide count", "cache count", "cache predicate", "object predicate",
                                       "kept in the game image", "kept on the heap", "cache (other field)"};
static const char *const QS_WHAT[] ={"made", "Begin", "End", "GetData", "SetPredication(FALSE)", "SetPredication(TRUE)"};
static std::mutex g_qs_lock;
static std::map<std::tuple<int, uint64_t, uint64_t, int, int>, uint64_t> g_qs;   // (what, caller, made at, class, type) -> calls
static void qs_note(int what, GxQuery *q, uint64_t caller) {
    if (!q || !qs_on()) return;
    std::lock_guard<std::mutex> lk(g_qs_lock);
    g_qs[std::make_tuple(what, caller, q->made_from, qs_class(q), (int)q->desc.Query)]++;
}
static void qs_dump() {
    if (!qs_on()) return;
    static std::map<std::tuple<int, uint64_t, uint64_t, int, int>, uint64_t> last;
    std::vector<std::pair<std::tuple<int, uint64_t, uint64_t, int, int>, uint64_t>> rows;
    {
        std::lock_guard<std::mutex> lk(g_qs_lock);
        if (g_qs == last) return;
        last = g_qs;
        rows.assign(g_qs.begin(), g_qs.end());
    }
    auto off = [](uint64_t a) { return a >= g_game_lo && a < g_game_hi ? (unsigned long long)(a - g_game_lo) : (unsigned long long)a; };
    hlog("own: query sites (%zu, totals since start):", rows.size());
    int n = 0;
    for (auto &r : rows) {
        int what, cls, type; uint64_t caller, from;
        std::tie(what, caller, from, cls, type) = r.first;
        if (++n > 120) { hlog("own:   ... %zu more", rows.size() - 120); break; }
        hlog("own:   %-21s from game+0x%llx: %llu  (%s, D3D11 query type %d, made at game+0x%llx)", QS_WHAT[what], off(caller),
             (unsigned long long)r.second, QS_CLASS[cls], type, off(from));
    }
}
// GUARDIANS_FLARE_DIAG=1 (diagnostic): the lens flares' occlusion factor, read from the game's own data once a frame.
// The game draws each flare at count / expected (game+0x6452a4; Forge the same): count = what its occlusion test
// counted (the occlusion cache entry keyed (view * 9, flare, 0), count at +4), expected = the test's area in pixels
// the CPU worked out (flare record +0x4c), both raised to 10 when below; no upper limit. Logs every flare drawn with a
// factor over 1.2 (at most 200 lines) and, every second, the largest factor seen.
static bool flare_diag_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = env_get("GUARDIANS_FLARE_DIAG", v, sizeof v) && v[0] == '1' ? 1 : 0; }
    return on == 1;
}
// each flare test's quad as the GPU draws it (flare_quad_note in gx_render.inl: its corners projected on the CPU the way
// the test's vertex shader does): area in pixels, the part inside the viewport (bounding box), by the test's query object
// GUARDIANS_LIGHT_DIAG=1 (diagnostic): the lights' occlusion tests (game+0x6b86e0: a 60-vertex sphere, 1.06 x the light's
// radius, drawn against the depth buffer; a light whose test counted 0 is not drawn). light_test_note (gx_render.inl)
// projects the sphere on the CPU the way the test's vertex shader does; light_test_read compares the GPU's count with it
// when the game reads the result.
struct LightTest { float pos[3], r, x0, y0, x1, y1, znear, zfar, vpw, vph; int behind; uint64_t frame, draw; };
static std::unordered_map<const void *, LightTest> g_lt;
static bool light_diag_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = env_get("GUARDIANS_LIGHT_DIAG", v, sizeof v) && v[0] == '1' ? 1 : 0; }
    return on == 1;
}
static void light_test_read(const GxQuery *q, uint64_t v) {   // (G.lock held)
    auto it = g_lt.find(q);
    if (it == g_lt.end()) return;
    const LightTest &t = it->second;
    static uint64_t n, zero, zero_big;
    static double told;
    static int lines;
    n++;
    float on = std::max(0.f, std::min(t.x1, t.vpw) - std::max(t.x0, 0.f)) * std::max(0.f, std::min(t.y1, t.vph) - std::max(t.y0, 0.f));
    if (!v) { zero++; if (on > 20000 || t.behind) zero_big++; }
    if (((!v && (on > 20000 || t.behind)) || (lines & 7) == 7) && lines < 1200) {
        lines++;
        hlog("own: light test: light %.2f %.2f %.2f r %.2f: counted %llu; sphere on screen %.0f,%.0f..%.0f,%.0f (%.0f px), depth %.6f..%.6f, %d corners behind the camera; "
             "drawn in frame %llu, read in %llu", t.pos[0], t.pos[1], t.pos[2], t.r, (unsigned long long)v, t.x0, t.y0, t.x1, t.y1, on, t.zfar, t.znear, t.behind,
             (unsigned long long)t.frame, (unsigned long long)G.frames);
    }
    {   // each light's results in a row: the ones that keep changing between 0 and a count while their sphere hardly moves
        struct Hist { std::vector<uint32_t> v; LightTest first; double t0; int flips; bool last; uint64_t f_last; std::string txt; };
        static std::unordered_map<int32_t, Hist> hist;
        uint64_t h = q->home;
        int32_t id = h >= QS_CACHE ? *(const int32_t *)(h - (h - QS_CACHE) % 0x30 + 0x28) : 0;
        Hist &x = hist[id];
        if (x.v.empty()) { x.first = t; x.t0 = now_s(); x.flips = 0; x.txt.clear(); }
        else if (x.last != (v != 0)) x.flips++;
        x.last = v != 0;
        char b[48];
        snprintf(b, sizeof b, " %llu:%llu", (unsigned long long)(t.frame - x.first.frame), (unsigned long long)v);
        if (x.txt.size() < 700) x.txt += b;
        x.v.push_back((uint32_t)v);
        if (now_s() - x.t0 > 0.5) {
            static int hl;
            if (x.flips >= 5 && hl++ < 400)
                hlog("own: light %d (%.2f %.2f %.2f r %.2f, first test draw %llu) flips %d times in %zu tests; sphere then %.0f,%.0f..%.0f,%.0f depth %.6f..%.6f, now %.0f,%.0f..%.0f,%.0f "
                     "depth %.6f..%.6f; frame:count%s", id, t.pos[0], t.pos[1], t.pos[2], t.r, (unsigned long long)x.first.draw, x.flips, x.v.size(), x.first.x0, x.first.y0, x.first.x1, x.first.y1, x.first.zfar, x.first.znear,
                     t.x0, t.y0, t.x1, t.y1, t.zfar, t.znear, x.txt.c_str());
            x.v.clear();
        }
    }
    if (now_s() - told > 5) { told = now_s(); hlog("own: light tests read: %llu, counted 0: %llu, of those large on screen: %llu", (unsigned long long)n,
                                                   (unsigned long long)zero, (unsigned long long)zero_big); }
    g_lt.erase(it);
}
struct FlareQuad { float area, onscreen; uint64_t frame; };
static std::mutex g_fq_lock;
static std::unordered_map<const void *, FlareQuad> g_fq;
static void flare_diag_tick() {
    if (!flare_diag_on()) return;
    const uint8_t *recs = (const uint8_t *)0x1451b87d8ull, *cache = (const uint8_t *)QS_CACHE;
    const int32_t *stamp = (const int32_t *)0x1451c6fd8ull;
    if (!readable(recs, 0x200 * 0x70) || !readable(cache, 0x800 * 0x30) || !readable(stamp, 4)) return;
    static int lines;
    static double sec_t;
    static float sec_max;
    static int sec_n;
    int32_t now = *stamp;
    for (int i = 0; i < 0x200; i++) {
        const uint8_t *r = recs + i * 0x70;
        if (*(const int32_t *)(r + 0x48) != now) continue;
        int32_t expected = *(const int32_t *)(r + 0x4c);
        for (int s = 0; s < 0x800; s++) {
            const uint8_t *e = cache + s * 0x30;
            if (*(const int32_t *)(e + 0x24) != i || *(const int32_t *)(e + 0x28) != 0 || *(const int32_t *)(e + 0x20) % 9 || !e[1]) continue;
            int32_t c = *(const int32_t *)(e + 4), cc = (c >= 1 && c <= 9) ? 10 : c, n = expected < 10 ? 10 : expected;
            float f = (float)cc / (float)n;
            sec_n++;
            if (f > sec_max) {
                sec_max = f;
                if (f > 1.2f && lines < 400) {
                    lines++;
                    FlareQuad fq = {-1, -1, 0};
                    {
                        std::lock_guard<std::mutex> g(g_fq_lock);
                        auto it = g_fq.find(*(const void *const *)(e + 0x10));
                        if (it != g_fq.end()) fq = it->second;
                    }
                    hlog("own: flare %d: factor %.2f (counted %d, expected %d; key %d, cache slot %d, frame %llu); its test quad as drawn: "
                         "%.1f px, %.1f on screen (frame %llu)", i, f, c, expected, *(const int32_t *)(e + 0x20), s, (unsigned long long)G.frames,
                         fq.area, fq.onscreen, (unsigned long long)fq.frame);
                }
            }
            if (f > 5.0f && now_s() > 60) g_qt_now = true;   // GUARDIANS_QUERY_TRACE=flare: trace the next frame
        }
    }
    if (now_s() - sec_t >= 1.0) {
        // the render camera (game+0x640ca8: [0x144d698b0 + index * 8], index at 0x144545e5c): its viewport rectangle at
        // +0x168 (x0, y0, x1, y1 as int16) is what the game sizes the flares' expected areas by
        int16_t vr[4] = {};
        const int32_t *ci = (const int32_t *)0x144545e5cull;
        if (readable(ci, 4) && *ci >= 0 && *ci < 64) {
            const uint8_t *const *slot = (const uint8_t *const *)(0x144d698b0ull + (uint64_t)*ci * 8);
            if (readable(slot, 8) && *slot && readable(*slot + 0x168, 8)) memcpy(vr, *slot + 0x168, 8);
        }
        if (sec_n) hlog("own: flares: %d drawn-with-a-result in the last second, largest factor %.2f; camera viewport %d,%d..%d,%d",
                        sec_n, sec_max, vr[0], vr[1], vr[2], vr[3]);
        sec_t = now_s(); sec_max = 0; sec_n = 0;
    }
}
static void oq_status() {                         // the status thread, every 10 s
    if (!OQ.heap) return;
    static uint64_t last[6];
    uint64_t now[6] = {OQ.begun, OQ.ended, OQ.split, OQ.predicated, OQ.get_ready, OQ.get_pending};
    if (!memcmp(now, last, sizeof now)) return;
    hlog("own: occlusion queries: %llu begun, %llu ended (%llu across a submission: visible; %llu begun while others counted), %llu draws predicated, GetData %llu "
         "ready / %llu not yet", (unsigned long long)OQ.begun, (unsigned long long)OQ.ended, (unsigned long long)OQ.split,
         (unsigned long long)OQ.overlapped, (unsigned long long)OQ.predicated, (unsigned long long)OQ.get_ready, (unsigned long long)OQ.get_pending);
    hlog("own: occlusion queries: results resolved in %llu runs at %llu points", (unsigned long long)OQ.resolves, (unsigned long long)OQ.flushes);
    memcpy(last, now, sizeof now);
}
