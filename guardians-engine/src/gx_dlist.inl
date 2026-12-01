// gx_dlist.inl - the engine's command lists, recorded on the game's render thread and played into D3D12 by a worker.
// DList has the methods of ID3D12GraphicsCommandList the renderer uses (same names and arguments: the call sites are
// those of a D3D12 list) and records each call with copies of its arguments into a stream. gfx_submit hands the stream
// to the worker thread (gx_dlist_worker.inl), which plays it into a real command list, executes it, signals the fence
// and presents. The D3D12 runtime's and the driver's work per call - about a third of the render thread's time at 4K -
// runs beside the game instead of inside it. Calls that read CPU descriptors when they are played (render targets,
// clears) are safe because descriptor slots are freed only once the GPU is past every list that could use them
// (desc_free) and a view whose resource changed gets a new slot (view_cpu).
// Included by gx_render.inl before the renderer state.
enum DOp : uint16_t {
    DO_BARRIER = 1, DO_COPYBUF, DO_COPYTEX, DO_COPYRES, DO_ENDQ, DO_BEGINQ, DO_RESOLVEQ, DO_GFXTABLE, DO_CSTABLE, DO_GFXRS, DO_CSRS,
    DO_PSO, DO_DISPATCH, DO_EXECIND, DO_MARKER, DO_SOTARGETS, DO_VBS, DO_IB, DO_TOPO, DO_DRAW, DO_DRAWIDX, DO_CLEARRTV, DO_CLEARDSV,
    DO_CLEARUAVU, DO_CS32, DO_VIEWPORTS, DO_SCISSORS, DO_STENCIL, DO_BLEND, DO_OMRT, DO_HEAPS, DO_BBCOPY, DO_BBCLEAR,
    DO_MKCBV, DO_MKSRV, DO_MKUAV, DO_COPYDESC, DO_MEMCPY, DO_PRED,
};
struct DList {
    std::vector<uint8_t> b;
    size_t n = 0;
    void clear() { n = 0; }
    // room for one call: {op, payload bytes} then the payload (8-byte aligned)
    uint8_t *put(DOp op, size_t bytes) {
        size_t need = 8 + ((bytes + 7) & ~(size_t)7);
        if (n + need > b.size()) b.resize((n + need) * 2 > (1u << 16) ? (n + need) * 2 : (1u << 16));
        uint8_t *p = b.data() + n;
        *(uint16_t *)p = op;
        *(uint32_t *)(p + 4) = (uint32_t)bytes;
        n += need;
        return p + 8;
    }
    template <class T> T *put(DOp op) { return (T *)put(op, sizeof(T)); }
    // ---- the D3D12 calls
    void ResourceBarrier(UINT k, const D3D12_RESOURCE_BARRIER *bs) {
        for (UINT i = 0; i < k; i++) (bs[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV ? g_nbar_uav : g_nbar_tr)++;
        uint8_t *p = put(DO_BARRIER, 8 + sizeof(D3D12_RESOURCE_BARRIER) * k);
        *(UINT *)p = k;
        memcpy(p + 8, bs, sizeof(D3D12_RESOURCE_BARRIER) * k);
    }
    struct CopyBuf { ID3D12Resource *d; UINT64 doff; ID3D12Resource *s; UINT64 soff, n; };
    void CopyBufferRegion(ID3D12Resource *d, UINT64 doff, ID3D12Resource *s, UINT64 soff, UINT64 bytes) { g_ncopies++; *put<CopyBuf>(DO_COPYBUF) = {d, doff, s, soff, bytes}; }
    struct CopyTex { D3D12_TEXTURE_COPY_LOCATION d, s; UINT x, y, z; bool has_box; D3D12_BOX box; };
    void CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *s, const D3D12_BOX *box) {
        g_ncopies++;
        CopyTex *c = put<CopyTex>(DO_COPYTEX);
        c->d = *d; c->s = *s; c->x = x; c->y = y; c->z = z; c->has_box = box != NULL;
        if (box) c->box = *box;
    }
    struct CopyRes { ID3D12Resource *d, *s; };
    void CopyResource(ID3D12Resource *d, ID3D12Resource *s) { g_ncopies++; *put<CopyRes>(DO_COPYRES) = {d, s}; }
    struct Query { ID3D12QueryHeap *h; D3D12_QUERY_TYPE t; UINT i; };
    void EndQuery(ID3D12QueryHeap *h, D3D12_QUERY_TYPE t, UINT i) { *put<Query>(DO_ENDQ) = {h, t, i}; }
    void BeginQuery(ID3D12QueryHeap *h, D3D12_QUERY_TYPE t, UINT i) { *put<Query>(DO_BEGINQ) = {h, t, i}; }
    struct Resolve { ID3D12QueryHeap *h; D3D12_QUERY_TYPE t; UINT start, k; ID3D12Resource *d; UINT64 off; };
    void ResolveQueryData(ID3D12QueryHeap *h, D3D12_QUERY_TYPE t, UINT start, UINT k, ID3D12Resource *d, UINT64 off) {
        *put<Resolve>(DO_RESOLVEQ) = {h, t, start, k, d, off};
    }
    struct Pred { ID3D12Resource *b; UINT64 off; D3D12_PREDICATION_OP op; };
    void SetPredication(ID3D12Resource *b, UINT64 off, D3D12_PREDICATION_OP op) { *put<Pred>(DO_PRED) = {b, off, op}; }
    struct Table { UINT i; D3D12_GPU_DESCRIPTOR_HANDLE h; };
    void SetGraphicsRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { *put<Table>(DO_GFXTABLE) = {i, h}; }
    void SetComputeRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { *put<Table>(DO_CSTABLE) = {i, h}; }
    void SetGraphicsRootSignature(ID3D12RootSignature *r) { *put<ID3D12RootSignature *>(DO_GFXRS) = r; }
    void SetComputeRootSignature(ID3D12RootSignature *r) { *put<ID3D12RootSignature *>(DO_CSRS) = r; }
    void SetPipelineState(ID3D12PipelineState *s) { *put<ID3D12PipelineState *>(DO_PSO) = s; }
    struct Disp { UINT x, y, z; };
    void Dispatch(UINT x, UINT y, UINT z) { *put<Disp>(DO_DISPATCH) = {x, y, z}; }
    struct ExecInd { ID3D12CommandSignature *sig; UINT max; ID3D12Resource *a; UINT64 aoff; ID3D12Resource *c; UINT64 coff; };
    void ExecuteIndirect(ID3D12CommandSignature *sig, UINT max, ID3D12Resource *a, UINT64 aoff, ID3D12Resource *c, UINT64 coff) {
        *put<ExecInd>(DO_EXECIND) = {sig, max, a, aoff, c, coff};
    }
    void SetMarker(UINT meta, const void *data, UINT size) {
        uint8_t *p = put(DO_MARKER, 8 + size);
        *(UINT *)p = meta; *(UINT *)(p + 4) = size;
        if (size) memcpy(p + 8, data, size);
    }
    void SOSetTargets(UINT start, UINT k, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *v) {
        uint8_t *p = put(DO_SOTARGETS, 8 + sizeof(*v) * k);
        *(UINT *)p = start; *(UINT *)(p + 4) = v ? k : ~0u;
        if (v && k) memcpy(p + 8, v, sizeof(*v) * k);
    }
    void IASetVertexBuffers(UINT start, UINT k, const D3D12_VERTEX_BUFFER_VIEW *v) {
        uint8_t *p = put(DO_VBS, 8 + sizeof(*v) * k);
        *(UINT *)p = start; *(UINT *)(p + 4) = k;
        if (k) memcpy(p + 8, v, sizeof(*v) * k);
    }
    void IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *v) { *put<D3D12_INDEX_BUFFER_VIEW>(DO_IB) = *v; }
    void IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY t) { *put<D3D12_PRIMITIVE_TOPOLOGY>(DO_TOPO) = t; }
    struct Draw { UINT a, b, c; INT d; UINT e; };
    void DrawInstanced(UINT a, UINT b, UINT c, UINT d) { *put<Draw>(DO_DRAW) = {a, b, c, (INT)d, 0}; }
    void DrawIndexedInstanced(UINT a, UINT b, UINT c, INT d, UINT e) { *put<Draw>(DO_DRAWIDX) = {a, b, c, d, e}; }
    struct ClearRtv { D3D12_CPU_DESCRIPTOR_HANDLE h; FLOAT c[4]; UINT k; };
    void ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT k, const D3D12_RECT *r) {
        uint8_t *p = put(DO_CLEARRTV, sizeof(ClearRtv) + sizeof(D3D12_RECT) * k);
        ClearRtv *x = (ClearRtv *)p;
        x->h = h; memcpy(x->c, c, 16); x->k = k;
        if (k) memcpy(p + sizeof(ClearRtv), r, sizeof(D3D12_RECT) * k);
    }
    struct ClearDsv { D3D12_CPU_DESCRIPTOR_HANDLE h; D3D12_CLEAR_FLAGS f; FLOAT d; UINT8 s; UINT k; };
    void ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 s, UINT k, const D3D12_RECT *r) {
        uint8_t *p = put(DO_CLEARDSV, sizeof(ClearDsv) + sizeof(D3D12_RECT) * k);
        *(ClearDsv *)p = {h, f, d, s, k};
        if (k) memcpy(p + sizeof(ClearDsv), r, sizeof(D3D12_RECT) * k);
    }
    struct ClearUav { D3D12_GPU_DESCRIPTOR_HANDLE g; D3D12_CPU_DESCRIPTOR_HANDLE c; ID3D12Resource *r; UINT v[4]; UINT k; };
    void ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource *r, const UINT v[4], UINT k,
                                      const D3D12_RECT *rects) {
        uint8_t *p = put(DO_CLEARUAVU, sizeof(ClearUav) + sizeof(D3D12_RECT) * k);
        ClearUav *x = (ClearUav *)p;
        x->g = g; x->c = c; x->r = r; memcpy(x->v, v, 16); x->k = k;
        if (k) memcpy(p + sizeof(ClearUav), rects, sizeof(D3D12_RECT) * k);
    }
    void SetComputeRoot32BitConstants(UINT i, UINT k, const void *data, UINT off) {
        uint8_t *p = put(DO_CS32, 12 + 4 * k);
        *(UINT *)p = i; *(UINT *)(p + 4) = k; *(UINT *)(p + 8) = off;
        memcpy(p + 12, data, 4 * k);
    }
    void RSSetViewports(UINT k, const D3D12_VIEWPORT *v) {
        uint8_t *p = put(DO_VIEWPORTS, 8 + sizeof(*v) * k);
        *(UINT *)p = k;
        memcpy(p + 8, v, sizeof(*v) * k);
    }
    void RSSetScissorRects(UINT k, const D3D12_RECT *r) {
        uint8_t *p = put(DO_SCISSORS, 8 + sizeof(*r) * k);
        *(UINT *)p = k;
        memcpy(p + 8, r, sizeof(*r) * k);
    }
    void OMSetStencilRef(UINT r) { *put<UINT>(DO_STENCIL) = r; }
    void OMSetBlendFactor(const FLOAT f[4]) { memcpy(put(DO_BLEND, 16), f, 16); }
    struct OmRt { UINT k; BOOL single; bool has_ds; D3D12_CPU_DESCRIPTOR_HANDLE ds, rt[8]; };
    void OMSetRenderTargets(UINT k, const D3D12_CPU_DESCRIPTOR_HANDLE *rt, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *ds) {
        OmRt *x = put<OmRt>(DO_OMRT);
        x->k = k > 8 ? 8 : k; x->single = single; x->has_ds = ds != NULL;
        if (ds) x->ds = *ds;
        if (rt) memcpy(x->rt, rt, sizeof(*rt) * (single ? 1 : x->k));
    }
    void SetDescriptorHeaps(UINT k, ID3D12DescriptorHeap *const *h) {
        uint8_t *p = put(DO_HEAPS, 8 + sizeof(*h) * k);
        *(UINT *)p = k;
        memcpy(p + 8, h, sizeof(*h) * k);
    }
    // ---- descriptors into the shader-visible heap (device calls, played in order with the list; their sources must
    // stay as they are until then: views' slots are freed by fence, the null descriptors and the ring never change)
    struct MkCbv { D3D12_CONSTANT_BUFFER_VIEW_DESC d; D3D12_CPU_DESCRIPTOR_HANDLE h; };
    void MkCbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC *d, D3D12_CPU_DESCRIPTOR_HANDLE h) { *put<struct MkCbv>(DO_MKCBV) = {*d, h}; }
    struct MkSrv { ID3D12Resource *r; D3D12_SHADER_RESOURCE_VIEW_DESC d; D3D12_CPU_DESCRIPTOR_HANDLE h; };
    void MkSrv(ID3D12Resource *r, const D3D12_SHADER_RESOURCE_VIEW_DESC *d, D3D12_CPU_DESCRIPTOR_HANDLE h) { *put<struct MkSrv>(DO_MKSRV) = {r, *d, h}; }
    struct MkUav { ID3D12Resource *r, *c; D3D12_UNORDERED_ACCESS_VIEW_DESC d; D3D12_CPU_DESCRIPTOR_HANDLE h; };
    void MkUav(ID3D12Resource *r, ID3D12Resource *c, const D3D12_UNORDERED_ACCESS_VIEW_DESC *d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
        *put<struct MkUav>(DO_MKUAV) = {r, c, *d, h};
    }
    struct CopyDescs { D3D12_CPU_DESCRIPTOR_HANDLE d, s; };
    void CopyDesc(D3D12_CPU_DESCRIPTOR_HANDLE d, D3D12_CPU_DESCRIPTOR_HANDLE s) { *put<CopyDescs>(DO_COPYDESC) = {d, s}; }
    // ---- a copy of the title's bytes into the upload ring, made when the list is played (vertex and index data: the
    // game does not change them before the GPU has read them - measured: 0 of ~43 MB a frame); h: their hash at the
    // draw (GUARDIANS_PROF=2 checks it), else 0
    struct Memcpy { uint8_t *d; const uint8_t *s; uint64_t n, h; };
    void CopyBytes(uint8_t *d, const uint8_t *src, uint64_t n, uint64_t h) { *put<Memcpy>(DO_MEMCPY) = {d, src, n, h}; }
    // ---- ours: the frame into the swap chain's current back buffer (chosen when it is played: the worker presents)
    struct BbCopy { ID3D12Resource *src; uint64_t frame; };   // frame: the game's frame it shows (diagnostics)
    void BackbufferCopy(ID3D12Resource *src, uint64_t frame) { *put<BbCopy>(DO_BBCOPY) = {src, frame}; }
    void BackbufferClear(const FLOAT c[4]) { memcpy(put(DO_BBCLEAR, 16), c, 16); }
};
