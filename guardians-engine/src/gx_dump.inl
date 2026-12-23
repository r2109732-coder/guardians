// gx_dump.inl - frame dump (GUARDIANS_DUMP_AT=<seconds since the device was made>): one whole frame after that time,
// each render target / compute target / copy destination read back when the frame is done with it (the next draw
// changes targets, a copy writes it, the frame is presented), then written in order as PNG files to
// data\logs\dump\NNN-<event>-<format>-<w>x<h>.png. Included by gx_render.inl's users (gx.cpp) after the renderer.

struct DumpShot {
    ID3D12Resource *rb;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 rowbytes;
    UINT fmt;                    // the resource's own (typed) format
    uint32_t seq;
    char what[64];
    bool quiet;                  // only counted (inf / NaN pixels), no files
    uint64_t addr;               // the resource's title-memory address (0 = ours)
    const void *res;
};
static struct {
    int state;                   // 0 off, 1 armed, 2 capturing this frame, 3 done
    double at;
    std::vector<DumpShot> shots;
    GxResource *cur;             // the target being drawn into
    GxResource *cur_more[7];     // and the draw's other render targets (rt1-7), taken with it
    uint32_t seq;
    int frames_left;             // GUARDIANS_DUMP_FRAMES=n: n frames in a row (the numbering runs on)
} D;
// per draw of the dump frame: what it was, and what the GPU did with it (pipeline statistics)
struct DumpDraw { int kind; UINT a, b, topo, nrt, rt0, dsf, nvb, vb0; uint64_t vs, ps; bool ib, cb0; UINT cb0_vec4; char st[160]; char bl[320]; };
static ID3D12QueryHeap *g_dq_heap;
static ID3D12Resource *g_dq_rb;
static std::vector<DumpDraw> g_dq;
static const UINT DQ_MAX = 16384;
static int dump_draw_begin(DList *l, RState *rs, int kind, UINT a, UINT b, D3D12_PRIMITIVE_TOPOLOGY topo,
                           UINT nrt, DXGI_FORMAT rt0, DXGI_FORMAT dsf, UINT nvb, UINT vb0) {
    if (D.state != 2 || g_dq.size() >= DQ_MAX) return -1;
    if (!g_dq_heap) {
        D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, DQ_MAX, 0};
        if (FAILED(G.d3d->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&g_dq_heap))) return -1;
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = DQ_MAX * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&g_dq_rb);
    }
    DumpDraw d = {kind, a, b, (UINT)topo, nrt, (UINT)rt0, (UINT)dsf, nvb, vb0,
                  rs->st[0].shader ? rs->st[0].shader->hash : 0, rs->st[4].shader ? rs->st[4].shader->hash : 0, rs->ib != NULL,
                  rs->st[0].cb[0] != NULL, rs->st[0].shader ? rs->st[0].shader->cb_vec4[0] : 0};
    d.st[0] = 0;
    {   // depth / stencil / raster state: why a draw that passes clipping shades nothing
        const D3D11_DEPTH_STENCIL_DESC *z = rs->depth ? (const D3D11_DEPTH_STENCIL_DESC *)rs->depth->desc : NULL;
        const D3D11_RASTERIZER_DESC *r = rs->raster ? (const D3D11_RASTERIZER_DESC *)rs->raster->desc : NULL;
        snprintf(d.st, sizeof d.st, "Z %d w%d f%d S %d r%02x w%02x ff%u fp%u bf%u ref %u | cull %d ccw %d clip %d bias %d/%g",
                 z ? (int)z->DepthEnable : -1, z ? (int)z->DepthWriteMask : -1, z ? (int)z->DepthFunc : -1, z ? (int)z->StencilEnable : -1,
                 z ? z->StencilReadMask : 0, z ? z->StencilWriteMask : 0, z ? z->FrontFace.StencilFunc : 0, z ? z->FrontFace.StencilPassOp : 0,
                 z ? z->BackFace.StencilFunc : 0, rs->stencil_ref, r ? (int)r->CullMode : -1, r ? (int)r->FrontCounterClockwise : -1,
                 r ? (int)r->DepthClipEnable : -1, r ? r->DepthBias : 0, r ? r->SlopeScaledDepthBias : 0.0f);
    }
    {   // blend state and sample mask
        const D3D11_BLEND_DESC *bd = rs->blend ? (const D3D11_BLEND_DESC *)rs->blend->desc : NULL;
        if (bd) {                                  // per target: on/off, write mask, src / dst / op (colour) and alpha
            int m = snprintf(d.bl, sizeof d.bl, "blend a2c %d ind %d", (int)bd->AlphaToCoverageEnable, (int)bd->IndependentBlendEnable);
            for (int k = 0; k < 4 && m < (int)sizeof d.bl - 48; k++) {
                const D3D11_RENDER_TARGET_BLEND_DESC &t = bd->RenderTarget[k];
                m += snprintf(d.bl + m, sizeof d.bl - m, " rt%d on %d mask %x %u/%u/%u %u/%u/%u", k, (int)t.BlendEnable, t.RenderTargetWriteMask,
                              (unsigned)t.SrcBlend, (unsigned)t.DestBlend, (unsigned)t.BlendOp, (unsigned)t.SrcBlendAlpha, (unsigned)t.DestBlendAlpha,
                              (unsigned)t.BlendOpAlpha);
            }
            snprintf(d.bl + m, sizeof d.bl - m, "; sample mask %x", rs->sample_mask);
        }
        else snprintf(d.bl, sizeof d.bl, "no blend state; sample mask %x", rs->sample_mask);
    }
    int q = (int)g_dq.size();
    g_dq.push_back(d);
    {
        char rts[200] = "";
        int m = 0;
        for (UINT i = 0; i < rs->nrtv && i < 8 && m < 180; i++)
            if (rs->rtv[i] && rs->rtv[i]->res)
                m += snprintf(rts + m, sizeof rts - m, " rt%u@%llx/%u", i, (unsigned long long)rs->rtv[i]->res->addr, res_format(rs->rtv[i]->res));
        hlog("own: dump ev draw %d (%u, VS %016llx PS %016llx)%s", q, a, (unsigned long long)d.vs, (unsigned long long)d.ps, rts);
    }
    l->BeginQuery(g_dq_heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q);
    return q;
}
static bool dump_capturing() { return D.state == 2; }
static size_t dump_draw_count() { return g_dq.size(); }
// GUARDIANS_SO_VS=<vertex shader hash, hex>: the first draw of the dump frame with that shader streams its SV_Position
// out (4 floats per vertex, 3 per triangle) and the dump logs them
static struct { uint64_t vs; bool done, armed; int q, nth, seen; ID3D12Resource *buf, *rb; } SO;
static bool dump_so_wanted(uint64_t vs) {      // GUARDIANS_SO_VS=<hash>[:n]: the n-th such draw (from 1)
    static int init;
    if (!init) {
        init = 1;
        char v[48] = {};
        if (env_get("GUARDIANS_SO_VS", v, sizeof v) && v[0]) {
            char *e = NULL;
            SO.vs = strtoull(v, &e, 16);
            SO.nth = e && *e == ':' ? atoi(e + 1) : 1;
        }
    }
    if (!SO.vs || vs != SO.vs || D.state != 2 || SO.done) return false;
    return ++SO.seen == SO.nth;
}
static void dump_so_begin(DList *l, int q) {
    const UINT64 n = 1 << 20;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = n + 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (!SO.buf && FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&SO.buf))) return;
    D3D12_HEAP_PROPERTIES rp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    if (!SO.rb && FAILED(G.d3d->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&SO.rb))) return;
    uint64_t z = ring_alloc(256, 256);              // the filled-size counter starts at 0
    memset(G.ring_cpu + z, 0, 256);
    l->CopyBufferRegion(SO.buf, n, G.ring, z, 256);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = SO.buf; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_STREAM_OUT;
    l->ResourceBarrier(1, &b);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW v = {SO.buf->GetGPUVirtualAddress(), n, SO.buf->GetGPUVirtualAddress() + n};
    l->SOSetTargets(0, 1, &v);
    SO.armed = true;
    SO.q = q;
}
static void dump_so_end(DList *l) {
    if (!SO.armed) return;
    l->SOSetTargets(0, 0, NULL);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = SO.buf; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_STREAM_OUT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    l->ResourceBarrier(1, &b);
    l->CopyBufferRegion(SO.rb, 0, SO.buf, 0, (1 << 20) + 256);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    l->ResourceBarrier(1, &b);
    SO.armed = false;
    SO.done = true;
}
static void dump_so_log() {
    if (!SO.done || !SO.rb) return;
    const uint8_t *p = NULL;
    D3D12_RANGE rr = {0, (1 << 20) + 256};
    if (FAILED(SO.rb->Map(0, &rr, (void **)&p)) || !p) return;
    uint64_t filled = *(const uint64_t *)(p + (1 << 20));
    hlog("own: dump draw %d streamed out %llu bytes of SV_Position", SO.q, (unsigned long long)filled);
    const float *f = (const float *)p;
    for (uint64_t i = 0; i < filled / 16 && i < 36; i++)
        hlog("own:   vertex %llu: %g %g %g %g", (unsigned long long)i, f[i * 4], f[i * 4 + 1], f[i * 4 + 2], f[i * 4 + 3]);
    D3D12_RANGE none = {0, 0};
    SO.rb->Unmap(0, &none);
}
static std::unordered_map<uint64_t, int> g_dq_pairs;
static bool dump_pair_first(RState *rs) {
    uint64_t k = (rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0) * 31 + (rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0);
    k = k * 1000003 + (uint64_t)(uintptr_t)rs->depth * 7 + (uint64_t)(uintptr_t)rs->vb[0];
    return ++g_dq_pairs[k] <= 2;
}
static void dump_draw_end(DList *l, int q) {
    if (q < 0 || !g_dq_heap) return;
    l->EndQuery(g_dq_heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q);
    l->ResolveQueryData(g_dq_heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q, 1, g_dq_rb, (UINT64)q * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
}
static void dump_draws_log() {
    dump_vb_gpu_log();
    dump_tex_gpu_log();
    if (g_dq.empty() || !g_dq_rb) return;
    D3D12_QUERY_DATA_PIPELINE_STATISTICS *st = NULL;
    D3D12_RANGE rr = {0, g_dq.size() * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)};
    if (FAILED(g_dq_rb->Map(0, &rr, (void **)&st)) || !st) return;
    static const char *kinds[] = {"Draw", "DrawIndexed", "DrawInstanced", "DrawIndexedInstanced"};
    uint64_t with_ps = 0, clipped_all = 0, no_vs = 0;
    for (size_t i = 0; i < g_dq.size(); i++) {
        const DumpDraw &d = g_dq[i];
        const D3D12_QUERY_DATA_PIPELINE_STATISTICS &s = st[i];
        if (s.PSInvocations) with_ps++;
        if (s.CInvocations && !s.CPrimitives) clipped_all++;
        if (!s.VSInvocations) no_vs++;
        if (true)
            hlog("own: dump draw %zu %s(%u, %u) topo %u RT %u fmt %u DSV %u VB %u (vb0 %u B) IB %d VS %016llx PS %016llx cb0 %d (%u vec4): "
                 "IA verts %llu prims %llu, VS %llu, HS %llu DS %llu GS %llu/%llu, clip in %llu out %llu, PS %llu; %s; %s", i, kinds[d.kind & 3], d.a, d.b, d.topo, d.nrt, d.rt0,
                 d.dsf, d.nvb, d.vb0, (int)d.ib, (unsigned long long)d.vs, (unsigned long long)d.ps, (int)d.cb0, d.cb0_vec4,
                 (unsigned long long)s.IAVertices, (unsigned long long)s.IAPrimitives, (unsigned long long)s.VSInvocations,
                 (unsigned long long)s.HSInvocations, (unsigned long long)s.DSInvocations, (unsigned long long)s.GSInvocations,
                 (unsigned long long)s.GSPrimitives,
                 (unsigned long long)s.CInvocations, (unsigned long long)s.CPrimitives, (unsigned long long)s.PSInvocations, d.st, d.bl);
    }
    hlog("own: dump draws: %zu, %llu shaded pixels, %llu clipped away entirely, %llu without vertex shader work", g_dq.size(),
         (unsigned long long)with_ps, (unsigned long long)clipped_all, (unsigned long long)no_vs);
    D3D12_RANGE none = {0, 0};
    g_dq_rb->Unmap(0, &none);
    g_dq.clear();
    g_dq_pairs.clear();
}
// GUARDIANS_DUMP_AFTER_SIZE=<w>x<h>:<n>[:<s>]: the frame dump n frames after the game first draws into a render target
// of that size (from s seconds on: a resolution change; the replays drift by seconds, this does not)
static uint64_t g_dump_arm_frame;
static void dump_size_seen(uint32_t w, uint32_t h) {
    static int on = -1;
    static uint32_t ww, hh, nn;
    static double from;
    if (on < 0) { char v[48] = {}; on = env_get("GUARDIANS_DUMP_AFTER_SIZE", v, sizeof v) && sscanf(v, "%ux%u:%u:%lf", &ww, &hh, &nn, &from) >= 3; }
    if (!on || g_dump_arm_frame || w != ww || h != hh || now_s() < from) return;
    g_dump_arm_frame = G.frames + nn;
    hlog("own: a %ux%u render target: frame dump at frame %llu", w, h, (unsigned long long)g_dump_arm_frame);
}
static void dump_init() {
    char v[32];
    if (env_get("GUARDIANS_DUMP_AT", v, sizeof v)) { D.at = atof(v); D.state = 1; hlog("own: frame dump armed for t >= %.1f s", D.at); }
    D.frames_left = env_get("GUARDIANS_DUMP_FRAMES", v, sizeof v) ? atoi(v) : 1;
    if (D.frames_left < 1) D.frames_left = 1;
}
// read back subresource 0 of r (called with G.lock held, list open)
static int g_quiet_shots;
static void dump_shot(DList *l, GxResource *r, const char *what, bool quiet) {
    if (D.state != 2 || !r || !r->g || !r->g->r || D.shots.size() >= 240 + 160) return;
    if (quiet ? g_quiet_shots >= 700 : D.shots.size() - g_quiet_shots >= 240) return;
    if (quiet) g_quiet_shots++;
    GpuRes *g = r->g;
    D3D12_RESOURCE_DESC d = g->r->GetDesc();
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || d.SampleDesc.Count > 1) return;
    DumpShot s = {};
    G.d3d->GetCopyableFootprints(&d, 0, 1, 0, &s.fp, &s.rows, &s.rowbytes, NULL);
    UINT64 bytes = s.fp.Footprint.RowPitch * (UINT64)s.rows * s.fp.Footprint.Depth;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                              __uuidof(ID3D12Resource), (void **)&s.rb))) return;
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
    dst.pResource = s.rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = s.fp;
    src.pResource = g->r; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
    s.fmt = res_format(r);
    s.seq = quiet ? 900 + g_quiet_shots : D.seq++;
    s.quiet = quiet;
    s.addr = r->addr;
    s.res = r;
    snprintf(s.what, sizeof s.what, "%s", what);
    D.shots.push_back(s);
}
// the stencil plane (plane 1) of a depth-stencil resource, as an 8-bit gray picture (GUARDIANS_DUMP_SRV_PS draws)
static void dump_stencil(DList *l, GpuRes *g, const char *what) {
    if (D.state != 2 || !g || !g->r || D.shots.size() >= 240 + 160) return;
    D3D12_RESOURCE_DESC d = g->r->GetDesc();
    if (d.Format != DXGI_FORMAT_R32G8X24_TYPELESS && d.Format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT && d.Format != DXGI_FORMAT_R24G8_TYPELESS &&
        d.Format != DXGI_FORMAT_D24_UNORM_S8_UINT) return;
    UINT sub = (d.MipLevels ? d.MipLevels : 1) * (d.DepthOrArraySize ? d.DepthOrArraySize : 1);   // plane 1, mip 0, slice 0
    DumpShot s = {};
    G.d3d->GetCopyableFootprints(&d, sub, 1, 0, &s.fp, &s.rows, &s.rowbytes, NULL);
    UINT64 bytes = s.fp.Footprint.RowPitch * (UINT64)s.rows;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                              __uuidof(ID3D12Resource), (void **)&s.rb))) return;
    D3D12_RESOURCE_STATES was = g->state;
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
    dst.pResource = s.rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = s.fp;
    dst.PlacedFootprint.Offset = 0;
    src.pResource = g->r; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = sub;
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
    res_barrier(l, g, was);
    s.fmt = 61;                                   // written as R8 gray
    s.seq = D.seq++;
    s.addr = 0;
    s.res = NULL;
    snprintf(s.what, sizeof s.what, "%s", what);
    D.shots.push_back(s);
    hlog("own: dump stencil %s: footprint format %u, %ux%u, row pitch %u", what, (unsigned)s.fp.Footprint.Format, s.fp.Footprint.Width,
         s.fp.Footprint.Height, s.fp.Footprint.RowPitch);
}
// before a draw / dispatch: the target it draws into; when it changes, the previous one is done for now
static void dump_target(DList *l, GxResource *t, const char *what, GxResource *const *more) {
    if (D.state != 2 || t == D.cur) return;
    if (D.cur) {
        char w[64];
        snprintf(w, sizeof w, "%s-d%llu", what, (unsigned long long)G.draws);
        dump_shot(l, D.cur, w);
        for (int k = 0; k < 7; k++)
            if (D.cur_more[k]) { snprintf(w, sizeof w, "%s-d%llu-rt%d", what, (unsigned long long)G.draws, k + 1); dump_shot(l, D.cur_more[k], w); }
    }
    D.cur = t;
    for (int k = 0; k < 7; k++) D.cur_more[k] = more ? more[k] : NULL;
}

// GUARDIANS_NAN_RUNS=1 (dump frame): inf / NaN pixels of the R11G11B10 target after every run of draws with one pixel shader:
// which material makes them (GUARDIANS_EXP=9 looks after every draw: 33 MB each at 4K)
static int dump_nan_runs() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_NAN_RUNS", v, sizeof v) ? atoi(v) : 0; }
    return on;
}
static void dump_run(DList *l, uint64_t ps) {
    static GxResource *t;
    static uint64_t was;
    static size_t q0;
    static int n;
    if (!dump_nan_runs()) return;
    if (D.cur == t && was == ps) return;
    if (t && D.cur == t && t->g && res_format(t) == DXGI_FORMAT_R11G11B10_FLOAT && n < 250) {
        char w[64];
        snprintf(w, sizeof w, "run%03d-q%zu-%zu-%016llx", n++, q0, g_dq.size(), (unsigned long long)was);
        dump_shot(l, t, w, true);
    }
    t = D.cur;
    was = ps;
    q0 = g_dq.size();
}

// ---- PNG
static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
    uint8_t be[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    fwrite(be, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (n) fwrite(data, 1, n, f);
    uLong c = crc32(0, (const Bytef *)type, 4);
    if (n) c = crc32(c, data, n);
    uint8_t cb[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
    fwrite(cb, 1, 4, f);
}
static bool png_write(const wchar_t *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    std::vector<uint8_t> raw((size_t)(w * 4 + 1) * h);
    for (uint32_t y = 0; y < h; y++) { raw[(size_t)y * (w * 4 + 1)] = 0; memcpy(&raw[(size_t)y * (w * 4 + 1) + 1], rgba + (size_t)y * w * 4, (size_t)w * 4); }
    uLongf zn = compressBound((uLong)raw.size());
    std::vector<uint8_t> z(zn);
    if (compress2(z.data(), &zn, raw.data(), (uLong)raw.size(), 1) != Z_OK) return false;
    FILE *f = _wfopen(path, L"wb");
    if (!f) return false;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    fwrite(sig, 1, 8, f);
    uint8_t ih[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w, (uint8_t)(h >> 24), (uint8_t)(h >> 16),
                      (uint8_t)(h >> 8), (uint8_t)h, 8, 6, 0, 0, 0};
    png_chunk(f, "IHDR", ih, 13);
    png_chunk(f, "IDAT", z.data(), (uint32_t)zn);
    png_chunk(f, "IEND", NULL, 0);
    fclose(f);
    return true;
}
static float half_to_float(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023, bits;
    if (e == 0) { float v = m / 1024.0f / 16384.0f; return s ? -v : v; }
    if (e == 31) bits = (s << 31) | 0x7f800000 | (m << 13);
    else bits = (s << 31) | ((e - 15 + 127) << 23) | (m << 13);
    float f; memcpy(&f, &bits, 4); return f;
}
static float small_float(uint32_t v, int mbits) {          // R11G11B10's 11 / 10-bit floats (5-bit exponent, no sign)
    uint32_t e = v >> mbits, m = v & ((1u << mbits) - 1);
    if (e == 0) return m / (float)(1u << mbits) / 16384.0f;
    if (e == 31) return 65504.0f;
    return ldexpf(1.0f + m / (float)(1u << mbits), (int)e - 15);
}
static uint8_t tone(float x) { if (!(x > 0)) return 0; x = x / (1.0f + x); return (uint8_t)(powf(x, 1 / 2.2f) * 255.0f + 0.5f); }
// one texel row -> RGBA8; false if the format is not handled
static bool dump_convert(UINT fmt, const uint8_t *row, uint32_t w, uint8_t *out, float *gmin, float *gmax, std::vector<float> *gray) {
    for (uint32_t x = 0; x < w; x++) {
        uint8_t *o = out + x * 4;
        o[3] = 255;
        switch (fmt) {
        case 27: case 28: case 29: case 30: case 31: case 32: memcpy(o, row + x * 4, 4); o[3] = 255; break;
        case 87: case 90: case 91: o[0] = row[x * 4 + 2]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4]; break;
        case 88: case 92: case 93: o[0] = row[x * 4 + 2]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4]; break;
        case 23: case 24: case 25: { uint32_t v = *(const uint32_t *)(row + x * 4);
            o[0] = (uint8_t)((v & 1023) >> 2); o[1] = (uint8_t)(((v >> 10) & 1023) >> 2); o[2] = (uint8_t)(((v >> 20) & 1023) >> 2); break; }
        case 9: case 10: { const uint16_t *p = (const uint16_t *)(row + x * 8);
            o[0] = tone(half_to_float(p[0])); o[1] = tone(half_to_float(p[1])); o[2] = tone(half_to_float(p[2])); break; }
        case 11: case 12: case 13: case 14: { const uint16_t *p = (const uint16_t *)(row + x * 8);
            o[0] = (uint8_t)(p[0] >> 8); o[1] = (uint8_t)(p[1] >> 8); o[2] = (uint8_t)(p[2] >> 8); break; }
        case 1: case 2: { const float *p = (const float *)(row + x * 16); o[0] = tone(p[0]); o[1] = tone(p[1]); o[2] = tone(p[2]); break; }
        case 26: { uint32_t v = *(const uint32_t *)(row + x * 4);
            o[0] = tone(small_float(v & 0x7ff, 6)); o[1] = tone(small_float((v >> 11) & 0x7ff, 6)); o[2] = tone(small_float(v >> 22, 5)); break; }
        case 33: case 34: { const uint16_t *p = (const uint16_t *)(row + x * 4); o[0] = tone(half_to_float(p[0])); o[1] = tone(half_to_float(p[1])); o[2] = 0; break; }
        case 35: case 36: case 37: case 38: { const uint16_t *p = (const uint16_t *)(row + x * 4); o[0] = (uint8_t)(p[0] >> 8); o[1] = (uint8_t)(p[1] >> 8); o[2] = 0; break; }
        case 48: case 49: case 50: case 51: case 52: o[0] = row[x * 2]; o[1] = row[x * 2 + 1]; o[2] = 0; break;
        case 60: case 61: case 62: case 63: case 64: case 65: o[0] = o[1] = o[2] = row[x]; break;
        // single-channel depth / float formats: gray, normalized after the whole image is read
        case 19: case 20: case 21: case 22: case 39: case 40: case 41: case 42: case 43:
        case 53: case 54: case 55: case 56: case 57: case 58: case 59: case 44: case 45: case 46: {
            float v;
            if (fmt <= 22) v = *(const float *)(row + x * 8);
            else if (fmt <= 43) { if (fmt == 42 || fmt == 43) v = (float)*(const uint32_t *)(row + x * 4); else v = *(const float *)(row + x * 4); }
            else if (fmt >= 44 && fmt <= 46) v = (*(const uint32_t *)(row + x * 4) & 0xffffff) / 16777215.0f;
            else if (fmt == 54) v = half_to_float(*(const uint16_t *)(row + x * 2));
            else v = *(const uint16_t *)(row + x * 2) / 65535.0f;
            gray->push_back(v);
            if (v < *gmin) *gmin = v;
            if (v > *gmax) *gmax = v;
            break;
        }
        default: return false;
        }
    }
    return true;
}
// after the frame: wait for the GPU, write every shot
static const wchar_t *g_dump_dir_override;     // a marker screenshot's folder (gx_shot_request), else data\logs\dump
static void dump_write() {
    gfx_submit();
    gfx_wait(G.submitted);
    wchar_t dir[MAX_PATH + 32];
    if (g_dump_dir_override) swprintf(dir, sizeof dir / sizeof *dir, L"%ls", g_dump_dir_override);
    else swprintf(dir, sizeof dir / sizeof *dir, L"%lsdata\\logs\\dump", g_dir);
    CreateDirectoryW(dir, NULL);
    int written = 0;
    for (DumpShot &s : D.shots) {
        const bool files = !dump_nan_runs() || !strcmp(s.what, "presented") || strstr(s.what, "shot");
        uint32_t w = s.fp.Footprint.Width, h = s.fp.Footprint.Height;
        uint8_t *p = NULL;
        D3D12_RANGE rr = {0, (SIZE_T)(s.fp.Footprint.RowPitch * (UINT64)s.rows)};
        if (SUCCEEDED(s.rb->Map(0, &rr, (void **)&p)) && p) {
            std::vector<uint8_t> rgba((size_t)w * h * 4);
            std::vector<float> gray;
            float gmin = 3.4e38f, gmax = -3.4e38f;
            bool ok = true;
            UINT cf = s.fmt;
            if (cf >= 19 && cf <= 22 && s.fp.Footprint.Format == DXGI_FORMAT_R32_TYPELESS) cf = DXGI_FORMAT_R32_FLOAT;   // the depth plane
            for (uint32_t y = 0; y < h && ok && !s.quiet && files; y++) ok = dump_convert(cf, p + (size_t)y * s.fp.Footprint.RowPitch, w, &rgba[(size_t)y * w * 4], &gmin, &gmax, &gray);
            {   // inf / NaN pixels in float targets (they poison luminance averages and exposure)
                uint64_t bad = 0;
                uint32_t x0 = w, y0 = h, x1 = 0, y1 = 0;
                for (uint32_t y = 0; y < h; y++) {
                    const uint8_t *row = p + (size_t)y * s.fp.Footprint.RowPitch;
                    for (uint32_t x = 0; x < w; x++) {
                        bool b = false;
                        if (cf == 26) {
                            uint32_t v = *(const uint32_t *)(row + x * 4);
                            b = ((v >> 6) & 31) == 31 || ((v >> 17) & 31) == 31 || ((v >> 27) & 31) == 31;
                        } else if (cf == 10) {
                            const uint16_t *hp = (const uint16_t *)(row + x * 8);
                            for (int k = 0; k < 4; k++) b |= ((hp[k] >> 10) & 31) == 31;
                        } else if (cf == 2) {
                            const uint32_t *fp32 = (const uint32_t *)(row + x * 16);
                            for (int k = 0; k < 4; k++) b |= ((fp32[k] >> 23) & 255) == 255;
                        } else break;
                        if (b && bad < 12) {          // the first ones: where and what
                            const uint32_t *v = (const uint32_t *)(row + (size_t)x * (cf == 26 ? 4 : cf == 10 ? 8 : 16));
                            hlog("own: dump %03u %s: inf / NaN at (%u,%u): %08x %08x", s.seq, s.what, x, y, v[0], cf == 26 ? 0u : v[1]);
                        }
                        if (b) { bad++; if (x < x0) x0 = x; if (y < y0) y0 = y; if (x > x1) x1 = x; if (y > y1) y1 = y; }
                    }
                }
                if (bad || s.quiet) hlog("own: dump %03u %s (format %u, %p at %llx): %llu pixels inf / NaN, in x %u-%u y %u-%u", s.seq, s.what, cf, s.res,
                                         (unsigned long long)s.addr, (unsigned long long)bad, x0, x1, y0, y1);
            }
            if (s.quiet && cf == DXGI_FORMAT_R16_FLOAT) {   // the largest finite value, how many over 100, how many inf / NaN
                float best = 0; uint32_t bx = 0, by = 0; uint64_t over = 0, bad16 = 0;
                for (uint32_t y = 0; y < h; y++) {
                    const uint16_t *row = (const uint16_t *)(p + (size_t)y * s.fp.Footprint.RowPitch);
                    for (uint32_t x = 0; x < w; x++) {
                        uint16_t v = row[x];
                        if (((v >> 10) & 31) == 31) { bad16++; continue; }
                        uint32_t e = (v >> 10) & 31, m = v & 1023;
                        float f = e ? ldexpf(1.0f + m / 1024.0f, (int)e - 15) : ldexpf((float)m, -24);
                        if (v & 0x8000) f = -f;
                        if (f > 100) over++;
                        if (f > best) { best = f; bx = x; by = y; }
                    }
                }
                hlog("own: dump %03u %s R16F largest %g at (%u,%u) of %ux%u; %llu over 100, %llu inf / NaN", s.seq, s.what, best, bx, by, w, h,
                     (unsigned long long)over, (unsigned long long)bad16);
            }
            if (s.quiet && cf == 26) {               // the brightest pixel (finite), and how many are over 100
                auto f11 = [](uint32_t m, uint32_t e, int mb) -> float {
                    if (!e) return ldexpf((float)m, -14 - mb);
                    return ldexpf(1.0f + (float)m / (float)(1u << mb), (int)e - 15);
                };
                float best = 0; uint32_t bx = 0, by = 0; uint64_t over = 0;
                for (uint32_t y = 0; y < h; y++) {
                    const uint32_t *row = (const uint32_t *)(p + (size_t)y * s.fp.Footprint.RowPitch);
                    for (uint32_t x = 0; x < w; x++) {
                        uint32_t v = row[x];
                        if (((v >> 6) & 31) == 31 || ((v >> 17) & 31) == 31 || ((v >> 27) & 31) == 31) continue;
                        float r = f11(v & 63, (v >> 6) & 31, 6), g = f11((v >> 11) & 63, (v >> 17) & 31, 6), b = f11((v >> 22) & 31, (v >> 27) & 31, 5);
                        float m = r > g ? (r > b ? r : b) : (g > b ? g : b);
                        if (m > 100) over++;
                        if (m > best) { best = m; bx = x; by = y; }
                    }
                }
                hlog("own: dump %03u %s brightest %g at (%u,%u) of %ux%u; %llu pixels over 100", s.seq, s.what, best, bx, by, w, h, (unsigned long long)over);
            }
            if (s.quiet && cf == 26) {               // GUARDIANS_PROBE=fx,fy (fractions of the target): that pixel's value
                static float pfx = -1, pfy = -1;
                if (pfx < 0) {
                    char v[48] = {};
                    pfx = pfy = 2;
                    if (env_get("GUARDIANS_PROBE", v, sizeof v) && v[0]) sscanf(v, "%f,%f", &pfx, &pfy);
                }
                if (pfx <= 1 && pfy <= 1) {
                    uint32_t px = (uint32_t)(pfx * w), py = (uint32_t)(pfy * h);
                    if (px >= w) px = w - 1;
                    if (py >= h) py = h - 1;
                    uint32_t v = *(const uint32_t *)(p + (size_t)py * s.fp.Footprint.RowPitch + px * 4);
                    auto f11 = [](uint32_t m, uint32_t e, int mb) -> float {
                        if (!e) return ldexpf((float)m, -14 - mb);
                        return ldexpf(1.0f + (float)m / (float)(1u << mb), (int)e - 15);
                    };
                    float r = f11(v & 63, (v >> 6) & 31, 6), g = f11((v >> 11) & 63, (v >> 17) & 31, 6), bl = f11((v >> 22) & 31, (v >> 27) & 31, 5);
                    hlog("own: dump %03u %s probe (%u,%u): %g %g %g", s.seq, s.what, px, py, r, g, bl);
                }
            }
            if (s.quiet && cf >= 27 && cf <= 30) {    // (GUARDIANS_PROBE_RGBA8=1) an RGBA8 target's probed pixel, and a 9x3 block around it
                float pfx = 2, pfy = 2;
                char v[48] = {};
                if (env_get("GUARDIANS_PROBE", v, sizeof v) && v[0]) sscanf(v, "%f,%f", &pfx, &pfy);
                if (pfx <= 1 && pfy <= 1) {
                    uint32_t px = (uint32_t)(pfx * w), py = (uint32_t)(pfy * h);
                    if (px >= w - 4) px = w - 5;
                    if (px < 4) px = 4;
                    if (py >= h - 1) py = h - 2;
                    if (py < 1) py = 1;
                    char line[400];
                    int m = snprintf(line, sizeof line, "own: dump %03u %s probe (%u,%u) RGBA8:", s.seq, s.what, px, py);
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -4; dx <= 4; dx++)
                            m += snprintf(line + m, sizeof line - m, " %08x", *(const uint32_t *)(p + (size_t)(py + dy) * s.fp.Footprint.RowPitch + (px + dx) * 4));
                    hlog("%s", line);
                }
            }
            if (s.quiet) {
                D3D12_RANGE none = {0, 0};
                s.rb->Unmap(0, &none);
                s.rb->Release();
                continue;
            }
            if (ok && gray.size() == (size_t)w * h) {
                wchar_t rpath[MAX_PATH + 160];
                swprintf(rpath, sizeof rpath / sizeof *rpath, L"%ls\\%03u-%hs-f%u-%ux%u.f32", dir, s.seq, s.what, s.fmt, w, h);
                FILE *rf = _wfopen(rpath, L"wb");
                if (rf) { fwrite(gray.data(), sizeof(float), gray.size(), rf); fclose(rf); }
            }
            if (ok && !gray.empty()) {
                float span = gmax > gmin ? gmax - gmin : 1.0f;
                for (size_t i = 0; i < gray.size() && i < (size_t)w * h; i++) {
                    uint8_t v = (uint8_t)((gray[i] - gmin) / span * 255.0f);
                    rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = v; rgba[i * 4 + 3] = 255;
                }
            }
            wchar_t path[MAX_PATH + 160];
            swprintf(path, sizeof path / sizeof *path, L"%ls\\%03u-%hs-f%u-%ux%u.png", dir, s.seq, s.what, s.fmt, w, h);
            if (!files) {}
            else if (ok && png_write(path, rgba.data(), w, h)) written++;
            else hlog("own: dump %03u (%s, format %u, %ux%u) not written%s", s.seq, s.what, s.fmt, w, h, ok ? "" : " (format)");
            if (!gray.empty()) hlog("own: dump %03u %s: values %g .. %g", s.seq, s.what, gmin, gmax);
            D3D12_RANGE none = {0, 0};
            s.rb->Unmap(0, &none);
        }
        s.rb->Release();
    }
    hlog("own: frame dump: %d of %zu targets written to %ls", written, D.shots.size(), g_dump_dir_override ? L"the marker folder" : L"data\\logs\\dump");
    dump_draws_log();
    dump_so_log();
    D.shots.clear();
}
// GUARDIANS_SHOTS=<seconds>,<seconds>,...: only the presented picture at each of those times (a light way to see
// where a long scripted run got to), written as 5NN-shot-<seconds>s-*.png next to the frame dumps
static std::vector<double> g_shot_at;
static size_t g_shot_next;
// gx_shot_request (the host's F8 marker, any thread): the next presented picture as <dir>\000-<name>-*.png
static wchar_t g_req_dir[MAX_PATH];
static char g_req_name[96];
static volatile LONG g_req;                       // 1 = the strings are set and a shot is wanted
void gx_shot_request(const wchar_t *dir, const char *name) {
    static volatile LONG busy;
    if (InterlockedCompareExchange(&g_req, 0, 0) || InterlockedExchange(&busy, 1)) return;   // one at a time
    swprintf(g_req_dir, MAX_PATH, L"%ls", dir);
    snprintf(g_req_name, sizeof g_req_name, "%s", name);
    InterlockedExchange(&g_req, 1);
    InterlockedExchange(&busy, 0);
}
static void shots_present(DList *l, GxResource *presented) {
    static bool init;
    if (!init) {
        init = true;
        char v[512] = {};
        if (env_get("GUARDIANS_SHOTS", v, sizeof v))
            for (char *t = strtok(v, ","); t; t = strtok(NULL, ",")) g_shot_at.push_back(atof(t));
        if (!g_shot_at.empty()) hlog("own: %zu screenshots armed", g_shot_at.size());
    }
    if (InterlockedCompareExchange(&g_req, 0, 0) && D.state != 2) {
        int was = D.state;
        uint32_t seq = D.seq;
        D.state = 2;
        D.seq = 0;
        dump_shot(l, presented, g_req_name);
        g_dump_dir_override = g_req_dir;
        dump_write();
        g_dump_dir_override = NULL;
        D.state = was;
        D.seq = seq;
        hlog("own: marker screenshot %s", g_req_name);
        InterlockedExchange(&g_req, 0);
    }
    if (g_shot_next >= g_shot_at.size() || D.state == 2 || now_s() < g_shot_at[g_shot_next]) return;
    int was = D.state;
    uint32_t seq = D.seq;
    D.state = 2;
    D.seq = 500 + (uint32_t)g_shot_next;
    char w[32];
    snprintf(w, sizeof w, "shot-%.0fs", g_shot_at[g_shot_next]);
    dump_shot(l, presented, w);
    dump_write();
    D.state = was;
    D.seq = seq;
    g_shot_next++;
}
// GUARDIANS_NAN_RUNS=1: the dump waits (looking 5 times a second from its time on) until the middle of the picture has a hole: 5000
// pixels of exactly 0, what invalid pixels leave after the bloom. =2: it only counts them, no dump
static bool dump_hole(DList *l, GxResource *presented) {
    static double next;
    if (now_s() < next) return false;
    next = now_s() + 0.2;
    D.state = 2;
    dump_shot(l, presented, "hole");
    D.state = 1;
    if (D.shots.empty()) return false;
    gfx_submit();
    gfx_wait(G.submitted);
    DumpShot s = D.shots.back();
    D.shots.clear();
    uint32_t zero = 0;
    uint8_t *p = NULL;
    if (SUCCEEDED(s.rb->Map(0, NULL, (void **)&p)) && p) {
        const uint32_t w = s.fp.Footprint.Width, h = s.fp.Footprint.Height;
        for (uint32_t y = h / 3; y < h * 2 / 3; y++) {
            const uint32_t *row = (const uint32_t *)(p + (size_t)y * s.fp.Footprint.RowPitch);
            for (uint32_t x = w / 4; x < w * 3 / 4; x++) zero += !(row[x] & 0x3fffffff);
        }
        D3D12_RANGE none = {0, 0};
        s.rb->Unmap(0, &none);
    }
    s.rb->Release();
    static int looks, holes;
    looks++;
    if (zero >= 5000) holes++;
    if (zero || looks % 25 == 0) hlog("own: hole: %u black pixels in the middle (%d of %d looks had a hole)", zero, holes, looks);
    return zero >= 5000 && dump_nan_runs() == 1;
}
// at present (G.lock held): arm -> capture the next frame -> write
static void dump_present(DList *l, GxResource *presented) {
    shots_present(l, presented);
    if (dump_nan_runs()) l = gfx_list();          // (a screenshot has submitted the one this began with)
    if (InterlockedExchange(&g_luma_dump_req, 0) && D.state == 0) {
        D.at = 0;
        D.state = 1;
        hlog("own: frame dump armed by a flash (GUARDIANS_LUMA_DUMP)");
    }
    if (g_dump_arm_frame && g_dump_arm_frame != ~0ull && D.state == 0 && G.frames >= g_dump_arm_frame) { D.state = 1; D.at = 0; g_dump_arm_frame = ~0ull; }
    if (D.state == 1 && now_s() >= D.at && dump_nan_runs() && !dump_hole(l, presented)) return;
    if (D.state == 1 && now_s() >= D.at) { D.state = 2; D.cur = NULL; D.seq = 0; hlog("own: frame dump: capturing frame %llu", (unsigned long long)G.frames); return; }
    if (D.state != 2) return;
    if (D.cur) dump_shot(l, D.cur, "last");
    dump_shot(l, presented, "presented");
    D.state = 3;
    dump_write();
    if (--D.frames_left > 0) { D.state = 2; D.cur = NULL; hlog("own: frame dump: capturing frame %llu", (unsigned long long)G.frames); }
}
