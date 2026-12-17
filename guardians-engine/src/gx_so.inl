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
// the first draw after SOSetTargets. The buffers written count as written by the GPU (their bytes are the GPU's from
// then on, as with UAVs), so the draws that read them take the GPU's copy.

static ID3D12Resource *g_so_cnt;                  // the write positions, 16 bytes each
static D3D12_RESOURCE_STATES g_so_cnt_state = D3D12_RESOURCE_STATE_COPY_DEST;
static const uint32_t SO_CNT_SLOTS = 4096;
static std::unordered_map<const GxResource *, uint32_t> g_so_slot;   // buffer -> its write position's slot
static uint64_t g_so_draws;

static uint32_t so_slot(const GxResource *r) {
    auto it = g_so_slot.find(r);
    if (it != g_so_slot.end()) return it->second;
    uint32_t k = (uint32_t)(g_so_slot.size() % SO_CNT_SLOTS);
    g_so_slot[r] = k;
    return k;
}
// before a draw: true when its geometry shader streams out and buffers are bound (they and their positions are set
// on the list); so_unbind after the draw
static bool so_bind(DList *l, RState *rs) {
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
    for (int i = 0; i < 4; i++) {
        GxResource *r = rs->so[i];
        if (!r || r->dim != 1) continue;
        GpuRes *g = res_gpu(r);
        if (!g || !g->r) continue;
        res_upload(l, r);                          // (what the CPU put there before: the parts not written stay)
        res_barrier(l, g, D3D12_RESOURCE_STATE_STREAM_OUT);
        v[i].BufferLocation = g->r->GetGPUVirtualAddress();
        v[i].SizeInBytes = r->bd.ByteWidth;
        v[i].BufferFilledSizeLocation = g_so_cnt->GetGPUVirtualAddress() + so_slot(r) * 16ull;
        if (!g->gpu_written) note_first_gpu_write(r, "stream output");
        g->gpu_written = true;
        g->dirty = false;
        alias_wrote(r);
    }
    l->SOSetTargets(0, 4, v);
    g_so_draws++;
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
