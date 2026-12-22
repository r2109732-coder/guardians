// gx_untile.inl - untiling textures off the render thread. A placement texture in a tiled layout that must go up (new,
// or its memory written) becomes a job for a pool of workers: they copy its tiled bytes out of title memory (mip by
// mip, only the mips whose memory is there, with the fault-safe copy) and untile every subresource with the
// console's xg_x.dll into a linear buffer laid out as the upload wants it. The render thread meanwhile leaves the
// texture as it was; when the job is done it copies the result into the upload ring and records the GPU copies. A
// job taken from bytes that changed while it ran (the resource's version moved) is done again.
// The level streams hundreds of MB of textures at once (mission 1's fall down the cliff): untiled on the render
// thread under a per-frame budget they reached the GPU seconds late (the cliff black), without the budget the frames
// stalled. GUARDIANS_UNTILE_THREADS=0 keeps the old way (render thread, 8 MB a frame).
// Included by gx_render.inl before res_upload.
struct UntileJob {
    // inputs (copies: a worker never touches the GxResource, which may be gone by then)
    int dim = 0;
    D3D11_TEXTURE2D_DESC t2 = {};
    D3D11_TEXTURE3D_DESC t3 = {};
    UINT tile = 0, pitch = 0, subs = 0, mips = 1;
    const uint8_t *src = nullptr;
    uint32_t version = 0;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp;
    std::vector<UINT> rows;
    uint64_t total = 0;
    std::vector<uint8_t> want;             // per subresource: to untile (the ones not on the GPU yet); empty: all
    // results
    std::vector<uint8_t> out;
    std::vector<uint8_t> ok;               // per subresource: untiled
    std::vector<uint64_t> mip_hash;        // GUARDIANS_TEX_AUDIT: per mip, the hash of the tiled bytes copied (0: not copied)
    UINT missing = 0;
    volatile int done = 0;
    volatile LONG refs = 2;                // the texture's GpuRes and the worker; the last one deletes it
};
static void ujob_release(UntileJob *j);
static int tex_watch_on();                     // gx_texwatch.inl
// GUARDIANS_TEX_AUDIT=1 (test): every 10 s the tiled bytes of every texture that went up are hashed again, mip by mip,
// against what went up: mips the title changed without the engine seeing it (not through the DMA engine) are counted
// and the first ones shown. =2 also marks those textures for upload again.
static int tex_audit_mode() {
    static int m = -1;
    if (m < 0) { char v[8] = {}; m = env_get("GUARDIANS_TEX_AUDIT", v, sizeof v) ? atoi(v) : 0; if (m) hlog("own: GUARDIANS_TEX_AUDIT=%d", m); }
    return m;
}

static struct {
    std::mutex lock;
    std::condition_variable cv;
    std::deque<UntileJob *> queue;
    std::vector<UntileJob *> trash;               // finished jobs to delete (by a worker: freeing their buffers is slow)
    int threads = -1;
    volatile LONG64 jobs_done = 0, bytes_done = 0;
    volatile LONG in_flight = 0;
} UT;

static void ujob_release(UntileJob *j) {
    if (!j || InterlockedDecrement(&j->refs) != 0) return;
    {
        std::lock_guard<std::mutex> g(UT.lock);
        UT.trash.push_back(j);
    }
    UT.cv.notify_one();
}
// jobs whose results the copier is copying: released at the next frame's present (the frame's copies are all done by
// then: dw_present waits for the copier)
static std::vector<UntileJob *> g_untile_held, g_untile_held_prev;
static void untile_release_held() {
    for (UntileJob *j : g_untile_held_prev) ujob_release(j);
    g_untile_held_prev.swap(g_untile_held);
    g_untile_held.clear();
}
// an address computer from a job's copy of the description (xg_computer's twin)
static void *xg_computer_job(const UntileJob *j) { return xg_computer_of(XgSrc{j->dim, &j->t2, &j->t3, j->tile, j->pitch}); }
static void untile_run(UntileJob *j) {
    void *xc = xg_computer_job(j);
    j->ok.assign(j->subs, 0);
    if (!xc) { j->missing = j->subs; return; }
    // the tiled bytes: XG's layout gives each mip's place; the mips whose memory is there are copied out
    static thread_local uint8_t layout[32768];
    typedef HRESULT (*layout_t)(void *, void *);
    typedef uint64_t (*size_t_fn)(void *);
    uint64_t tsize = ((size_t_fn)(*(void ***)xc)[3])(xc);
    std::vector<uint8_t> tiled((size_t)tsize + 64);
    std::vector<uint8_t> have(j->mips, 0), need(j->mips, j->want.empty() ? 1 : 0);
    if (tex_audit_mode() || tex_watch_on()) j->mip_hash.assign(j->mips, 0);
    for (UINT s = 0; s < j->subs && !j->want.empty(); s++) if (j->want[s]) need[s % (j->mips ? j->mips : 1)] = 1;
    if (SUCCEEDED(((layout_t)(*(void ***)xc)[2])(xc, layout))) {
        for (UINT m = 0; m < j->mips && 64 + 96 * m + 16 <= sizeof layout; m++) {
            if (!need[m]) continue;                                      // on the GPU already
            const uint64_t *mm = (const uint64_t *)(layout + 64 + 96 * m);
            uint64_t sz = mm[0], off = mm[1];
            if (!sz || off + sz > tsize) continue;
            if (!readable(j->src + off, sz)) continue;                    // not committed yet (streamed later)
            if (safe_copy(tiled.data() + off, j->src + off, sz)) {
                have[m] = 1;
                if (!j->mip_hash.empty()) j->mip_hash[m] = bytes_hash(tiled.data() + off, sz) | 1;
            }
        }
    }
    j->out.resize((size_t)j->total);
    for (UINT s = 0; s < j->subs; s++) {
        UINT mip = s % (j->mips ? j->mips : 1);
        if (!j->want.empty() && !j->want[s]) continue;
        if (!have[mip]) { j->missing++; continue; }
        if (xg_untile(xc, s, tiled.data(), j->out.data() + j->fp[s].Offset, j->fp[s].Footprint.RowPitch,
                      j->fp[s].Footprint.RowPitch * j->rows[s])) j->ok[s] = 1;
        else j->missing++;
    }
    xg_release(xc);
}
static DWORD WINAPI untile_worker(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // the game's own threads come first
    for (;;) {
        UntileJob *j;
        {
            std::unique_lock<std::mutex> g(UT.lock);
            UT.cv.wait(g, [] { return !UT.queue.empty() || !UT.trash.empty(); });
            if (!UT.trash.empty()) {
                UntileJob *t = UT.trash.back();
                UT.trash.pop_back();
                g.unlock();
                delete t;
                continue;
            }
            j = UT.queue.front();
            UT.queue.pop_front();
        }
        if (j->refs > 1) {                                                // its texture still wants it
            untile_run(j);
            InterlockedIncrement64(&UT.jobs_done);
            InterlockedAdd64(&UT.bytes_done, (LONG64)j->total);
        }
        __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
        InterlockedDecrement(&UT.in_flight);
        ujob_release(j);
    }
    return 0;
}
static bool untile_threads_on() {
    if (UT.threads < 0) {
        if (!xg_ready()) { UT.threads = 0; return false; }   // XG loaded here, once: the workers only use it
        char v[16];
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        int n = (int)si.dwNumberOfProcessors / 2;
        if (n < 2) n = 2;
        if (n > 12) n = 12;
        if (env_get("GUARDIANS_UNTILE_THREADS", v, sizeof v)) n = atoi(v);
        UT.threads = n;
        for (int i = 0; i < n; i++) {
            HANDLE t = CreateThread(NULL, 0, untile_worker, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
        hlog("own: texture untiling on %d worker thread(s)%s", n, n ? "" : " - none: on the render thread, 8 MB a frame");
    }
    return UT.threads > 0;
}
// the render thread's side, for a dirty tiled texture: hand it to the workers, or put a finished job's result up.
// Returns true when the texture went up (dirty is then cleared by the caller's bookkeeping here).
static void untile_async(DList *l, GxResource *r, GpuRes *g) {
    UntileJob *j = g->ujob;
    if (j) {
        if (!__atomic_load_n(&j->done, __ATOMIC_ACQUIRE)) return;       // still being untiled: as it was meanwhile
        g->ujob = NULL;
        if (j->out.size() < j->total) {                                 // no address computer for it: later again
            ujob_release(j);
            g->retry_at = G.frames + 30;
            return;
        }
        if (j->version == r->version) {
            PROF(PB_UNTILE_PUT);
            // the span of the subresources untiled this time (a retry for mips streamed in later has only those)
            uint64_t lo = ~0ull, hi = 0;
            for (UINT s = 0; s < j->subs; s++) {
                if (!j->ok[s]) continue;
                uint64_t a0 = j->fp[s].Offset, a1 = a0 + (uint64_t)j->fp[s].Footprint.RowPitch * j->rows[s] * j->fp[s].Footprint.Depth;
                if (a0 < lo) lo = a0;
                if (a1 > hi) hi = a1;
            }
            if (lo >= hi) {                                             // nothing new (the mips it waits for still are not there)
                g->dirty = true;
                g->retry_at = G.frames + 30;
                ujob_release(j);
                return;
            }
            if (g->sub_up.size() != j->subs || g->sub_up_version != j->version) { g->sub_up.assign(j->subs, 0); g->sub_up_version = j->version; g->mip_hash.clear(); }
            if (!j->mip_hash.empty()) {
                if (g->mip_hash.size() != j->mips) g->mip_hash.assign(j->mips, 0);
                for (UINT m = 0; m < j->mips; m++) if (j->mip_hash[m]) g->mip_hash[m] = j->mip_hash[m];
            }
            uint64_t base = ring_alloc(hi - lo, 512) - lo;            // (footprint offsets and lo are multiples of 512)
            bool later = cp_threaded();               // the copier copies it (and the job lives until the next frame)
            for (UINT s = 0; s < j->subs; s++) {
                if (!j->ok[s]) continue;
                uint64_t a0 = j->fp[s].Offset, n = (uint64_t)j->fp[s].Footprint.RowPitch * j->rows[s] * j->fp[s].Footprint.Depth;
                if (later) cp_add(G.ring_cpu + (base + a0), j->out.data() + a0, n, 0);
                else memcpy(G.ring_cpu + (base + a0), j->out.data() + a0, (size_t)n);
                g->sub_up[s] = 1;
            }
            gp_copy(j->total);
            res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_DEST);
            UINT went = 0;
            for (UINT s = 0; s < j->subs; s++) {
                if (!j->ok[s]) continue;
                D3D12_TEXTURE_COPY_LOCATION dst = {}, from = {};
                dst.pResource = g->r; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = s;
                from.pResource = G.ring; from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint = j->fp[s];
                from.PlacedFootprint.Offset += base;
                l->CopyTextureRegion(&dst, 0, 0, 0, &from, NULL);
                went++;
            }
            G.uploads++;
            G.untiled += went;
            g->dirty = false;
            g->retry_at = 0;
            if (j->missing) {                                           // the rest when the title has streamed it in
                g->dirty = true;
                g->retry_at = G.frames + 30;
                G.mips_waiting++;
            }
            if (later) g_untile_held.push_back(j);                       // released at the next frame's end
            else ujob_release(j);
            return;
        }
        ujob_release(j);                                                // the bytes changed meanwhile: again
    }
    j = new UntileJob();
    j->dim = r->dim;
    j->t2 = r->t2;
    j->t3 = r->t3;
    j->tile = r->tile;
    j->pitch = r->pitch;
    j->src = res_cpu(r);
    j->version = r->version;
    j->subs = g->subs;
    j->mips = res_mips(r) ? res_mips(r) : 1;
    D3D12_RESOURCE_DESC d = g->r->GetDesc();
    j->fp.resize(g->subs);
    j->rows.resize(g->subs);
    std::vector<UINT64> rowbytes(g->subs);
    G.d3d->GetCopyableFootprints(&d, 0, g->subs, 0, j->fp.data(), j->rows.data(), rowbytes.data(), &j->total);
    if (g->sub_up.size() == g->subs && g->sub_up_version == r->version) {   // a retry: the ones not on the GPU yet
        j->want.resize(g->subs);
        for (UINT i = 0; i < g->subs; i++) j->want[i] = !g->sub_up[i];
    }
    g->ujob = j;
    InterlockedIncrement(&UT.in_flight);
    {
        std::lock_guard<std::mutex> gl(UT.lock);
        UT.queue.push_back(j);
    }
    UT.cv.notify_one();
}
// A texture a draw is about to sample before any of it reached the GPU (its first untiling still queued or running):
// it is finished before the draw. Without this the draw sampled an empty (zero) texture: mission 1's ending cutscene
// cuts to the ship and for two frames its upper hull is gone (its material discards where the alpha is 0) until the
// workers catch up; ~700 such bindings in that cutscene, ~20000 while a checkpoint loads. The render thread runs a
// queued job itself (up to GUARDIANS_UNTILE_NOW_MS, default 12, a frame); past that the job moves to the front of the
// workers' queue and the render thread waits for it (up to GUARDIANS_UNTILE_WAIT_MS more, default 20): the workers do
// those in parallel. 0 / 0 turns it off. Returns true when the texture is up now.
static uint64_t g_untile_now_frame, g_untile_now_jobs, g_untile_now_waits, g_untile_now_over;
static double g_untile_now_ms, g_untile_wait_ms, g_untile_now_ms_all;
static bool untile_now(DList *l, GxResource *r, GpuRes *g) {
    static double run_budget = -1, wait_budget = -1;
    if (run_budget < 0) {
        char v[16] = {};
        run_budget = env_get("GUARDIANS_UNTILE_NOW_MS", v, sizeof v) ? atof(v) : 12.0;
        wait_budget = env_get("GUARDIANS_UNTILE_WAIT_MS", v, sizeof v) ? atof(v) : 20.0;
    }
    UntileJob *j = g->ujob;
    if (!j || (run_budget <= 0 && wait_budget <= 0)) return false;
    if (!__atomic_load_n(&j->done, __ATOMIC_ACQUIRE)) {
        if (g_untile_now_frame != G.frames) { g_untile_now_frame = G.frames; g_untile_now_ms = 0; g_untile_wait_ms = 0; }
        const SlScope slow(SL_UNTILE);
        double t0 = now_s();
        bool mine = false, queued = false;
        {
            std::lock_guard<std::mutex> lk(UT.lock);
            auto it = std::find(UT.queue.begin(), UT.queue.end(), j);
            if (it != UT.queue.end()) {
                queued = true;
                UT.queue.erase(it);
                if (g_untile_now_ms < run_budget) mine = true;    // run here
                else UT.queue.push_front(j);                     // first for the workers
            }
        }
        if (mine) {                                // as a worker would (untile_worker)
            untile_run(j);
            InterlockedIncrement64(&UT.jobs_done);
            InterlockedAdd64(&UT.bytes_done, (LONG64)j->total);
            __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
            InterlockedDecrement(&UT.in_flight);
            ujob_release(j);                       // (the worker's reference)
            g_untile_now_jobs++;
            double ms = (now_s() - t0) * 1e3;
            g_untile_now_ms += ms;
            g_untile_now_ms_all += ms;
        } else {
            if (queued) UT.cv.notify_all();
            if (g_untile_wait_ms >= wait_budget) { g_untile_now_over++; return false; }
            double left = (wait_budget - g_untile_wait_ms) / 1e3;
            while (!__atomic_load_n(&j->done, __ATOMIC_ACQUIRE) && now_s() - t0 < left) SwitchToThread();
            double ms = (now_s() - t0) * 1e3;
            g_untile_wait_ms += ms;
            g_untile_now_ms_all += ms;
            g_untile_now_waits++;
        }
        if (!__atomic_load_n(&j->done, __ATOMIC_ACQUIRE)) return false;
    }
    untile_async(l, r, g);                         // its result up (the copies come before the draw)
    return !g->sub_up.empty();
}
// a texture going away: its job (if any) is dropped (the worker skips or finishes it and the last reference frees it)
static void untile_forget(GpuRes *g) {
    if (g && g->ujob) { ujob_release(g->ujob); g->ujob = NULL; }
}

// the audit (GUARDIANS_TEX_AUDIT): on the render thread, every 1200 frames
static void tex_audit_tick() {
    int mode = tex_audit_mode();
    if (!mode || G.frames % 1200 != 0) return;
    uint64_t t0 = GetTickCount64();
    std::vector<GxResource *> rs;
    {
        std::lock_guard<std::mutex> gl(g_addr_lock);
        for (auto &e : g_by_addr) {
            GxResource *r = e.second.first;
            if (r->g && !r->g->mip_hash.empty() && (r->dim == 3 || r->dim == 4)) rs.push_back(r);
        }
    }
    uint64_t tex = 0, mips_same = 0, mips_changed = 0, tex_changed = 0, now_there = 0, mlod = 0, changed_below_clamp = 0;
    int shown = 0;
    static thread_local uint8_t layout[32768];
    typedef HRESULT (*layout_t)(void *, void *);
    for (GxResource *r : rs) {
        GpuRes *g = r->g;
        void *xc = xg_computer(r);
        if (!xc) continue;
        tex++;
        if (r->min_lod > 0.0f) mlod++;
        const uint8_t *src = res_cpu(r);
        char list[160]; int ln = 0; list[0] = 0;
        bool any = false;
        if (SUCCEEDED(((layout_t)(*(void ***)xc)[2])(xc, layout))) {
            UINT mips = (UINT)g->mip_hash.size();
            for (UINT m = 0; m < mips && 64 + 96 * m + 16 <= sizeof layout; m++) {
                const uint64_t *mm = (const uint64_t *)(layout + 64 + 96 * m);
                uint64_t sz = mm[0], off = mm[1];
                if (!sz) continue;
                bool rd = readable(src + off, sz);
                if (!g->mip_hash[m]) { if (rd && !g->dirty) now_there++; continue; }
                if (!rd) continue;
                uint64_t h = bytes_hash(src + off, sz) | 1;
                if (h == g->mip_hash[m]) { mips_same++; continue; }
                mips_changed++;
                any = true;
                if ((float)m < r->min_lod) changed_below_clamp++;
                if (ln < 150) ln += snprintf(list + ln, sizeof list - ln, " %u", m);
            }
        }
        xg_release(xc);
        if (any) {
            tex_changed++;
            if (shown < 16) {
                shown++;
                hlog("own: tex audit: %p at %llx %ux%u fmt %u, %u mips, min LOD %.1f, version %u: mips changed since they went up:%s",
                     (void *)r, (unsigned long long)r->addr, r->dim == 3 ? r->t2.Width : r->t3.Width, r->dim == 3 ? r->t2.Height : r->t3.Height,
                     res_format(r), res_mips(r), r->min_lod, r->version, list);
            }
            if (mode >= 2) res_mark_dirty(r);
        }
    }
    hlog("own: tex audit (frame %llu, %llu ms): %llu textures (%llu with a min LOD); mips unchanged %llu, changed %llu (in %llu textures, %llu "
         "finer than the clamp); mips not up yet whose memory is there now %llu",
         (unsigned long long)G.frames, (unsigned long long)(GetTickCount64() - t0), (unsigned long long)tex, (unsigned long long)mlod,
         (unsigned long long)mips_same, (unsigned long long)mips_changed, (unsigned long long)tex_changed, (unsigned long long)changed_below_clamp,
         (unsigned long long)now_there);
}
