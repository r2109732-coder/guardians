// gx_so.inl - stream output (included by gx_render.inl, before rd_draw).
//
// Halo 5 skins some meshes ahead of drawing them (mission 1's ending cutscene, 2026-12-16): a vertex shader skins each
// vertex of a point list, a pass-through geometry shader made with CreateGeometryShaderWithStreamOutput writes the
// result into the buffers SOSetTargets bound, and later draws read those buffers as vertices. Before this the engine
// refused those geometry shaders, the skinning draws failed (a vertex shader with no position output and no pixel
// shader), the buffers kept whatever they held, and the cutscene's characters were drawn from it: polygons across the
// screen.
//
// D3D11 keeps each buffer's write position itself (SOSetTargets' offsets; 0xffffffff carries on where the last output
// stopped). D3D12 reads and writes it at a GPU address: 16 bytes a buffer in g_so_cnt, set from the offsets given at
// the first draw after SOSetTargets. The game's targets are its per-frame vertex rings (1 MiB), whose other parts the
// CPU fills every frame: the ranges stream output wrote are noted (GpuRes so_rng, for that frame and the next) and the
// CPU page sync copies around them; the buffer is not marked GPU-written as a whole (that slowed the CPU sync of its
// other parts to one look in 4 frames).

static ID3D12Resource *g_so_cnt;                  // the write positions, 16 bytes each
static D3D12_RESOURCE_STATES g_so_cnt_state = D3D12_RESOURCE_STATE_COPY_DEST;
static const uint32_t SO_CNT_SLOTS = 4096;
static std::unordered_map<const GxResource *, uint32_t> g_so_slot;   // buffer -> its write position's slot
static uint64_t g_so_draws;
static std::unordered_map<const GxResource *, uint64_t> g_so_end;   // where each buffer's last output stopped (CPU's estimate)

static uint32_t so_slot(const GxResource *r) {
    auto it = g_so_slot.find(r);
    if (it != g_so_slot.end()) return it->second;
    uint32_t k = (uint32_t)(g_so_slot.size() % SO_CNT_SLOTS);
    g_so_slot[r] = k;
    return k;
}
// GUARDIANS_SO_LOG=1 (diagnostic): for the first 4000 events after stream output starts, each stream-output draw
// (frame, buffer, offset, vertices) and each draw that reads such a buffer (as vertices or through a view)
static int g_so_log = -1;
static int g_so_log_n;
static bool so_log_on() {
    if (g_so_log < 0) { char v[8] = {}; g_so_log = env_get("GUARDIANS_SO_LOG", v, sizeof v) && v[0] == '1'; }
    return g_so_log && !g_so_slot.empty() && g_so_log_n < 4000;
}
static void so_log_reads(const RState *rs, int k, UINT a, UINT b, UINT cc, INT d, UINT e) {
    if (!so_log_on()) return;
    const char *stn[6] = {"VS", "HS", "DS", "GS", "PS", "CS"};
    for (UINT i = 0; i < 16; i++) {
        const GxResource *r = rs->vb[i];
        if (!r || !g_so_slot.count(r)) continue;
        g_so_log_n++;
        hlog("own: so-read f%llu vb%u %p off %u stride %u | kind %d a %u b %u c %u d %d e %u | VS %016llx PS %016llx", (unsigned long long)G.frames, i,
             (const void *)r, rs->vb_off[i], rs->vb_stride[i], k, a, b, cc, d, e, rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull,
             rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
    }
    for (int s = 0; s < 5; s++) {
        if (!rs->st[s].shader) continue;
        UINT n = rs->st[s].shader->srv_used < N_SRV ? rs->st[s].shader->srv_used : N_SRV;
        for (UINT i = 0; i < n; i++) {
            const GxView *v = rs->st[s].srv[i];
            if (!v || !v->res || !g_so_slot.count(v->res)) continue;
            const D3D11_SHADER_RESOURCE_VIEW_DESC *sd = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
            g_so_log_n++;
            hlog("own: so-read f%llu %s t%u %p view fmt %u first %u count %u | kind %d a %u b %u c %u d %d e %u | VS %016llx PS %016llx",
                 (unsigned long long)G.frames, stn[s], i, (const void *)v->res, (unsigned)sd->Format, sd->Buffer.FirstElement, sd->Buffer.NumElements,
                 k, a, b, cc, d, e, rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull,
                 rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
        }
    }
}
// before a draw: true when its geometry shader streams out and buffers are bound (they and their positions are set
// on the list); so_unbind after the draw
static bool so_bind(DList *l, RState *rs, int kind, UINT a, UINT b) {
    GxShader *gs = rs->st[ST_GS].shader;
    if (!gs || !gs->so_hash) return false;
    bool any = false;
    for (int i = 0; i < 4; i++) any |= rs->so[i] && rs->so[i]->dim == 1;
    if (!any) return false;
    if (!g_so_cnt) {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = SO_CNT_SLOTS * 16ull; bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource),
                                                  (void **)&g_so_cnt))) {
            g_so_cnt = NULL;
            static bool said;
            if (!said) { said = true; hlog("own: stream output: the write-position buffer could not be made"); }
            return false;
        }
        g_so_cnt_state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    rs->so_new_was = rs->so_new;
    if (rs->so_new) {                              // the offsets SOSetTargets gave: into the positions
        raw_barrier(l, g_so_cnt, g_so_cnt_state, D3D12_RESOURCE_STATE_COPY_DEST);
        for (int i = 0; i < 4; i++) {
            if (!(rs->so_new >> i & 1) || !rs->so[i]) continue;
            uint64_t o = ring_alloc(16, 16);
            memset(G.ring_cpu + o, 0, 16);
            *(uint32_t *)(G.ring_cpu + o) = rs->so_off[i];
            l->CopyBufferRegion(g_so_cnt, so_slot(rs->so[i]) * 16ull, G.ring, o, 16);
        }
        rs->so_new = 0;
    }
    raw_barrier(l, g_so_cnt, g_so_cnt_state, D3D12_RESOURCE_STATE_STREAM_OUT);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW v[4] = {};
    // how many vertices it streams out (a point list through a pass-through: one each); unknown (indirect): to the end
    uint64_t verts = kind == DK_DRAW || kind == DK_INDEXED ? a : kind == DK_INSTANCED || kind == DK_INDEXED_INSTANCED ? (uint64_t)a * b : ~0ull;
    for (int i = 0; i < 4; i++) {
        GxResource *r = rs->so[i];
        if (!r || r->dim != 1) continue;
        GpuRes *g = res_gpu(r);
        if (!g || !g->r) continue;
        res_upload(l, r);                          // (the first time: the CPU's bytes and the page hashes the sync compares)
        res_barrier(l, g, D3D12_RESOURCE_STATE_STREAM_OUT);
        v[i].BufferLocation = g->r->GetGPUVirtualAddress();
        v[i].SizeInBytes = r->bd.ByteWidth;
        v[i].BufferFilledSizeLocation = g_so_cnt->GetGPUVirtualAddress() + so_slot(r) * 16ull;
        // the range it writes: from the offset given (or where the last output stopped), its vertices times the stride
        uint64_t stride = 0;
        for (const D3D12_SO_DECLARATION_ENTRY &e : gs->so_decl) if (e.OutputSlot == i) { stride = gs->so_strides[i]; break; }
        uint64_t from = (rs->so_new_was >> i & 1) ? rs->so_off[i] : g_so_end[r];
        uint64_t to = verts == ~0ull || !stride ? r->bd.ByteWidth : from + verts * stride;
        if (to > r->bd.ByteWidth) to = r->bd.ByteWidth;
        g_so_end[r] = to;
        if (g->so_frame + 1 < G.frames) g->so_rng.clear();
        g->so_frame = G.frames;
        if (from < to) g->so_rng.push_back({from, to});
        if (g->so_rng.size() > 64) g->so_rng.erase(g->so_rng.begin());
    }
    l->SOSetTargets(0, 4, v);
    g_so_draws++;
    if (so_log_on()) {
        g_so_log_n++;
        hlog("own: so-write f%llu %p off %d (new %u) stride %u | VS %016llx GS %016llx", (unsigned long long)G.frames, (void *)rs->so[0], (int)rs->so_off[0],
             rs->so_new_was & 1u, gs->so_strides[0], rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull, (unsigned long long)gs->hash);
    }
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 6)
        hlog("own: stream output draw %llu: VS %016llx GS %016llx into %p (%u B, offset %d)%s", (unsigned long long)g_so_draws,
             rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull, (unsigned long long)gs->hash, (void *)rs->so[0],
             rs->so[0] ? rs->so[0]->bd.ByteWidth : 0u, (int)rs->so_off[0], rs->so[1] ? " and more" : "");
    return true;
}
static void so_unbind(DList *l) {
    D3D12_STREAM_OUTPUT_BUFFER_VIEW v[4] = {};
    l->SOSetTargets(0, 4, v);
}
// the pipeline's stream-output layout (gfx_desc)
static void so_desc(const GxShader *gs, D3D12_STREAM_OUTPUT_DESC &so) {
    so = {};
    if (!gs || !gs->so_hash) return;
    so.pSODeclaration = gs->so_decl.data();
    so.NumEntries = (UINT)gs->so_decl.size();
    UINT slots = 0;                                // strides up to the last buffer an entry writes
    for (const D3D12_SO_DECLARATION_ENTRY &e : gs->so_decl) if (e.OutputSlot + 1u > slots) slots = e.OutputSlot + 1u;
    if (slots > gs->so_nstrides) slots = gs->so_nstrides;
    so.pBufferStrides = gs->so_strides;
    so.NumStrides = slots;
    so.RasterizedStream = gs->so_rast;
}
