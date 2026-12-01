// gx_dlist_worker.inl - plays the recorded lists (gx_dlist.inl) into D3D12 on a worker thread, in order: each one into a
// real command list, executed, the frame fence signaled with its value; presents queued behind the frame's lists. The
// game's thread waits only when the worker is more than one frame behind (dw_present) or for fences, as before.
// GUARDIANS_RECORD_THREAD=0: the lists are played on the game's thread at submission (the old timing, for tests).
// Included by gx_render.inl after the renderer state (G).
static void pw_backbuffer_copy(ID3D12GraphicsCommandList *l, ID3D12Resource *src);   // gx.cpp (the presenter)
static void pw_backbuffer_clear(ID3D12GraphicsCommandList *l, const FLOAT c[4]);
static void pw_present(UINT sync);
static bool safe_copy(uint8_t *dst, const uint8_t *src, size_t n);       // gx_render.inl: fault-safe reads of the title's memory
static uint64_t bytes_hash(const uint8_t *p, size_t n);
static volatile int64_t g_dw_late_bytes, g_dw_late_n;                  // GUARDIANS_PROF=2: bytes that changed between the draw and the copy
static uint64_t g_bb_frame;                       // the game's frame the back-buffer copy being played shows (worker thread)

static void dl_play(const DList *d, ID3D12GraphicsCommandList *l) {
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
            g_bb_frame = x->frame;
            pw_backbuffer_copy(l, x->src);
            break;
        }
        case DO_BBCLEAR: pw_backbuffer_clear(l, (const FLOAT *)a); break;
        default: break;
        }
    }
}

// The copier: the title's vertex and index bytes copied into the upload ring on a thread of its own, as the draws are
// recorded (not when the list is played: the game rewrites some of them early in the next frame - measured 21 MB a
// frame changed before the worker's copy, none before the frame's end). The frame's present waits until every copy is
// done, and the worker plays a list only after the copies recorded before its submission.
struct CopyJob { uint8_t *d; const uint8_t *s; uint64_t n, h; };
static struct Copier {
    std::mutex lock;
    std::condition_variable cv, done;
    std::deque<std::vector<CopyJob> *> q;
    std::vector<std::vector<CopyJob> *> pool;
    std::vector<CopyJob> *cur = nullptr;          // the batch the game's thread is filling
    uint64_t pushed = 0;                          // batches handed over (game's thread)
    volatile uint64_t finished = 0;               // batches done (copier)
    int on = -1;
} CP;
static DWORD WINAPI cp_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        std::vector<CopyJob> *b;
        {
            std::unique_lock<std::mutex> g(CP.lock);
            CP.cv.wait(g, [] { return !CP.q.empty(); });
            b = CP.q.front();
            CP.q.pop_front();
        }
        for (const CopyJob &j : *b) {
            if (j.h && (bytes_hash(j.s, j.n) | 1) != j.h) { __atomic_add_fetch(&g_dw_late_bytes, (int64_t)j.n, __ATOMIC_RELAXED); __atomic_add_fetch(&g_dw_late_n, 1, __ATOMIC_RELAXED); }
            if (!safe_copy(j.d, j.s, j.n)) memset(j.d, 0, j.n);
        }
        b->clear();
        {
            std::lock_guard<std::mutex> g(CP.lock);
            CP.pool.push_back(b);
            CP.finished = CP.finished + 1;
        }
        CP.done.notify_all();
    }
    return 0;
}
static bool cp_threaded() {
    if (CP.on < 0) {
        char v[8];
        CP.on = env_get("GUARDIANS_COPY_LATER", v, sizeof v) && v[0] == '0' ? 0 : 1;
        if (CP.on) {
            HANDLE t = CreateThread(NULL, 0, cp_thread, NULL, 0, NULL);
            if (t) CloseHandle(t); else CP.on = 0;
        }
        hlog("own: vertex and index copies %s", CP.on ? "made by a thread of their own" : "made at the draw");
    }
    return CP.on > 0;
}
// the batch being filled to the copier; its number (0: nothing new)
static uint64_t cp_flush() {
    if (!CP.cur || CP.cur->empty()) return CP.pushed;
    {
        std::lock_guard<std::mutex> g(CP.lock);
        CP.q.push_back(CP.cur);
        CP.cur = nullptr;
        CP.pushed++;
    }
    CP.cv.notify_one();
    return CP.pushed;
}
static void cp_add(uint8_t *d, const uint8_t *src, uint64_t n, uint64_t h) {
    if (!CP.cur) {
        std::lock_guard<std::mutex> g(CP.lock);
        if (!CP.pool.empty()) { CP.cur = CP.pool.back(); CP.pool.pop_back(); }
        else CP.cur = new std::vector<CopyJob>();
    }
    CP.cur->push_back({d, src, n, h});
    if (CP.cur->size() >= 64) cp_flush();          // the copier starts on them while the game records more
}
// until the copier has done batch `upto`
static void cp_wait(uint64_t upto) {
    if (CP.finished >= upto) return;
    std::unique_lock<std::mutex> g(CP.lock);
    CP.done.wait(g, [upto] { return CP.finished >= upto; });
}
struct DWork { DList *d; uint64_t fence; bool present; UINT sync; uint64_t copies; };
static struct DWorker {
    std::mutex lock;
    std::condition_variable cv, done;
    std::deque<DWork> q;
    std::vector<DList *> pool;
    int mode = -1;                                // 1 worker thread, 0 inline
    int presents = 0;                             // queued and not yet presented
    bool busy = false;                            // playing one
    ID3D12GraphicsCommandList *list;
    struct A { ID3D12CommandAllocator *a; uint64_t fence; };
    std::vector<A> allocs;
    volatile uint64_t signaled;                   // the last fence value the player signaled
} DW;
static DList *dl_get() {
    std::lock_guard<std::mutex> g(DW.lock);
    DList *d;
    if (!DW.pool.empty()) { d = DW.pool.back(); DW.pool.pop_back(); }
    else d = new DList();
    d->clear();
    return d;
}
static void dl_recycle(DList *d) {
    std::lock_guard<std::mutex> g(DW.lock);
    DW.pool.push_back(d);
}
// one recorded list into D3D12: played into the real list, executed, the fence signaled with its value
static void dw_execute(DList *d, uint64_t v) {
    uint64_t done = G.fence->GetCompletedValue();
    DWorker::A *a = NULL;
    for (DWorker::A &x : DW.allocs) if (x.fence <= done) { a = &x; break; }
    if (!a) {
        ID3D12CommandAllocator *ca = NULL;
        if (FAILED(G.d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&ca))) return;
        DW.allocs.push_back({ca, 0});
        a = &DW.allocs.back();
    }
    a->a->Reset();
    if (!DW.list) {
        if (FAILED(G.d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a->a, NULL, __uuidof(ID3D12GraphicsCommandList), (void **)&DW.list))) {
            DW.list = NULL;
            return;
        }
    } else DW.list->Reset(a->a, NULL);
    uint64_t t0 = prof_begin();
    dl_play(d, DW.list);
    prof_end(PB_W_PLAY, t0);
    t0 = prof_begin();
    HRESULT closed = DW.list->Close();
    if (FAILED(closed)) {                         // (a call D3D12 refused while recording: the list does nothing)
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8) hlog("own: a command list did not close: hr=0x%08lx (submission %llu)", (unsigned long)closed, (unsigned long long)v);
    }
    ID3D12CommandList *ls[] = {DW.list};
    G.q->ExecuteCommandLists(1, ls);
    prof_end(PB_W_EXEC, t0);
    G.q->Signal(G.fence, v);
    a->fence = v;
    DW.signaled = v;
}
static DWORD WINAPI dw_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        DWork w;
        {
            std::unique_lock<std::mutex> g(DW.lock);
            DW.cv.wait(g, [] { return !DW.q.empty(); });
            w = DW.q.front();
            DW.q.pop_front();
            DW.busy = true;
        }
        if (w.d) { cp_wait(w.copies); dw_execute(w.d, w.fence); dl_recycle(w.d); }
        if (w.present) { uint64_t t0 = prof_begin(); pw_present(w.sync); prof_end(PB_W_PRESENT, t0); }
        {
            std::lock_guard<std::mutex> g(DW.lock);
            if (w.present) DW.presents--;
            DW.busy = false;
        }
        DW.done.notify_all();
    }
    return 0;
}
static bool dw_threaded() {
    if (DW.mode < 0) {
        char v[8];
        DW.mode = env_get("GUARDIANS_RECORD_THREAD", v, sizeof v) && v[0] == '0' ? 0 : 1;
        if (DW.mode) {
            HANDLE t = CreateThread(NULL, 0, dw_thread, NULL, 0, NULL);
            if (t) CloseHandle(t); else DW.mode = 0;
        }
        hlog("own: command lists %s", DW.mode ? "played into D3D12 on a thread of their own" : "played into D3D12 on the game's thread");
    }
    return DW.mode > 0;
}
// a closed list with its fence value: to the player
static void dw_push(DList *d, uint64_t v) {
    uint64_t copies = cp_flush();                 // the copies recorded into it: done before it is played
    if (!dw_threaded()) { cp_wait(copies); dw_execute(d, v); dl_recycle(d); return; }
    {
        std::lock_guard<std::mutex> g(DW.lock);
        DW.q.push_back({d, v, false, 0, copies});
    }
    DW.cv.notify_one();
}
// a present, behind the lists pushed before it; the game's thread goes on while the worker is at most a frame behind
static void dw_present(UINT sync) {
    cp_wait(cp_flush());                          // the frame's copies all made before the game writes the next frame's bytes
    if (!dw_threaded()) { pw_present(sync); return; }
    std::unique_lock<std::mutex> g(DW.lock);
    DW.presents++;
    DW.q.push_back({NULL, 0, true, sync, 0});
    DW.cv.notify_one();
    DW.done.wait(g, [] { return DW.presents <= 1; });
}
// until the worker has played and presented everything queued (a swap-chain resize)
static void dw_drain() {
    if (DW.mode <= 0) return;
    std::unique_lock<std::mutex> g(DW.lock);
    DW.done.wait(g, [] { return DW.q.empty() && !DW.busy; });
}
