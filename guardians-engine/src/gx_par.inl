// gx_par.inl - the game's bundles recorded by several threads at once (included by gx_defer.inl after replay).
// Past the first mission nearly every draw comes from a bundle (a command list recorded once and executed every frame):
// ~1150 bundles with ~20000 draws a frame, in two unbroken runs, 75 % of the frame on the game's drawing thread. A bundle
// starts from the state the game has bound and leaves it as it was, so bundles can be recorded side by side.
//
// The game's thread puts the bundles it executes into chunks (~160 draws: the bound state at the chunk's start and what
// changed between its bundles). The drawing threads take the chunks in order and record each into a stream of its own,
// ahead of its turn: they only READ what all draws share (resource states, page marks, caches), and the draw code for
// that (pw_draw) does nothing but look whether everything a draw needs is ready. If something is not - a texture to send
// up, a resource in another state, a new pipeline - the chunk waits until all before it are in order (its turn), the
// other threads pause between two draws, and rd_draw, the code every draw went through before, does that one draw.
// What was recorded ahead counts only if nothing it relied on has changed since (g_spec_epoch); otherwise it is recorded
// again. The streams go to the players in the chunks' order, whoever finished first.
// Every other call of the game's that records, submits or changes memory waits for the batch first (ParStop).
// GUARDIANS_DRAW_THREADS=<n>: how many (0: every draw on the game's thread, as before).
enum { PC_QUEUED = 0, PC_TAKEN = 1, PC_DONE = 2 };
enum { PO_STATE = 1, PO_LIST = 2 };
static const size_t ST_BIND = offsetof(StageState, last_sh);          // a stage's bindings; after them its caches
static const size_t RS_TAIL = offsetof(RState, uav);
static_assert(ST_BIND % 32 == 0, "a stage's bindings in blocks of 32 bytes");
static_assert(RS_TAIL == 6 * sizeof(StageState), "the stages come first");
struct PwChunk {
    uint64_t no;
    volatile int32_t state;
    uint32_t draws;                               // how many draws its bundles hold
    std::vector<uint8_t> ops;                     // {kind, n}: PO_STATE n x {offset, 32 bytes}; PO_LIST {list}
    std::vector<GxCmdList *> lists;               // (held until the batch is over)
    // what was recorded
    uint32_t epoch;                               // g_spec_epoch when it was begun
    DList *d, *dd;                                // its calls; the descriptors it writes (good whatever becomes of its calls)
    uint32_t drawn;
    std::vector<GxResource *> wrote;              // the targets it draws into
    std::vector<GxResource *> shared;             // textures it samples whose memory another one was written over
    uint64_t snaps, snap_bytes;
    std::vector<ChkDraw> chk;                     // (GUARDIANS_PAR_CHECK)
    RState base;                                  // the game's bindings at its start
};
struct PwTargets {
    bool ok;
    uint32_t mut;
    GxView *vrtv[8], *vdsv;
    UINT nrtv;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[8], dsv;
    ID3D12Resource *res[8], *dres;
    DXGI_FORMAT rtf[8], dsf;
    UINT nrt, samples;
    bool has_ds, ds_ro;
    GpuRes *dg;
    std::vector<D3D12_RESOURCE_BARRIER> st_to, st_back;   // read-only depth with a written stencil: around each draw
};
static const int PW_WHY = 40;
// What a draw found not ready, for the next batches like this one (par_prepare): they have it done before they begin
enum { PK_NONE = 0, PK_READ, PK_TARGET, PK_DEPTH, PK_SHIFT, PK_SYNC, PK_ARGS };
struct PwMiss { GxResource *r; uint32_t kind, want; uint64_t off, n; };
struct ParPrep { PwMiss m; uint64_t frame; };
// What this thread found last, by key: in its own cache. The shared tables behind it are in other cores' caches as often as not
// (a look at one took longer than copying 256 bytes of constants again), so they are asked only for what is worth it.
struct PwOwn {
    static const uint32_t N = 4096;
    struct E { uint64_t key; uint64_t v; } e[N];
    bool find(uint64_t key, uint64_t *v) const { const E &x = e[(uint32_t)(key >> 20) & (N - 1)]; if (x.key != key) return false; *v = x.v; return true; }
    void put(uint64_t key, uint64_t v) { e[(uint32_t)(key >> 20) & (N - 1)] = E{key, v}; }
};
struct alignas(64) PW {
    volatile int32_t running;                     // reading shared state now (0: paused, waiting, idle)
    char pad[60];
    int id;
    GxContext *ctx;                               // a context of its own: the bundle's bindings
    RState *run;
    PwChunk *c;
    bool turn, dead;                              // every chunk before this one is in order / what it counted on has changed
    DList *l, *dd;
    EmitCache ec;
    uint64_t rcur, rend;                          // its piece of the upload ring
    uint32_t vcur, vend;                          // ... of the view heap
    uint32_t gen;
    std::vector<CopyJob> *cur;
    PwOwn tabs, snaps;
    uint64_t salt_list, salt_frame;               // in their keys: good for this submission / this frame
    struct Last { const GxShader *sh; const GxResource *dres; uint32_t rev, epoch, gen, base; } last_cb[5], last_srv[5];
    PwTargets t;
    PwMiss miss;
    struct Cbs { const GpuRes *g; uint64_t off, n; D3D12_GPU_VIRTUAL_ADDRESS va; };
    std::vector<Cbs> cbs;                         // the windows its stream has copied (pw_cbs)
    uint64_t why[PW_WHY], n_draws, n_redo, n_slow, n_chunks, n_wait;
    RState base;                                  // the game's bindings where the chunk is now
};
static struct ParState {
    int n = -1;                                   // drawing threads (0: off)
    PW *w[9];                                     // theirs, and last the one of whoever waits for the batch (it helps)
    int nw = 0;
    std::mutex gate;                              // the batch being filled, or ended
    DWORD front = 0;                              // the game's thread that fills it
    PwChunk *cur = nullptr;
    PwChunk *ring[1024];
    std::vector<PwChunk *> pool, used;
    uint64_t batch_draws = 0;
    uint32_t chunk_draws = 160, max_batch = 12000;
    RState *shadow = nullptr;                     // the game's bindings as the open chunk knows them
    alignas(64) volatile uint64_t queued = 0;
    alignas(64) volatile uint64_t taken = 0;
    alignas(64) volatile uint64_t committed = 0;
    alignas(64) volatile int32_t halt = 0;        // somebody changes shared state: pause
    volatile uint32_t mut = 1;                    // ... counted
    alignas(64) volatile int32_t sleepers = 0;
    std::mutex mx, commit, room;
    size_t empty = 0;                             // a stream with nothing but its descriptor heaps
    uint64_t sig = 0;                             // the batch: the targets bound when it began
    std::unordered_map<uint64_t, std::vector<ParPrep>> prep;
    std::mutex want_lock;
    std::vector<GxResource *> want;               // textures drawn as they are, with more to send up: after the batch
    uint64_t n_prep = 0, n_want = 0;
    uint64_t batches = 0, n_lists = 0, n_late = 0, n_quiet = 0, join_ticks = 0;
} P;
static thread_local bool t_quiet;                 // this thread holds the others paused (rd_draw in a chunk's turn)
static thread_local int t_stops;
static SnapCache g_par_bound(1 << 16), g_par_made(1 << 16);          // the tables of the open submission (as g_tab_bound / g_tab_made)

// ---- pausing
static inline void pw_enter(PW &w) {
    for (;;) {
        __atomic_store_n(&w.running, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&P.halt, __ATOMIC_SEQ_CST)) return;
        __atomic_store_n(&w.running, 0, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&P.halt, __ATOMIC_ACQUIRE)) _mm_pause();
    }
}
static inline void pw_leave(PW &w) { __atomic_store_n(&w.running, 0, __ATOMIC_SEQ_CST); }
ParQuiet::ParQuiet() {
    if (P.n <= 0 || t_quiet) return;
    self = t_pw && t_pw->running ? t_pw : NULL;
    if (self) pw_leave(*self);
    P.mx.lock();
    __atomic_store_n(&P.halt, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < P.nw; i++) while (__atomic_load_n(&P.w[i]->running, __ATOMIC_SEQ_CST)) _mm_pause();
    P.mut = P.mut + 1;
    P.n_quiet++;
    t_quiet = mine = true;
}
ParQuiet::~ParQuiet() {
    if (!mine) return;
    t_quiet = false;
    P.mut = P.mut + 1;
    __atomic_store_n(&P.halt, 0, __ATOMIC_SEQ_CST);
    P.mx.unlock();
    if (self) pw_enter(*self);
}
static inline bool par_dead(const PW &w) { return w.dead; }

// ---- rooms: pieces of the rings taken under a lock, then used without one. false: full (rd_draw waits for the GPU)
static bool pw_ring(PW &w, uint64_t n, uint64_t *o) {
    n = (n + 255) & ~255ull;
    if (w.rcur + n > w.rend) {
        const uint64_t want = n > (256u << 10) ? n : (1u << 20);
        std::lock_guard<std::mutex> g(P.room);
        uint64_t h = (G.ring_head + 255) & ~255ull;
        const uint64_t tail = G.ring_tail;
        if (h >= tail ? !(h + want <= G.ring_cap || want < tail) : !(h + want < tail)) return false;
        if (h >= tail && h + want > G.ring_cap) h = 0;
        G.ring_head = h + want;
        w.rcur = h; w.rend = h + want;
    }
    *o = w.rcur;
    w.rcur += n;
    return true;
}
static bool pw_views(PW &w, uint32_t n, uint32_t *o) {
    if (w.vcur + n > w.vend) {
        const uint32_t want = n > 2048 ? n : 2048;
        std::lock_guard<std::mutex> g(P.room);
        uint32_t h = G.gv_head;
        const uint32_t tail = G.gv_tail;
        if (h >= tail) { if (h + want > G.gv_cap) { if (want >= tail) return false; h = 0; } }
        else if (h + want >= tail) return false;
        G.gv_head = h + want;
        w.vcur = h; w.vend = h + want;
    }
    *o = w.vcur;
    w.vcur += n;
    return true;
}

// ---- looking, without changing anything that matters. Functions return 0 when all is ready, else why not (PW_WHAT)
enum { PN_OK = 0, PN_VS, PN_SO, PN_RTV, PN_RTV_STATE, PN_SC, PN_DSV, PN_DSV_STATE, PN_PSO, PN_UAV, PN_CB_MEM, PN_CB_SHIFT, PN_CB_SYNC, PN_CB_STATE, PN_HTILE, PN_SRV_VIEW,
       PN_SRV_DEPTH, PN_SRV_ALIAS, PN_SRV_UP, PN_SRV_UNTILE, PN_SRV_SYNC, PN_SRV_STATE, PN_SHADOW, PN_SAMP, PN_ROOM, PN_LAYOUT, PN_VB, PN_VB_UP, PN_VB_SYNC, PN_VB_STATE,
       PN_IB, PN_IND, PN_IND_ZERO, PN_SRV_RING };
static const char *const PW_WHAT[PW_WHY] = {"", "no vertex shader", "stream output", "a target's view", "a target's state", "the swap chain", "a depth view", "a depth state", "a pipeline", "a UAV",
    "constants' memory", "constants off 256", "constants changed", "constants' state", "HTILE", "a resource's view", "a depth alias", "an aliased texture", "an upload", "untiling", "a buffer changed",
    "a resource's state", "depth also sampled", "a sampler", "a full ring", "a layout", "no vertices", "vertices to send", "vertices changed", "vertices' state", "no indices", "indirect arguments",
    "empty arguments", "a ring snapshot"};
struct PageLock {
    volatile char *p;
    explicit PageLock(GpuRes *g) : p(&g->mx) { while (__atomic_test_and_set(p, __ATOMIC_ACQUIRE)) while (*p) _mm_pause(); }
    ~PageLock() { __atomic_clear(p, __ATOMIC_RELEASE); }
};
static inline bool pw_readable_as(const GpuRes *g, uint32_t want) {   // res_barrier would do nothing
    const uint32_t READS = D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ, s = g->state;
    return s == want || (s && !(s & ~READS) && (s & want) == want);
}
static inline bool pw_view(GxView *v, D3D12_CPU_DESCRIPTOR_HANDLE *out) {   // view_cpu's first half
    const GpuRes *g = v->res->g;
    const GpuView *gv = (const GpuView *)v->gpu;
    if (!(g && g->r && gv && gv->made && gv->for_res == g->r &&
          gv->lod == (v->kind == 0 ? view_lod(v) : 0.0f))) return false;
    *out = gv->h;
    return true;
}
// its memory was last written as this texture (alias_wrote would only count the write: done when the chunk is in order)
static inline bool pw_alias_mine(const GxResource *r) {
    return r->dim != 3 || !r->addr || !alias_sync_on() || (r->alias && r->alias->addr == r->addr && r->alias->g == r->g);
}
// alias_sync would do nothing. shared: because it has the newest contents already - so far
static inline bool pw_alias_synced(GxResource *r, bool *shared) {
    if (r->dim != 3 || !r->addr) return true;
    if (!r->alias || r->alias->addr != r->addr) {
        if (r->alias_none == g_alias_last_gen) return true;
        auto it = g_alias_last.find(r->addr);     // (changes only while the drawing threads are paused)
        if (it == g_alias_last.end()) { r->alias_none = g_alias_last_gen; return true; }
        r->alias = &it->second;
    }
    const AliasLast &a = *r->alias;
    if (!a.g || a.g == r->g || !a.g->r) return true;
    if (r->g->alias_epoch < a.epoch) return false;
    *shared = true;
    return true;
}
// a buffer marked changed (res_upload): one that went up before only needs its pages looked at, which comes next. false: it has to go up
static inline bool pw_clean(GpuRes *g) {
    if (!g->dirty) return true;
    if (!g->buffer || (!g->shared && !g->gpu_written && g->page_hash.empty())) return false;
    const PageLock pl(g);
    g->changed_at = G.frames;
    g->dirty = false;
    return true;
}
// geo_late, for several threads at once (the buffer's lock held)
static bool pw_geo_late(PW &w, GxResource *r, GpuRes *g, uint64_t off, uint64_t n) {
    if (!geo_late_on() || g->dirty || g->shared || g->in_ring || g->gpu_written || g->changed_at + 300 > G.frames || g->page_hash.empty() || so_live(g)) return false;
    if (g->state != D3D12_RESOURCE_STATE_GENERIC_READ || g->moved_gen == G.list_gen) return false;
    const uint8_t *src = res_cpu(r);
    const uint64_t total = r->addr ? res_cpu_len(g, src, r->bd.ByteWidth) : r->bd.ByteWidth;
    if (off >= total) return false;
    if (off + n > total) n = total - off;
    const size_t p0 = off / 4096, p1 = (off + n - 1) / 4096;
    if (p1 >= g->page_hash.size()) return false;
    const uint32_t frame = (uint32_t)(G.frames + 1);
    for (size_t p = p0; p <= p1; p++) if (!g->page_frame[p]) return false;
    for (size_t p = p0; p <= p1;) {
        if (g->page_frame[p] == frame) { p++; continue; }
        size_t e = p;
        while (e <= p1 && e - p < 32 && g->page_frame[e] != frame) g->page_frame[e++] = frame;
        const uint64_t from = p * 4096, len = (e * 4096 < total ? e * 4096 : total) - from;
        cp_add(w.cur, NULL, src + from, len, (uint64_t) new PageLook{r, g, &g->page_hash[p], g->r, from, G.submitted + 1});
        p = e;
    }
    return true;
}
// res_sync_buffer up to where a page would have to go up: false then (the buffer's lock held)
static bool pw_sync(PW &w, GxResource *r, uint64_t off, uint64_t n, uint64_t need) {
    GpuRes *g = r->g;
    if (!g->buffer || !n || g->shared) return true;
    if (g->in_ring && !(r->bd.BindFlags & D3D11_BIND_UNORDERED_ACCESS) && r->addr && !g->gpu_written) {   // (ring_read)
        need = need ? std::min<uint64_t>(need, r->bd.ByteWidth) : r->bd.ByteWidth;
        return g->ring_gen == G.list_gen && g->ring_have >= need;
    }
    if (so_live(g)) return false;
    const uint8_t *src = res_cpu(r);
    const uint64_t total = r->addr ? res_cpu_len(g, src, r->bd.ByteWidth) : r->bd.ByteWidth;
    if (!total || off >= total) return true;
    if (off + n > total) n = total - off;
    const uint32_t frame = (uint32_t)(G.frames + 1);
    if (g->page_hash.empty()) return !g->gpu_written;
    const size_t p0 = off / 4096, p1 = (off + n - 1) / 4096;
    const bool small = p1 - p0 < 4, gpu = g->gpu_written, once = gpu || !small;
    if (once && g->chk_frame == frame && p0 >= g->chk_lo && p1 <= g->chk_hi) return true;
    const bool still = gpu && geo_late_on() && g->changed_at + 300 <= G.frames;
    for (size_t p = p0; p <= p1 && p < g->page_hash.size(); p++) {
        const bool look = gpu ? g->page_frame[p] == 0 || (g->page_frame[p] != frame && ((frame + p) & 3) == 0) : small || g->page_frame[p] != frame;
        if (!look) continue;
        const uint64_t len = total - p * 4096 < 4096 ? total - p * 4096 : 4096;
        if (still && g->page_frame[p]) {
            cp_add(w.cur, NULL, src + p * 4096, len, (uint64_t) new PageLook{r, g, &g->page_hash[p], NULL, p * 4096, 0});
        } else {
            const uint64_t h = bytes_hash(src + p * 4096, len);
            if (h != HASH_FAULT && h != g->page_hash[p]) return false;
        }
        g->page_frame[p] = frame;
    }
    if (once) {
        if (g->chk_frame == frame && p0 <= g->chk_hi + 1 && p1 + 1 >= g->chk_lo) {
            if (p0 < g->chk_lo) g->chk_lo = p0;
            if (p1 > g->chk_hi) g->chk_hi = p1;
        } else { g->chk_frame = frame; g->chk_lo = p0; g->chk_hi = p1; }
    }
    return true;
}
// buffer_address: 0 ready (*va), -1 there is nothing (as its false), else why not
static int pw_buffer(PW &w, GxResource *r, uint64_t offset, uint64_t want, D3D12_GPU_VIRTUAL_ADDRESS *va, uint64_t *size, D3D12_RESOURCE_STATES state) {
    if (!r || r->dim != 1) return -1;
    uint64_t n = r->bd.ByteWidth > offset ? r->bd.ByteWidth - offset : 0;
    if (want && want < n) n = want;
    if (!n) return -1;
    GpuRes *g = r->g;
    const bool geo = r->addr && (state == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER || state == D3D12_RESOURCE_STATE_INDEX_BUFFER);
    if ((!g || !g->gpu_written) && !so_live(g) && !r->own_shared && r->bd.ByteWidth <= SNAPSHOT_MAX) {
        if (!r->addr && !r->cpu) return PN_CB_MEM;
        const uint64_t key = kmix(kmix(kmix(kmix(1469598103934665603ull, (uint64_t)r), offset), n), r->version);
        SnapCache &cache = geo && snap_frame_on() ? g_snap_frame : g_snap_cache;
        const uint64_t mine = kmix(key, geo && snap_frame_on() ? w.salt_frame : w.salt_list);
        uint64_t o;
        if (w.snaps.find(mine, &o)) { *va = G.ring_gpu + o; *size = n; return 0; }
        if (cache.find(key, &o)) { w.snaps.put(mine, o); *va = G.ring_gpu + o; *size = n; return 0; }
        if (!pw_ring(w, n, &o)) return PN_ROOM;
        if (geo) cp_add(w.cur, G.ring_cpu + o, res_cpu(r) + offset, n, 0);
        else title_snapshot(G.ring_cpu + o, res_cpu(r) + offset, n, r->addr != 0);
        chk_ring(o, n, res_cpu(r) + offset);
        cache.put(key, o);
        w.snaps.put(mine, o);
        *va = G.ring_gpu + o;
        *size = n;
        w.c->snaps++; w.c->snap_bytes += n;
        return 0;
    }
    if (!g || !g->r || !pw_clean(g)) return PN_VB_UP;
    if (!pw_readable_as(g, state)) { w.miss = {r, PK_READ, (uint32_t)state, 0, 0}; return PN_VB_STATE; }
    const bool win = r->addr && !g->gpu_written && snap_frame_on() && geo;
    uint64_t wkey = 0, whit;
    if (win) {
        wkey = kmix(kmix(kmix(kmix(0x77696e646f77ull, (uint64_t)r), offset), n), r->version);
        if (w.snaps.find(kmix(wkey, w.salt_frame), &whit)) wkey = 0;
        else if (g_snap_frame.find(wkey, &whit)) { w.snaps.put(kmix(wkey, w.salt_frame), 0); wkey = 0; }
    }
    if (!win || wkey) {
        const PageLock pl(g);
        if (!(wkey && pw_geo_late(w, r, g, offset, n)) && !pw_sync(w, r, offset, n, 0)) return PN_VB_SYNC;
    }
    if (wkey) { g_snap_frame.put(wkey, 0); w.snaps.put(kmix(wkey, w.salt_frame), 0); }
    *va = g->r->GetGPUVirtualAddress() + offset;
    *size = n;
    return 0;
}
// buffer_address_range
static int pw_buffer_range(PW &w, GxResource *r, uint64_t offset, uint64_t lo, uint64_t hi, D3D12_GPU_VIRTUAL_ADDRESS *va, uint64_t *size) {
    if (!r || r->dim != 1) return -1;
    const GpuRes *g = r->g;
    if ((g && g->gpu_written) || so_live(g) || r->bd.ByteWidth > SNAPSHOT_MAX) return -1;
    const uint64_t total = r->bd.ByteWidth > offset ? r->bd.ByteWidth - offset : 0;
    if (hi > total) hi = total;
    if (lo >= hi) return -1;
    if (!r->addr && !r->cpu) return PN_CB_MEM;
    const uint64_t key = kmix(kmix(kmix(kmix(kmix(0x7672616e67650001ull, (uint64_t)r), offset), lo), hi), r->version);
    SnapCache &cache = r->addr && snap_frame_on() ? g_snap_frame : g_snap_cache;
    const uint64_t mine = kmix(key, r->addr && snap_frame_on() ? w.salt_frame : w.salt_list);
    uint64_t o;
    if (w.snaps.find(mine, &o)) { *va = G.ring_gpu + o; *size = hi; return 0; }
    if (cache.find(key, &o)) { w.snaps.put(mine, o); *va = G.ring_gpu + o; *size = hi; return 0; }
    if (!pw_ring(w, hi, &o)) return PN_ROOM;
    if (r->addr) cp_add(w.cur, G.ring_cpu + o + lo, res_cpu(r) + offset + lo, hi - lo, 0);
    else title_snapshot(G.ring_cpu + o + lo, res_cpu(r) + offset + lo, hi - lo, false);
    chk_ring(o, hi, res_cpu(r) + offset, lo);
    cache.put(key, o);
    w.snaps.put(mine, o);
    *va = G.ring_gpu + o;
    *size = hi;
    w.c->snaps++; w.c->snap_bytes += hi - lo;
    return 0;
}
static void pw_barriers(DList *l, const std::vector<D3D12_RESOURCE_BARRIER> &b) {   // (without the counters of ResourceBarrier)
    uint8_t *p = l->put(DO_BARRIER, 8 + sizeof(D3D12_RESOURCE_BARRIER) * b.size());
    *(UINT *)p = (UINT)b.size();
    memcpy(p + 8, b.data(), sizeof(D3D12_RESOURCE_BARRIER) * b.size());
}
// a copy the open submission has already: this thread's, then anybody's
static inline bool pw_snap_find(PW &w, uint64_t key, uint64_t *o) {
    const uint64_t mine = kmix(key, w.salt_list);
    if (w.snaps.find(mine, o)) return true;
    if (!g_snap_cache.find(key, o)) return false;
    w.snaps.put(mine, *o);
    return true;
}
// cbs_copy: a window of a large buffer the GPU writes, at an offset D3D12 cannot bind, copied by the GPU to a place it can. The copy
// is in this chunk's own stream, so only the draws after it in the same stream use it again.
static int pw_cbs(PW &w, GxResource *cb, uint64_t off, uint64_t n, D3D12_GPU_VIRTUAL_ADDRESS *va) {
    GpuRes *g = cb->g;
    if (!g_cbs || g_cbs_state != D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER || off + n > g->bytes) return PN_CB_SHIFT;
    if (!pw_readable_as(g, D3D12_RESOURCE_STATE_COPY_SOURCE)) { w.miss = {cb, PK_READ, D3D12_RESOURCE_STATE_COPY_SOURCE, 0, 0}; return PN_CB_STATE; }
    {
        const PageLock pl(g);
        if (!pw_sync(w, cb, off, n, 0)) return PN_CB_SYNC;
    }
    for (const PW::Cbs &x : w.cbs) if (x.g == g && x.off == off && x.n == n) { *va = x.va; return 0; }
    const uint64_t size = (n + 255) & ~255ull;
    uint64_t o = __atomic_load_n(&g_cbs_head, __ATOMIC_RELAXED), at;
    do at = o + size > CBS_CAP ? 0 : o; while (!__atomic_compare_exchange_n(&g_cbs_head, &o, at + size, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    std::vector<D3D12_RESOURCE_BARRIER> b(1);
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = g_cbs; b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    pw_barriers(w.l, b);
    *w.l->put<DList::CopyBuf>(DO_COPYBUF) = {g_cbs, at, g->r, off, n};
    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    pw_barriers(w.l, b);
    *va = g_cbs->GetGPUVirtualAddress() + at;
    chk_ring(CHK_CBS + at, size, (const uint8_t *)g + (off << 8));
    if (w.cbs.size() < 64) w.cbs.push_back({g, off, n, *va});
    return 0;
}
// cb_bind for a graphics stage. *bound: there is a window (else a null view)
static int pw_cb(PW &w, const StageState &st, UINT i, CbBind &out, bool *bound) {
    GxResource *cb = st.cb[i];
    *bound = out.live = false;
    if (!cb || cb->dim != 1) return 0;
    const uint64_t off = st.cb_off[i], total = cb->bd.ByteWidth, decl = (uint64_t)st.shader->cb_vec4[i] * 16;
    uint64_t n = off < total ? total - off : 0;
    if (n > 65536) n = 65536;
    if (!decl) n = 0;
    else if (n > decl) n = decl;
    if (!n) return 0;
    const GpuRes *g = cb->g;
    if (!g || !g->gpu_written) {
        if (!cb->addr && !cb->cpu) return PN_CB_MEM;
        uint64_t o = 0, key = 0;
        bool reuse = false;
        if (cb->addr && n < 2048) {
            static int again = -1;
            if (again < 0) { char v[8]; again = !(env_get("GUARDIANS_CB_AGAIN", v, sizeof v) && v[0] == '0'); }
            if (again) { key = kmix(kmix(kmix(w.salt_list, (uint64_t)cb), off), n); reuse = w.snaps.find(key, &o); }   // (this thread's copy; another's is not worth looking for)
            else out.live = true;
        } else if (!cb->addr) {
            key = kmix(kmix(kmix(kmix(0x6362636263626362ull, (uint64_t)cb), off), n), cb->version);
            reuse = pw_snap_find(w, key, &o);
        } else {
            out.live = true;
            const uint64_t h = bytes_hash(res_cpu(cb) + off, n);
            if (h != HASH_FAULT) {
                key = kmix(kmix(kmix(kmix(0x6362000163620001ull, (uint64_t)cb), off), n), h);
                reuse = pw_snap_find(w, key, &o);
            }
        }
        if (!reuse) {
            if (!pw_ring(w, n, &o)) return PN_ROOM;
            title_snapshot(G.ring_cpu + o, res_cpu(cb) + off, n, cb->addr != 0);
            ring_tail(o, n);
            chk_ring(o, n, res_cpu(cb) + off);
            if (key && cb->addr && n < 2048) w.snaps.put(key, o);
            else if (key) { g_snap_cache.put(key, o); w.snaps.put(kmix(key, w.salt_list), o); }
            w.c->snaps++; w.c->snap_bytes += n;
        }
        out.cd = {G.ring_gpu + o, (UINT)((n + 255) & ~255ull)};
        *bound = true;
        return 0;
    }
    if (!g->r) return PN_CB_STATE;
    if (off & 255) {                              // (shift_cbv: one of its 64 copies, while they are as new as the buffer)
        if (!shift_cbv_on() || !g->buffer || g->shared || g->bytes > (64u << 10) || (off & 3) || off + n > g->bytes) {
            D3D12_GPU_VIRTUAL_ADDRESS va;
            if (int e = pw_cbs(w, cb, off, n, &va)) return e;
            out.cd = {va, (UINT)((n + 255) & ~255ull)};
            out.live = true;
            *bound = true;
            return 0;
        }
        if (!g->shift || g->shift_epoch != g->wepoch) { w.miss = {cb, PK_SHIFT, 0, off, n}; return PN_CB_SHIFT; }
        {
            const PageLock pl(cb->g);
            if (!pw_sync(w, cb, off, n, 0)) return PN_CB_SYNC;
        }
        const uint64_t slot = (g->bytes + 512 + 255) & ~255ull, sft = (256 - (off & 255)) & 255;
        out.cd = {g->shift->GetGPUVirtualAddress() + (sft / 4) * slot + sft + off, (UINT)((n + 255) & ~255ull)};
        out.live = true;
        *bound = true;
        return 0;
    }
    if (!pw_readable_as(g, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)) { w.miss = {cb, PK_READ, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, 0, 0}; return PN_CB_STATE; }
    {
        const PageLock pl(cb->g);
        if (!pw_sync(w, cb, off, n, 0)) return PN_CB_SYNC;
    }
    out.cd = {g->r->GetGPUVirtualAddress() + off, (UINT)((n + 255) & ~255ull)};
    *bound = true;
    return 0;
}
// srv_bind
static int pw_srv(PW &w, GxView *v, SrvBind &o) {
    o.mk = o.live = false;
    GxResource *r = v ? v->res : NULL;
    if (!r) { o.src = G.null_srv; o.live = v != NULL; return 0; }
    GpuRes *g = r->g;
    if (r->dim == 1) {
        if (r->addr && r->htile_value != 1 && !g_htile.empty()) {
            if (r->htile_value) return PN_HTILE;
            std::lock_guard<std::mutex> lk(g_htile_lock);
            uint32_t value = 1;
            for (const HtileRange &h : g_htile) if (r->addr >= h.addr && r->addr < h.addr + h.bytes) { value = h.value; break; }
            r->htile_value = value;
            if (value != 1) return PN_HTILE;
        }
        if ((!g || !g->gpu_written) && r->bd.ByteWidth <= SNAPSHOT_MAX) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d = srv_desc_of(v, NULL);
            uint64_t elem = d.Buffer.StructureByteStride ? d.Buffer.StructureByteStride : 4;
            if (d.Format != DXGI_FORMAT_UNKNOWN && d.Format != DXGI_FORMAT_R32_TYPELESS) { UINT bpe, blk; fmt_info(d.Format, &bpe, &blk); elem = bpe; }
            if (!elem || (!r->addr && !r->cpu)) return PN_CB_MEM;
            if (256 % elem && srv_record_copy_on()) {
                const uint64_t key = kmix(kmix(kmix(0x7265636f72640001ull, (uint64_t)r), elem), r->version), n = r->bd.ByteWidth;
                uint64_t at = 0;
                if (!g_snap_cache.find(key, &at)) {
                    if (!pw_ring(w, n + elem, &at)) return PN_ROOM;
                    at = (at + elem - 1) / elem * elem;
                    title_snapshot(G.ring_cpu + at, res_cpu(r), n, true);
                    chk_ring(at, n, res_cpu(r));
                    g_snap_cache.put(key, at);
                    w.c->snaps++; w.c->snap_bytes += n;
                }
                d.Buffer.FirstElement += at / elem;
                o.mk = true; o.r = G.ring; o.d = d;
                return 0;
            }
            D3D12_GPU_VIRTUAL_ADDRESS va;
            uint64_t n;
            const int e = pw_buffer(w, r, 0, 0, &va, &n, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (e > 0) return e;
            if (!e) {
                if (va < G.ring_gpu || va >= G.ring_gpu + G.ring_cap) return PN_SRV_RING;
                const uint64_t off = va - G.ring_gpu;
                if (off % elem == 0) {
                    d.Buffer.FirstElement += off / elem;
                    o.mk = true; o.r = G.ring; o.d = d;
                    return 0;
                }
            }
            o.src = G.null_srv;
            return 0;
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE src;
    if (!pw_view(v, &src)) return PN_SRV_VIEW;
    if (r->dim == 3) {
        if (r->addr && !g->gpu_written && !g_alias.empty() && alias_sync_on() && r->dsa_none != g_alias_gen) {   // (alias_depth_srv)
            auto it = g_alias.find(r->addr);
            const GpuRes *dg = it != g_alias.end() ? it->second : NULL;
            if (dg && dg != g && dg->r) return PN_SRV_DEPTH;
            r->dsa_none = g_alias_gen;
        }
        bool shared = false;
        if (!pw_alias_synced(r, &shared)) return PN_SRV_ALIAS;
        if (shared) w.c->shared.push_back(r);
    }
    if (!pw_clean(g)) {
        // A tiled texture (untile_async): drawn as it is while the workers untile what is new - the job is begun, and its
        // result sent up, right after the batch (par_wanted). Not one with nothing on the GPU yet: that waits (untile_now).
        if (g->buffer || !r->addr || !r->tile || r->tile == 8 || g->shared || g->gpu_written || !untile_threads_on() || (g->sub_up.empty() && !g->soft_mip) ||
            (res_bind(r) & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL))) return PN_SRV_UP;
        const UntileJob *uj = g->ujob;
        if (!(g->retry_at && G.frames < g->retry_at) && !(uj && !__atomic_load_n(&uj->done, __ATOMIC_ACQUIRE))) {
            std::lock_guard<std::mutex> lk(P.want_lock);
            if (P.want.empty() || P.want.back() != r) P.want.push_back(r);
        }
    }
    if (r->dim == 3 && g->ujob && g->sub_up.empty() && !g->soft_mip && !g->gpu_written) return PN_SRV_UNTILE;
    uint32_t want = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (g == w.t.dg) want |= D3D12_RESOURCE_STATE_DEPTH_READ;
    if (!pw_readable_as(g, want)) { w.miss = {r, PK_READ, want, 0, 0}; return PN_SRV_STATE; }
    if (r->dim == 1) {
        uint64_t need = 0;
        if (r->addr && r->bd.StructureByteStride) {
            const D3D11_SHADER_RESOURCE_VIEW_DESC *sd = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
            if (sd->ViewDimension == D3D11_SRV_DIMENSION_BUFFER && sd->Buffer.NumElements)
                need = ((uint64_t)sd->Buffer.FirstElement + sd->Buffer.NumElements) * r->bd.StructureByteStride;
        }
        const uint32_t ep = __atomic_load_n(&g_tab_epoch, __ATOMIC_ACQUIRE);
        const uint64_t tag = (uint64_t)G.list_gen << 32 | ep, all = need ? need : ~0ull;
        const PageLock pl(g);
        if (g->sync_tag != tag || all > g->sync_need) {
            if (!pw_geo_late(w, r, g, 0, r->bd.ByteWidth) && !pw_sync(w, r, 0, r->bd.ByteWidth, need)) { w.miss = {r, PK_SYNC, need ? (uint32_t)std::min<uint64_t>(need, ~0u) : 0u, 0, r->bd.ByteWidth}; return PN_SRV_SYNC; }
            g->sync_tag = g_tab_epoch == ep ? tag : 0;
            g->sync_need = all;
        }
    }
    o.src = src;
    if (g->dirty || g->ujob || (r->alias && r->alias->g && r->alias->g != g)) o.live = true;
    return 0;
}
static int pw_samplers(StageState &st, uint32_t *base) {   // stage_samplers, for a table that is there
    const uint32_t k = samp_count(st);
    if (st.last_samp_ok && st.last_samp_gen == G.samp_gen && st.last_sk >= k && st.last_samp_epoch == g_samp_epoch && !memcmp(st.samp, st.last_sp, sizeof st.samp)) {
        *base = st.last_sbase;
        return 0;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE sh[N_SAMP];
    const uint32_t ep = g_samp_epoch;
    uint64_t key = kmix(1469598103934665603ull, k);
    for (UINT i = 0; i < N_SAMP; i++) {
        const GxState *s = st.samp[i];
        if (s && !s->samp_index) return PN_SAMP;
        sh[i] = s ? heap_cpu(G.cpu_samp, G.inc_samp, s->samp_index) : G.null_samp;
        if (i < k) key = kmix(key, sh[i].ptr);
    }
    auto it = G.samp_tables.find(key);            // (changes only while the drawing threads are paused)
    if (it == G.samp_tables.end()) return PN_SAMP;
    for (UINT i = 0; i < N_SAMP; i++) { st.last_sh[i] = sh[i].ptr; st.last_sp[i] = st.samp[i]; st.last_si[i] = st.samp[i] ? st.samp[i]->samp_index : 0u; }
    st.last_sbase = it->second; st.last_samp_gen = G.samp_gen; st.last_samp_ok = true; st.last_samp_epoch = ep; st.last_sk = k;
    *base = it->second;
    return 0;
}
static inline void pw_table(PW &w, UINT root, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    if (w.ec.tab[root] == h.ptr) return;
    w.ec.tab[root] = h.ptr;
    w.l->SetGraphicsRootDescriptorTable(root, h);
}
// stage_tables_gfx
static int pw_tables(PW &w, StageState &st, int s) {
    const GxShader *sh = st.shader;
    const uint32_t gen = G.list_gen;
    if (sh->cb_mask) {
        PW::Last &L = w.last_cb[s];
        uint32_t base, stamp = __atomic_load_n(&g_tab_epoch, __ATOMIC_ACQUIRE);
        if (L.sh == sh && L.rev == st.cb_rev && L.epoch == stamp && L.gen == gen) base = L.base;
        else {
            uint64_t h = kmix(w.salt_list ^ 0x7461626c65636231ull, stamp), hit;
            for (uint32_t m = sh->cb_mask; m; m &= m - 1) {
                const UINT i = (UINT)__builtin_ctz(m);
                h = kmix(kmix(h, (uint64_t)st.cb[i] ^ (uint64_t)i << 56), (uint64_t)st.cb_off[i] << 32 | sh->cb_vec4[i]);
            }
            bool live = false;
            if (w.tabs.find(h, &hit)) base = (uint32_t)hit;
            else {
                CbBind o[N_CBV];
                uint32_t ok = 0;
                uint64_t k = w.salt_list ^ 0x7461626c65636232ull;
                for (uint32_t m = sh->cb_mask; m; m &= m - 1) {
                    const UINT i = (UINT)__builtin_ctz(m);
                    bool bound;
                    if (int e = pw_cb(w, st, i, o[i], &bound)) return e;
                    if (bound) { ok |= 1u << i; k = kmix(kmix(k, o[i].cd.BufferLocation), o[i].cd.SizeInBytes | (uint64_t)i << 32); }
                    else k = kmix(k, i | 0x100);
                    live = live || o[i].live;
                }
                if (w.tabs.find(k, &hit)) base = (uint32_t)hit;
                else {
                    if (!pw_views(w, 32 - (uint32_t)__builtin_clz(sh->cb_mask), &base)) return PN_ROOM;
                    for (uint32_t m = sh->cb_mask; m; m &= m - 1) {
                        const UINT i = (UINT)__builtin_ctz(m);
                        const D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, base + i);
                        if (ok >> i & 1) w.dd->MkCbv(&o[i].cd, dst); else w.dd->CopyDesc(dst, G.null_cbv);
                    }
                    chk_cb_table(base, sh->cb_mask, ok, o);
                    w.tabs.put(k, base);
                }
                if (g_tab_epoch != stamp) live = true;
                if (!live) w.tabs.put(h, base);
            }
            L = {live ? NULL : sh, NULL, st.cb_rev, stamp, gen, base};
        }
        pw_table(w, s * 3 + RS_CBV, heap_gpu(G.gpu_view, G.inc_view, base));
    }
    if (sh->srv_used) {
        PW::Last &L = w.last_srv[s];
        // (a written depth buffer the shader also samples is rd_draw's: looked for when a table is made, so the buffer is part of its key)
        const GxResource *dres = w.t.has_ds && !w.t.ds_ro ? w.t.vdsv->res : NULL;
        uint32_t base, stamp = __atomic_load_n(&g_tab_epoch, __ATOMIC_ACQUIRE);
        if (L.sh == sh && L.rev == st.srv_rev && L.epoch == stamp && L.gen == gen && L.dres == dres) base = L.base;
        else {
            const UINT nsrv = st.srv_count < N_SRV ? st.srv_count : N_SRV;
            uint64_t h = kmix(kmix(0x7461626c65737231ull, stamp), (uint64_t)dres), hit;
            for (int x = 0; x < 2; x++)
                for (uint64_t m = sh->srv_mask[x]; m; m &= m - 1) {
                    const UINT i = x * 64 + (UINT)__builtin_ctzll(m);
                    h = kmix(h, (uint64_t)(i < nsrv ? st.srv[i] : NULL) ^ (uint64_t)i << 56);
                }
            bool live = false;
            if (w.tabs.find(kmix(h, w.salt_list), &hit)) base = (uint32_t)hit;
            else if (g_par_bound.find(h, &hit)) { base = (uint32_t)hit; w.tabs.put(kmix(h, w.salt_list), base); }
            else {
                SrvBind o[N_SRV];
                uint64_t k = 0x7461626c65737232ull;
                for (int x = 0; x < 2; x++)
                    for (uint64_t m = sh->srv_mask[x]; m; m &= m - 1) {
                        const UINT i = x * 64 + (UINT)__builtin_ctzll(m);
                        GxView *v = st.srv[i];
                        if (v && dres && v->res == dres) return PN_SHADOW;   // (rd_draw looks at every slot, counted or not)
                        if (int e = pw_srv(w, i < nsrv ? v : NULL, o[i])) return e;
                        live = live || o[i].live;
                        k = srv_bind_key(k, i, o[i]);
                    }
                if (g_par_made.find(k, &hit)) base = (uint32_t)hit;
                else {
                    if (!pw_views(w, sh->srv_used < N_SRV ? sh->srv_used : N_SRV, &base)) return PN_ROOM;
                    for (int x = 0; x < 2; x++)
                        for (uint64_t m = sh->srv_mask[x]; m; m &= m - 1) {
                            const UINT i = x * 64 + (UINT)__builtin_ctzll(m);
                            const D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, base + i);
                            if (o[i].mk) w.dd->MkSrv(o[i].r, &o[i].d, dst); else w.dd->CopyDesc(dst, o[i].src);
                        }
                    chk_srv_table(base, sh->srv_mask, o);
                    g_par_made.put(k, base);
                }
                if (g_tab_epoch != stamp) live = true;
                if (!live) { g_par_bound.put(h, base); w.tabs.put(kmix(h, w.salt_list), base); }
            }
            L = {live ? NULL : sh, dres, st.srv_rev, stamp, gen, base};
        }
        pw_table(w, s * 3 + RS_SRV, heap_gpu(G.gpu_view, G.inc_view, base));
    }
    if (sh->samp_mask) {
        uint32_t base;
        if (int e = pw_samplers(st, &base)) return e;
        pw_table(w, s * 3 + RS_SAMP, heap_gpu(G.gpu_samp, G.inc_samp, base));
    }
    return 0;
}
static int pw_targets(PW &w, const RState *rs) {
    PwTargets &t = w.t;
    if (t.ok && t.mut == P.mut && t.nrtv == rs->nrtv && t.vdsv == rs->dsv && !memcmp(t.vrtv, rs->rtv, sizeof t.vrtv)) return 0;
    t.ok = false;
    t.mut = P.mut;
    t.nrtv = rs->nrtv; t.vdsv = rs->dsv;
    memcpy(t.vrtv, rs->rtv, sizeof t.vrtv);
    t.nrt = 0; t.samples = 1; t.dsf = DXGI_FORMAT_UNKNOWN; t.dg = NULL; t.dres = NULL; t.has_ds = t.ds_ro = false;
    t.st_to.clear(); t.st_back.clear();
    auto wrote = [&](GxResource *r) { if (std::find(w.c->wrote.begin(), w.c->wrote.end(), r) == w.c->wrote.end()) w.c->wrote.push_back(r); };
    for (UINT i = 0; i < rs->nrtv && i < 8; i++) {
        GxView *v = rs->rtv[i];
        if (!v || !v->res) continue;
        GxResource *r = v->res;
        if (!pw_view(v, &t.rtv[t.nrt])) return PN_RTV;
        if (!pw_alias_mine(r) || r->g->state != D3D12_RESOURCE_STATE_RENDER_TARGET || !r->g->gpu_written) { w.miss = {r, PK_TARGET, 0, 0, 0}; return PN_RTV_STATE; }
        if (r->is_swapchain && G.last_sc != r) return PN_SC;
        const D3D11_RENDER_TARGET_VIEW_DESC *s = (const D3D11_RENDER_TARGET_VIEW_DESC *)v->desc;
        t.rtf[t.nrt] = s->Format ? s->Format : (DXGI_FORMAT)res_format(r);
        if (r->dim == 3 && r->t2.SampleDesc.Count > 1) t.samples = r->t2.SampleDesc.Count;
        t.res[t.nrt++] = r->g->r;
        wrote(r);
    }
    if (GxView *v = rs->dsv) if (GxResource *r = v->res) {
        const D3D11_DEPTH_STENCIL_VIEW_DESC *s = (const D3D11_DEPTH_STENCIL_VIEW_DESC *)v->desc;
        if (!pw_view(v, &t.dsv)) return PN_DSV;
        GpuRes *g = r->g;
        t.has_ds = true;
        t.ds_ro = s->Flags & D3D11_DSV_READ_ONLY_DEPTH;
        bool shared = false;
        if (!g->gpu_written || !(t.ds_ro ? pw_alias_synced(r, &shared) && !shared : pw_alias_mine(r))) return PN_DSV_STATE;
        if (t.ds_ro ? !(g->state & D3D12_RESOURCE_STATE_DEPTH_READ) && g->state != D3D12_RESOURCE_STATE_DEPTH_WRITE : g->state != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
            if (!t.ds_ro) w.miss = {r, PK_DEPTH, 0, 0, 0};
            return PN_DSV_STATE;
        }
        t.dg = g;
        t.dres = g->r;
        t.dsf = fmt_dsv(s->Format ? s->Format : res_format(r));
        if (r->dim == 3 && r->t2.SampleDesc.Count > 1) t.samples = r->t2.SampleDesc.Count;
        if (!t.ds_ro) wrote(r);
        if (t.ds_ro && g->state != D3D12_RESOURCE_STATE_DEPTH_WRITE && !(s->Flags & D3D11_DSV_READ_ONLY_STENCIL) &&
            (t.dsf == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || t.dsf == DXGI_FORMAT_D24_UNORM_S8_UINT)) {
            const D3D12_RESOURCE_DESC rd = g->r->GetDesc();
            const UINT mips = rd.MipLevels ? rd.MipLevels : 1, slices = rd.DepthOrArraySize ? rd.DepthOrArraySize : 1;
            for (UINT k = 0; k < mips * slices; k++) {
                D3D12_RESOURCE_BARRIER b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = g->r;
                b.Transition.Subresource = mips * slices + k;          // plane 1
                b.Transition.StateBefore = g->state; b.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                t.st_to.push_back(b);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                t.st_back.push_back(b);
            }
        }
    }
    t.ok = true;
    return 0;
}
// rd_draw for a draw whose every input is ready: 0 recorded, else what is not (nothing that matters was changed)
static int pw_draw(PW &w, GxContext *c, DrawKind k, UINT a, UINT b, UINT cc, INT d, UINT e) {
    RState *rs = c->rs;
    if (!rs->st[ST_VS].shader) return PN_VS;
    if (rs->st[ST_GS].shader && rs->st[ST_GS].shader->so_hash) return PN_SO;
    if (int why = pw_targets(w, rs)) return why;
    const PwTargets &t = w.t;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype;
    const D3D12_PRIMITIVE_TOPOLOGY topo = draw_topology(c, &ptype);
    const uint64_t pk = pso_quick_key(rs, ptype, t.rtf, t.nrt, t.dsf, t.samples);
    const PsoQuick *pe = pso_quick(pk);
    if (!pe) return PN_PSO;
    const PsoQuick &pq = *pe;
    DList *l = w.l;
    EmitCache &E = w.ec;
    if (!E.valid) {
        memset((void *)&E, 0, sizeof E);
        E.valid = true;
        E.sref = ~0u;
        E.topo = (D3D12_PRIMITIVE_TOPOLOGY)-1;
        E.nrt = ~0u;
        memset(E.bf, 0xff, sizeof E.bf);
    }
    if (E.root != G.rs_gfx) { l->SetGraphicsRootSignature(G.rs_gfx); E.root = G.rs_gfx; }
    uint32_t uav_decl = 0;
    for (int s = 0; s < 5; s++) if (rs->st[s].shader) {
        if (int why = pw_tables(w, rs->st[s], s)) return why;
        uav_decl |= rs->st[s].shader->uav_used;
    }
    for (UINT i = 0; i < N_UAV; i++) if (rs->gfx_uav[i] && (uav_decl >> i & 1)) return PN_UAV;
    if (!g_null_uavs) return PN_UAV;
    pw_table(w, 15, heap_gpu(G.gpu_view, G.inc_view, GV_FIXED));
    GxResource *iargs = k == DK_INDIRECT ? g_ind_args : NULL;
    if (iargs && iargs->dim == 1 && !iargs->own_shared && !(iargs->g && iargs->g->gpu_written) && (uint64_t)g_ind_off + (g_ind_indexed ? 20 : 16) <= iargs->bd.ByteWidth) {
        uint32_t x[5] = {};
        if (!iargs->addr && !iargs->cpu) return PN_CB_MEM;
        if (safe_copy((uint8_t *)x, res_cpu(iargs) + g_ind_off, g_ind_indexed ? 20 : 16)) {
            if (!x[0] || !x[1]) return PN_IND_ZERO;   // (left out, and counted, there)
            if (g_ind_indexed) { k = DK_INDEXED_INSTANCED; a = x[0]; b = x[1]; cc = x[2]; d = (INT)x[3]; e = x[4]; }
            else { k = DK_INSTANCED; a = x[0]; b = x[1]; cc = x[2]; d = (INT)x[3]; }
            __atomic_add_fetch(&g_ind_cpu, 1, __ATOMIC_RELAXED);
        }
    }
    D3D12_VERTEX_BUFFER_VIEW vbv[16] = {};
    UINT nvb = 0;
    bool vknown = false;
    uint64_t vlo = 0, vhi = 0, ilo = 0, ihi = 1;
    if (k == DK_DRAW) { vlo = b; vhi = (uint64_t)b + a; vknown = true; }
    else if (k == DK_INSTANCED) { vlo = cc; vhi = (uint64_t)cc + a; ilo = (UINT)d; ihi = (uint64_t)(UINT)d + b; vknown = true; }
    else if ((k == DK_INDEXED || k == DK_INDEXED_INSTANCED) && rs->ib && rs->ib->dim == 1 && (!rs->ib->g || !rs->ib->g->gpu_written) && g_avx2 > 0) {
        if (!rs->ib->addr && !rs->ib->cpu) return PN_CB_MEM;
        const bool wide = rs->ib_fmt == 1 || rs->ib_fmt == DXGI_FORMAT_R32_UINT;
        const uint64_t start = k == DK_INDEXED ? b : cc, isz = wide ? 4 : 2, o = rs->ib_off + start * isz;
        uint32_t mn, mx;
        if (a && o + (uint64_t)a * isz <= rs->ib->bd.ByteWidth && index_range_avx2(res_cpu(rs->ib) + o, a, wide, &mn, &mx)) {
            const int64_t lo = (int64_t)d + mn, hi = (int64_t)d + mx + 1;
            if (lo >= 0 && hi > lo) {
                vlo = (uint64_t)lo; vhi = (uint64_t)hi; vknown = true;
                if (k == DK_INDEXED_INSTANCED) { ilo = e; ihi = (uint64_t)e + b; }
            }
        }
    }
    if (rs->layout && !rs->layout->summed) return PN_LAYOUT;
    const uint32_t per_inst = vknown && rs->layout ? rs->layout->inst : 0;
    const uint32_t *step = rs->layout ? rs->layout->step : NULL;
    for (UINT i = 0; i < 16; i++) {
        if (!rs->vb[i]) continue;
        D3D12_GPU_VIRTUAL_ADDRESS va;
        uint64_t n;
        int r = -1;
        if (vknown && rs->vb_stride[i]) {
            const uint64_t st = rs->vb_stride[i];
            uint64_t lo, hi;
            if (per_inst >> i & 1) {
                const uint64_t sr = step[i];
                if (!sr) { lo = 0; hi = 1; }
                else { lo = ilo / sr; hi = (ihi + sr - 1) / sr; }
            } else { lo = vlo; hi = vhi; }
            if (hi > lo) r = pw_buffer_range(w, rs->vb[i], rs->vb_off[i], lo * st, hi * st + 64, &va, &n);
        }
        if (r < 0) r = pw_buffer(w, rs->vb[i], rs->vb_off[i], 0, &va, &n, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        if (r > 0) return r;
        if (!r) { vbv[i].BufferLocation = va; vbv[i].SizeInBytes = (UINT)n; vbv[i].StrideInBytes = rs->vb_stride[i]; }
        nvb = i + 1;
    }
    if (rs->layout) for (uint32_t want = rs->layout->slots; want; want &= want - 1) if (!vbv[__builtin_ctz(want)].SizeInBytes) return PN_VB;   // (reported there)
    ID3D12Resource *ind_res = NULL;
    uint64_t ind_off = 0;
    if (k == DK_INDIRECT) {
        if (!iargs || !g_sig_draw[g_ind_indexed] || !iargs->g || !iargs->g->r) return PN_IND;
        const GpuRes *ag = iargs->g;
        if (ag->gpu_written && !ag->shared) {
            if (!pw_readable_as(ag, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)) { w.miss = {iargs, PK_READ, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, 0, 0}; return PN_IND; }
            ind_res = ag->r;
            ind_off = g_ind_off;
        } else {
            D3D12_GPU_VIRTUAL_ADDRESS va;
            uint64_t n;
            const int r = pw_buffer(w, iargs, g_ind_off, g_ind_indexed ? 20 : 16, &va, &n, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            if (r) return PN_IND;
            if (va >= G.ring_gpu && va < G.ring_gpu + G.ring_cap) { ind_res = G.ring; ind_off = va - G.ring_gpu; }
            else if (iargs->own_shared && args_vram_on()) {
                if (!args_ready(ag)) { w.miss = {iargs, PK_ARGS, 0, 0, 0}; return PN_IND; }
                ind_res = ag->args;
                ind_off = g_ind_off;
            } else { ind_res = ag->r; ind_off = g_ind_off; }
        }
    }
    D3D12_INDEX_BUFFER_VIEW ibv = {};
    const bool indexed = k == DK_INDEXED || k == DK_INDEXED_INSTANCED || (k == DK_INDIRECT && g_ind_indexed);
    if (indexed) {
        D3D12_GPU_VIRTUAL_ADDRESS va;
        uint64_t n;
        if (!rs->ib) return PN_IB;
        const bool wide = rs->ib_fmt == 1 || rs->ib_fmt == DXGI_FORMAT_R32_UINT;
        const UINT isz = wide ? 4 : 2;
        uint64_t ioff = rs->ib_off, iwant = 0;
        bool exact = false;
        if (k != DK_INDIRECT && rs->ib->dim == 1 && (!rs->ib->g || !rs->ib->g->gpu_written) && rs->ib->bd.ByteWidth <= SNAPSHOT_MAX) {
            const uint64_t start = k == DK_INDEXED ? b : cc, o = rs->ib_off + start * isz, want = (uint64_t)a * isz;
            if (o < rs->ib->bd.ByteWidth && want) { ioff = o; iwant = want; exact = true; }
        }
        const int r = pw_buffer(w, rs->ib, ioff, iwant, &va, &n, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        if (r) return r < 0 ? (int)PN_IB : r;
        if (exact) { if (k == DK_INDEXED) b = 0; else cc = 0; }
        ibv = {va, (UINT)n, wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
    }
    // everything is there: the calls
    if (nvb) l->IASetVertexBuffers(0, nvb, vbv);
    if (pq.ns) { const D3D12_VERTEX_BUFFER_VIEW z = {}; l->IASetVertexBuffers(LINK_NULL_SLOT, 1, &z); }
    if (indexed) l->IASetIndexBuffer(&ibv);
    {
        bool same = E.nrt == t.nrt && E.has_ds == t.has_ds && (!t.has_ds || (E.dsv.ptr == t.dsv.ptr && E.dsv_res == t.dres));
        for (UINT i = 0; same && i < t.nrt; i++) same = E.rtv[i].ptr == t.rtv[i].ptr && E.rtv_res[i] == t.res[i];
        if (!same) {
            l->OMSetRenderTargets(t.nrt, t.nrt ? t.rtv : NULL, FALSE, t.has_ds ? &t.dsv : NULL);
            E.nrt = t.nrt; E.has_ds = t.has_ds; E.dsv = t.has_ds ? t.dsv : D3D12_CPU_DESCRIPTOR_HANDLE{}; E.dsv_res = t.dres;
            for (UINT i = 0; i < t.nrt; i++) { E.rtv[i] = t.rtv[i]; E.rtv_res[i] = t.res[i]; }
        }
    }
    const int larger = t.has_ds && t.dg ? t.dg->scale : 1;       // into a live shadow map (gx_shadowres.inl)
    D3D12_VIEWPORT lvp[16];
    const D3D12_VIEWPORT *vp = shadow_vp((const D3D12_VIEWPORT *)rs->vp, rs->nvp, larger, lvp);
    if (rs->nvp && (E.nvp != rs->nvp || memcmp(E.vp, vp, rs->nvp * sizeof(D3D12_VIEWPORT)))) {
        l->RSSetViewports(rs->nvp, vp);
        E.nvp = rs->nvp;
        memcpy(E.vp, vp, rs->nvp * sizeof(D3D12_VIEWPORT));
    }
    {
        const bool scissor = rs->raster && ((const D3D11_RASTERIZER_DESC *)rs->raster->desc)->ScissorEnable;
        D3D12_RECT full[16];
        const D3D12_RECT *sc;
        UINT n;
        if (scissor && rs->nsc) { n = rs->nsc; sc = shadow_sc((const D3D12_RECT *)rs->sc, n, larger, full); }
        else {
            n = rs->nvp ? rs->nvp : 1;
            for (UINT i = 0; i < n; i++) full[i] = {0, 0, 16384, 16384};
            sc = full;
        }
        if (E.nsc != n || memcmp(E.sc, sc, n * sizeof(D3D12_RECT))) {
            l->RSSetScissorRects(n, sc);
            E.nsc = n;
            memcpy(E.sc, sc, n * sizeof(D3D12_RECT));
        }
    }
    if (memcmp(E.bf, rs->blend_factor, sizeof E.bf)) { l->OMSetBlendFactor(rs->blend_factor); memcpy(E.bf, rs->blend_factor, sizeof E.bf); }
    if (E.sref != rs->stencil_ref) { l->OMSetStencilRef(rs->stencil_ref); E.sref = rs->stencil_ref; }
    if (E.pso != pq.p) { l->SetPipelineState(pq.p); E.pso = pq.p; }
    if (E.topo != topo) { l->IASetPrimitiveTopology(topo); E.topo = topo; }
    if (!t.st_to.empty()) pw_barriers(l, t.st_to);
    if (chk_on()) chk_draw(&w.c->chk, rs, E, vbv, nvb, &ibv, (int)k, a, b, cc, d, e, ind_res, ind_off);
    switch (k) {
    case DK_DRAW: l->DrawInstanced(a, 1, b, 0); break;
    case DK_INDEXED: l->DrawIndexedInstanced(a, 1, b, d, 0); break;
    case DK_INSTANCED: l->DrawInstanced(a, b, cc, (UINT)d); break;
    case DK_INDEXED_INSTANCED: l->DrawIndexedInstanced(a, b, cc, d, e); break;
    case DK_INDIRECT: l->ExecuteIndirect(g_sig_draw[g_ind_indexed], 1, ind_res, ind_off, NULL, 0); break;
    }
    if (!t.st_back.empty()) pw_barriers(l, t.st_back);
    w.c->drawn++;
    w.n_draws++;
    return 0;
}

// ---- chunks in order
static DList *par_stream() {
    DList *l = dl_get();
    ID3D12DescriptorHeap *heaps[] = {G.gpu_view, G.gpu_samp};
    l->SetDescriptorHeaps(2, heaps);
    return l;
}
static void par_recycle(DList *&d) {
    if (!d) return;
    std::lock_guard<std::mutex> g(DW.lock);
    DW.pool.push_back(d);
    d = NULL;
}
// what chunk c has recorded so far goes to the players (c's turn), behind what rd_draw recorded before it
static void par_out(PwChunk *c) {
    const uint64_t v = G.submitted + 1;
    if (G.open && G.list->n > P.empty && (c->drawn || (c->dd && c->dd->n))) {
        dw_push(G.list, v, false, G.draws_in_part);
        G.list = par_stream();
        G.draws_in_part = 0;
        EC.valid = false;
    }
    if (c->dd) { if (c->dd->n) { dw_push(c->dd, v, false, 0); c->dd = NULL; } else par_recycle(c->dd); }
    if (c->d) { if (c->drawn) { dw_push(c->d, v, false, c->drawn); c->d = NULL; } else par_recycle(c->d); }
    for (GxResource *r : c->wrote) {
        alias_wrote(r);
        if (r->g && (r->g->state & D3D12_RESOURCE_STATE_DEPTH_WRITE)) r->g->depth_epoch++;
    }
    G.draws += c->drawn; G.draws_in_list += c->drawn;
    G.snapshots += c->snaps; G.snap_bytes += c->snap_bytes;
    c->wrote.clear(); c->shared.clear();
    c->drawn = 0; c->snaps = c->snap_bytes = 0;
}
static inline bool par_good(const PwChunk *c) {   // nothing the chunk relied on has changed since it was begun
    if (c->epoch != __atomic_load_n(&g_spec_epoch, __ATOMIC_ACQUIRE)) return false;
    for (const GxResource *r : c->shared)         // (the chunks before it may have drawn into the memory it samples)
        if (r->alias && r->alias->g && r->alias->g != r->g && r->g->alias_epoch < r->alias->epoch) return false;
    return true;
}
static void pw_fresh(PW &w) {                     // a new stream: nothing set
    if (!w.l) w.l = par_stream(); else w.l->n = P.empty;
    if (!w.dd) w.dd = dl_get();
    w.ec.valid = false;
    w.t.ok = false;
    w.cbs.clear();
}
// Passes repeat every frame, and their first draws find the same resources in another state (what compute wrote, what the
// pass before drew into). So each kind of batch remembers what its draws had to have done in their turn, and has it done
// before it begins: then no chunk has to wait. Being wrong costs a barrier.
static void par_note(const PwMiss &m) {           // (the others paused)
    std::vector<ParPrep> &v = P.prep[P.sig];
    for (ParPrep &x : v) if (x.m.r == m.r && x.m.kind == m.kind && x.m.off == m.off) { x.m = m; x.frame = G.frames; return; }
    if (v.size() >= 256) return;
    v.push_back({m, G.frames});
    m.r->prep = 1;
}
static void par_forget(const GxResource *r) {     // (G.lock held) the resource goes
    for (auto &kv : P.prep)
        for (size_t i = 0; i < kv.second.size();) if (kv.second[i].m.r == r) { kv.second[i] = kv.second.back(); kv.second.pop_back(); } else i++;
}
static void par_prepare(DList *l) {               // (G.lock held, no batch)
    auto it = P.prep.find(P.sig);
    if (it == P.prep.end()) return;
    std::vector<ParPrep> &v = it->second;
    const uint32_t READS = D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ;
    for (int pass = 0; pass < 2; pass++)          // (what is read first: a copy of a target is made before it is drawn into)
        for (size_t i = 0; i < v.size();) {
            const PwMiss &m = v[i].m;
            GpuRes *g = m.r->g;
            if (m.r->dying || !g || !g->r || G.frames > v[i].frame + 600) { v[i] = v.back(); v.pop_back(); continue; }
            i++;
            const bool target = m.kind == PK_TARGET || m.kind == PK_DEPTH;
            if (target != (pass == 1)) continue;
            if (target) {
                alias_sync(l, m.r);
                res_barrier(l, g, m.kind == PK_TARGET ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE);
                alias_wrote(m.r);
                g->gpu_written = true;
            } else if (m.kind == PK_READ) {
                if (g->dirty || (g->state && !(g->state & ~READS) && (g->state & m.want) == m.want)) continue;
                res_barrier(l, g, (D3D12_RESOURCE_STATES)m.want);
            } else if (m.kind == PK_SHIFT) {
                D3D12_GPU_VIRTUAL_ADDRESS va;
                if (g->gpu_written && g->shift_epoch != g->wepoch) { res_sync_buffer(l, m.r, m.off, m.n); shift_cbv(l, g, m.off, m.n, &va); }
            } else if (m.kind == PK_ARGS) {
                args_local(l, m.r, g);
            } else if (m.kind == PK_SYNC) {
                g_up_need = m.want;
                res_upload_q(l, m.r);
                if (!geo_late(m.r, g, 0, m.r->bd.ByteWidth)) res_sync_buffer(l, m.r, 0, m.r->bd.ByteWidth);
                g_up_need = 0;
                res_barrier(l, g, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            P.n_prep++;
        }
}
// the textures the batch drew with while more of them was to be sent up (G.lock held, no batch)
static void par_wanted() {
    if (P.want.empty()) return;
    std::sort(P.want.begin(), P.want.end());
    P.want.erase(std::unique(P.want.begin(), P.want.end()), P.want.end());
    for (GxResource *r : P.want) {
        DList *l = gfx_list();
        if (!r->g || !r->g->r || r->dying) continue;
        res_upload_q(l, r);
        if (r->g->state == D3D12_RESOURCE_STATE_COPY_DEST) res_barrier(gfx_list(), r->g, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        P.n_want++;
    }
    P.want.clear();
}
// a draw that rd_draw has to do: in the chunk's turn, the other threads paused
static void pw_slow(PW &w, GxContext *c, DrawKind k, UINT a, UINT b, UINT cc, INT d, UINT e) {
    PwChunk *ch = w.c;
    pw_leave(w);
    if (!w.turn) {
        w.n_wait++;
        while (__atomic_load_n(&P.committed, __ATOMIC_ACQUIRE) != ch->no) {
            if (ch->epoch != __atomic_load_n(&g_spec_epoch, __ATOMIC_ACQUIRE)) { w.dead = true; pw_enter(w); return; }
            _mm_pause();
        }
        if (!par_good(ch)) { w.dead = true; pw_enter(w); return; }   // (begun again, now with its turn)
        w.turn = true;
    }
    w.n_slow++;
    ch->d = w.l; ch->dd = w.dd; w.l = w.dd = NULL;
    par_out(ch);
    {
        const ParQuiet quiet;
        t_pw = NULL;
        if (w.miss.kind) par_note(w.miss);
        if (chk_on()) g_chk_out = &ch->chk;
        rd_draw(c, k, a, b, cc, d, e);
        g_chk_out = NULL;
        t_pw = &w;
    }
    pw_fresh(w);
    pw_enter(w);
}
static void par_draw(PW &w, GxContext *c, int k, UINT a, UINT b, UINT cc, INT d, UINT e) {
    if (w.dead) return;
    if (__builtin_expect(P.halt, 0)) {
        pw_leave(w);
        pw_enter(w);
        if (!w.turn && w.c->epoch != __atomic_load_n(&g_spec_epoch, __ATOMIC_ACQUIRE)) { w.dead = true; return; }
    }
    w.miss.kind = PK_NONE;
    const int why = pw_draw(w, c, (DrawKind)k, a, b, cc, d, e);
    if (!why) return;
    w.why[why]++;
    pw_slow(w, c, (DrawKind)k, a, b, cc, d, e);
}
static void rs_copy_bind(RState *to, const RState *from) {
    for (int s = 0; s < 6; s++) memcpy((void *)&to->st[s], (const void *)&from->st[s], ST_BIND);
    memcpy((uint8_t *)to + RS_TAIL, (const uint8_t *)from + RS_TAIL, sizeof(RState) - RS_TAIL);
    binds_moved(to);
}
static void pw_calls(PW &w, const PwChunk *c) {   // chunk c's bundles, replayed on w's own context
    rs_copy_bind(&w.base, &c->base);
    for (const uint8_t *p = c->ops.data(), *end = p + c->ops.size(); p < end && !w.dead;) {
        const uint32_t kind = ((const uint32_t *)p)[0], n = ((const uint32_t *)p)[1];
        p += 8;
        if (kind == PO_STATE) {
            for (uint32_t i = 0; i < n; i++, p += 40) memcpy((uint8_t *)&w.base + *(const uint64_t *)p, p + 8, 32);
            continue;
        }
        const GxCmdList *cl = *(GxCmdList *const *)p;
        p += 8;
        rs_copy_bind(w.run, &w.base);
        replay(w.ctx, (const CmdStream *)cl->stream, 1, true);
    }
}
// GUARDIANS_PAR_CHECK=1: the batch just recorded, once more through rd_draw, draw by draw against what the threads recorded.
// The second stream's draws are dropped; what else is in it (a barrier, a copy, descriptors) goes where it belongs, behind the batch.
static void chk_batch(PW &w) {
    static uint64_t draws, bad, soft, batches, kinds[12], lines, short_n;
    std::vector<ChkDraw> again;
    {
        std::lock_guard<std::mutex> lk(G.lock);
        gfx_list();
    }
    DList *real = G.list;
    const uint64_t was_draws = G.draws, was_snaps = G.snapshots, was_bytes = G.snap_bytes;
    const uint32_t in_list = G.draws_in_list, in_part = G.draws_in_part;
    G.list = par_stream();
    EC.valid = false;
    g_chk_out = &again;
    const RState *was_in = t_inherit;
    const bool was_free = g_bind_free;
    const int was_depth = g_list_depth;
    t_inherit = &w.base; g_bind_free = true; g_list_depth = 1; t_quiet = true;   // (g_par_batch still set: nothing is submitted or cut)
    w.dead = false;
    for (PwChunk *c : P.used) {
        const size_t from = again.size();
        pw_calls(w, c);
        const size_t n = again.size() - from;
        if (n != c->chk.size()) { short_n++; if (lines++ < 60) hlog("own: par check: frame %llu chunk %llu: %zu draws by the threads, %zu by rd_draw", (unsigned long long)G.frames, (unsigned long long)c->no, c->chk.size(), n); }
        for (size_t i = 0; i < n && i < c->chk.size(); i++) {
            const ChkDraw &x = c->chk[i], &y = again[from + i];
            if (!memcmp(x.h, y.h, sizeof x.h)) continue;
            if (y.soft) {                         // (resources alone: the textures were as far as they were when the threads drew)
                ChkDraw z = x;
                z.h[6] = y.h[6];
                if (!memcmp(z.h, y.h, sizeof z.h)) { soft++; continue; }
            }
            bad++;
            char what[256];
            int m = 0;
            for (int q = 0; q < 12; q++) if (x.h[q] != y.h[q]) { kinds[q]++; m += snprintf(what + m, sizeof what - m, " %s", CHK_WHAT[q]); }
            if (lines++ < 60)
                hlog("own: par check: frame %llu chunk %llu draw %zu of %zu (VS %016llx PS %016llx): other%s", (unsigned long long)G.frames, (unsigned long long)c->no, i, n,
                     (unsigned long long)y.vs, (unsigned long long)y.ps, what);
        }
        draws += n;
    }
    t_inherit = was_in; g_bind_free = was_free; g_list_depth = was_depth; t_quiet = false;
    g_chk_out = NULL;
    DList *two = G.list;
    G.list = real;
    EC.valid = false;
    G.draws = was_draws; G.snapshots = was_snaps; G.snap_bytes = was_bytes; G.draws_in_list = in_list; G.draws_in_part = in_part;
    for (const uint8_t *p = two->b.data(), *end = p + two->n; p < end;) {
        const uint16_t op = *(const uint16_t *)p;
        const uint32_t bytes = *(const uint32_t *)(p + 4);
        if (op == DO_BARRIER || op == DO_COPYBUF || op == DO_COPYTEX || op == DO_COPYRES || op == DO_MKCBV || op == DO_MKSRV || op == DO_MKUAV || op == DO_COPYDESC || op == DO_MEMCPY)
            memcpy(G.list->put((DOp)op, bytes), p + 8, bytes);
        p += 8 + ((bytes + 7) & ~7u);
    }
    par_recycle(two);
    if (++batches % 400 == 0) {
        char what[300];
        int m = 0;
        for (int q = 0; q < 12; q++) if (kinds[q]) m += snprintf(what + m, sizeof what - m, " %s %llu;", CHK_WHAT[q], (unsigned long long)kinds[q]);
        hlog("own: par check: %llu batches, %llu draws, %llu not the same (%llu chunks with another number of draws), %llu more with a texture that came up in that frame%s%s", (unsigned long long)batches, (unsigned long long)draws, (unsigned long long)bad,
             (unsigned long long)short_n, (unsigned long long)soft, m ? ":" : "", m ? what : "");
    }
}
// chunk c recorded by w; on return its stream is in c, good if par_good still says so in its turn (w.turn: it is)
static void pw_record(PW &w, PwChunk *c) {
    w.c = c;
    PW *was = t_pw;
    const RState *was_in = t_inherit;
    const bool was_free = g_bind_free;
    const int was_depth = g_list_depth;
    t_pw = &w; t_inherit = &w.base; g_bind_free = true; g_list_depth = 1;
    for (;;) {
        w.turn = __atomic_load_n(&P.committed, __ATOMIC_ACQUIRE) == c->no;
        w.dead = false;
        pw_enter(w);
        c->epoch = __atomic_load_n(&g_spec_epoch, __ATOMIC_ACQUIRE);
        if (w.gen != G.list_gen) { w.gen = G.list_gen; w.rcur = w.rend = 0; w.vcur = w.vend = 0; }
        w.salt_list = kmix(0x6c697374ull, G.list_gen);
        w.salt_frame = kmix(kmix(0x6672616d65ull, G.frames), g_snap_frame.gen);
        c->wrote.clear(); c->shared.clear();
        c->drawn = 0; c->snaps = c->snap_bytes = 0;
        c->chk.clear();
        pw_fresh(w);
        pw_calls(w, c);
        cp_flush(w.cur);
        pw_leave(w);
        if (!w.dead) break;
        w.n_redo++;
    }
    t_pw = was; t_inherit = was_in; g_bind_free = was_free; g_list_depth = was_depth;
    c->d = w.l; c->dd = w.dd;
    w.l = w.dd = NULL;
    w.n_chunks++;
}
// the recorded chunks whose turn it is, put in order (by whoever gets here: the others go on)
static void par_commit(PW &w) {
    for (;;) {
        if (!P.commit.try_lock()) return;         // (who has it looks again after letting go)
        for (;;) {
            const uint64_t i = P.committed;
            if (i >= __atomic_load_n(&P.queued, __ATOMIC_ACQUIRE)) break;
            PwChunk *c = P.ring[i & 1023];
            if (__atomic_load_n(&c->state, __ATOMIC_SEQ_CST) != PC_DONE) break;
            if (!par_good(c)) {
                P.n_late++;
                par_recycle(c->d);
                w.dd = c->dd; c->dd = NULL;       // (the descriptors written so far stay: tables made of them may be in use)
                pw_record(w, c);
            }
            par_out(c);
            c->state = PC_QUEUED;
            __atomic_store_n(&P.committed, i + 1, __ATOMIC_SEQ_CST);
        }
        P.commit.unlock();
        const uint64_t i = __atomic_load_n(&P.committed, __ATOMIC_SEQ_CST);
        if (i >= __atomic_load_n(&P.queued, __ATOMIC_SEQ_CST) || __atomic_load_n(&P.ring[i & 1023]->state, __ATOMIC_SEQ_CST) != PC_DONE) return;
    }
}
static bool par_take(PW &w) {
    uint64_t i = __atomic_load_n(&P.taken, __ATOMIC_ACQUIRE);
    do { if (i >= __atomic_load_n(&P.queued, __ATOMIC_ACQUIRE)) return false; }
    while (!__atomic_compare_exchange_n(&P.taken, &i, i + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    PwChunk *c = P.ring[i & 1023];
    c->state = PC_TAKEN;
    pw_record(w, c);
    if (w.turn) {                                 // (its turn came while it was recorded: nothing can have changed since)
        par_out(c);
        c->state = PC_QUEUED;
        __atomic_store_n(&P.committed, i + 1, __ATOMIC_SEQ_CST);
    } else __atomic_store_n(&c->state, PC_DONE, __ATOMIC_SEQ_CST);
    par_commit(w);
    return true;
}
typedef BOOL (WINAPI *wait_addr_t)(volatile VOID *, PVOID, SIZE_T, DWORD);
typedef VOID (WINAPI *wake_addr_t)(PVOID);
static wait_addr_t g_wait_addr;
static wake_addr_t g_wake_one;
// GUARDIANS_DRAW_AB=<s>:<n>+<n>+... (measuring): from that time on this many drawing threads, each for 3 seconds, round and round
// (0: every draw on the game's thread); GUARDIANS_FPS_LOG's lines say which. Compares them under the same load.
static DWORD WINAPI par_ab_thread(void *) {
    char v[96] = {};
    env_get("GUARDIANS_DRAW_AB", v, sizeof v);
    const char *p = strchr(v, ':');
    std::vector<int> n;
    while (p && p[1]) { n.push_back(atoi(p + 1)); p = strpbrk(p + 1, ",+"); }
    if (n.empty()) return 0;
    while (now_s() < atof(v)) Sleep(50);
    for (size_t k = 0;; k++) { g_par_active = n[k % n.size()]; Sleep(3000); }
}
static DWORD WINAPI pw_thread(void *arg) {
    PW &w = *(PW *)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    smp_join('W');
    eng_cores("GUARDIANS_DRAW_CORES");
    for (;;) {
        if (g_par_active >= 0 && w.id >= g_par_active) { Sleep(1); continue; }
        if (par_take(w)) continue;
        bool more = false;
        for (int i = 0; i < 1500 && !more; i++) { _mm_pause(); more = __atomic_load_n(&P.taken, __ATOMIC_RELAXED) < __atomic_load_n(&P.queued, __ATOMIC_ACQUIRE); }
        if (more) continue;
        __atomic_add_fetch(&P.sleepers, 1, __ATOMIC_SEQ_CST);
        uint64_t q = __atomic_load_n(&P.queued, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&P.taken, __ATOMIC_SEQ_CST) >= q) g_wait_addr((volatile VOID *)&P.queued, &q, sizeof q, g_par_active >= 0 ? 50 : INFINITE);
        __atomic_sub_fetch(&P.sleepers, 1, __ATOMIC_SEQ_CST);
    }
    return 0;
}
static PW *pw_new() {
    PW *w = (PW *)_aligned_malloc(sizeof(PW), 64);
    memset((void *)w, 0, sizeof *w);
    new (&w->t.st_to) std::vector<D3D12_RESOURCE_BARRIER>();
    new (&w->t.st_back) std::vector<D3D12_RESOURCE_BARRIER>();
    new (&w->cbs) std::vector<PW::Cbs>();
    w->ctx = new_context(g_dev, false, 0);
    w->run = ctx_rs(w->ctx);
    return w;
}
static bool par_on() {
    if (P.n >= 0) return P.n > 0;
    char v[8];
    DWORD_PTR mine = 0, all = 0;                  // the logical processors this process may use
    int hw = GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) ? __builtin_popcountll((uint64_t)mine) : 0;
    if (hw <= 0) { SYSTEM_INFO si; GetSystemInfo(&si); hw = (int)si.dwNumberOfProcessors; }
    int n = env_get("GUARDIANS_DRAW_THREADS", v, sizeof v) ? atoi(v) : hw >= 24 ? 4 : hw >= 16 ? 3 : hw >= 12 ? 2 : 0;
    if (n > 8) n = 8;
    if (env_get("GUARDIANS_CHUNK_DRAWS", v, sizeof v) && atoi(v) > 0) P.chunk_draws = (uint32_t)atoi(v);
    if (env_get("GUARDIANS_BATCH_DRAWS", v, sizeof v) && atoi(v) > 0) P.max_batch = (uint32_t)atoi(v);
    HMODULE m = GetModuleHandleW(L"kernelbase.dll");
    g_wait_addr = (wait_addr_t)(void *)GetProcAddress(m, "WaitOnAddress");
    g_wake_one = (wake_addr_t)(void *)GetProcAddress(m, "WakeByAddressSingle");
    if (!g_wait_addr || !g_wake_one || !G.tier3 || !dw_threaded() || !copy_later() || !geo_late_on()) n = 0;
    if (n <= 0) { P.n = 0; hlog("own: bundles recorded on the game's thread"); return false; }
    P.shadow = (RState *)calloc(1, sizeof(RState));
    { DList *l = par_stream(); P.empty = l->n; par_recycle(l); }
    for (int i = 0; i <= n; i++) { P.w[i] = pw_new(); P.w[i]->id = i; }
    char ab[96];
    if (env_get("GUARDIANS_DRAW_AB", ab, sizeof ab)) { HANDLE h = CreateThread(NULL, 0, par_ab_thread, NULL, 0, NULL); if (h) CloseHandle(h); }
    P.nw = n + 1;
    __atomic_store_n(&P.n, n, __ATOMIC_SEQ_CST);
    for (int i = 0; i < n; i++) { HANDLE h = CreateThread(NULL, 0, pw_thread, P.w[i], 0, NULL); if (h) CloseHandle(h); }
    hlog("own: bundles recorded by %d drawing threads (%d logical processors)", n, hw);
    return true;
}
// the test and capture switches look at every draw in order: while one is on, so do we
static bool par_usable() {
    static uint64_t frame = ~0ull;
    static bool ok;
    if (frame != G.frames) {
        frame = G.frames;
        static int tests = -1;
        if (tests < 0) {
            char v[64];
            tests = cb_late_on() || late_on() || late_check_on() || g_prof_on > 1 || g_reupload > 0 || g_watch_on > 0 || g_dred_marks || fw_on() || at_on() || tex_log_on() || OQ.on == 4 || OQ.on == 5;
            static const char *const each[] = {"GUARDIANS_VB_RESIDENT", "GUARDIANS_SNAP_CHECK", "GUARDIANS_WATCH_ADDR", "GUARDIANS_FORCE_INST", "GUARDIANS_TEST_KEEPUAV", "GUARDIANS_SO_VS",
                                               "GUARDIANS_TABLE_STATS", "GUARDIANS_CB_LOG"};
            for (const char *e : each) if (env_get(e, v, sizeof v) && strcmp(v, "0")) tests = 1;
            if (env_get("GUARDIANS_READ_UNION", v, sizeof v) && v[0] == '0') tests = 1;
            if (tests) hlog("own: a test switch looks at every draw: bundles are recorded on the game's thread");
        }
        ok = !tests && !draw_diag();
    }
    return ok && !dump_capturing() && g_par_active != 0;
}
static bool par_stream_ok(CmdStream *s) {
    if (s->par >= 0) return s->par;
    static const uint16_t ok[] = {9, 63, 67, 24, 18, 72, 26, 60, 64, 32, 10, 68, 27, 62, 66, 33, 12, 71, 13, 61, 65, 25, 11, 70, 19, 20, 21, 34, 35, 36, 37, 44, 45, 46,
                                  69, 253, 182, 212, 215, 159, 160, 14, 15, 22, 23, 40, 41, 155, 199, 200, 143, 205, 203, 204};
    int8_t good = 1;
    uint32_t n = 0;
    for (const Cmd &c : s->cmds) {
        if (std::find(std::begin(ok), std::end(ok), c.slot) == std::end(ok)) {
            static volatile int32_t lg;
            if (good && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8) hlog("own: a bundle calls slot %u: recorded on the game's thread", c.slot);
            good = 0;
        }
        n += is_draw_slot(c.slot);
    }
    s->par_draws = n;
    s->par = good;
    return good != 0;
}
static void par_queue() {                         // the open chunk to the drawing threads (the gate held)
    PwChunk *c = P.cur;
    P.cur = NULL;
    c->no = P.queued;
    c->state = PC_QUEUED;
    P.ring[c->no & 1023] = c;
    P.used.push_back(c);
    __atomic_store_n(&P.queued, c->no + 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&P.sleepers, __ATOMIC_SEQ_CST)) g_wake_one((PVOID)&P.queued);
}
// everything handed out is recorded and in order (the gate held). The waiting thread records too.
static void par_join() {
    if (!g_par_batch) return;
    const uint64_t t0 = __rdtsc();
    if (P.cur) par_queue();
    PW &w = *P.w[P.nw - 1];
    while (__atomic_load_n(&P.committed, __ATOMIC_ACQUIRE) < P.queued) {
        if (par_take(w)) continue;
        par_commit(w);
        _mm_pause();
    }
    if (chk_on()) chk_batch(w);
    for (PwChunk *c : P.used) {
        for (GxCmdList *l : c->lists) obj_release(l);
        c->lists.clear();
        c->ops.clear();
        P.pool.push_back(c);
    }
    P.used.clear();
    P.batch_draws = 0;
    P.mut = P.mut + 1;
    g_par_batch = false;
    {
        std::lock_guard<std::mutex> lk(G.lock);
        par_wanted();
        if (G.draws_in_list >= 2000) gfx_submit();
    }
    P.join_ticks += __rdtsc() - t0;
}
static bool par_begin(const RState *rs) {         // (the gate held) room for a batch, and the streams cut where it goes
    std::lock_guard<std::mutex> lk(G.lock);
    for (int i = 0; i < 6 && ring_free() < (160ull << 20); i++) {
        gfx_submit();
        if (G.ring_marks.empty() || G.ring_marks.front().frame == G.frames) break;
        ring_wait_oldest();
    }
    gfx_reserve();
    gv_make_room(160000);
    if (!gfx_list() || oq_counting()) return false;
    uint64_t sig = 0x6261746368ull;
    for (UINT i = 0; i < rs->nrtv && i < 8; i++) sig = kmix(sig, rs->rtv[i] ? (uint64_t)rs->rtv[i]->res : 0);
    P.sig = kmix(sig, rs->dsv ? (uint64_t)rs->dsv->res : 0);
    par_prepare(G.list);
    if (G.list->n > P.empty) gfx_cut();
    P.mut = P.mut + 1;
    g_par_batch = true;
    P.batches++;
    return true;
}
__attribute__((target("avx2"))) static void rs_diff(const RState *now, RState *was, std::vector<uint8_t> &out) {
    const size_t at = out.size();
    uint32_t n = 0;
    for (int s = 0; s < 7; s++) {
        const size_t from = s < 6 ? s * sizeof(StageState) : RS_TAIL, to = s < 6 ? from + ST_BIND : sizeof(RState);
        for (size_t o = from; o < to; o += 32) {
            if (o + 32 > to) o = to - 32;
            const __m256i a = _mm256_loadu_si256((const __m256i *)((const uint8_t *)now + o)), b = _mm256_loadu_si256((const __m256i *)((const uint8_t *)was + o)), x = _mm256_xor_si256(a, b);
            if (_mm256_testz_si256(x, x)) continue;
            _mm256_storeu_si256((__m256i *)((uint8_t *)was + o), a);
            if (!n) out.resize(at + 8);
            const size_t p = out.size();
            out.resize(p + 40);
            *(uint64_t *)(out.data() + p) = o;
            _mm256_storeu_si256((__m256i *)(out.data() + p + 8), a);
            n++;
        }
    }
    if (n) { ((uint32_t *)(out.data() + at))[0] = PO_STATE; ((uint32_t *)(out.data() + at))[1] = n; }
}
// ExecuteCommandList of a bundle on the immediate context: handed to the drawing threads. false: replayed here
static bool par_list(GxContext *c, GxCmdList *l, BOOL restore) {
    if (restore || c->deferred || !(l->flags & DEFERRED_BUNDLE) || g_list_depth || t_pw || t_quiet || !c->rs || !G.ready || !par_on()) return false;
    CmdStream *s = (CmdStream *)l->stream;
    if (!s->holds || !par_stream_ok(s) || !bundle_restore_on()) return false;   // (a first run collects the objects the bundle binds)
    if (!s->par_draws) return true;               // (it draws nothing and leaves nothing behind)
    std::lock_guard<std::mutex> g(P.gate);
    const DWORD me = GetCurrentThreadId();
    if (P.front != me) { par_join(); P.front = me; }
    if (!par_usable()) { par_join(); return false; }
    if (!g_par_batch && !par_begin(c->rs)) return false;
    PwChunk *ch = P.cur;
    if (!ch) {
        if (P.pool.empty()) { ch = new PwChunk(); ch->d = ch->dd = NULL; }
        else { ch = P.pool.back(); P.pool.pop_back(); }
        ch->draws = 0;
        memcpy((void *)&ch->base, (const void *)c->rs, sizeof(RState));
        memcpy((void *)P.shadow, (const void *)c->rs, sizeof(RState));
        P.cur = ch;
    } else rs_diff(c->rs, P.shadow, ch->ops);
    const size_t at = ch->ops.size();
    ch->ops.resize(at + 16);
    ((uint32_t *)(ch->ops.data() + at))[0] = PO_LIST;
    ((uint32_t *)(ch->ops.data() + at))[1] = 0;
    *(GxCmdList **)(ch->ops.data() + at + 8) = l;
    obj_addref(l);
    ch->lists.push_back(l);
    l->runs++;
    P.n_lists++;
    __atomic_add_fetch(&g_replays, 1, __ATOMIC_RELAXED);
    ch->draws += s->par_draws;
    P.batch_draws += s->par_draws;
    if (ch->draws >= P.chunk_draws) par_queue();
    if (P.batch_draws >= P.max_batch || P.used.size() >= 1000) par_join();
    return true;
}
// the submission ends in a chunk's turn (a full ring), the others paused: what they have recorded ahead starts over
static void par_submitting() {
    __atomic_add_fetch(&g_spec_epoch, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < P.nw; i++) { PW &w = *P.w[i]; cp_flush(w.cur); w.rcur = w.rend = 0; w.vcur = w.vend = 0; }
    static int lg;
    if (lg++ < 12) hlog("own: a submission in the middle of a batch of bundles (the rings were full)");
}
static void par_closed() { g_par_bound.clear(); g_par_made.clear(); }   // (gfx_submit) the tables were the submission's
ParStop::ParStop() {
    if (P.n <= 0 || t_quiet || t_pw || t_stops) return;
    if (GetCurrentThreadId() == P.front) {
        if (!g_par_batch) return;
        std::lock_guard<std::mutex> g(P.gate);
        par_join();
        return;
    }
    P.gate.lock();                                // another thread: no new batch until it is through
    held = true;
    t_stops++;
    par_join();
}
ParStop::~ParStop() { if (held) { t_stops--; P.gate.unlock(); } }
static void par_settle() {
    if (!g_par_batch || t_quiet || t_pw || GetCurrentThreadId() != P.front) return;
    std::lock_guard<std::mutex> g(P.gate);
    par_join();
}
static void par_status(uint64_t frames) {         // (the status thread, every 10 s) per frame
    if (P.n <= 0 || !frames) return;
    static uint64_t was[8], wwas[PW_WHY];
    uint64_t now[8] = {P.n_lists, 0, 0, 0, 0, P.batches, P.n_late, P.n_quiet}, why[PW_WHY] = {};
    static uint64_t jt;
    for (int i = 0; i < P.nw; i++) {
        const PW &w = *P.w[i];
        now[1] += w.n_draws; now[2] += w.n_chunks; now[3] += w.n_redo; now[4] += w.n_slow;
        for (int k = 0; k < PW_WHY; k++) why[k] += w.why[k];
    }
    const double f = (double)frames;
    if (now[0] != was[0])
        hlog("own: drawing threads: a frame: %.0f bundles, %.0f draws in %.1f chunks, %.1f batches; begun again %.2f (%.2f of them after they were done); %.1f draws in turn, %.1f pauses; waited %.2f Mcycles",
             (now[0] - was[0]) / f, (now[1] - was[1]) / f, (now[2] - was[2]) / f, (now[5] - was[5]) / f, (now[3] - was[3] + now[6] - was[6]) / f, (now[6] - was[6]) / f, (now[4] - was[4]) / f,
             (now[7] - was[7]) / f, (P.join_ticks - jt) / f / 1e6);
    char line[700];
    int m = 0;
    for (int k = 1; k < PW_WHY && m < 600; k++) if (why[k] != wwas[k]) m += snprintf(line + m, sizeof line - m, " %s %.2f;", PW_WHAT[k] ? PW_WHAT[k] : "?", (why[k] - wwas[k]) / f);
    if (m) hlog("own: drawing threads: not ready, a frame:%s", line);
    static uint64_t pw, ww;
    static uint64_t sr;
    if (G.gs_resets != sr) hlog("own: sampler heap full, the other one used: %llu times in 10 s", (unsigned long long)(G.gs_resets - sr));
    sr = G.gs_resets;
    if (P.n_prep != pw || P.n_want != ww) hlog("own: drawing threads: made ready before a batch, a frame: %.1f; textures sent up after one: %.1f", (P.n_prep - pw) / f, (P.n_want - ww) / f);
    pw = P.n_prep; ww = P.n_want;
    memcpy(was, now, sizeof was);
    memcpy(wwas, why, sizeof wwas);
    jt = P.join_ticks;
}
