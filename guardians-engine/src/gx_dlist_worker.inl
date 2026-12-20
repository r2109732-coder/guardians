// gx_dlist_worker.inl - plays the recorded lists (gx_dlist.inl) into D3D12 on threads of their own. The game's thread cuts
// its stream into parts of a few hundred draws (gfx_cut; a part sets all its state itself, as a new list does). The
// playing threads (GUARDIANS_PLAY_THREADS, 3) each take the next part and play it into a real command list; one more
// thread executes them in the order they were recorded - all parts of a submission in one call, then the frame fence
// with its value - and presents behind the frame's last one. The game's thread waits only when that thread is more than
// one frame behind (dw_present) or for fences. With one playing thread, scenes of 10000 draws and more waited for it.
// GUARDIANS_RECORD_THREAD=0: the lists are played on the game's thread at submission (the old timing, for tests).
// Included by gx_render.inl after the renderer state (G).
static void pw_backbuffer_copy(ID3D12GraphicsCommandList *l, ID3D12Resource *src);   // gx.cpp (the presenter)
static void pw_backbuffer_clear(ID3D12GraphicsCommandList *l, const FLOAT c[4]);
static void pw_present(UINT sync);
static bool safe_copy(uint8_t *dst, const uint8_t *src, size_t n);       // gx_render.inl: fault-safe reads of the title's memory
static uint64_t bytes_hash(const uint8_t *p, size_t n);
// what can be read of [src, src + n), page by page, zeros for the pages that cannot (one unreadable page used to cost the
// whole copy); lost: a flag per page of src, or NULL. Returns how many pages were lost.
static uint64_t copy_pages(uint8_t *d, const uint8_t *src, uint64_t n, uint8_t *lost) {
    uint64_t bad = 0;
    for (uint64_t o = 0, i = 0; o < n; i++) {
        uint64_t e = (((uint64_t)(src + o) | 4095) + 1) - (uint64_t)src, k = (e < n ? e : n) - o;
        if (!safe_copy(d + o, src + o, (size_t)k)) { memset(d + o, 0, (size_t)k); bad++; if (lost) lost[i] = 1; }
        o += k;
    }
    return bad;
}
static const uint64_t HASH_FAULT = 0x5afef001deadbeefull;                // bytes_hash: the memory could not be read
static volatile int64_t g_dw_late_bytes, g_dw_late_n;                  // GUARDIANS_PROF=2: bytes that changed between the draw and the copy
static uint64_t g_bb_frame;                       // the game's frame the back-buffer copy being played shows (worker thread)

static void dw_wait_presented(uint64_t n);          // until the n-th present is done
static void dl_play(const DList *d, ID3D12GraphicsCommandList *l, uint64_t presents) {
    const uint8_t *p = d->b.data(), *end = p + d->n;
    while (p < end) {
        uint16_t op = *(const uint16_t *)p;
        uint32_t bytes = *(const uint32_t *)(p + 4);
        const uint8_t *a = p + 8;
        p += 8 + ((bytes + 7) & ~7u);
        switch (op) {
        case DO_BARRIER: l->ResourceBarrier(*(const UINT *)a, (const D3D12_RESOURCE_BARRIER *)(a + 8)); break;
        case DO_COPYBUF: { const DList::CopyBuf *c = (const DList::CopyBuf *)a; l->CopyBufferRegion(c->d, c->doff, c->s, c->soff, c->n); break; }
        case DO_COPYTEX: { const DList::CopyTex *c = (const DList::CopyTex *)a; l->CopyTextureRegion(&c->d, c->x, c->y, c->z, &c->s, c->has_box ? &c->box : NULL); break; }
        case DO_COPYRES: { const DList::CopyRes *c = (const DList::CopyRes *)a; l->CopyResource(c->d, c->s); break; }
        case DO_ENDQ: { const DList::Query *q = (const DList::Query *)a; l->EndQuery(q->h, q->t, q->i); break; }
        case DO_BEGINQ: { const DList::Query *q = (const DList::Query *)a; l->BeginQuery(q->h, q->t, q->i); break; }
        case DO_RESOLVEQ: { const DList::Resolve *r = (const DList::Resolve *)a; l->ResolveQueryData(r->h, r->t, r->start, r->k, r->d, r->off); break; }
        case DO_PRED: { const DList::Pred *x = (const DList::Pred *)a; l->SetPredication(x->b, x->off, x->op); break; }
        case DO_GFXTABLE: { const DList::Table *t = (const DList::Table *)a; l->SetGraphicsRootDescriptorTable(t->i, t->h); break; }
        case DO_CSTABLE: { const DList::Table *t = (const DList::Table *)a; l->SetComputeRootDescriptorTable(t->i, t->h); break; }
        case DO_GFXRS: l->SetGraphicsRootSignature(*(ID3D12RootSignature *const *)a); break;
        case DO_CSRS: l->SetComputeRootSignature(*(ID3D12RootSignature *const *)a); break;
        case DO_PSO: l->SetPipelineState(*(ID3D12PipelineState *const *)a); break;
        case DO_DISPATCH: { const DList::Disp *x = (const DList::Disp *)a; l->Dispatch(x->x, x->y, x->z); break; }
        case DO_EXECIND: { const DList::ExecInd *e = (const DList::ExecInd *)a; l->ExecuteIndirect(e->sig, e->max, e->a, e->aoff, e->c, e->coff); break; }
        case DO_MARKER: l->SetMarker(*(const UINT *)a, a + 8, *(const UINT *)(a + 4)); break;
        case DO_SOTARGETS: {
            UINT k = *(const UINT *)(a + 4);
            l->SOSetTargets(*(const UINT *)a, k == ~0u ? 0 : k, k == ~0u ? NULL : (const D3D12_STREAM_OUTPUT_BUFFER_VIEW *)(a + 8));
            break;
        }
        case DO_VBS: l->IASetVertexBuffers(*(const UINT *)a, *(const UINT *)(a + 4), (const D3D12_VERTEX_BUFFER_VIEW *)(a + 8)); break;
        case DO_IB: l->IASetIndexBuffer((const D3D12_INDEX_BUFFER_VIEW *)a); break;
        case DO_TOPO: l->IASetPrimitiveTopology(*(const D3D12_PRIMITIVE_TOPOLOGY *)a); break;
        case DO_DRAW: { const DList::Draw *x = (const DList::Draw *)a; l->DrawInstanced(x->a, x->b, x->c, (UINT)x->d); break; }
        case DO_DRAWIDX: { const DList::Draw *x = (const DList::Draw *)a; l->DrawIndexedInstanced(x->a, x->b, x->c, x->d, x->e); break; }
        case DO_CLEARRTV: {
            const DList::ClearRtv *x = (const DList::ClearRtv *)a;
            l->ClearRenderTargetView(x->h, x->c, x->k, x->k ? (const D3D12_RECT *)(a + sizeof(DList::ClearRtv)) : NULL);
            break;
        }
        case DO_CLEARDSV: {
            const DList::ClearDsv *x = (const DList::ClearDsv *)a;
            l->ClearDepthStencilView(x->h, x->f, x->d, x->s, x->k, x->k ? (const D3D12_RECT *)(a + sizeof(DList::ClearDsv)) : NULL);
            break;
        }
        case DO_CLEARUAVU: {
            const DList::ClearUav *x = (const DList::ClearUav *)a;
            l->ClearUnorderedAccessViewUint(x->g, x->c, x->r, x->v, x->k, x->k ? (const D3D12_RECT *)(a + sizeof(DList::ClearUav)) : NULL);
            break;
        }
        case DO_CS32: l->SetComputeRoot32BitConstants(*(const UINT *)a, *(const UINT *)(a + 4), a + 12, *(const UINT *)(a + 8)); break;
        case DO_VIEWPORTS: l->RSSetViewports(*(const UINT *)a, (const D3D12_VIEWPORT *)(a + 8)); break;
        case DO_SCISSORS: l->RSSetScissorRects(*(const UINT *)a, (const D3D12_RECT *)(a + 8)); break;
        case DO_STENCIL: l->OMSetStencilRef(*(const UINT *)a); break;
        case DO_BLEND: l->OMSetBlendFactor((const FLOAT *)a); break;
        case DO_OMRT: {
            const DList::OmRt *x = (const DList::OmRt *)a;
            l->OMSetRenderTargets(x->k, x->k ? x->rt : NULL, x->single, x->has_ds ? &x->ds : NULL);
            break;
        }
        case DO_HEAPS: l->SetDescriptorHeaps(*(const UINT *)a, (ID3D12DescriptorHeap *const *)(a + 8)); break;
        case DO_MKCBV: { const struct DList::MkCbv *x = (const struct DList::MkCbv *)a; G.d3d->CreateConstantBufferView(&x->d, x->h); break; }
        case DO_MKSRV: { const struct DList::MkSrv *x = (const struct DList::MkSrv *)a; G.d3d->CreateShaderResourceView(x->r, &x->d, x->h); break; }
        case DO_MKUAV: { const struct DList::MkUav *x = (const struct DList::MkUav *)a; G.d3d->CreateUnorderedAccessView(x->r, x->c, &x->d, x->h); break; }
        case DO_COPYDESC: {
            const DList::CopyDescs *x = (const DList::CopyDescs *)a;
            G.d3d->CopyDescriptorsSimple(1, x->d, x->s, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            break;
        }
        case DO_MEMCPY: {
            const DList::Memcpy *x = (const DList::Memcpy *)a;
            if (x->h && (bytes_hash(x->s, x->n) | 1) != x->h) { __atomic_add_fetch(&g_dw_late_bytes, (int64_t)x->n, __ATOMIC_RELAXED); __atomic_add_fetch(&g_dw_late_n, 1, __ATOMIC_RELAXED); }
            if (!safe_copy(x->d, x->s, x->n)) memset(x->d, 0, x->n);   // (the memory went away: zeros)
            break;
        }
        case DO_BBCOPY: {
            const DList::BbCopy *x = (const DList::BbCopy *)a;
            dw_wait_presented(presents);              // (the swap chain's current buffer changes with each)
            g_bb_frame = x->frame;
            pw_backbuffer_copy(l, x->src);
            break;
        }
        case DO_BBCLEAR: dw_wait_presented(presents); pw_backbuffer_clear(l, (const FLOAT *)a); break;
        default: break;
        }
    }
}

// The copiers: the title's vertex and index bytes copied into the upload ring on threads of their own, as the draws are
// recorded (not when the list is played: the game rewrites some of them early in the next frame - measured 21 MB a
// frame changed before the worker's copy, none before the frame's end). The frame's present waits until every copy is
// done, and a submission is executed only after the copies recorded before it. GUARDIANS_COPY_THREADS: how many (3).
// GUARDIANS_PLAY_CORES / GUARDIANS_COPY_CORES=<hex mask> (test): the logical processors these threads may run on
// GUARDIANS_CORES_TEST=<s>:<play>/<copy>,<play>/<copy>,... (test): from that time on each pair of masks for 4 seconds, twice
// round, the frame rate with each in the log ("cores test")
static HANDLE g_eng_t[16];
static char g_eng_kind[16];
static volatile int32_t g_eng_n;
static DWORD WINAPI cores_test_thread(void *) {
    char v[512] = {};
    if (!env_get("GUARDIANS_CORES_TEST", v, sizeof v)) return 0;
    char *p = strchr(v, ':');
    if (!p) return 0;
    double at = atof(v);
    std::vector<std::pair<uint64_t, uint64_t>> m;
    for (p++; *p;) {
        char *e;
        uint64_t a = strtoull(p, &e, 16), b = *e == '/' ? strtoull(e + 1, &e, 16) : a;
        m.push_back({a, b});
        p = *e == ',' ? e + 1 : e;
        if (e == p && *p) break;
    }
    while (now_s() < at) Sleep(50);
    for (size_t k = 0; k < m.size() * 2; k++) {
        auto &c = m[k % m.size()];
        for (int i = 0; i < g_eng_n && i < 16; i++) SetThreadAffinityMask(g_eng_t[i], (DWORD_PTR)(g_eng_kind[i] == 'C' ? c.second : c.first));
        Sleep(500);
        uint64_t f0 = G.frames;
        double t0 = now_s();
        Sleep(3500);
        double t = now_s() - t0;
        uint64_t n = G.frames - f0;
        hlog("own: cores test: play %llx copy %llx: %.1f fps (%.2f ms)", (unsigned long long)c.first, (unsigned long long)c.second, n / t, n ? t * 1000 / n : 0.0);
    }
    return 0;
}
static void eng_cores(const char *name) {
    char v[32] = {};
    uint64_t m = env_get(name, v, sizeof v) ? strtoull(v, NULL, 16) : 0;
    if (m) SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m);
    int32_t i = __atomic_fetch_add(&g_eng_n, 1, __ATOMIC_ACQ_REL);
    if (i < 16) { g_eng_kind[i] = name[10] == 'C' ? 'C' : 'P'; g_eng_t[i] = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId()); }
    if (!i) { HANDLE h = CreateThread(NULL, 0, cores_test_thread, NULL, 0, NULL); if (h) CloseHandle(h); }
}
struct CopyJob { uint8_t *d; const uint8_t *s; uint64_t n, h; };
// d NULL: not a copy but a look whether n bytes at s (pages of a buffer) still are what the GPU has; h: the PageLook
struct PageLook { GxResource *r; GpuRes *g; const uint64_t *hash; ID3D12Resource *fix; uint64_t off, sub; };
// Pages found changed. fix: the buffer, readable at the start of submission sub and not moved in it before the look: the
// bytes go up in front of that submission (dw_fix), so its draws read them as if the render thread had looked itself.
// The render thread hears of every one at the frame's end (geo_looked).
struct PageHit { GxResource *r; GpuRes *g; ID3D12Resource *fix; uint64_t off, sub; const uint8_t *s; uint64_t n; };
static std::mutex g_late_lock;
static std::vector<PageHit> g_geo_changed, g_geo_fix;
static void page_look(const CopyJob &j) {
    PageLook *k = (PageLook *)j.h;
    // GUARDIANS_GEO_TEST=<n> (test): one look in n finds every page changed though none is (the fix runs, the picture must not change)
    static int test = -1;
    static volatile int32_t count;
    if (test < 0) { char v[16]; test = env_get("GUARDIANS_GEO_TEST", v, sizeof v) ? atoi(v) : 0; }
    const bool force = test > 0 && __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED) % test == 0;
    for (uint64_t o = 0; o < j.n; o += 4096) {
        uint64_t n = j.n - o < 4096 ? j.n - o : 4096, h = bytes_hash(j.s + o, n);
        if ((h == k->hash[o / 4096] && !force) || h == HASH_FAULT) continue;
        std::lock_guard<std::mutex> g(g_late_lock);
        PageHit x = {k->r, k->g, k->fix, k->off + o, k->sub, j.s + o, n};
        g_geo_changed.push_back(x);
        if (x.fix) g_geo_fix.push_back(x);
    }
    delete k;
}
static struct Copier {
    std::mutex lock;
    std::condition_variable cv, done;
    std::deque<std::pair<uint64_t, std::vector<CopyJob> *>> q;       // (number, batch)
    std::vector<std::vector<CopyJob> *> pool;
    std::vector<uint64_t> early;                  // batches done while one before them is not
    std::vector<CopyJob> *cur = nullptr;          // the batch the game's thread is filling
    volatile uint64_t pushed = 0;                 // batches handed over
    volatile uint64_t finished = 0;               // every batch up to this number is done
    int on = -1;
} CP;
static DWORD WINAPI cp_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    smp_join('C');
    eng_cores("GUARDIANS_COPY_CORES");
    for (;;) {
        std::pair<uint64_t, std::vector<CopyJob> *> b;
        {
            std::unique_lock<std::mutex> g(CP.lock);
            CP.cv.wait(g, [] { return !CP.q.empty(); });
            b = CP.q.front();
            CP.q.pop_front();
        }
        uint64_t t0 = prof_begin();
        for (const CopyJob &j : *b.second) {
            if (!j.d) { page_look(j); continue; }
            if (j.h && (bytes_hash(j.s, j.n) | 1) != j.h) { __atomic_add_fetch(&g_dw_late_bytes, (int64_t)j.n, __ATOMIC_RELAXED); __atomic_add_fetch(&g_dw_late_n, 1, __ATOMIC_RELAXED); }
            if (!safe_copy(j.d, j.s, j.n)) {
                uint64_t bad = copy_pages(j.d, j.s, j.n, NULL);
                static volatile int32_t lg;
                if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 12)
                    hlog("own: a draw's vertices at %llx (%llu B): %llu page(s) could not be read (zeros for this frame)", (unsigned long long)(uintptr_t)j.s,
                         (unsigned long long)j.n, (unsigned long long)bad);
            }
        }
        prof_end(PB_C_COPY, t0);
        b.second->clear();
        {
            std::lock_guard<std::mutex> g(CP.lock);
            CP.pool.push_back(b.second);
            if (b.first == CP.finished + 1) {
                uint64_t f = b.first;
                for (bool more = true; more;) {
                    more = false;
                    for (size_t i = 0; i < CP.early.size(); i++)
                        if (CP.early[i] == f + 1) { f++; CP.early[i] = CP.early.back(); CP.early.pop_back(); more = true; break; }
                }
                CP.finished = f;
            } else CP.early.push_back(b.first);
        }
        CP.done.notify_all();
    }
    return 0;
}
static bool cp_threaded() {
    if (CP.on < 0) {
        char v[8];
        CP.on = env_get("GUARDIANS_COPY_LATER", v, sizeof v) && v[0] == '0' ? 0 : 1;
        int n = env_get("GUARDIANS_COPY_THREADS", v, sizeof v) ? atoi(v) : 3, up = 0;
        for (int i = 0; CP.on && i < (n < 1 ? 1 : n > 8 ? 8 : n); i++) {
            HANDLE t = CreateThread(NULL, 0, cp_thread, NULL, 0, NULL);
            if (t) { CloseHandle(t); up++; }
        }
        if (!up) CP.on = 0;
        if (CP.on) hlog("own: vertex and index copies made by %d threads of their own", up);
        else hlog("own: vertex and index copies made at the draw");
    }
    return CP.on > 0;
}
// the batch being filled to the copier; its number (0: nothing new)
static uint64_t cp_flush(std::vector<CopyJob> *&cur) {
    if (!cur || cur->empty()) return __atomic_load_n(&CP.pushed, __ATOMIC_ACQUIRE);
    uint64_t v;
    {
        std::lock_guard<std::mutex> g(CP.lock);
        v = CP.pushed + 1;
        __atomic_store_n(&CP.pushed, v, __ATOMIC_RELEASE);
        CP.q.push_back({v, cur});
        cur = nullptr;
    }
    CP.cv.notify_one();
    return v;
}
static uint64_t cp_flush() { return cp_flush(CP.cur); }
static void cp_add(std::vector<CopyJob> *&cur, uint8_t *d, const uint8_t *src, uint64_t n, uint64_t h) {
    if (!cur) {
        std::lock_guard<std::mutex> g(CP.lock);
        if (!CP.pool.empty()) { cur = CP.pool.back(); CP.pool.pop_back(); }
        else cur = new std::vector<CopyJob>();
    }
    cur->push_back({d, src, n, h});
    if (cur->size() >= 64) cp_flush(cur);          // the copier starts on them while the game records more
}
static void cp_add(uint8_t *d, const uint8_t *src, uint64_t n, uint64_t h) { cp_add(CP.cur, d, src, n, h); }
// until the copier has done batch `upto`
static void cp_wait(uint64_t upto) {
    if (CP.finished >= upto) return;
    std::unique_lock<std::mutex> g(CP.lock);
    CP.done.wait(g, [upto] { return CP.finished >= upto; });
}
struct DWork {
    std::vector<DList *> ds;                      // the parts that make up one D3D12 list, in order (none: a present)
    uint64_t fence;                               // its submission's value
    bool last;                                    // the submission's last part: executed and signaled with it
    UINT sync;
    uint64_t copies;                              // (last) the copier's batches recorded before it
    uint64_t presents;                            // presents queued before it
    struct DPair *p;                              // what it was played into (NULL while it is not)
};
// a command list and its allocator: used again once the GPU is past the submission it was in
struct DPair { ID3D12CommandAllocator *a; ID3D12GraphicsCommandList *l; uint64_t fence; HRESULT closed; };
static struct DWorker {
    std::mutex lock;
    std::condition_variable cv, ready, done;      // parts to play / the next in order may be ready / presented, drained
    std::deque<DWork *> todo, order;              // not taken by a player yet / everything not executed yet
    std::vector<DList *> pool;
    std::vector<DPair *> pairs;
    int mode = -1;                                // 1 threads, 0 inline
    int presents = 0;                             // queued and not yet presented
    uint64_t queued = 0, presented = 0;           // presents, counted
    bool busy = false;                            // executing or presenting
    volatile uint64_t signaled;                   // the last fence value signaled
} DW;
static DList *dl_get() {
    std::lock_guard<std::mutex> g(DW.lock);
    DList *d;
    if (!DW.pool.empty()) { d = DW.pool.back(); DW.pool.pop_back(); }
    else d = new DList();
    d->clear();
    return d;
}
static void dw_wait_presented(uint64_t n) {
    std::unique_lock<std::mutex> g(DW.lock);
    if (DW.mode <= 0) return;
    DW.done.wait(g, [n] { return DW.presented >= n; });
}
// a command list with its allocator, taken and open (l NULL: could not be made)
static DPair *dw_pair() {
    uint64_t done = G.fence->GetCompletedValue();
    DPair *p = NULL;
    {
        std::lock_guard<std::mutex> g(DW.lock);
        for (DPair *x : DW.pairs) if (x->fence <= done) { p = x; break; }
        if (!p) { p = new DPair(); DW.pairs.push_back(p); }
        p->fence = ~0ull;                         // taken
    }
    p->closed = E_FAIL;
    if (!p->a && FAILED(G.d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&p->a))) { p->a = NULL; return p; }
    if (!p->l) {
        if (FAILED(G.d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p->a, NULL, __uuidof(ID3D12GraphicsCommandList), (void **)&p->l))) { p->l = NULL; return p; }
    } else { p->a->Reset(); p->l->Reset(p->a, NULL); }
    return p;
}
// a part into D3D12: a command list of its own, played and closed
static DPair *dw_play(DWork *w) {
    DPair *p = dw_pair();
    if (!p->l) return p;
    uint64_t t0 = prof_begin();
    for (const DList *d : w->ds) dl_play(d, p->l, w->presents);
    p->closed = p->l->Close();
    prof_end(PB_W_PLAY, t0);
    if (FAILED(p->closed)) {                      // (a call D3D12 refused while recording: the list does nothing)
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: a command list did not close: hr=0x%08lx (submission %llu)", (unsigned long)p->closed, (unsigned long long)w->fence);
    }
    return p;
}
// the pages the copiers found changed for submission v: a command list that puts them into their buffers, or NULL
static ID3D12CommandList *dw_fix(uint64_t v) {
    std::vector<PageHit> mine;
    {
        std::lock_guard<std::mutex> g(g_late_lock);
        for (size_t i = 0; i < g_geo_fix.size();) {
            if (g_geo_fix[i].sub <= v) { if (g_geo_fix[i].sub == v) mine.push_back(g_geo_fix[i]); g_geo_fix[i] = g_geo_fix.back(); g_geo_fix.pop_back(); }
            else i++;
        }
    }
    static std::vector<std::pair<uint64_t, ID3D12Resource *>> used;   // upload buffers of earlier fixes
    if (!used.empty()) {
        uint64_t done = G.fence->GetCompletedValue();
        for (size_t i = 0; i < used.size();) if (used[i].first <= done) { used[i].second->Release(); used[i] = used.back(); used.pop_back(); } else i++;
    }
    if (mine.empty()) return NULL;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = mine.size() * 4096; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *up = NULL;
    uint8_t *m = NULL;
    D3D12_RANGE none = {0, 0};
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, __uuidof(ID3D12Resource), (void **)&up))) return NULL;
    if (FAILED(up->Map(0, &none, (void **)&m)) || !m) { up->Release(); return NULL; }
    used.push_back({v, up});
    DPair *p = dw_pair();
    if (!p->l) return NULL;
    p->fence = v;
    std::sort(mine.begin(), mine.end(), [](const PageHit &a, const PageHit &b) { return a.fix != b.fix ? a.fix < b.fix : a.off < b.off; });
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    for (size_t i = 0; i < mine.size(); i++) {
        const PageHit &x = mine[i];
        if (!i || mine[i - 1].fix != x.fix) {
            b.Transition.pResource = x.fix; b.Transition.StateBefore = D3D12_RESOURCE_STATE_GENERIC_READ; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            p->l->ResourceBarrier(1, &b);
        }
        if (safe_copy(m + i * 4096, x.s, x.n)) p->l->CopyBufferRegion(x.fix, x.off, up, i * 4096, x.n);
        if (i + 1 == mine.size() || mine[i + 1].fix != x.fix) {
            b.Transition.pResource = x.fix; b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
            p->l->ResourceBarrier(1, &b);
        }
    }
    static int lg;
    if (lg++ < 12) hlog("own: still buffers changed: %zu pages of submission %llu put in front of it", mine.size(), (unsigned long long)v);
    return SUCCEEDED(p->l->Close()) ? p->l : NULL;
}
// the parts of one submission, in order, executed; the fence signaled with its value
static void dw_execute(std::vector<DWork *> &parts) {
    static std::vector<ID3D12CommandList *> ls;
    ls.clear();
    if (ID3D12CommandList *fx = dw_fix(parts.back()->fence)) ls.push_back(fx);
    for (DWork *w : parts) if (SUCCEEDED(w->p->closed)) ls.push_back(w->p->l);
    uint64_t v = parts.back()->fence, t0 = prof_begin();
    if (!ls.empty()) G.q->ExecuteCommandLists((UINT)ls.size(), ls.data());
    G.q->Signal(G.fence, v);
    prof_end(PB_W_EXEC, t0);
    std::lock_guard<std::mutex> g(DW.lock);
    for (DWork *w : parts) { w->p->fence = v; for (DList *d : w->ds) DW.pool.push_back(d); delete w; }
    parts.clear();
    DW.signaled = v;
}
static DWORD WINAPI dw_play_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    smp_join('P');
    eng_cores("GUARDIANS_PLAY_CORES");
    for (;;) {
        DWork *w;
        {
            std::unique_lock<std::mutex> g(DW.lock);
            DW.cv.wait(g, [] { return !DW.todo.empty(); });
            w = DW.todo.front();
            DW.todo.pop_front();
        }
        DPair *p = dw_play(w);
        {
            std::lock_guard<std::mutex> g(DW.lock);
            w->p = p;
        }
        DW.ready.notify_one();
    }
    return 0;
}
static DWORD WINAPI dw_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    smp_join('S');
    std::vector<DWork *> parts;
    for (;;) {
        DWork *w;
        {
            std::unique_lock<std::mutex> g(DW.lock);
            DW.ready.wait(g, [] { return !DW.order.empty() && (DW.order.front()->ds.empty() || DW.order.front()->p); });
            w = DW.order.front();
            DW.order.pop_front();
            DW.busy = true;
        }
        bool present = w->ds.empty();
        if (present) {
            uint64_t t0 = prof_begin();
            pw_present(w->sync);
            prof_end(PB_W_PRESENT, t0);
            delete w;
        } else {
            bool last = w->last;
            uint64_t copies = w->copies;
            parts.push_back(w);
            if (last) { cp_wait(copies); dw_execute(parts); }
        }
        {
            std::lock_guard<std::mutex> g(DW.lock);
            if (present) { DW.presents--; DW.presented++; }
            DW.busy = !parts.empty();
        }
        DW.done.notify_all();
    }
    return 0;
}
static bool dw_threaded() {
    if (DW.mode < 0) {
        char v[8];
        DW.mode = env_get("GUARDIANS_RECORD_THREAD", v, sizeof v) && v[0] == '0' ? 0 : 1;
        int n = env_get("GUARDIANS_PLAY_THREADS", v, sizeof v) ? atoi(v) : 3, up = 0;
        if (DW.mode) {
            HANDLE t = CreateThread(NULL, 0, dw_thread, NULL, 0, NULL);
            if (t) {
                CloseHandle(t);
                for (int i = 0; i < (n < 1 ? 1 : n > 8 ? 8 : n); i++) {
                    HANDLE h = CreateThread(NULL, 0, dw_play_thread, NULL, 0, NULL);
                    if (h) { CloseHandle(h); up++; }
                }
            }
            if (!up) DW.mode = 0;
        }
        if (DW.mode) hlog("own: command lists played into D3D12 by %d threads of their own", up);
        else hlog("own: command lists played into D3D12 on the game's thread");
    }
    return DW.mode > 0;
}
// a part of a submission (value v) to the players; last: the submission ends with it
// draws: how many are in it. Small parts (what a drawing thread left, a few draws of the game's thread between them) wait
// for more and share one D3D12 list: every part sets all the state it needs itself.
static std::vector<DList *> g_out;
static uint32_t g_out_draws;
static const uint32_t LIST_DRAWS = 250;
static void dw_push(DList *d, uint64_t v, bool last, uint32_t draws = 1u << 20) {
    g_out.push_back(d);
    g_out_draws += draws;
    if (!last && g_out_draws < LIST_DRAWS) return;
    uint64_t copies = cp_flush();                 // the copies recorded into it: done before it is executed
    DWork *w = new DWork{{}, v, last, 0, copies, 0, NULL};
    w->ds.swap(g_out);
    g_out_draws = 0;
    if (!dw_threaded()) {
        static std::vector<DWork *> parts;
        if (last) cp_wait(copies);
        w->p = dw_play(w);
        parts.push_back(w);
        if (last) dw_execute(parts);
        return;
    }
    {
        std::lock_guard<std::mutex> g(DW.lock);
        w->presents = DW.queued;
        DW.todo.push_back(w);
        DW.order.push_back(w);
    }
    DW.cv.notify_one();
}
// a present, behind the lists pushed before it; the game's thread goes on while the worker is at most a frame behind
static void dw_present(UINT sync) {
    cp_wait(cp_flush());                          // the frame's copies all made before the game writes the next frame's bytes
    if (!dw_threaded()) { pw_present(sync); return; }
    DWork *w = new DWork{{}, 0, false, sync, 0, 0, NULL};
    std::unique_lock<std::mutex> g(DW.lock);
    DW.presents++;
    DW.queued++;
    DW.order.push_back(w);
    DW.ready.notify_one();
    DW.done.wait(g, [] { return DW.presents <= 1; });
}
// until everything queued is played, executed and presented (a swap-chain resize)
static void dw_drain() {
    if (DW.mode <= 0) return;
    std::unique_lock<std::mutex> g(DW.lock);
    DW.done.wait(g, [] { return DW.order.empty() && !DW.busy; });
}
