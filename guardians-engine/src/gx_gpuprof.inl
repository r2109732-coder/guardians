// gx_gpuprof.inl - where the GPU's time goes, one frame. GUARDIANS_GPU_PASSES=<seconds>: the first frame after that
// time gets a timestamp at the start of every pass (draws into one set of targets, or a run of dispatches) and at its
// end; the passes are logged with their GPU time, biggest first. The frame waits for the GPU at its end (once).
// Included by gx_render.inl after the emit cache, before rd_draw.
struct GpSeg {
    char kind;                                   // 'd' draws, 'c' dispatches (per draw: 'D' / 'C')
    uint32_t q;                                  // its start timestamp (the next one's start is its end)
    uint32_t n;                                  // draws / dispatches in it
    uint64_t shader;                             // the first draw's pixel shader / the first dispatch's compute shader
    uint32_t w, h, fmt, nrt;                     // its first target
    bool depth;
    uint64_t vs;                                 // per draw: its vertex shader, counts
    GxShader *sh[2];                             // (pixel or compute, vertex): saved for the top ones
    uint32_t a, b;
    uint32_t q_after;                            // per draw: the timestamp right after it (0: none)
    uint32_t args_slot;                          // indirect draws: their arguments' copy (slot + 1; 0: none)
    uint32_t copies, barriers, depth_copies;     // recorded after it, before the next one
    GpBar bar[8]; uint32_t nbar;
    uint64_t copy_bytes;
};
static struct GpuPasses {
    int state;                                   // 0 off / waiting, 1 capturing this frame, 2 done
    double at;                                   // seconds after the first frame
    uint64_t t0;
    ID3D12QueryHeap *qh; ID3D12Resource *rb;
    uint32_t nq;
    std::vector<GpSeg> segs;
    bool per_draw;
    ID3D12Resource *args_rb;                     // indirect draws' arguments, copied in the captured frame
    uint32_t nargs;
} GP;
static const uint32_t GP_MAX = 8192;
static GxShader *g_gp_sh[2];                     // set by the caller before gp_mark
static void gp_init() {
    static bool tried;
    if (tried) return;
    tried = true;
    char v[16];
    if (!env_get("GUARDIANS_GPU_PASSES", v, sizeof v)) return;
    GP.at = atof(v);
    GP.per_draw = env_get("GUARDIANS_GPU_DRAWS", v, sizeof v) && v[0] == '1';
    LARGE_INTEGER q; QueryPerformanceCounter(&q); GP.t0 = q.QuadPart;
    D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, GP_MAX, 0};
    if (FAILED(G.d3d->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&GP.qh))) { GP.qh = NULL; return; }
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = GP_MAX * 8; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource),
                                              (void **)&GP.rb))) { GP.qh->Release(); GP.qh = NULL; return; }
    hlog("own: GPU passes: one frame at %.0f s", GP.at);
    bd.Width = 4096 * 32;
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource),
                                              (void **)&GP.args_rb))) GP.args_rb = NULL;
}
// at each present: start capturing when it is time
static void gp_frame_start() {
    gp_init();
    if (!GP.qh || GP.state) return;
    LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    if ((double)(q.QuadPart - GP.t0) / (double)f.QuadPart < GP.at) return;
    GP.state = 1;
    GP.nq = 0;
    GP.nargs = 0;
    GP.segs.clear();
}
static inline bool gp_on() { g_gp_capturing = GP.state == 1 && GP.per_draw; return GP.state == 1; }
// per draw: the GPU drained before each timestamp (a null aliasing barrier waits for all earlier work), so a draw's
// time is its own and not the backlog's (only in the one captured frame)
static void gp_drain(DList *l) {
    if (!GP.per_draw) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    l->ResourceBarrier(1, &b);
}
// a pass starts (kind 'd' with its targets, or 'c'): a timestamp; the same kind of pass going on: counted
static void gp_mark(DList *l, char kind, bool new_targets, uint64_t shader, GxResource *rt0, bool depth, UINT nrt,
                    uint64_t vs = 0, uint32_t a = 0, uint32_t b = 0) {
    if (!gp_on() || GP.nq + 2 >= GP_MAX) return;
    if (!GP.per_draw && !GP.segs.empty() && GP.segs.back().kind == kind && !new_targets) { GP.segs.back().n++; return; }
    if (!GP.segs.empty()) {                      // what was recorded since the last mark: the last segment's
        GpSeg &p = GP.segs.back();
        p.copies = g_gp_copies; p.barriers = g_gp_barriers; p.depth_copies = g_gp_depth; p.copy_bytes = g_gp_bytes;
        memcpy(p.bar, g_gp_bar, sizeof p.bar); p.nbar = g_gp_nbar;
    }
    g_gp_copies = g_gp_barriers = g_gp_depth = 0; g_gp_bytes = 0; g_gp_nbar = 0;
    GpSeg s = {};
    s.vs = vs; s.a = a; s.b = b;
    s.sh[0] = g_gp_sh[0]; s.sh[1] = g_gp_sh[1];
    s.kind = kind; s.q = GP.nq; s.n = 1; s.shader = shader; s.depth = depth; s.nrt = nrt;
    if (rt0 && rt0->dim == 3) { s.w = rt0->t2.Width; s.h = rt0->t2.Height; s.fmt = rt0->t2.Format; }
    gp_drain(l);
    l->EndQuery(GP.qh, D3D12_QUERY_TYPE_TIMESTAMP, GP.nq++);
    GP.segs.push_back(s);
}
// per draw: right after it
static void gp_after(DList *l) {
    if (!gp_on() || !GP.per_draw || GP.segs.empty() || GP.nq + 2 >= GP_MAX) return;
    GP.segs.back().q_after = GP.nq;
    gp_drain(l);
    l->EndQuery(GP.qh, D3D12_QUERY_TYPE_TIMESTAMP, GP.nq++);
}
// GUARDIANS_GPU_WATCH=<width>x<height>x<format>: in the captured frame, every barrier on resources like that, where
static void gp_watch(ID3D12Resource *r, const D3D12_RESOURCE_DESC &d, uint32_t before, uint32_t after) {
    static int w = -1; static uint32_t ww, wh, wf;
    if (w < 0) { char v[32] = {}; w = env_get("GUARDIANS_GPU_WATCH", v, sizeof v) && sscanf(v, "%ux%ux%u", &ww, &wh, &wf) == 3; }
    if (!w || d.Width != ww || d.Height != wh || (uint32_t)d.Format != wf) return;
    const GpSeg *s = GP.segs.empty() ? NULL : &GP.segs.back();
    hlog("own: GPU watch %p: state %x -> %x after pass #%zu (%c %016llx, VS %016llx, target %ux%u fmt %u, %u colour%s)", (void *)r, before, after,
         GP.segs.size() ? GP.segs.size() - 1 : 0, s ? s->kind : '-', s ? (unsigned long long)s->shader : 0ull, s ? (unsigned long long)s->vs : 0ull,
         s ? s->w : 0u, s ? s->h : 0u, s ? s->fmt : 0u, s ? s->nrt : 0u, s && s->depth ? " + depth" : "");
}
static void gp_bar_stamp(DList *l, GpBar &b) {
    if (!gp_on() || GP.nq + 2 >= GP_MAX) return;
    gp_drain(l);
    b.q = GP.nq;
    l->EndQuery(GP.qh, D3D12_QUERY_TYPE_TIMESTAMP, GP.nq++);
}
static void gp_args(DList *l, ID3D12Resource *src, uint64_t off, GpuRes *g) {
    if (!gp_on() || !GP.args_rb || GP.segs.empty() || GP.nargs >= 4096 || !src) return;
    if (g) res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(GP.args_rb, (uint64_t)GP.nargs * 32, src, off, 20);
    if (g) res_barrier(l, g, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    GP.segs.back().args_slot = ++GP.nargs;
}
// the frame's end (its last list still open): the end timestamp, then the results once the GPU is done
static void gp_frame_end(DList *l) {
    if (!gp_on()) return;
    GP.state = 2;
    l->EndQuery(GP.qh, D3D12_QUERY_TYPE_TIMESTAMP, GP.nq++);
    l->ResolveQueryData(GP.qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, GP.nq, GP.rb, 0);
}
static void gp_report() {
    if (GP.state != 2 || GP.segs.empty()) return;
    GP.state = 3;
    gfx_wait(G.submitted);
    uint64_t freq = 0;
    G.q->GetTimestampFrequency(&freq);
    const uint64_t *t = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)GP.nq * 8};
    if (FAILED(GP.rb->Map(0, &rr, (void **)&t)) || !t || !freq) return;
    struct Row { double ms; size_t i; };
    std::vector<Row> rows;
    double total = 0;
    for (size_t i = 0; i < GP.segs.size(); i++) {
        uint32_t a = GP.segs[i].q, b = i + 1 < GP.segs.size() ? GP.segs[i + 1].q : GP.nq - 1;
        double ms = t[b] > t[a] ? (double)(t[b] - t[a]) * 1000.0 / (double)freq : 0.0;
        total += ms;
        rows.push_back({ms, i});
    }
    hlog("own: GPU passes: %zu passes, %.2f ms from the first to the last timestamp", GP.segs.size(),
         t[GP.nq - 1] > t[0] ? (double)(t[GP.nq - 1] - t[0]) * 1000.0 / (double)freq : 0.0);
    std::sort(rows.begin(), rows.end(), [](const Row &x, const Row &y) { return x.ms > y.ms; });
    for (size_t k = 0; k < rows.size() && k < 40; k++) {
        const GpSeg &s = GP.segs[rows[k].i];
        if (GP.per_draw) {
            double own = s.q_after && t[s.q_after] > t[s.q] ? (double)(t[s.q_after] - t[s.q]) * 1000.0 / (double)freq : -1.0;
            hlog("own: GPU %s #%zu %.3f ms (itself %.3f, then the next one's setup: %u copies %.1f MB, %u depth copies, %u barriers): %s %016llx, VS %016llx (%u, %u), target %ux%u fmt %u (%u colour%s)",
                 s.kind == 'd' ? "draw" : "dispatch", rows[k].i, rows[k].ms, own, s.copies, s.copy_bytes / 1048576.0, s.depth_copies, s.barriers,
                 s.kind == 'd' ? "PS" : "CS", (unsigned long long)s.shader,
                 (unsigned long long)s.vs, s.a, s.b, s.w, s.h, s.fmt, s.nrt, s.depth ? " + depth" : "");
            uint32_t prev = s.q_after ? s.q_after : s.q;
            for (uint32_t b = 0; b < s.nbar && k < 6; b++) {
                double bm = s.bar[b].q && t[s.bar[b].q] >= t[prev] ? (double)(t[s.bar[b].q] - t[prev]) * 1000.0 / (double)freq : -1.0;
                if (s.bar[b].q) prev = s.bar[b].q;
                hlog("own:   barrier %.3f ms: dim %u %ux%u fmt %u flags %x: state %x -> %x", bm, s.bar[b].dim, s.bar[b].w, s.bar[b].h, s.bar[b].fmt,
                     s.bar[b].flags, s.bar[b].before, s.bar[b].after);
            }
        }
        else
        hlog("own: GPU pass #%zu %.3f ms: %u %s, %s %016llx, target %ux%u fmt %u (%u colour%s)", rows[k].i, rows[k].ms, s.n,
             s.kind == 'd' ? "draws" : "dispatches", s.kind == 'd' ? "PS" : "CS", (unsigned long long)s.shader, s.w, s.h, s.fmt, s.nrt,
             s.depth ? " + depth" : "");
    }
    const uint32_t *args = NULL;
    if (GP.args_rb && GP.nargs) { D3D12_RANGE ar = {0, (SIZE_T)GP.nargs * 32}; if (FAILED(GP.args_rb->Map(0, &ar, (void **)&args))) args = NULL; }
    {   // GUARDIANS_GPU_LIST=<fmt>x<colour targets>: every draw into such targets, in order (one pass's draws)
        char v[16] = {};
        uint32_t lf = 0, ln = 0;
        if (env_get("GUARDIANS_GPU_LIST", v, sizeof v) && sscanf(v, "%ux%u", &lf, &ln) == 2)
            for (size_t i = 0; i < GP.segs.size(); i++) {
                const GpSeg &g = GP.segs[i];
                if (g.kind != 'd' || g.fmt != lf || g.nrt != ln) continue;
                const uint32_t *av = g.args_slot && args ? args + (g.args_slot - 1) * 8 : NULL;
                hlog("own: GPU list #%zu: PS %016llx VS %016llx (%u, %u)%s args %u %u %u %d %u", i, (unsigned long long)g.shader, (unsigned long long)g.vs,
                     g.a, g.b, av ? "" : " (no)", av ? av[0] : 0u, av ? av[1] : 0u, av ? av[2] : 0u, av ? (int)av[3] : 0, av ? av[4] : 0u);
            }
    }
    for (size_t k = 0; k < rows.size() && k < 4; k++)    // the top ones' shaders, for offline reading (git-ignored dump folder)
        for (int j = 0; j < 2; j++) {
            GxShader *sh = GP.segs[rows[k].i].sh[j];
            if (!sh) continue;
            wchar_t path[MAX_PATH + 64];
            CreateDirectoryW(std::wstring(g_dir).append(L"data\\logs\\dump").c_str(), NULL);
            swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\gpu-top%zu-%016llx.dxbc", g_dir, k, (unsigned long long)sh->hash);
            FILE *f = _wfopen(path, L"wb");
            if (f) { fwrite(sh->code, 1, sh->len, f); fclose(f); }
        }
    D3D12_RANGE none = {0, 0};
    GP.rb->Unmap(0, &none);
}
