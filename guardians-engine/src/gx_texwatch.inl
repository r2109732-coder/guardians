// gx_texwatch.inl - textures the game rewrites in memory without telling the engine.
// The user's rocks drawn as dark shapes until walked up to (2026-11-25): a tiled texture goes up when a draw first
// needs it, mip by mip, from title memory. The game streams mips into that memory itself; when one was written after
// it went up (the memory was there, its data not yet - zeros), the GPU kept the old bytes. Through the DMA engine the
// engine sees the write (addr_written); written by the game's own code it did not: the texture audit (gx_untile.inl)
// found such mips inside the range the game samples. Far away the game samples those mips - a dark, flat rock - and
// close up finer ones that went up later, right.
// This thread hashes the mips that went up again, one pass at most every second at the lowest priority (~60 ms of one
// core per pass for ~900 textures; at least 8 pass-lengths apart on a slower machine), and the render thread marks the changed ones dirty (res_mark_dirty: a new version,
// so the whole texture goes up again at its next use - as a DMA write into it does). The hashes
// are the ones the untile workers took of the bytes they untiled. GUARDIANS_TEX_WATCH=0 turns it off;
// GUARDIANS_TEX_WATCH_MS=<n> another pace. Counted in the "own: streaming:" line.
static int tex_watch_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = !(env_get("GUARDIANS_TEX_WATCH", v, sizeof v) && v[0] == '0'); if (!on) hlog("own: GUARDIANS_TEX_WATCH=0"); }
    return on;
}
struct TwItem {
    GxResource *r;                      // (compared only: the texture may be gone by the time its result comes back)
    uint64_t addr;
    uint32_t dim, tile, pitch;
    D3D11_TEXTURE2D_DESC t2;
    D3D11_TEXTURE3D_DESC t3;
    std::vector<uint64_t> hash;         // per mip: the hash of the bytes that went up (0: not up)
};
struct TwHit { GxResource *r; uint64_t addr, lo, hi; uint32_t mips; };
static struct {
    std::mutex lock;
    std::condition_variable cv;
    std::vector<TwItem> work;
    std::vector<TwHit> hits;
    bool busy = false, started = false;
    uint64_t last_pass = 0;
} TW;
static volatile int64_t g_tw_passes, g_tw_mb, g_tw_found, g_tw_ms, g_tw_last_ms;
static DWORD WINAPI tw_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    static uint8_t layout[32768];
    typedef HRESULT (*layout_t)(void *, void *);
    for (;;) {
        std::vector<TwItem> work;
        {
            std::unique_lock<std::mutex> g(TW.lock);
            TW.cv.wait(g, [] { return !TW.work.empty(); });
            work.swap(TW.work);
        }
        std::vector<TwHit> hits;
        uint64_t bytes = 0, t0 = GetTickCount64();
        for (const TwItem &it : work) {
            void *xc = xg_computer_of(XgSrc{it.dim, &it.t2, &it.t3, it.tile, it.pitch});
            if (!xc) continue;
            uint64_t lo = ~0ull, hi = 0;
            UINT changed = 0;
            if (SUCCEEDED(((layout_t)(*(void ***)xc)[2])(xc, layout))) {
                for (UINT m = 0; m < it.hash.size() && 64 + 96 * m + 16 <= sizeof layout; m++) {
                    if (!it.hash[m]) continue;
                    const uint64_t *mm = (const uint64_t *)(layout + 64 + 96 * m);
                    uint64_t sz = mm[0], off = mm[1];
                    const uint8_t *p = (const uint8_t *)it.addr + off;
                    if (!sz || !readable(p, sz)) continue;
                    uint64_t h = bytes_hash(p, sz);
                    bytes += sz;
                    static int test = -1;           // GUARDIANS_TEX_WATCH_TEST=<n> (test): the first n textures count as changed
                    if (test < 0) { char v[8] = {}; test = env_get("GUARDIANS_TEX_WATCH_TEST", v, sizeof v) ? atoi(v) : 0; }
                    if (test > 0 && m == 0 && it.hash[0]) { test--; h = it.hash[m] ^ 2; }
                    if (h == HASH_FAULT || (h | 1) == it.hash[m]) continue;
                    if (off < lo) lo = off;
                    if (off + sz > hi) hi = off + sz;
                    changed++;
                }
            }
            xg_release(xc);
            if (hi > lo) hits.push_back({it.r, it.addr, lo, hi, changed});
        }
        int64_t ms = (int64_t)(GetTickCount64() - t0);
        __atomic_store_n(&g_tw_last_ms, ms, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_tw_ms, ms, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_tw_passes, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_tw_mb, (int64_t)(bytes >> 20), __ATOMIC_RELAXED);
        std::lock_guard<std::mutex> g(TW.lock);
        TW.hits.insert(TW.hits.end(), hits.begin(), hits.end());
        TW.busy = false;
    }
    return 0;
}
// the render thread, once a frame: the last pass's findings marked to go up again; a new pass handed over when due
static void tex_watch_tick() {
    if (!tex_watch_on() || !untile_threads_on()) return;
    if (!TW.started) {
        TW.started = true;
        HANDLE t = CreateThread(NULL, 0, tw_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
        hlog("own: texture watch: mips the game rewrites in memory after they went up are sent again");
    }
    std::vector<TwHit> hits;
    bool idle;
    {
        std::lock_guard<std::mutex> g(TW.lock);
        hits.swap(TW.hits);
        idle = !TW.busy;
    }
    for (const TwHit &h : hits) {
        std::lock_guard<std::mutex> gl(g_addr_lock);
        GxResource *r = NULL;                                    // still that texture?
        auto range = g_by_addr.equal_range(h.addr);
        for (auto it = range.first; it != range.second; ++it) if (it->second.first == h.r) r = h.r;
        if (!r || !r->g) continue;
        res_mark_dirty(r);
        int64_t n = __atomic_add_fetch(&g_tw_found, 1, __ATOMIC_RELAXED);
        if (n <= 16)
            hlog("own: texture watch: %p at %llx (%ux%u, format %u, %u mips, min LOD %.1f): %u mip(s) changed in memory after they went up (bytes %llu..%llu) - sent again",
                 (void *)r, (unsigned long long)r->addr, r->dim == 3 ? r->t2.Width : r->t3.Width, r->dim == 3 ? r->t2.Height : r->t3.Height,
                 res_format(r), res_mips(r), r->min_lod, h.mips, (unsigned long long)h.lo, (unsigned long long)h.hi);
    }
    static uint64_t every = 0;
    if (!every) { char v[16]; every = env_get("GUARDIANS_TEX_WATCH_MS", v, sizeof v) && atoi(v) > 0 ? (uint64_t)atoi(v) : 1000; }
    uint64_t now = GetTickCount64();
    uint64_t gap = every, last = (uint64_t)__atomic_load_n(&g_tw_last_ms, __ATOMIC_RELAXED) * 8;   // (a slower machine: less often)
    if (last > gap) gap = last;
    if (!idle || now - TW.last_pass < gap) return;
    TW.last_pass = now;
    std::vector<TwItem> items;
    {
        std::lock_guard<std::mutex> gl(g_addr_lock);
        items.reserve(g_by_addr.size());
        for (auto &e : g_by_addr) {
            GxResource *r = e.second.first;
            GpuRes *g = r->g;
            if ((r->dim != 3 && r->dim != 4) || !g || g->mip_hash.empty() || g->gpu_written || g->ujob) continue;
            if (g->sub_up.size() != g->subs || g->sub_up_version != r->version) continue;
            TwItem it;
            it.r = r; it.addr = r->addr; it.dim = r->dim; it.tile = r->tile; it.pitch = r->pitch; it.t2 = r->t2; it.t3 = r->t3;
            it.hash = g->mip_hash;
            items.push_back(std::move(it));
        }
    }
    if (items.empty()) return;
    {
        std::lock_guard<std::mutex> g(TW.lock);
        TW.work.swap(items);
        TW.busy = true;
    }
    TW.cv.notify_one();
}
