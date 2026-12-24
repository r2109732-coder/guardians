// gx_render.inl - the Guardians engine's D3D12 renderer for Halo 5 (included by gx.cpp, after the object types).
//
// Stage 2 (2026-11-23): the immediate context records into a D3D12 command list.
//  - Resources get D3D12 resources when the GPU first needs them (typeless formats, so views can reinterpret).
//    Contents written by the CPU reach the GPU three ways: small buffers (constants, vertices, indices, structured
//    data up to SNAPSHOT_MAX) are copied into the upload ring at every draw that uses them (the game writes constants
//    straight into buffer memory, no Map: a copy per draw is always current); bigger buffers and textures are uploaded
//    at first use and after Map / UpdateSubresource. Textures in title memory with a tiled layout are not detiled yet.
//  - Binding: D3D11's model - per stage 15 constant buffers, 128 SRVs, 16 samplers (+ 8 UAVs for compute) - as
//    descriptor tables, filled per draw from a shader-visible ring (samplers: cached tables).
//  - Pipelines: cached by every input; topology from the draw state the game writes at context +0x170.
//  - Present: the swap-chain buffer the game last rendered to is copied to our DXGI back buffer.
//  - Deferred contexts / command lists: not recorded yet.

// ---------------------------------------------------------------------------------------------------------------
// Formats
#include "gx_prof.inl"
#include "gx_dlist.inl"
#include <immintrin.h>
static inline uint64_t prof_begin() { return prof_on() ? __rdtsc() : 0; }
static inline void prof_end(int b, uint64_t t) { if (t) { __atomic_add_fetch(&g_prof_t[b], __rdtsc() - t, __ATOMIC_RELAXED); __atomic_add_fetch(&g_prof_n[b], 1, __ATOMIC_RELAXED); } }   // (several threads)
static DXGI_FORMAT fmt_typeless(UINT f) {
    struct R { UINT lo, hi, tl; };
    static const R map[] = {{1, 4, 1}, {5, 8, 5}, {9, 14, 9}, {15, 18, 15}, {19, 22, 19}, {23, 25, 23}, {27, 32, 27},
                            {33, 38, 33}, {39, 43, 39}, {44, 47, 44}, {48, 52, 48}, {53, 59, 53}, {60, 64, 60},
                            {70, 72, 70}, {73, 75, 73}, {76, 78, 76}, {79, 81, 79}, {82, 84, 82}, {87, 87, 90},
                            {90, 91, 90}, {88, 88, 92}, {92, 93, 92}, {94, 96, 94}, {97, 99, 97}};
    for (auto &r : map) if (f >= r.lo && f <= r.hi) return (DXGI_FORMAT)r.tl;
    return (DXGI_FORMAT)f;
}
static bool fmt_is_depth(UINT f) { return f == 19 || f == 20 || f == 39 || f == 40 || f == 44 || f == 45 || f == 53 || f == 55; }
static DXGI_FORMAT fmt_dsv(UINT f) {
    switch (fmt_typeless(f)) {
    case 19: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case 39: return DXGI_FORMAT_D32_FLOAT;
    case 44: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case 53: return DXGI_FORMAT_D16_UNORM;
    default: return (DXGI_FORMAT)f;
    }
}
// a readable format for a depth family (SRVs of depth buffers name the depth format sometimes)
static DXGI_FORMAT fmt_srv_of(UINT f) {
    switch (f) {
    case 19: case 20: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case 39: case 40: return DXGI_FORMAT_R32_FLOAT;
    case 44: case 45: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case 53: case 55: return DXGI_FORMAT_R16_UNORM;
    default: return (DXGI_FORMAT)f;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// GPU state
struct GpuRes {
    ID3D12Resource *r = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;     // as created
    uint64_t bytes = 0;                        // buffers
    UINT subs = 1;
    bool buffer = false, dirty = true, gpu_written = false, tiled_warned = false;
    // a buffer placed in a heap over the title's own memory (title_heap): the CPU and the GPU use the same bytes, as on
    // the console, so nothing is uploaded or synced
    bool shared = false;
    // A buffer the game placed in one of its 1 MiB rings and only reads on the GPU (ring_read): copied out of the ring by
    // the GPU, once per command list that reads it (ring_gen), ring_have bytes of it
    bool in_ring = false;
    uint32_t ring_gen = 0;
    uint64_t ring_have = 0;
    // the pages res_sync_buffer has already looked at this frame (one range; a use inside it has nothing to look at):
    // the GPU-written buffers are bound whole, thousands of pages, and walking them at every use was 15% of the frame
    uint32_t chk_frame = 0;
    uint64_t changed_at = 0;                   // the frame its CPU bytes were last found changed, or it went up whole (geo_late)
    uint32_t moved_gen = 0;                    // the command list its state last changed in
    int32_t cpu_len_faults = 0;
    size_t chk_lo = 0, chk_hi = 0;
    volatile char mx = 0;                      // the drawing threads look at its pages one at a time (gx_par.inl)
    uint64_t sync_tag = 0, sync_need = 0;      // srv_bind: the list and epoch it was last looked at whole, and for how many bytes
    struct UntileJob *ujob = nullptr;          // being untiled by the workers (gx_untile.inl)
    uint64_t alias_epoch = 0;                  // alias_sync: the newest write over its memory that its contents have
    // Depth buffers that a draw samples while it writes them (Halo's colour pass reads the depth it depth-tests
    // against; the Xbox allows it, D3D12 does not): the shaders read this copy, taken again after the depth changed
    // (a clear, a copy, a draw that writes it without sampling it).
    ID3D12Resource *shadow = nullptr;
    D3D12_RESOURCE_STATES shadow_state = D3D12_RESOURCE_STATE_COMMON;
    uint64_t depth_epoch = 1, shadow_epoch = 0;
    ID3D12Resource *dots_in = nullptr;         // depth targets: the resource whose stencil has the game's dot pattern (stencil_dots)
    uint64_t retry_at = 0;                     // tiled textures with mips not streamed in yet: the frame to look again
    std::vector<uint8_t> sub_up;               // tiled textures: subresources on the GPU for contents version sub_up_version
    std::vector<uint64_t> mip_hash;            // GUARDIANS_TEX_AUDIT: per mip, the hash of the tiled bytes that went up (0: none)
    uint32_t sub_up_version = 0;
    uint8_t scale = 1;                         // a live shadow map: made this many times as wide and high (gx_shadowres.inl)
    // Only its small mips are up, from this one on, while the workers untile the whole texture (untile_soft; 0: not so): its views
    // sample no finer one
    uint8_t soft_mip = 0;
    uint64_t soft_frame = 0, soft_moved = ~0ull;   // since this frame; the last frame it began or ended (GUARDIANS_PAR_CHECK)
    std::vector<uint64_t> soft_hash;           // per subresource: what went up that way (compared with the whole one's)
    // Staging buffers the CPU reads (usage STAGING, CPU read): a GPU copy into them is also copied into this readback
    // buffer, and Map(READ) brings it into title memory once that submission is done (rb_fence). The title reads its
    // exposure this way: without it the tone mapper's scale was -inf and the picture black.
    // Three of them, used in turn: Map(READ) takes the newest one the GPU has finished (the title reads its exposure
    // every frame, right after the copy - waiting for that copy drained the GPU each frame: ~4 ms of a 38 ms frame and
    // the GPU idle meanwhile). A frame or two late, as the console's own readbacks are.
    // Small buffers placed over the title's memory (shared) get a twin in video memory for the dispatches that write
    // them (twin_in / twin_out): the shared memory is system memory, and the GPU's atomics on it each crossed PCIe.
    ID3D12Resource *twin = nullptr;
    D3D12_RESOURCE_STATES twin_state = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Heap *own_heap = nullptr;            // a shared draw-argument buffer: the heap over its memory (own_shared_buffer)
    uint64_t pool_key = 0;                     // its D3D12 resource's description (0: not from / for the pool)
    // Constants the GPU wrote, bound at 4-byte offsets (shift_cbv): 64 copies of the buffer, each 4 bytes further on,
    // so every offset has one where it falls on a 256-byte boundary; made again after the GPU writes it (wepoch)
    uint64_t wepoch = 1, shift_epoch = 0;
    // A shared draw-argument buffer's bytes in video memory for the draws of one submission (args_local)
    ID3D12Resource *args = nullptr;
    D3D12_RESOURCE_STATES args_state = D3D12_RESOURCE_STATE_COMMON;
    uint64_t args_epoch = 0;
    uint32_t args_gen = 0;
    // Byte ranges stream output wrote (gx_so.inl) in frame so_frame: the GPU's bytes there, kept out of the CPU page sync.
    // The buffer is not "GPU-written" as a whole: the game's stream-output targets are its per-frame vertex rings,
    // whose other parts the CPU writes every frame.
    std::vector<std::pair<uint64_t, uint64_t>> so_rng;
    uint64_t so_frame = 0;
    ID3D12Resource *shift = nullptr;
    D3D12_RESOURCE_STATES shift_state = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource *rb = nullptr;              // slot 0 (also: "has readbacks")
    uint64_t rb_fence = 0;                     // the newest slot's fence (0: none queued since the last Map)
    ID3D12Resource *rbs[3] = {};
    uint64_t rbf[3] = {}, rbseq[3] = {}, rb_next = 0, rb_given = 0;
    // Placement textures the title makes over the same memory (a depth target and the texture it is sampled through,
    // e.g. the shadow maps) share one D3D12 resource: what one writes the other reads.
    int refs = 1;
    uint64_t alias_addr = 0;
    // Large buffers the CPU rewrites in place (the title writes title memory directly, no Map): a hash of their bytes
    // at upload; checked at most once a frame when the buffer is used (every 30th frame once it has stayed the same
    // 30 checks), uploaded again when it changed. Stale skinning / light data drew inf / NaN pixels (the Pelican).
    uint64_t cpu_hash = 0, checked_frame = 0;
    uint32_t stable = 0;
    // How much of a buffer's CPU memory can be read (the title's allocation may end before the buffer does: on the
    // console a read past it stays in the same page, here it can fault); looked at once a frame.
    uint64_t cpu_len = 0, cpu_len_frame = UINT64_MAX;
    const uint8_t *cpu_len_src = nullptr;
    // Buffers, per 4 KiB page: the hash of the CPU bytes the GPU copy was last given, and the frame it was last looked
    // at. The title's memory is shared (the last writer wins): a page the CPU rewrote goes up again before the GPU
    // uses it, a page only the GPU wrote keeps the GPU's bytes. (A 1 MiB constant ring the GPU had once written was
    // never uploaded again: the UI's projection, copied from it, read 0 and the logo / menu were not drawn.)
    std::vector<uint64_t> page_hash;
    std::vector<uint32_t> page_frame;
    // diagnostic (GUARDIANS_LATE=1): the hash of a CPU-written buffer's bytes when a dispatch took them, checked at the
    // buffer's next Map: a difference = the CPU wrote it after the dispatch was issued (the GPU would see it later)
    uint64_t late_hash = 0;
};
static std::unordered_map<uint64_t, GpuRes *> g_alias;
static uint32_t g_alias_gen = 1;                  // bumped when g_alias changes (alias_depth_srv keeps its "no" until then)
struct Gfx {
    ID3D12Device *d3d;
    ID3D12CommandQueue *q;
    ID3D12Fence *fence;
    uint64_t submitted, completed;
    HANDLE ev;
    std::mutex lock;                           // the immediate context and present (render thread) + IsFencePending
    // command lists
    struct Alloc { ID3D12CommandAllocator *a; uint64_t fence; };
    std::vector<Alloc> allocs;
    DList *list;                               // the open list (recorded here, played into D3D12 by gx_dlist_worker.inl)
    ID3D12CommandAllocator *cur;
    bool open;
    uint32_t draws_in_list, draws_in_part;
    // descriptor heaps
    ID3D12DescriptorHeap *cpu_view, *cpu_rtv, *cpu_dsv, *cpu_samp, *gpu_view, *gpu_samp;
    UINT inc_view, inc_rtv, inc_dsv, inc_samp;
    uint32_t next_view, next_rtv, next_dsv, next_samp;
    std::vector<uint32_t> free_view, free_rtv, free_dsv, free_samp;
    uint32_t gv_head, gv_cap, gv_tail;         // shader-visible view ring (tail: where the GPU's finished work ends)
    std::vector<std::pair<uint64_t, uint32_t>> gv_marks;
    std::unordered_map<uint64_t, uint32_t> samp_tables;   // 16 sampler ids -> table in gpu_samp
    uint32_t samp_gen;                                    // bumped when the sampler tables start again
    uint32_t list_gen;                                    // bumped when a command list opens
    uint32_t gs_next, gs_cap;
    uint64_t gs_resets;                           // the sampler heap in use filled up: on to the other one
    ID3D12DescriptorHeap *gpu_samp_alt;           // the other one
    uint64_t gs_other_done;                       // the last submission that used it    // upload ring
    ID3D12Resource *ring;
    uint8_t *ring_cpu;
    D3D12_GPU_VIRTUAL_ADDRESS ring_gpu;
    uint64_t ring_cap, ring_head, ring_tail;
    // Where each submission's part of the ring ends. What one list of a frame copied, the frame's later lists read too
    // (g_snap_frame): the frame's parts are free only once its last submission is done.
    struct RingMark { uint64_t fence, head, frame; };
    std::vector<RingMark> ring_marks;
    bool ring_force;                              // the ring is full: this frame's parts are freed too (their copies forgotten)
    // root signatures, pipelines
    ID3D12RootSignature *rs_gfx, *rs_cs;
    std::unordered_map<uint64_t, ID3D12PipelineState *> psos;
    // null descriptors and a zero buffer for unbound slots
    ID3D12Resource *zero_buf;
    D3D12_CPU_DESCRIPTOR_HANDLE null_srv, null_uav, null_cbv, null_samp;
    // graveyard: D3D12 objects freed by the game, released once the GPU is past them
    std::vector<std::pair<uint64_t, IUnknown *>> grave;
    struct DescGrave { uint64_t fence; int kind; uint32_t index; };
    std::vector<DescGrave> desc_grave;            // view descriptor slots, free again once the GPU is past them
    // what the game rendered last into a swap-chain buffer (presented)
    GxResource *last_sc;
    uint64_t frames, draws, dispatches, pso_made, pso_failed, uploads, snapshots, snap_bytes, depth_copies, untiled;
    uint64_t untile_bytes_frame, untile_deferred, mips_waiting, readbacks, readbacks_busy, cpu_rewrites;
    uint64_t res_made;                            // D3D12 resources made for the game's (the pool's misses)
    bool ready;
    bool tier3;                                   // resource binding tier 3: descriptors a shader never reads may stay unwritten
};
static Gfx G;
// the finest mip a texture view may sample: the game's streaming clamps, and the mips that are up (GpuRes::soft_mip)
static inline float view_lod(const GxView *v) {
    const float a = v->min_lod > v->res->min_lod ? v->min_lod : v->res->min_lod, b = v->res->g ? (float)v->res->g->soft_mip : 0.0f;
    return a > b ? a : b;
}
// Moved on by everything that can change what a descriptor table already made stands for, or what must happen before the
// GPU reads through it: a resource leaving a state, contents marked changed, a min LOD, a GPU side made (stage_tables_gfx)
static volatile uint32_t g_tab_epoch = 1;
static inline void tab_moved() { __atomic_add_fetch(&g_tab_epoch, 1, __ATOMIC_RELAXED); }
// ... by the render thread itself (under G.lock), counted: making a table moves the epoch too (barriers, uploads), and a move
// by another thread in the meantime (memory marked changed) must not be taken for one of those (TabWatch)
static uint32_t g_tab_own;
// Moved on when something that was ready for a draw stops being so: a resource leaves a state draws use it in, or gets another
// GPU side. What the drawing threads recorded ahead of their turn is good while this stands still (gx_par.inl).
static volatile uint32_t g_spec_epoch = 1;
static inline void tab_moved_here() { g_tab_own++; tab_moved(); __atomic_add_fetch(&g_spec_epoch, 1, __ATOMIC_RELEASE); }
static inline void tab_moved_ready() { g_tab_own++; tab_moved(); }   // (something became ready: nobody counted on it before)
struct TabWatch {
    uint32_t epoch = g_tab_epoch, own = g_tab_own;
    bool quiet() const { return g_tab_epoch - epoch == g_tab_own - own; }   // only our own moves since
    bool still() const { return g_tab_epoch == epoch; }                      // none at all
};
static void smp_join(char name);                   // gx_sample.inl
// The drawing threads (gx_par.inl): the game's bundles recorded by several threads at once
struct PW;
static thread_local PW *t_pw;                      // the drawing thread's own state while it records ahead of its turn
static void par_submitting();
static void par_closed();
static void par_forget(const struct GxResource *r);
static void par_settle();                          // the same as ParStop for the game's drawing thread, nothing for others
// An engine call that records or submits: waits until every bundle handed out is recorded, and keeps new ones back meanwhile
struct ParStop { bool held = false; ParStop(); ~ParStop(); };
// A change to what the drawing threads read (a dead resource freed): they pause between two draws meanwhile
struct ParQuiet { bool mine = false; PW *self = NULL; ParQuiet(); ~ParQuiet(); };
static void par_draw(PW &w, GxContext *c, int k, UINT a, UINT b, UINT cc, INT d, UINT e);
#include "gx_dlist_worker.inl"
#include "gx_sample.inl"
static void pc_start();                           // gx_psocache.inl
static void note_first_gpu_write(GxResource *r, const char *how);   // (diagnostic, by rd_draw)
// Vertex and index bytes from the title's memory copied into the ring by the copier thread (gx_dlist_worker.inl), done
// before the frame's present and before the list is played. GUARDIANS_COPY_LATER=0: copied at the draw.
static bool copy_later() { return cp_threaded(); }
static int g_reupload = -1;                       // GUARDIANS_REUPLOAD=1 (test): large buffers uploaded every frame
static std::vector<GxResource *> g_uploaded_big;
static void dump_target(DList *l, GxResource *t, const char *what, GxResource *const *more = NULL);
static void dump_run(DList *l, uint64_t ps);
static bool nan_watch_on();                       // gx_nanwatch.inl
static void nan_run(DList *l, RState *rs);
static void nan_present();
static void nan_dispatch(DList *l, RState *rs);
static void dump_shot(DList *l, GxResource *r, const char *what, bool quiet = false);
static int g_exp_mode_global;
static thread_local uint64_t g_replay_ra;
static bool g_dred_marks;                          // GUARDIANS_DRED_MARKS=1 (gx.cpp d3d12_init)
// The device is lost: why, and where the GPU was (DRED), once
static void device_lost_report(const char *where) {
    static volatile int32_t once;
    if (__atomic_add_fetch(&once, 1, __ATOMIC_RELAXED) != 1 || !G.d3d) return;
    HRESULT why = G.d3d->GetDeviceRemovedReason();
    hlog("own: DEVICE LOST (seen at %s): reason 0x%08lx; frame %llu, draws %llu, dispatches %llu", where, (unsigned long)why,
         (unsigned long long)G.frames, (unsigned long long)G.draws, (unsigned long long)G.dispatches);
    ID3D12DeviceRemovedExtendedData1 *dred = NULL;
    if (FAILED(G.d3d->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData1), (void **)&dred)) || !dred) {
        hlog("own:   no DRED data");
        return;
    }
    static const char *const OPS[] = {"SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect",
        "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "ClearRenderTargetView",
        "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData",
        "BeginSubmission", "EndSubmission", "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUint", "AtomicCopyBufferUint64",
        "ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2", "ProcessFrames1",
        "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo", "CopyRaytracingAccelerationStructure",
        "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion", "ResolveMotionVectorHeap", "SetPipelineState1",
        "InitializeExtensionCommand", "ExecuteExtensionCommand", "DispatchMesh"};
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bo = {};
    HRESULT hb = dred->GetAutoBreadcrumbsOutput1(&bo);
    if (FAILED(hb)) {                             // DRED 1.1: no marker strings
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT b0 = {};
        HRESULT h0 = dred->GetAutoBreadcrumbsOutput(&b0);
        hlog("own:   breadcrumbs (1.2) hr=0x%08lx; 1.1 hr=0x%08lx", (unsigned long)hb, (unsigned long)h0);
        int nodes = 0, shown = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE *n = SUCCEEDED(h0) ? b0.pHeadAutoBreadcrumbNode : NULL; n && nodes < 4096; n = n->pNext, nodes++) {
            UINT last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (last >= n->BreadcrumbCount || shown >= 4) continue;
            shown++;
            hlog("own:   command list %p: %u of %u operations done", (void *)n->pCommandList, last, n->BreadcrumbCount);
            for (UINT i = last >= 8 ? last - 8 : 0; i < n->BreadcrumbCount && i < last + 4; i++) {
                int op = n->pCommandHistory[i];
                hlog("own:     op %u: %s%s", i, op >= 0 && op < (int)(sizeof OPS / sizeof *OPS) ? OPS[op] : "?", i == last ? "   <- the first not done" : "");
            }
        }
        hlog("own:   %d command lists in the breadcrumbs, %d not finished shown", nodes, shown);
    }
    if (SUCCEEDED(hb)) {
        int nodes = 0, shown = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE1 *n = bo.pHeadAutoBreadcrumbNode; n && nodes < 4096; n = n->pNext, nodes++) {
            UINT last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (last >= n->BreadcrumbCount || shown >= 4) continue;
            shown++;
            hlog("own:   command list %p: %u of %u operations done", (void *)n->pCommandList, last, n->BreadcrumbCount);
            for (UINT i = last >= 8 ? last - 8 : 0; i < n->BreadcrumbCount && i < last + 4; i++) {
                int op = n->pCommandHistory[i];
                const wchar_t *mark = NULL;
                for (UINT k = 0; k < n->BreadcrumbContextsCount; k++)
                    if (n->pBreadcrumbContexts[k].BreadcrumbIndex == i) mark = n->pBreadcrumbContexts[k].pContextString;
                hlog("own:     op %u: %s%s%ls%s", i, op >= 0 && op < (int)(sizeof OPS / sizeof *OPS) ? OPS[op] : "?", mark ? " " : "", mark ? mark : L"",
                     i == last ? "   <- the first not done" : "");
            }
            const D3D12_DRED_BREADCRUMB_CONTEXT *before = NULL;   // the last marker at or before it (the draw it was in)
            for (UINT k = 0; k < n->BreadcrumbContextsCount; k++)
                if (n->pBreadcrumbContexts[k].BreadcrumbIndex <= last && (!before || n->pBreadcrumbContexts[k].BreadcrumbIndex > before->BreadcrumbIndex))
                    before = &n->pBreadcrumbContexts[k];
            if (before) hlog("own:     last marker before it: op %u %ls", before->BreadcrumbIndex, before->pContextString);
        }
        hlog("own:   %d command lists in the breadcrumbs, %d not finished shown", nodes, shown);
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT1 pf = {};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&pf))) {
        hlog("own:   page fault at GPU address %llx", (unsigned long long)pf.PageFaultVA);
        int k = 0;
        for (const D3D12_DRED_ALLOCATION_NODE1 *a = pf.pHeadExistingAllocationNode; a && k < 12; a = a->pNext, k++)
            hlog("own:     allocation there: %ls (type %d)", a->ObjectNameW ? a->ObjectNameW : L"(no name)", (int)a->AllocationType);
        k = 0;
        for (const D3D12_DRED_ALLOCATION_NODE1 *a = pf.pHeadRecentFreedAllocationNode; a && k < 12; a = a->pNext, k++)
            hlog("own:     freed allocation there: %ls (type %d)", a->ObjectNameW ? a->ObjectNameW : L"(no name)", (int)a->AllocationType);
    }
    dred->Release();
}       // the recording site of the draw being replayed (gx_defer.inl)
static void dump_present(DList *l, GxResource *presented);
static void dump_init();
static int dump_draw_begin(DList *l, struct RState *rs, int kind, UINT a, UINT b, D3D12_PRIMITIVE_TOPOLOGY topo,
                           UINT nrt, DXGI_FORMAT rt0, DXGI_FORMAT dsf, UINT nvb, UINT vb0);
static void dump_draw_end(DList *l, int q);
static bool dump_pair_first(struct RState *rs);
static bool dump_capturing();
static size_t dump_draw_count();
static void dump_stencil(DList *l, struct GpuRes *g, const char *what);
static bool dump_so_wanted(uint64_t vs);
static void dump_so_begin(DList *l, int q);
static void dump_so_end(DList *l);
static const uint64_t SNAPSHOT_MAX = 256 << 10;
static const UINT N_CBV = 15, N_SRV = 128, N_SAMP = 16, N_UAV = 8;   // D3D11 binding: per stage

// the heaps' start addresses, kept (gfx_init): asking the heap for every descriptor was 5% of the render thread
struct HeapBase { ID3D12DescriptorHeap *h; SIZE_T cpu; UINT64 gpu; };
static HeapBase g_hb[7];                          // the shader-visible view heap first: nearly every call
static inline D3D12_CPU_DESCRIPTOR_HANDLE heap_cpu(ID3D12DescriptorHeap *h, UINT inc, uint32_t i) {
    for (const HeapBase &b : g_hb) if (b.h == h && b.cpu) return D3D12_CPU_DESCRIPTOR_HANDLE{b.cpu + (SIZE_T)i * inc};
    D3D12_CPU_DESCRIPTOR_HANDLE c = h->GetCPUDescriptorHandleForHeapStart();
    c.ptr += (SIZE_T)i * inc;
    return c;
}
static inline D3D12_GPU_DESCRIPTOR_HANDLE heap_gpu(ID3D12DescriptorHeap *h, UINT inc, uint32_t i) {
    for (const HeapBase &b : g_hb) if (b.h == h && b.gpu) return D3D12_GPU_DESCRIPTOR_HANDLE{b.gpu + (UINT64)i * inc};
    D3D12_GPU_DESCRIPTOR_HANDLE g = h->GetGPUDescriptorHandleForHeapStart();
    g.ptr += (UINT64)i * inc;
    return g;
}
static uint32_t desc_alloc(std::vector<uint32_t> &fl, uint32_t &next, uint32_t cap) {
    if (!fl.empty()) { uint32_t i = fl.back(); fl.pop_back(); return i; }
    if (next >= cap) return ~0u;
    return next++;
}

// ---------------------------------------------------------------------------------------------------------------
// Submission and fences
// What the open command list has set (rd_draw sets only what differs; a new list starts empty). The render targets are
// compared by descriptor and resource (a view's descriptor is made again in place when its resource changes).
static struct EmitCache {
    bool valid;
    ID3D12PipelineState *pso;
    ID3D12RootSignature *root;
    UINT nrt; bool has_ds;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[8], dsv;
    ID3D12Resource *rtv_res[8], *dsv_res;
    UINT nvp, nsc;
    D3D12_VIEWPORT vp[16];
    D3D12_RECT sc[16];
    float bf[4];
    UINT sref;
    D3D12_PRIMITIVE_TOPOLOGY topo;
    UINT64 tab[16];                               // the graphics root tables set
} EC;
// GPU time (the [perf] line, GUARDIANS_PROF): a timestamp at each command list's start and end; the sum over the lists the GPU has
// finished is its busy time (the lists run one after another on the one queue)
static struct GpuTime {
    ID3D12QueryHeap *qh; ID3D12Resource *rb; const uint64_t *rbp; uint64_t freq;
    uint32_t next, open = ~0u; uint64_t fence[128];
    uint64_t ticks, lists;
} GT;
static uint64_t g_ring_bytes;                     // GUARDIANS_PROF: bytes taken from the upload ring
static void gt_begin(DList *l) {
    static int on = -1;                            // (two timestamps a command list; GUARDIANS_GPU_TIME=0: without)
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_GPU_TIME", v, sizeof v) && v[0] == '0'); }
    if (!on) return;
    if (!GT.qh) {
        D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 256, 0};
        if (FAILED(G.d3d->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&GT.qh))) { GT.qh = NULL; on = 0; return; }
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 256 * 8; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                  __uuidof(ID3D12Resource), (void **)&GT.rb))) { GT.qh->Release(); GT.qh = NULL; on = 0; return; }
        GT.rb->Map(0, NULL, (void **)&GT.rbp);
        G.q->GetTimestampFrequency(&GT.freq);
    }
    uint32_t k = GT.next++ & 127;
    GT.fence[k] = 0;
    GT.open = k;
    l->EndQuery(GT.qh, D3D12_QUERY_TYPE_TIMESTAMP, k * 2);
}
static void gt_end(DList *l, uint64_t v) {
    if (!GT.qh || GT.open == ~0u) return;
    uint32_t k = GT.open;
    GT.open = ~0u;
    l->EndQuery(GT.qh, D3D12_QUERY_TYPE_TIMESTAMP, k * 2 + 1);
    l->ResolveQueryData(GT.qh, D3D12_QUERY_TYPE_TIMESTAMP, k * 2, 2, GT.rb, k * 16);
    GT.fence[k] = v;
}
static void gt_retire(uint64_t done) {
    if (!GT.qh) return;
    for (uint32_t k = 0; k < 128; k++)
        if (GT.fence[k] && GT.fence[k] <= done) {
            uint64_t a = GT.rbp[k * 2], b = GT.rbp[k * 2 + 1];
            if (b > a) GT.ticks += b - a;
            GT.lists++;
            GT.fence[k] = 0;
        }
}
static void gfx_retire() {
    G.completed = G.fence->GetCompletedValue();
    gt_retire(G.completed);
    while (!G.ring_marks.empty() && G.ring_marks.front().fence <= G.completed && (G.ring_marks.front().frame != G.frames || G.ring_force)) {
        G.ring_tail = G.ring_marks.front().head;
        G.ring_marks.erase(G.ring_marks.begin());
    }
    while (!G.gv_marks.empty() && G.gv_marks.front().first <= G.completed) {
        G.gv_tail = G.gv_marks.front().second;
        G.gv_marks.erase(G.gv_marks.begin());
    }
    for (size_t i = 0; i < G.grave.size();) {
        if (G.grave[i].first <= G.completed) { G.grave[i].second->Release(); G.grave[i] = G.grave.back(); G.grave.pop_back(); }
        else i++;
    }
    for (size_t i = 0; i < G.desc_grave.size();) {
        Gfx::DescGrave &d = G.desc_grave[i];
        if (d.fence <= G.completed) {
            (d.kind == 2 ? G.free_rtv : d.kind == 3 ? G.free_dsv : G.free_view).push_back(d.index);
            d = G.desc_grave.back(); G.desc_grave.pop_back();
        } else i++;
    }
}
static void gfx_wait(uint64_t v) {
    if (G.fence->GetCompletedValue() >= v) { gfx_retire(); return; }
    PROF(PB_WAIT);
    const SlScope slow(SL_WAIT);
    G.fence->SetEventOnCompletion(v, G.ev);
    WaitForSingleObject(G.ev, 5000);
    gfx_retire();
}
static DList *gfx_list() {
    if (G.open) return G.list;
    gfx_retire();
    G.list = dl_get();
    G.open = true;
    G.draws_in_list = G.draws_in_part = 0;
    G.list_gen++;
    EC.valid = false;
    ID3D12DescriptorHeap *heaps[] = {G.gpu_view, G.gpu_samp};
    G.list->SetDescriptorHeaps(2, heaps);
    gt_begin(G.list);
    return G.list;
}
static bool g_in_draw, g_draw_broken;
static bool oq_counting();                        // gx_query.inl: a D3D12 query is open in the list
// The open list's calls so far go to the players while the rest of it is still being recorded (between draws only; D3D12
// wants a query begun and ended in one list). The next part starts as a new list does: nothing set.
static const uint32_t PART_DRAWS = 400;
static void gfx_cut() {
    if (!G.open || g_in_draw || !dw_threaded() || oq_counting()) return;
    dw_push(G.list, G.submitted + 1, false, G.draws_in_part);
    G.list = dl_get();
    G.draws_in_part = 0;
    EC.valid = false;
    ID3D12DescriptorHeap *heaps[] = {G.gpu_view, G.gpu_samp};
    G.list->SetDescriptorHeaps(2, heaps);
}
// (resource, offset, size, version) -> ring offset, for one command list: an open-addressing table emptied by bumping
// its generation (a std::unordered_map allocated a node for every snapshot, thousands a frame)
struct SnapCache {
    const uint32_t N;                             // (a frame of 27000 draws has more than 16000 vertex and index windows)
    explicit SnapCache(uint32_t n) : N(n) {}
    // v: generation << 32 | ring offset (the ring is smaller than 4 GiB; ~0: being filled in). The drawing threads find and
    // put at the same time; an entry does not change until clear(), which nobody else runs beside.
    struct E { volatile uint64_t key, v; };
    E *volatile e = nullptr;
    uint32_t gen = 1;
    volatile uint32_t used = 0;
    void clear() { gen++; used = 0; if (!gen) { if (e) memset((void *)e, 0, sizeof(E) * N); gen = 1; } }
    bool find(uint64_t key, uint64_t *off) const {
        const E *t = e;
        if (!t) return false;
        for (uint32_t i = (uint32_t)(key ^ (key >> 29)) & (N - 1), k = 0; k < 64; i = (i + 1) & (N - 1), k++) {
            const uint64_t v = __atomic_load_n(&t[i].v, __ATOMIC_ACQUIRE);
            if ((uint32_t)(v >> 32) != gen) return false;
            if ((uint32_t)v != ~0u && t[i].key == key) { *off = (uint32_t)v; return true; }
        }
        return false;
    }
    void put(uint64_t key, uint64_t off) {
        if (!e) {
            E *n = (E *)calloc(N, sizeof(E)), *was = nullptr;
            if (!__atomic_compare_exchange_n(&e, &was, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) free(n);
        }
        E *t = e;
        if (!t || used > N / 2) return;           // full enough: later copies are not reused (still correct)
        for (uint32_t i = (uint32_t)(key ^ (key >> 29)) & (N - 1), k = 0; k < 64; i = (i + 1) & (N - 1), k++) {
            uint64_t v = __atomic_load_n(&t[i].v, __ATOMIC_ACQUIRE);
            while ((uint32_t)(v >> 32) != gen) {
                if (!__atomic_compare_exchange_n(&t[i].v, &v, (uint64_t)gen << 32 | 0xffffffffu, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
                t[i].key = key;
                __atomic_store_n(&t[i].v, (uint64_t)gen << 32 | (uint32_t)off, __ATOMIC_RELEASE);
                __atomic_add_fetch(&used, 1, __ATOMIC_RELAXED);
                return;
            }
            if ((uint32_t)v != ~0u && t[i].key == key) return;   // (another thread put the same window)
        }
    }
};
// GUARDIANS_PAR_CHECK=1 (test, slow): every batch of bundles is recorded twice, by the drawing threads and then by rd_draw, and
// each draw's whole state compared (gx_par.inl: chk_batch). Kept for it: what each piece of the upload ring is a copy of, what
// each descriptor table holds, and the draws in order.
static int g_chk = -1;
static inline bool chk_on() {
    if (__builtin_expect(g_chk < 0, 0)) { char v[8]; g_chk = env_get("GUARDIANS_PAR_CHECK", v, sizeof v) && v[0] == '1'; }
    return g_chk > 0;
}
struct ChkPart { const char *what; uint64_t v; };
struct ChkDraw { uint64_t h[12]; uint64_t vs, ps; bool soft; };   // (CHK_WHAT)
static std::mutex g_chk_lock;
struct ChkSrc { uint64_t end, src, lo; };
static std::map<uint64_t, ChkSrc> g_chk_ring;         // ring offset -> the bytes it was copied from
static std::unordered_map<uint64_t, uint64_t> g_chk_tab;   // a table's first descriptor -> what it holds
static std::vector<ChkDraw> *g_chk_out;
static const uint64_t CHK_CBS = 1ull << 40;          // (g_chk_ring: the copies in g_cbs, from there on)
static void chk_ring(uint64_t o, uint64_t n, const void *src, uint64_t lo = 0) {
    if (!chk_on()) return;
    std::lock_guard<std::mutex> g(g_chk_lock);
    auto a = g_chk_ring.lower_bound(o);
    while (a != g_chk_ring.end() && a->first < o + n) a = g_chk_ring.erase(a);
    g_chk_ring[o] = {o + n, (uint64_t)src, lo};
}
static SnapCache g_snap_cache(1 << 17);
static SnapCache g_snap_frame(1 << 17);                    // the same for the whole frame: the title's vertex and index data
static void gfx_wait(uint64_t v);
// the ring (or the view ring) is full: until the oldest submission is done, its part free again
static void ring_wait_oldest() {
    if (G.ring_marks.empty()) return;
    const SlScope room(SL_RING);
    if (G.ring_marks.front().frame == G.frames) {  // this frame's: what its lists copied so far is not used again
        g_snap_frame.clear();
        G.ring_force = true;
    }
    gfx_wait(G.ring_marks.front().fence);
    G.ring_force = false;
}
static void oq_list_closing(DList *l);            // gx_query.inl
static void cb_late_flush();                     // (stage_tables: constants copied when the list closes)
static uint64_t gfx_submit() {
    if (!G.open) return G.submitted;
    if (g_par_batch) par_submitting();            // (the rings are full in the middle of a batch: what was recorded ahead starts over)
    oq_list_closing(G.list);                      // occlusion queries still counting end in this list
    if (g_in_draw) g_draw_broken = true;          // the list this draw is being recorded into ends here
    g_snap_cache.clear();
    par_closed();
    cb_late_flush();                              // the constant windows bound in this list, as they are now
    gt_end(G.list, G.submitted + 1);
    uint64_t v = ++G.submitted;
    dw_push(G.list, v, true);                     // played into D3D12, executed, the fence signaled with v
    G.list = NULL;
    for (Gfx::RingMark &m : G.ring_marks) if (m.frame == G.frames) m.fence = v;   // (it may read what those copied)
    {
        static uint64_t rh;
        static uint32_t gh;
        g_ring_used += G.ring_head >= rh ? G.ring_head - rh : G.ring_cap - rh + G.ring_head;
        g_desc_used += G.gv_head >= gh ? G.gv_head - gh : G.gv_cap - gh + G.gv_head;
        rh = G.ring_head; gh = G.gv_head;
    }
    G.ring_marks.push_back({v, G.ring_head, G.frames});
    G.gv_marks.push_back({v, G.gv_head});
    G.open = false;
    return v;
}
static bool ctx_live(GxContext *c);
static uint64_t rd_flush();
static void lc_break(int kind);                   // gx_census.inl
#include "gx_query.inl"
static void gfx_bury(IUnknown *o) {
    if (!o) return;
    G.grave.push_back({G.submitted + 1, o});
}

// ---------------------------------------------------------------------------------------------------------------
// Upload ring and shader-visible descriptor ring
static uint64_t ring_alloc(uint64_t size, uint64_t align) {
    size = (size + align - 1) & ~(align - 1);
    g_ring_bytes += size;
    for (int tries = 0; tries < 3; tries++) {
        uint64_t h = (G.ring_head + align - 1) & ~(align - 1);
        uint64_t tail = G.ring_tail;
        bool fits;
        if (h >= tail) fits = h + size <= G.ring_cap || size < tail;    // to the end, or wrap to the start (head == tail
                                                                        // reads as empty: never fill up to the tail)
        else fits = h + size < tail;
        if (G.ring_marks.empty() && !G.open) fits = true;
        if (fits) {
            if (h >= tail && h + size > G.ring_cap) h = 0;
            G.ring_head = h + size;
            return h;
        }
        // full: submit what is open and wait for the oldest submission
        gfx_submit();
        ring_wait_oldest();
    }
    gfx_submit();
    gfx_wait(G.submitted);
    g_snap_frame.clear();
    G.ring_marks.clear();
    G.ring_tail = G.ring_head = 0;
    G.ring_head = size;
    return 0;
}
// Room for one draw / dispatch before it starts recording (a submission in the middle closed the list under it).
static uint64_t ring_free() {
    if (G.ring_marks.empty() && !G.open) return G.ring_cap;
    uint64_t h = G.ring_head, t = G.ring_tail;
    return h >= t ? (G.ring_cap - h > t ? G.ring_cap - h : t) : t - h;
}
static const uint32_t GV_FIXED = 1000000 - 64;   // the shader-visible heap's last 64 descriptors: fixed tables (null UAVs)
// The shader-visible view ring works as the upload ring: what the GPU has finished ends at gv_tail (gfx_retire), and
// room for a draw's tables is made by waiting for the oldest submissions only. (It used to wait for ALL submitted
// work at every wrap - every 1.5 frames, ~3 ms a frame with the GPU drained.)
static void gv_make_room(uint32_t need) {
    for (int tries = 0; tries < 64; tries++) {
        uint32_t h = G.gv_head, t = G.gv_tail;
        if (G.gv_marks.empty() && !G.open) { G.gv_head = G.gv_tail = 0; h = t = 0; }   // nothing in flight
        if (h >= t) {
            if (h + need <= G.gv_cap) return;
            if (need < t) { G.gv_head = 0; return; }                // wrap: [0, tail) is free
        } else if (h + need < t) return;
        gfx_submit();
        const SlScope room(SL_DESC);
        if (!G.gv_marks.empty()) gfx_wait(G.gv_marks.front().first);
        else gfx_retire();
    }
    gfx_submit();                                                     // (not reached in practice)
    gfx_wait(G.submitted);
    G.gv_head = G.gv_tail = 0;
}
// Two shader-visible sampler heaps (2048 descriptors each, D3D12's limit), used in turn: when the one in use is full, the
// tables start again in the other, which the GPU is long past by then. With one, the CPU waited for the GPU to finish
// everything (every few seconds in mission 1's cutscenes, whose ~70 tables a frame fill a heap in about 2 s).
static inline uint32_t samp_half_end() { return G.gs_cap; }
static void samp_heap_full() {
    gfx_submit();                                 // (what is recorded so far uses this heap)
    const uint64_t mine = G.submitted;
    if (G.gpu_samp_alt) {
        gfx_wait(G.gs_other_done);
        G.gs_other_done = mine;
        std::swap(G.gpu_samp, G.gpu_samp_alt);
    } else gfx_wait(mine);
    G.samp_tables.clear(); G.gs_next = 0; G.samp_gen++; G.gs_resets++;
    gfx_list();
}
static void gfx_reserve() {
    PROF(PB_RESERVE);
    const uint64_t RING_NEED = 48ull << 20;
    const uint32_t VIEW_NEED = 6 * (N_CBV + N_SRV + N_UAV), SAMP_NEED = 6 * N_SAMP;
    for (int i = 0; i < 4 && ring_free() < RING_NEED; i++) {
        gfx_submit();
        ring_wait_oldest();
    }
    gv_make_room(VIEW_NEED);
    if (G.gs_next + SAMP_NEED > samp_half_end()) samp_heap_full();
}
static uint32_t gv_alloc(uint32_t n) {
    if (G.gv_head + n > G.gv_cap || (G.gv_head < G.gv_tail && G.gv_head + n >= G.gv_tail)) gv_make_room(n);
    uint32_t b = G.gv_head;
    G.gv_head += n;
    return b;
}

// ---------------------------------------------------------------------------------------------------------------
// Root signatures: graphics = per stage VS HS DS GS PS {CBV b0-14, SRV t0-127, sampler s0-15} + UAV u0-7;
// compute = {CBV, SRV, sampler, UAV}
enum { RS_CBV = 0, RS_SRV = 1, RS_SAMP = 2 };
static ID3D12RootSignature *make_rs(bool compute) {
    typedef HRESULT (WINAPI *ser_t)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    static ser_t ser = (ser_t)(void *)GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature");
    if (!ser) return NULL;
    D3D12_DESCRIPTOR_RANGE ranges[16][1];
    D3D12_ROOT_PARAMETER params[16];
    UINT np = 0;
    auto table = [&](D3D12_DESCRIPTOR_RANGE_TYPE t, UINT n, D3D12_SHADER_VISIBILITY vis) {
        D3D12_DESCRIPTOR_RANGE &r = ranges[np][0];
        r.RangeType = t; r.NumDescriptors = n; r.BaseShaderRegister = 0; r.RegisterSpace = 0;
        r.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER &p = params[np++];
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable.NumDescriptorRanges = 1;
        p.DescriptorTable.pDescriptorRanges = ranges[np - 1];
        p.ShaderVisibility = vis;
    };
    if (compute) {
        table(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, N_CBV, D3D12_SHADER_VISIBILITY_ALL);
        table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, N_SRV, D3D12_SHADER_VISIBILITY_ALL);
        table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, N_SAMP, D3D12_SHADER_VISIBILITY_ALL);
        table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, N_UAV, D3D12_SHADER_VISIBILITY_ALL);
    } else {
        static const D3D12_SHADER_VISIBILITY vis[5] = {D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_HULL,
            D3D12_SHADER_VISIBILITY_DOMAIN, D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_PIXEL};
        for (int s = 0; s < 5; s++) {
            table(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, N_CBV, vis[s]);
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, N_SRV, vis[s]);
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, N_SAMP, vis[s]);
        }
        table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, N_UAV, D3D12_SHADER_VISIBILITY_ALL);
    }
    D3D12_ROOT_SIGNATURE_DESC d = {};
    d.NumParameters = np;
    d.pParameters = params;
    d.Flags = compute ? D3D12_ROOT_SIGNATURE_FLAG_NONE : (D3D12_ROOT_SIGNATURE_FLAGS)(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT);
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = ser(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) {
        hlog("own: root signature (%s) hr=0x%08lx %s", compute ? "compute" : "graphics", (unsigned long)hr,
             err ? (const char *)err->GetBufferPointer() : "");
        return NULL;
    }
    ID3D12RootSignature *rs = NULL;
    hr = G.d3d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rs);
    blob->Release();
    if (FAILED(hr)) hlog("own: CreateRootSignature hr=0x%08lx", (unsigned long)hr);
    return rs;
}

static bool gfx_init(GxDevice *d) {
    if (G.ready) return true;
    if (!d->d3d || !d->queue) return false;
    G.d3d = d->d3d;
    G.q = d->queue;
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
        if (SUCCEEDED(G.d3d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof o)))
            G.tier3 = o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3;
        // Only the slots a shader declares get descriptors (constant buffers and shader resources). Measured slower once
        // (24.7 vs 26.8 fps, 2026-11-24) while textures were untiled on the render thread: the skipped slots' uploads
        // came later and in worse places. Untiled on workers now. GUARDIANS_ALL_SLOTS=1: every slot written (test).
        char v[8];
        if (env_get("GUARDIANS_ALL_SLOTS", v, sizeof v) && v[0] == '1') G.tier3 = false;
        hlog("own: resource binding tier %d: %s", (int)o.ResourceBindingTier, G.tier3 ? "only the shader resources a shader declares get descriptors" : "every slot written");
    }
    if (FAILED(G.d3d->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&G.fence))) return false;
    G.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n, bool vis, ID3D12DescriptorHeap **out) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {t, n, vis ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        HRESULT hr = G.d3d->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)out);
        if (FAILED(hr)) hlog("own: descriptor heap type %d x%u hr=0x%08lx", (int)t, n, (unsigned long)hr);
        return SUCCEEDED(hr);
    };
    if (!heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1 << 18, false, &G.cpu_view) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 << 16, false, &G.cpu_rtv) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1 << 14, false, &G.cpu_dsv) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, false, &G.cpu_samp) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1000000, true, &G.gpu_view) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, true, &G.gpu_samp)) return false;
    if (!heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, true, &G.gpu_samp_alt)) G.gpu_samp_alt = NULL;
    G.inc_view = G.d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    G.inc_rtv = G.d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    G.inc_dsv = G.d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    G.inc_samp = G.d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    G.gv_cap = GV_FIXED - 256;                  // the ring (a table's 143-entry range stays inside the heap); then the fixed tables
    G.gs_cap = 2048;
    {
        ID3D12DescriptorHeap *hs[7] = {G.gpu_view, G.cpu_view, G.gpu_samp, G.cpu_rtv, G.cpu_dsv, G.cpu_samp, G.gpu_samp_alt};
        for (int i = 0; i < 7; i++)
            if (hs[i]) g_hb[i] = HeapBase{hs[i], hs[i]->GetCPUDescriptorHandleForHeapStart().ptr, i == 0 || i == 2 || i == 6 ? hs[i]->GetGPUDescriptorHandleForHeapStart().ptr : 0};
    }
    // upload ring
    // System memory (the upload heap). GUARDIANS_RING_VRAM=1 (test): video memory where the GPU has an upload heap there
    // (D3D12_HEAP_TYPE_GPU_UPLOAD, Resizable BAR; the CPU writes it through the BAR). Measured at 1080p 2026-11-24: GPU
    // 9.3 -> 9.0 ms a frame, but the CPU's copies into it slower (63 -> 49 fps): system memory stays the default.
    G.ring_cap = 512ull << 20;
    { char v[8]; if (env_get("GUARDIANS_RING_MB", v, sizeof v) && atoi(v) >= 256 && atoi(v) <= 3072) G.ring_cap = (uint64_t)atoi(v) << 20; }   // (test)
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = G.ring_cap; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bool ring_vram = false;
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16 = {};
        char v[8];
        bool want_vram = env_get("GUARDIANS_RING_VRAM", v, sizeof v) && v[0] == '1';
        if (want_vram && SUCCEEDED(G.d3d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof o16)) && o16.GPUUploadHeapSupported) {
            D3D12_HEAP_PROPERTIES vp = hp;
            vp.Type = (D3D12_HEAP_TYPE)5;                         // D3D12_HEAP_TYPE_GPU_UPLOAD
            ring_vram = SUCCEEDED(G.d3d->CreateCommittedResource(&vp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                                                                 __uuidof(ID3D12Resource), (void **)&G.ring));
            if (!ring_vram) G.ring = NULL;
        }
        hlog("own: upload ring %llu MiB in %s", (unsigned long long)(G.ring_cap >> 20),
             ring_vram ? "video memory (GPU upload heap)" : want_vram ? "system memory (no GPU upload heap: Resizable BAR off?)" : "system memory");
    }
    if (!ring_vram && FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                                              __uuidof(ID3D12Resource), (void **)&G.ring))) { hlog("own: upload ring failed"); return false; }
    D3D12_RANGE none = {0, 0};
    G.ring->Map(0, &none, (void **)&G.ring_cpu);
    G.ring_gpu = G.ring->GetGPUVirtualAddress();
    // zero buffer (64 KiB) for unbound constant buffers
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    rd.Width = 65536;
    G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&G.zero_buf);
    // null descriptors (CPU heap)
    G.null_srv = heap_cpu(G.cpu_view, G.inc_view, G.next_view++);
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
    G.d3d->CreateShaderResourceView(NULL, &sd, G.null_srv);
    G.null_uav = heap_cpu(G.cpu_view, G.inc_view, G.next_view++);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_UINT; ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    G.d3d->CreateUnorderedAccessView(NULL, NULL, &ud, G.null_uav);
    G.null_cbv = heap_cpu(G.cpu_view, G.inc_view, G.next_view++);
    D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {G.zero_buf ? G.zero_buf->GetGPUVirtualAddress() : 0, 65536};
    G.d3d->CreateConstantBufferView(G.zero_buf ? &cd : NULL, G.null_cbv);
    G.null_samp = heap_cpu(G.cpu_samp, G.inc_samp, G.next_samp++);
    D3D12_SAMPLER_DESC smp = {};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = 3.402823466e+38f; smp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    G.d3d->CreateSampler(&smp, G.null_samp);
    G.rs_gfx = make_rs(false);
    G.rs_cs = make_rs(true);
    if (!G.rs_gfx || !G.rs_cs) return false;
    G.ready = true;
    pc_start();                                   // the pipelines of earlier runs, made ahead on a thread (gx_psocache.inl)
    dump_init();
    hlog("own: renderer ready (upload ring %llu MiB, %u shader-visible descriptors)", (unsigned long long)(G.ring_cap >> 20), G.gv_cap);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Resources on the GPU
static uint64_t g_share_reuploads;               // textures sharing an earlier one's GPU side, sent up again (res_gpu)
static void res_barrier(DList *l, GpuRes *g, D3D12_RESOURCE_STATES want) {
    if (!g || !g->r) return;
    if (want & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RENDER_TARGET |
                D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_STREAM_OUT)) g->wepoch++;
    {   // GUARDIANS_TEST_KEEPUAV=<width>x<height>x<format> (test only, not valid D3D12): such textures stay UAV for reads
        static int k = -1; static uint32_t kw, kh, kf;
        if (k < 0) { char v[32] = {}; k = env_get("GUARDIANS_TEST_KEEPUAV", v, sizeof v) && sscanf(v, "%ux%ux%u", &kw, &kh, &kf) == 3; }
        if (k && g->state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && !(want & ~(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))) {
            D3D12_RESOURCE_DESC d = g->r->GetDesc();
            if (d.Width == kw && d.Height == kh && (uint32_t)d.Format == kf) return;
        }
    }
    if (g->state == want) {
        if (want & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_STREAM_OUT)) tab_moved_ready();
        if (want == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = g->r;
            l->ResourceBarrier(1, &b);
        }
        return;
    }
    // Reads combine: a resource stays in every read state it was put in (buffers: all of them at once), so going from
    // one kind of read to another is no barrier - read-to-read transitions were most of ~2400 barriers a frame, each one
    // a point where the GPU waits. GUARDIANS_READ_UNION=0: one read state at a time (as before).
    static int read_union = -1;
    if (read_union < 0) { char v[8]; read_union = env_get("GUARDIANS_READ_UNION", v, sizeof v) && v[0] == '0' ? 0 : 1; }
    const UINT READS = D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ;
    if (read_union && want && !(want & ~READS)) {
        bool cur_read = g->state && !(g->state & ~READS);
        if (cur_read && (g->state & want) == want) return;            // readable that way already
        if (g->buffer) want = D3D12_RESOURCE_STATE_GENERIC_READ;
        else if (cur_read) want = (D3D12_RESOURCE_STATES)(g->state | want);
    }
    // (leaving a read state, or being a target: draws counted on it. An upload or a compute output becoming readable: nobody did)
    if ((g->state && !(g->state & ~READS)) || (g->state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE))) tab_moved_here();
    else tab_moved_ready();
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g->r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = g->state;
    b.Transition.StateAfter = want;
    l->ResourceBarrier(1, &b);
    gp_bar(l, g->r, g->state, want);
    g->state = want;
    g->moved_gen = G.list_gen;
    g_gp_barriers++;
}
static UINT res_mips(const GxResource *r) {
    UINT w, h, m;
    if (r->dim == 2) { w = r->t1.Width; h = 1; m = r->t1.MipLevels; }
    else if (r->dim == 3) { w = r->t2.Width; h = r->t2.Height; m = r->t2.MipLevels; }
    else if (r->dim == 4) { w = r->t3.Width; h = r->t3.Height > r->t3.Depth ? r->t3.Height : r->t3.Depth; m = r->t3.MipLevels; }
    else return 1;
    if (m) return m;
    m = 1;
    for (UINT x = w > h ? w : h; x > 1; x >>= 1) m++;
    return m;
}
static UINT res_format(const GxResource *r) {
    return r->dim == 2 ? (UINT)r->t1.Format : r->dim == 3 ? (UINT)r->t2.Format : r->dim == 4 ? (UINT)r->t3.Format : 0;
}
static UINT res_bind(const GxResource *r) {
    return r->dim == 1 ? r->bd.BindFlags : r->dim == 2 ? r->t1.BindFlags : r->dim == 3 ? r->t2.BindFlags : r->t3.BindFlags;
}
// The title's memory as a D3D12 heap (ID3D12Device3::OpenExistingHeapFromAddress), one per allocation, for the buffers
// both the CPU and the GPU write: the 1 MiB rings the game puts constants in (CPU) and compute output in (GPU). With a
// GPU copy of their own, either side's writes were lost: syncing whole pages up put stale CPU bytes over the GPU's
// output (the device was lost), not syncing left the UI projection, copied out of a ring, at 0.
struct TitleHeap { ID3D12Heap *h; uint64_t base, size; ID3D12Resource *whole; };   // whole: a buffer over all of it (title_ring_at)
static std::map<uint64_t, TitleHeap> g_title_heaps;
// g_title_heaps' lock: the drawing side looks heaps up and adds them, the game's threads take them away as they free the
// memory (gx_memory_leaving). Nodes of rings are never removed, so title_ring_at's pointer stays good unlocked.
static SRWLOCK g_title_heaps_lock = SRWLOCK_INIT;
struct TitleHeapsLocked {
    TitleHeapsLocked() { AcquireSRWLockExclusive(&g_title_heaps_lock); }
    ~TitleHeapsLocked() { ReleaseSRWLockExclusive(&g_title_heaps_lock); }
};
static int g_share_mode = -1;                    // GUARDIANS_SHARE=0 turns it off
static ID3D12Resource *title_buffer(GxResource *r, D3D12_RESOURCE_DESC d) {
    if (g_share_mode < 0) {
        char v[8] = {};
        g_share_mode = env_get("GUARDIANS_SHARE", v, sizeof v) && v[0] == '0' ? 0 : 1;
    }
    if (!g_share_mode || (r->addr & 0xffff)) return NULL;
    MEMORY_BASIC_INFORMATION mi = {};
    if (!VirtualQuery((const void *)r->addr, &mi, sizeof mi) || mi.State != MEM_COMMIT) return NULL;
    uint64_t base = (uint64_t)mi.AllocationBase;
    TitleHeapsLocked locked;
    auto it = g_title_heaps.find(base);
    if (it == g_title_heaps.end()) {
        ID3D12Device3 *d3 = NULL;
        ID3D12Heap *h = NULL;
        HRESULT hr = G.d3d->QueryInterface(__uuidof(ID3D12Device3), (void **)&d3);
        if (SUCCEEDED(hr)) {
            hr = d3->OpenExistingHeapFromAddress((const void *)base, __uuidof(ID3D12Heap), (void **)&h);
            d3->Release();
        }
        uint64_t size = 0;
        if (SUCCEEDED(hr) && h) size = h->GetDesc().SizeInBytes; else h = NULL;
        hlog("own: title memory at %llx: allocation %llx, region %llx+%llx (state %lx, protect %lx, type %lx); heap over it: hr=0x%08lx, %llu bytes",
             (unsigned long long)r->addr, (unsigned long long)base, (unsigned long long)(uint64_t)mi.BaseAddress, (unsigned long long)mi.RegionSize,
             (unsigned long)mi.State, (unsigned long)mi.Protect, (unsigned long)mi.Type, (unsigned long)hr, (unsigned long long)size);
        it = g_title_heaps.emplace(base, TitleHeap{h, base, size, NULL}).first;
    }
    TitleHeap &th = it->second;
    if (!th.h || r->addr - base + d.Width > th.size) return NULL;
    d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    ID3D12Resource *res = NULL;
    HRESULT hr = G.d3d->CreatePlacedResource(th.h, r->addr - base, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&res);
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 16 || FAILED(hr))
        hlog("own: buffer %p at %llx (%u B, bind 0x%x) placed over the title's memory: hr=0x%08lx", (void *)r, (unsigned long long)r->addr,
             r->bd.ByteWidth, r->bd.BindFlags, (unsigned long)hr);
    return SUCCEEDED(hr) ? res : NULL;
}
// The game's own address range for title memory (guardians-host title_memory.cpp): everything in it is the game's. What
// lies outside it - the 1 MiB rings among it - can have the graphics driver's uncached memory right behind it.
static bool in_title_range(uint64_t a) { return a >= 0x100000000ull && a < 0x1000000000ull; }
// how many of the n bytes at p belong to the allocation p is in. A buffer may be declared longer than the memory it is
// placed over (the light lists: 1146880 bytes at wherever the ring is); what came after the ring was copied with it,
// and where that was the driver's uncached memory each 8 bytes took 130-10000 ns: 10-40 ms a frame (2026-12-12).
static uint64_t own_extent(const uint8_t *p, uint64_t n) {
    if (in_title_range((uint64_t)p)) return n;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(p, &mi, sizeof mi)) return n;
    const void *base = mi.AllocationBase;
    const uint8_t *e = (const uint8_t *)mi.BaseAddress + mi.RegionSize;
    while (e < p + n && VirtualQuery(e, &mi, sizeof mi) && mi.AllocationBase == base && mi.State != MEM_FREE) e = (const uint8_t *)mi.BaseAddress + mi.RegionSize;
    return e >= p + n ? n : (uint64_t)(e - p);
}
// The ring (a 1 MiB allocation of the game's outside the title range) that address a is in, with a D3D12 buffer over all
// of it. NULL: not a ring, or sharing is off.
static TitleHeap *title_ring_at(uint64_t a, uint64_t *off) {
    static int on = -1;                           // GUARDIANS_RING_READ=0 (test): such buffers are copied by the CPU, as before
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_RING_READ", v, sizeof v) && v[0] == '0'); }
    if (!on || in_title_range(a)) return NULL;
    TitleHeapsLocked locked;
    auto it = g_title_heaps.upper_bound(a);
    if (it != g_title_heaps.begin()) --it;
    if (it == g_title_heaps.end() || a < it->first || a >= it->first + std::max<uint64_t>(it->second.size, 0x10000)) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((const void *)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || mi.Type != MEM_PRIVATE || mi.Protect != PAGE_READWRITE) return NULL;
        uint64_t base = (uint64_t)mi.AllocationBase;
        if (!VirtualQuery((const void *)base, &mi, sizeof mi) || mi.RegionSize != 0x100000 || mi.State != MEM_COMMIT) return NULL;
        ID3D12Device3 *d3 = NULL;
        ID3D12Heap *h = NULL;
        if (SUCCEEDED(G.d3d->QueryInterface(__uuidof(ID3D12Device3), (void **)&d3))) {
            if (FAILED(d3->OpenExistingHeapFromAddress((const void *)base, __uuidof(ID3D12Heap), (void **)&h))) h = NULL;
            d3->Release();
        }
        it = g_title_heaps.emplace(base, TitleHeap{h, base, h ? h->GetDesc().SizeInBytes : 0, NULL}).first;
    }
    TitleHeap &th = it->second;
    if (!th.h || a >= th.base + th.size) return NULL;
    if (!th.whole) {
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = th.size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        HRESULT hr = G.d3d->CreatePlacedResource(th.h, 0, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&th.whole);
        if (FAILED(hr)) { hlog("own: no buffer over the ring at %llx: hr=0x%08lx", (unsigned long long)th.base, (unsigned long)hr); th.whole = NULL; return NULL; }
        static int lg;
        if (lg++ < 4) hlog("own: buffers the game places in the ring at %llx are read from it by the GPU", (unsigned long long)th.base);
    }
    *off = a - th.base;
    return &th;
}
// The game is about to free [base, base + size) (guardians-host title_memory.cpp, before it unmaps a view there). A heap
// over the title's memory keeps Windows from unmapping it while the heap lives: leaving a mission once ended the game
// (2026-12-19: the view under a heap opened 73 s before could not be unmapped as the mission's memory was freed; the
// game takes a failed VirtualFree as fatal). So our heaps over that memory are released here; the buffers placed in
// them hold them until they are freed themselves (after the GPU is past them). The rings (outside the title range,
// with a buffer over all of them) stay.
int gx_memory_leaving(uint64_t base, uint64_t size) {
    int n = 0;
    TitleHeapsLocked locked;
    for (auto it = g_title_heaps.lower_bound(base); it != g_title_heaps.end() && it->first < base + size;) {
        if (!in_title_range(it->first) || it->second.whole) { ++it; continue; }
        if (it->second.h) it->second.h->Release();
        it = g_title_heaps.erase(it);
        n++;
    }
    static volatile int32_t lg;
    if (n && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 32)
        hlog("own: the game frees %llx+%llx: %d heap(s) of ours over it let go", (unsigned long long)base, (unsigned long long)size, n);
    return n;
}
// A draw-argument buffer's own memory (GxResource::own_shared, gx.cpp dev_create_buffer) as a D3D12 buffer: a heap
// over the VirtualAlloc'd block and the buffer placed at its start. The CPU and the GPU then use the same bytes.
static ID3D12Resource *own_shared_buffer(GxResource *r, D3D12_RESOURCE_DESC d, ID3D12Heap **heap) {
    ID3D12Device3 *d3 = NULL;
    ID3D12Heap *h = NULL;
    HRESULT hr = G.d3d->QueryInterface(__uuidof(ID3D12Device3), (void **)&d3);
    if (SUCCEEDED(hr)) { hr = d3->OpenExistingHeapFromAddress(r->cpu, __uuidof(ID3D12Heap), (void **)&h); d3->Release(); }
    ID3D12Resource *res = NULL;
    if (SUCCEEDED(hr) && h) {
        if (d.Width > h->GetDesc().SizeInBytes) hr = E_INVALIDARG;
        else {
            d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            hr = G.d3d->CreatePlacedResource(h, 0, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&res);
        }
    }
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8 || FAILED(hr))
        hlog("own: draw-argument buffer %p (%u B) in memory the CPU and GPU share: hr=0x%08lx", (void *)r, r->bd.ByteWidth, (unsigned long)hr);
    if (FAILED(hr) || !res) { if (h) h->Release(); return NULL; }
    *heap = h;
    return res;
}
// Its D3D12 side and memory, released together once the GPU is past them (the heap before the memory under it).
struct OwnSharedBox : IUnknown {
    ID3D12Resource *res; ID3D12Heap *heap; void *mem;
    OwnSharedBox(ID3D12Resource *r, ID3D12Heap *h, void *m) : res(r), heap(h), mem(m) {}
    virtual ~OwnSharedBox() {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **o) override { *o = NULL; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        if (res) res->Release();
        if (heap) heap->Release();
        if (mem) VirtualFree(mem, 0, MEM_RELEASE);
        delete this;
        return 0;
    }
};
// D3D12 resources the game's freed placement resources had, kept for new ones with the same description: the game
// makes and frees ~13 a frame (the same render targets and buffers over the same memory), and making and releasing
// D3D12 resources was ~7% of the render thread. Taken only once the GPU is past their last use. GUARDIANS_POOL=0: off.
struct PoolRes { ID3D12Resource *r; D3D12_RESOURCE_STATES state; uint64_t key, fence; };
static std::vector<PoolRes> g_pool;
static bool pool_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = env_get("GUARDIANS_POOL", v, sizeof v) && v[0] == '0' ? 0 : 1; }
    return on > 0;
}
static uint64_t pool_key_of(const D3D12_RESOURCE_DESC &d, D3D12_RESOURCE_STATES init) {
    uint64_t k = 1469598103934665603ull;
    const uint8_t *b = (const uint8_t *)&d;
    for (size_t i = 0; i < sizeof d; i++) k = (k ^ b[i]) * 1099511628211ull;
    return (k ^ (uint64_t)init * 0x9E3779B97F4A7C15ull) | 1;
}
static ID3D12Resource *pool_take(uint64_t key, D3D12_RESOURCE_STATES *state) {
    for (size_t i = 0; i < g_pool.size(); i++)
        if (g_pool[i].key == key && g_pool[i].fence <= G.completed) {
            ID3D12Resource *r = g_pool[i].r;
            *state = g_pool[i].state;
            g_pool[i] = g_pool.back();
            g_pool.pop_back();
            return r;
        }
    return NULL;
}
static void pool_put(ID3D12Resource *r, D3D12_RESOURCE_STATES state, uint64_t key) {
    if (g_pool.size() >= 256) {                   // full: the oldest goes (released once the GPU is past it)
        gfx_bury(g_pool.front().r);
        g_pool.erase(g_pool.begin());
    }
    g_pool.push_back({r, state, key, G.submitted + 1});
}
// GUARDIANS_PREMAKE=1 (test, off): a texture's D3D12 resource made on threads of their own when the game makes the
// texture (pm_queue), taken by res_gpu at its first use if done. Measured 2026-11-25: 120 -> ~73 fps - the game makes
// and frees ~13 placement textures a frame (the pool serves those), and making a committed resource for each of them
// on the side (~1500 a second) held up the render thread in the driver.
struct PreMake {
    D3D12_RESOURCE_DESC d; D3D12_RESOURCE_STATES init; D3D12_CLEAR_VALUE cv; bool has_cv;
    ID3D12Resource *r; volatile LONG done, refs;
};
static struct { std::mutex lock; std::condition_variable cv, done; std::deque<PreMake *> q; int on = -1; } PM;
static void pm_release(PreMake *p) {
    if (InterlockedDecrement(&p->refs)) return;
    if (p->r) p->r->Release();                    // made and never taken
    delete p;
}
static DWORD WINAPI pm_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        PreMake *p;
        {
            std::unique_lock<std::mutex> g(PM.lock);
            PM.cv.wait(g, [] { return !PM.q.empty(); });
            p = PM.q.front();
            PM.q.pop_front();
        }
        if (p->refs > 1) {                        // its texture still wants it
            D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
            if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &p->d, p->init, p->has_cv ? &p->cv : NULL,
                                                      __uuidof(ID3D12Resource), (void **)&p->r))) p->r = NULL;
        }
        {
            std::lock_guard<std::mutex> g(PM.lock);
            p->done = 1;
        }
        PM.done.notify_all();
        pm_release(p);
    }
    return 0;
}
static bool res_d3d_desc(GxResource *r, D3D12_RESOURCE_DESC *pd, D3D12_CLEAR_VALUE *pcv_out, bool *has_cv, D3D12_RESOURCE_STATES *init);
static void pm_queue(GxResource *r) {
    if (PM.on < 0) {
        char v[8];
        PM.on = env_get("GUARDIANS_PREMAKE", v, sizeof v) && v[0] == '1' ? 1 : 0;
        for (int i = 0; PM.on && i < 2; i++) { HANDLE t = CreateThread(NULL, 0, pm_thread, NULL, 0, NULL); if (t) CloseHandle(t); else PM.on = 0; }
    }
    if (!PM.on || !G.ready || r->dim < 2 || r->pre) return;
    PreMake *p = new PreMake();
    if (!res_d3d_desc(r, &p->d, &p->cv, &p->has_cv, &p->init)) { delete p; return; }
    p->r = NULL; p->done = 0; p->refs = 2;
    __atomic_store_n(&r->pre, p, __ATOMIC_RELEASE);
    {
        std::lock_guard<std::mutex> g(PM.lock);
        PM.q.push_back(p);
    }
    PM.cv.notify_one();
}
// res_gpu: the resource made ahead for r (waits if it is being made), if its description is the one wanted
static ID3D12Resource *pm_take(GxResource *r, const D3D12_RESOURCE_DESC &d, D3D12_RESOURCE_STATES init) {
    PreMake *p = __atomic_exchange_n(&r->pre, (PreMake *)NULL, __ATOMIC_ACQ_REL);
    if (!p) return NULL;
    ID3D12Resource *res = NULL;
    if (!__atomic_load_n(&p->done, __ATOMIC_ACQUIRE)) { pm_release(p); return NULL; }   // not made yet: made here (never waited for)
    if (p->r && !memcmp(&p->d, &d, sizeof d) && p->init == init) { res = p->r; p->r = NULL; }
    pm_release(p);
    return res;
}
static void pm_drop(GxResource *r) {
    PreMake *p = __atomic_exchange_n(&r->pre, (PreMake *)NULL, __ATOMIC_ACQ_REL);
    if (p) pm_release(p);                         // (still queued: the thread skips it; made: released)
}
#include "gx_shadowres.inl"
static bool res_d3d_desc(GxResource *r, D3D12_RESOURCE_DESC *pd, D3D12_CLEAR_VALUE *pcv_out, bool *has_cv, D3D12_RESOURCE_STATES *init) {
    D3D12_RESOURCE_DESC d = {};
    UINT bind = res_bind(r);
    D3D12_CLEAR_VALUE cv = {}, *pcv = NULL;
    if (r->dim < 2) return false;
    UINT fmt = res_format(r);
    d.Dimension = r->dim == 2 ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : r->dim == 3 ? D3D12_RESOURCE_DIMENSION_TEXTURE2D : D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    d.Width = r->dim == 2 ? r->t1.Width : r->dim == 3 ? r->t2.Width : r->t3.Width;
    d.Height = r->dim == 3 ? r->t2.Height : r->dim == 4 ? r->t3.Height : 1;
    d.DepthOrArraySize = (UINT16)(r->dim == 2 ? r->t1.ArraySize : r->dim == 3 ? r->t2.ArraySize : r->t3.Depth);
    if (!d.DepthOrArraySize) d.DepthOrArraySize = 1;
    d.MipLevels = (UINT16)res_mips(r);
    d.Format = fmt_typeless(fmt);
    d.SampleDesc.Count = r->dim == 3 && r->t2.SampleDesc.Count ? r->t2.SampleDesc.Count : 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (r->dim == 3) {
        const int k = shadow_scale_of(r->t2.Width, r->t2.Height, d.MipLevels, d.Format, bind);
        d.Width *= k; d.Height *= k;
    }
    if (bind & D3D11_BIND_RENDER_TARGET) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if ((bind & D3D11_BIND_DEPTH_STENCIL) || fmt_is_depth(fmt)) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if ((bind & D3D11_BIND_UNORDERED_ACCESS) && d.SampleDesc.Count == 1 && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        d.Flags &= ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        cv.Format = fmt_dsv(fmt); cv.DepthStencil.Depth = 0.0f; pcv = &cv;
    } else if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
        cv.Format = (DXGI_FORMAT)fmt;
        if (fmt_typeless(fmt) == (DXGI_FORMAT)fmt) pcv = NULL; else pcv = &cv;
    }
    *pd = d;
    *pcv_out = cv;
    *has_cv = pcv != NULL;
    *init = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_COMMON;
    return true;
}
// GUARDIANS_WATCH_ADDR=<hex>,<hex>,... (diagnostic): resources at those title addresses - when their GPU side is made
// (and whether it shares an older one's) and each kind of GPU write to them ("own: watch addr" lines)
static bool watch_addr(const GxResource *r) {
    static std::vector<uint64_t> want;
    static int init = 0;
    if (!init) {
        init = 1;
        char v[512] = {};
        if (env_get("GUARDIANS_WATCH_ADDR", v, sizeof v))
            for (char *t = strtok(v, ","); t; t = strtok(NULL, ",")) want.push_back(strtoull(t, NULL, 16));
    }
    if (want.empty() || !r || !r->addr) return false;
    for (uint64_t a : want) if (r->addr == a) return true;
    return false;
}
static void watch_write(const GxResource *r, const char *how, uint64_t sh1, uint64_t sh2) {
    if (!watch_addr(r)) return;
    static std::unordered_map<std::string, int> seen;
    char key[160];
    snprintf(key, sizeof key, "%p %s %016llx %016llx", (void *)r, how, (unsigned long long)sh1, (unsigned long long)sh2);
    if (seen[key]++ >= 3) return;
    hlog("own: watch addr %llx: %p (GPU side %p, resource %p) written by %s (shaders %016llx %016llx), frame %llu", (unsigned long long)r->addr, (void *)r, (void *)r->g,
         r->g ? (void *)r->g->r : NULL, how, (unsigned long long)sh1, (unsigned long long)sh2, (unsigned long long)G.frames);
}
static void untile_forget(GpuRes *g);           // (gx_untile.inl)
static GpuRes *res_gpu(GxResource *r) {
    if (r->g && r->g->r) return r->g;
    // (a buffer's first: nobody can have counted on it. A texture's may be over memory others are sampled through: g_alias)
    if (r->dim == 1) tab_moved_ready(); else tab_moved_here();
    if (!r->g) r->g = new GpuRes();
    GpuRes *g = r->g;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC d = {};
    UINT bind = res_bind(r);
    D3D12_CLEAR_VALUE cv = {}, *pcv = NULL;
    if (r->dim == 1) {
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = (r->bd.ByteWidth + 255) & ~255u;
        if (!d.Width) d.Width = 256;
        d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;     // any buffer may become a UAV through a packet
        g->buffer = true;
        g->bytes = d.Width;
    } else {
        UINT fmt = res_format(r);
        d.Dimension = r->dim == 2 ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : r->dim == 3 ? D3D12_RESOURCE_DIMENSION_TEXTURE2D
                                                                         : D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d.Width = r->dim == 2 ? r->t1.Width : r->dim == 3 ? r->t2.Width : r->t3.Width;
        d.Height = r->dim == 3 ? r->t2.Height : r->dim == 4 ? r->t3.Height : 1;
        d.DepthOrArraySize = (UINT16)(r->dim == 2 ? r->t1.ArraySize : r->dim == 3 ? r->t2.ArraySize : r->t3.Depth);
        if (!d.DepthOrArraySize) d.DepthOrArraySize = 1;
        d.MipLevels = (UINT16)res_mips(r);
        d.Format = fmt_typeless(fmt);
        d.SampleDesc.Count = r->dim == 3 && r->t2.SampleDesc.Count ? r->t2.SampleDesc.Count : 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (r->dim == 3) {
            g->scale = (uint8_t)shadow_scale_of(r->t2.Width, r->t2.Height, d.MipLevels, d.Format, bind);
            d.Width *= g->scale; d.Height *= g->scale;
        }
        if (bind & D3D11_BIND_RENDER_TARGET) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if ((bind & D3D11_BIND_DEPTH_STENCIL) || fmt_is_depth(fmt)) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if ((bind & D3D11_BIND_UNORDERED_ACCESS) && d.SampleDesc.Count == 1 && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
            d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
            d.Flags &= ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            cv.Format = fmt_dsv(fmt); cv.DepthStencil.Depth = 0.0f; pcv = &cv;
        } else if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
            cv.Format = (DXGI_FORMAT)fmt;
            if (fmt_typeless(fmt) == (DXGI_FORMAT)fmt) pcv = NULL; else pcv = &cv;
        }
        g->subs = d.MipLevels * (r->dim == 4 ? 1 : d.DepthOrArraySize);
    }
    if (watch_addr(r)) {
        auto it = g_alias.find(r->addr);
        D3D12_RESOURCE_DESC od = it != g_alias.end() && it->second != g && it->second->r ? it->second->r->GetDesc() : D3D12_RESOURCE_DESC{};
        hlog("own: watch addr %llx: %p gets its GPU side: dim %u %llux%u x%u, %u mips, format %u, flags %x (bind 0x%x, usage %u, tile %u); before over that memory: %s %p (%llux%u x%u, %u mips, format %u, flags %x)",
             (unsigned long long)r->addr, (void *)r, (unsigned)d.Dimension, (unsigned long long)d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, (unsigned)d.Format,
             (unsigned)d.Flags, bind, r->dim == 3 ? (unsigned)r->t2.Usage : 0u, r->tile, od.Width ? "GPU side" : "none", od.Width ? (void *)it->second : NULL,
             (unsigned long long)od.Width, od.Height, od.DepthOrArraySize, od.MipLevels, (unsigned)od.Format, (unsigned)od.Flags);
    }
    if (r->dim >= 2 && r->addr) {                // an alias of a texture made before over the same memory: share it
        auto it = g_alias.find(r->addr);
        if (it != g_alias.end() && it->second != g && it->second->r) {
            GpuRes *o = it->second;
            D3D12_RESOURCE_DESC od = o->r->GetDesc();
            bool same = od.Dimension == d.Dimension && od.Width == d.Width && od.Height == d.Height && od.DepthOrArraySize == d.DepthOrArraySize &&
                        od.MipLevels == d.MipLevels && od.Format == d.Format && od.SampleDesc.Count == d.SampleDesc.Count;
            D3D12_RESOURCE_FLAGS all = od.Flags | d.Flags;
            bool ok = same && !((all & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
                                (all & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
            static volatile int32_t lg;
            if (ok && (all & ~od.Flags)) {            // it needs a use the first one was not made for: made again, with both
                D3D12_RESOURCE_DESC nd = od;
                nd.Flags = all;
                D3D12_CLEAR_VALUE ncv = {}, *npcv = NULL;
                D3D12_RESOURCE_STATES ninit = D3D12_RESOURCE_STATE_COMMON;
                if (all & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) { ncv.Format = fmt_dsv(od.Format); npcv = &ncv; ninit = D3D12_RESOURCE_STATE_DEPTH_WRITE; }
                ID3D12Resource *nr = NULL;
                if (SUCCEEDED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &nd, ninit, npcv, __uuidof(ID3D12Resource), (void **)&nr))) {
                    gfx_bury(o->r);
                    o->r = nr;
                    g_alias_gen++;
                    o->pool_key = 0;                  // (another description than its pool key: not pooled)
                    o->state = ninit;
                    if (o->shadow) { gfx_bury(o->shadow); o->shadow = NULL; }
                } else ok = false;
            }
            if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 24)
                hlog("own: texture %p at %llx (dim %u, %llux%u x%u, format %u, flags %x) %s the one made before over that memory (format %u, flags %x)",
                     (void *)r, (unsigned long long)r->addr, r->dim, (unsigned long long)d.Width, d.Height, d.DepthOrArraySize, (unsigned)d.Format,
                     (unsigned)d.Flags, ok ? "shares" : "does not match", (unsigned)od.Format, (unsigned)od.Flags);
            if (ok) {
                delete g;
                r->g = o;
                o->refs++;
                // A texture the title streams into memory another one used (its texture pool reuses a slot for a new
                // texture of the same size and format): what is in that memory now is the new one, so it goes up again.
                // Kept as it was, the new texture showed the old one's picture until the texture watch noticed the
                // memory had changed - seconds later or not at all (mission 1's ending cutscene, 2026-12-16: an icy rock
                // on parts of Halsey's face, the ship's upper hull gone for two frames). Not for what the GPU draws
                // (render targets, depth, UAVs: the GPU's bytes are their contents). GUARDIANS_SHARE_REUPLOAD=0: as before.
                static int reup = -1;
                if (reup < 0) { char v[8] = {}; reup = !(env_get("GUARDIANS_SHARE_REUPLOAD", v, sizeof v) && v[0] == '0'); }
                const D3D12_RESOURCE_FLAGS drawn = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (reup && !o->gpu_written && !(all & drawn)) {
                    untile_forget(o);                 // (a job still running copied the old texture's bytes)
                    o->dirty = true;
                    o->sub_up.clear();
                    o->soft_mip = 0;
                    o->retry_at = 0;
                    g_share_reuploads++;
                }
                return o;
            }
        }
    }
    D3D12_RESOURCE_STATES init = D3D12_RESOURCE_STATE_COMMON;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) init = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    if (r->dim == 1 && r->addr && (bind & D3D11_BIND_UNORDERED_ACCESS) && (g->r = title_buffer(r, d))) {
        g->shared = true;
        g->state = init;
        g->dirty = false;
        return g;
    }
    if (r->dim == 1 && r->own_shared && r->cpu && (g->r = own_shared_buffer(r, d, &g->own_heap))) {
        g->shared = true;
        g->state = init;
        g->dirty = false;
        return g;
    }
    uint64_t pkey = pool_on() ? pool_key_of(d, init) : 0;
    D3D12_RESOURCE_STATES pstate = init;
    if (pkey && (g->r = pool_take(pkey, &pstate))) {
        pm_drop(r);                                     // (one made ahead is not needed)
        g->state = pstate;
        g->fmt = d.Format;
        g->pool_key = pkey;
        if (r->dim >= 2 && r->addr && !g_alias.count(r->addr)) { g_alias[r->addr] = g; g->alias_addr = r->addr; g_alias_gen++; }
        return g;
    }
    const SlScope slow(SL_RES);
    uint64_t pt_rc = prof_begin();
    if (r->pre && (g->r = pm_take(r, d, init))) {      // made ahead when the game made the texture (done already)
        prof_end(PB_RES_CREATE, pt_rc);
        g->state = init;
        g->fmt = d.Format;
        g->pool_key = pkey;
        if (r->dim >= 2 && r->addr && !g_alias.count(r->addr)) { g_alias[r->addr] = g; g->alias_addr = r->addr; g_alias_gen++; }
        return g;
    }
    HRESULT hr = G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init, pcv, __uuidof(ID3D12Resource), (void **)&g->r);
    prof_end(PB_RES_CREATE, pt_rc);
    G.res_made++;
    g->pool_key = pkey;
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED) device_lost_report("CreateCommittedResource");
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 16)
            hlog("own: resource %p (dim %u, %llux%u, format %u, bind 0x%x) not made on the GPU: hr=0x%08lx", (void *)r, r->dim,
                 (unsigned long long)d.Width, d.Height, (unsigned)d.Format, bind, (unsigned long)hr);
        g->r = NULL;
        return g;
    }
    g->state = init;
    g->fmt = d.Format;
    if (r->dim >= 2 && r->addr && !g_alias.count(r->addr)) { g_alias[r->addr] = g; g->alias_addr = r->addr; g_alias_gen++; }
    if (g_dred_marks) {                           // names for DRED / PIX (GUARDIANS_DRED_MARKS=1)
        wchar_t nm[96];
        swprintf(nm, 96, L"res %p @%llx dim %u fmt %u %llux%u", (void *)r, (unsigned long long)r->addr, r->dim, (unsigned)d.Format,
                 (unsigned long long)d.Width, d.Height);
        g->r->SetName(nm);
    }
    return g;
}
#include "gx_xg.inl"
#include "gx_watch.inl"
// CPU contents -> the GPU resource (whole resource). Placement textures in a tiled layout (tile mode != 8, linear)
// are untiled by the console's xg_x.dll (gx_xg.inl).
static const uint64_t UNTILE_BUDGET = 8ull << 20;   // bytes untiled per frame (the rest waits for the next frames)
static uint64_t bytes_hash(const uint8_t *p, size_t n);
static uint64_t bytes_hash_avx2(const uint8_t *p, size_t n);
// Reading the title's memory can fault: the title freed the memory under a resource that a recorded command list
// still uses, or a buffer runs past its allocation (on the console the GPU reads there without faulting). The two
// functions that read it for us - bytes_hash and safe_copy - return HASH_FAULT / false when that happens: an
// exception handler unwinds them back into their caller.
static bool safe_copy(uint8_t *dst, const uint8_t *src, size_t n);
static bool late_check_on();
// readable(p, n): one byte of each page read, a fault caught the same way. It used to ask VirtualQuery, which answers
// with the size of the whole region and walks its page tables to find it: the title's memory is one region of several
// GB, and one call took 10-25 ms per GB left in it, under a lock the other threads' page faults wait for (one whole-
// buffer upload a frame cost 34 ms, the texture watch asked for every mip; 2026-12-12).
// (noipa: these functions return false only through the exception handler; seeing only "return true", the compiler
// dropped the callers' checks)
__attribute__((noipa)) static bool probe_pages(const volatile uint8_t *p, const volatile uint8_t *end) {
    for (; p < end; p = (const volatile uint8_t *)(((uintptr_t)p | 4095) + 1)) (void)*p;
    return true;
}
static volatile int64_t g_probe_faults;           // pages asked about that could not be read
static volatile int32_t g_read_faults;
static LONG CALLBACK title_read_fault(EXCEPTION_POINTERS *e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionCode != STATUS_GUARD_PAGE_VIOLATION &&
        e->ExceptionRecord->ExceptionCode != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
    DWORD64 rip = e->ContextRecord->Rip, base = 0;
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(rip, &base, NULL);
    if (!fn) return EXCEPTION_CONTINUE_SEARCH;
    DWORD64 start = base + fn->BeginAddress;
    bool hash = start == (DWORD64)(void *)&bytes_hash || start == (DWORD64)(void *)&bytes_hash_avx2, copy = start == (DWORD64)(void *)&safe_copy;
    bool probe = start == (DWORD64)(void *)&probe_pages;
    if (!hash && !copy && !probe) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT c = *e->ContextRecord;
    void *hd = NULL;
    DWORD64 est = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, rip, fn, &c, &hd, &est, NULL);
    c.Rax = hash ? HASH_FAULT : 0;
    *e->ContextRecord = c;
    if (probe) { __atomic_add_fetch(&g_probe_faults, 1, __ATOMIC_RELAXED); return EXCEPTION_CONTINUE_EXECUTION; }
    int32_t k = __atomic_add_fetch(&g_read_faults, 1, __ATOMIC_RELAXED);
    if (k <= 8 || (k & (k - 1)) == 0)
        hlog("own: reading the title's memory at %llx faulted (%s; %d so far): the memory is gone or ends early - left as it was",
             (unsigned long long)e->ExceptionRecord->ExceptionInformation[1], hash ? "hash" : "copy", (int)k);
    return EXCEPTION_CONTINUE_EXECUTION;
}
static BOOL CALLBACK title_read_guard_once(PINIT_ONCE, PVOID, PVOID *) { AddVectoredExceptionHandler(1, title_read_fault); return TRUE; }
static void title_read_guard() {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static int done;
    if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) return;
    InitOnceExecuteOnce(&once, title_read_guard_once, NULL, NULL);
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
}
bool readable(const void *p, size_t n) {
    uintptr_t a = (uintptr_t)p;
    if (!n) return true;
    if (a < 0x10000 || a > 0x7ffffffeffffull || n > 0x7ffffffeffffull - a) return false;
    title_read_guard();
    return probe_pages((const volatile uint8_t *)p, (const volatile uint8_t *)p + n);
}
// a copy from the title's memory that returns false instead of faulting (loads the compiler keeps as loads; a cache line
// a step, so the write-combined rings get whole lines and it keeps up with memcpy)
__attribute__((noipa, optimize("no-tree-loop-distribute-patterns")))
static bool safe_copy(uint8_t *dst, const uint8_t *src, size_t n) {
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m128i a = _mm_loadu_si128((const __m128i *)(src + i)), b = _mm_loadu_si128((const __m128i *)(src + i + 16));
        __m128i c = _mm_loadu_si128((const __m128i *)(src + i + 32)), d = _mm_loadu_si128((const __m128i *)(src + i + 48));
        _mm_storeu_si128((__m128i *)(dst + i), a); _mm_storeu_si128((__m128i *)(dst + i + 16), b);
        _mm_storeu_si128((__m128i *)(dst + i + 32), c); _mm_storeu_si128((__m128i *)(dst + i + 48), d);
    }
    for (; i + 8 <= n; i += 8) { uint64_t v = *(const volatile uint64_t *)(src + i); memcpy(dst + i, &v, 8); }
    for (; i < n; i++) dst[i] = *(const volatile uint8_t *)(src + i);
    return true;
}
// GUARDIANS_LATE=1 (diagnostic): GpuRes::late_hash, and the upload-ring copy each CPU-written buffer last went up from
// (checked against the CPU bytes at its next Map: a difference = the copy was taken while the CPU was still writing)
static int g_late = -1;
static bool late_on() { if (g_late < 0) { char v[8]; g_late = env_get("GUARDIANS_LATE", v, sizeof v) && v[0] == '1'; } return g_late > 0; }
struct LateUp { uint64_t off, len, frame; };
static std::unordered_map<const void *, LateUp> g_late_up;
static void late_note(const void *r, uint64_t off, uint64_t len) { if (late_on()) g_late_up[r] = LateUp{off, len, G.frames}; }
#include "gx_untile.inl"
#include "gx_texwatch.inl"
static uint64_t readable_prefix(const uint8_t *p, uint64_t n);
// A buffer's bytes copied for a draw (buffer_address, buffer_address_range, constants). The game can free the memory under
// a buffer that a command list it replays still binds: on 2026-12-16 a cinematic's map was unloaded, the next frame's
// list bound a 249 KB shader-resource buffer that was gone, and a plain memcpy crashed the game. What cannot be read goes
// up as zeros. title: the bytes are in the title's memory (our own memory is copied plainly).
static void title_snapshot(uint8_t *dst, const uint8_t *src, uint64_t n, bool title) {
    if (!title) { memcpy(dst, src, n); return; }
    title_read_guard();
    if (safe_copy(dst, src, n)) return;
    uint64_t ok = readable_prefix(src, n);
    if (!safe_copy(dst, src, ok)) ok = 0;
    memset(dst + ok, 0, n - ok);
    static volatile int32_t lg;
    int32_t k = __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED);
    if (k <= 8 || (k & (k - 1)) == 0)
        hlog("own: a draw's buffer at %llx (%llu B) is gone or ends early (freed under a replayed command list; %d so far): "
             "%llu B copied, zeros for the rest", (unsigned long long)(uintptr_t)src, (unsigned long long)n, (int)k, (unsigned long long)ok);
}
// A constant window is a multiple of 256 bytes in D3D12, the shader's own size is not: the bytes between them are zeros, what
// D3D11 reads past the end, not what an earlier frame left in the ring. Shaders do read there: the fog table's (CS
// 96550bee6fba9769) blends entries i and i + 1 of 256 numbers at the very end of its constants, and at the last one the
// next, whose weight is 0, is past the end. Harmless until the bytes left there were an infinity or a NaN (0 * NaN): the
// table's far corner was NaN for that frame, and the bloom made black boxes with a white glow of the fog drawn with it
// (Meridian, 2026-12-24). GUARDIANS_CB_TAIL=0: what the ring holds, as before; =nan (test): all ones, a NaN every time.
static void ring_tail(uint64_t o, uint64_t n) {    // after the n bytes of a window at ring offset o
    static int fill = -1;
    if (fill < 0) {
        char v[8] = {};
        const bool got = env_get("GUARDIANS_CB_TAIL", v, sizeof v);
        fill = got && v[0] == '0' ? 2 : got && v[0] == 'n' ? 1 : 0;
        if (fill) hlog("own: GUARDIANS_CB_TAIL: the bytes after a shader's constants are %s", fill == 1 ? "NaN" : "what the ring held");
    }
    if ((n & 255) && fill < 2) memset(G.ring_cpu + o + n, fill ? 0xff : 0, 256 - (n & 255));
}
static uint64_t g_up_need;                       // how many bytes of a buffer its reader's view covers (0: all)
static uint64_t g_ring_reads;                    // copies the GPU made out of the rings (ring_read)
// A buffer placed in one of the game's rings, read on the GPU only (the light lists of the tiled lighting, 224 bytes a
// light): the GPU copies what the view covers out of the ring when the list gets there. On the console the GPU reads
// the ring itself then; a copy taken by the CPU while the list is recorded misses what the game's other threads still
// write before the list runs, and cost 10-40 ms a frame (own_extent). Once per command list. false: not such a buffer.
static bool ring_read(DList *l, GxResource *r, GpuRes *g) {
    if (r->dim != 1 || !r->addr || (r->bd.BindFlags & D3D11_BIND_UNORDERED_ACCESS) || g->gpu_written || !g->r) return false;
    uint64_t need = g_up_need ? std::min<uint64_t>(g_up_need, r->bd.ByteWidth) : r->bd.ByteWidth;
    if (g->in_ring && g->ring_gen == G.list_gen && g->ring_have >= need) return true;
    uint64_t off = 0;
    TitleHeap *th = title_ring_at(r->addr, &off);
    if (!th) { g->in_ring = false; return false; }
    D3D12_RESOURCE_BARRIER b = {};                // after what compute wrote into the rings in this list
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    l->ResourceBarrier(1, &b);
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_DEST);
    uint64_t n = std::min(need, th->size - off);
    l->CopyBufferRegion(g->r, 0, th->whole, off, n);
    gp_copy(n);
    g_ring_reads++;
    g->in_ring = true; g->ring_gen = G.list_gen; g->ring_have = need;
    return true;
}
static void res_upload(DList *l, GxResource *r);
static inline void res_upload_q(DList *l, GxResource *r) {
    GpuRes *g = r->g;
    if (g && g->r && !g->dirty) return;
    res_upload(l, r);
}
static void res_upload(DList *l, GxResource *r) {
    PROF(PB_UPLOAD_TEX);
    title_read_guard();
    GpuRes *g = res_gpu(r);
    g->changed_at = G.frames;
    if (g->shared) { g->dirty = false; return; }
    if (g->gpu_written) { g->dirty = false; return; }        // the GPU's bytes are its contents (CPU writes: res_sync_buffer)
    if (!g->r || !g->dirty) return;
    UINT bind = res_bind(r);
    if (!g->buffer && (bind & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) && r->addr) { g->dirty = false; return; }
    void *xc = NULL;
    UINT missing = 0;
    bool tiled = !g->buffer && r->addr && r->tile && r->tile != 8;
    // over the frame's budget: next frame (stays dirty) - except small textures, which go up at once. A level's colour
    // grading LUT (a small 3D texture the tone mapper maps every pixel through) waited behind the level's big textures
    // and the whole picture came out black for ~10 s at mission 1's start (the slide down the cliff).
    static uint64_t budget = 0;                     // GUARDIANS_UNTILE_MB=<n> (test): another budget per frame
    if (!budget) { char v[16]; budget = env_get("GUARDIANS_UNTILE_MB", v, sizeof v) && atoi(v) > 0 ? (uint64_t)atoi(v) << 20 : UNTILE_BUDGET; }
    if (tiled && G.untile_bytes_frame >= budget) {
        D3D12_RESOURCE_DESC rd = g->r ? g->r->GetDesc() : D3D12_RESOURCE_DESC{};
        UINT bpe = 4, blk = 1;
        fmt_info(rd.Format, &bpe, &blk);
        uint64_t texels = rd.Width * (uint64_t)rd.Height * rd.DepthOrArraySize;   // depth or array slices
        uint64_t est = texels * (bpe ? bpe : 4) / ((uint64_t)blk * blk) * 4 / 3;   // with its mips
        if (!g->r || est > (1u << 20)) { G.untile_deferred++; return; }
    }
    if (tiled && g->retry_at && G.frames < g->retry_at) return;
    if (tiled && untile_threads_on()) { untile_async(l, r, g); return; }   // the workers untile it (gx_untile.inl)
    if (tiled && !(xc = xg_computer(r))) {
        if (!g->tiled_warned) {
            g->tiled_warned = true;
            static volatile int32_t n;
            int32_t k = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
            if (k <= 8 || (k & (k - 1)) == 0)
                hlog("own: texture %p at %llx has tile mode %u (%ux%u fmt %u): not detiled yet (left as it is); %d so far", (void *)r,
                     (unsigned long long)r->addr, r->tile, r->dim == 3 ? r->t2.Width : 0u, r->dim == 3 ? r->t2.Height : 0u, res_format(r), (int)k);
        }
        g->dirty = false;
        return;
    }
    const uint8_t *src = res_cpu(r);
    // A buffer that went up before and was marked dirty since (Map, UpdateSubresource, a DMA write): its pages are looked
    // at again at their next use (res_mark_dirty cleared their check marks) and only the changed ones go up - copying
    // the whole buffer again was ~3.5 MB a frame for three buffers the game maps every frame.
    if (g->buffer && !g->page_hash.empty()) { g->dirty = false; return; }   // (its pages are looked at: res_mark_dirty)
    if (g->buffer && ring_read(l, r, g)) { g->dirty = false; return; }
    uint64_t pt_up = prof_begin();
    if (g->buffer) {
        uint64_t n = r->bd.ByteWidth;
        g_up_bytes[0] += n;
        double ts0 = prof_on() ? now_s() : 0, ts1 = 0, ts2 = 0, ts3 = 0;
        uint64_t off = ring_alloc(n, 256);
        if (ts0) ts1 = now_s();
        uint64_t ok = n;                                  // how much of the buffer's memory is readable
        uint64_t mine = r->addr ? own_extent(src, n) : n;   // (not what lies after the game's memory)
        bool can = !r->addr || (mine == n && readable(src, n));
        if (ts0) ts2 = now_s();
        if (!can) {
            // a buffer placed over memory that does not reach its end (the title's allocation is shorter than the
            // buffer): the readable part, zeros after it
            ok = readable_prefix(src, mine);
            static volatile int32_t lg;
            if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
                hlog("own: buffer %p at %llx (%llu B) runs past readable memory after %llu B: the rest uploads as zeros", (void *)r,
                     (unsigned long long)r->addr, (unsigned long long)n, (unsigned long long)ok);
        }
        // First "sent" (a change marked by another thread from here on stays marked), then the page hashes, then the bytes: what
        // a game thread writes into the buffer meanwhile (a level streaming in) differs from the hash then and goes up at the
        // next look. With the bytes first, a page written between the two was taken for sent and never was: part of the
        // level's data missing until the next load, now and then (2026-12-20).
        g->dirty = false;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        size_t pages = (n + 4095) / 4096;
        g->page_hash.resize(pages);
        g->page_frame.assign(pages, (uint32_t)(G.frames + 1));
        // the page hashes come from the title's memory (the ring is write-combined: reading it back is very slow);
        // pages past its readable part hash as nothing
        for (size_t i = 0; i < pages; i++) {
            uint64_t at = (uint64_t)i * 4096, len = n - at < 4096 ? n - at : 4096;
            g->page_hash[i] = at + len <= ok ? bytes_hash(src + at, len) : 0;
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (!safe_copy(G.ring_cpu + off, src, ok)) {      // (memory that went away meanwhile) page by page: the lost ones are looked at again
            std::vector<uint8_t> lost(ok / 4096 + 2, 0);
            uint64_t bad = copy_pages(G.ring_cpu + off, src, ok, lost.data());
            const uint64_t lead = (uint64_t)src & 4095;   // (pages of memory, not of the buffer, when it starts inside one)
            for (size_t i = 0; i < lost.size(); i++) {
                if (!lost[i]) continue;
                size_t p = (size_t)(i * 4096 > lead ? (i * 4096 - lead) / 4096 : 0);
                for (size_t q = p; q <= p + 1 && q < pages; q++) { g->page_hash[q] = 0; g->page_frame[q] = 0; }
            }
            static volatile int32_t lg;
            if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 12)
                hlog("own: buffer %p at %llx (%llu B): %llu page(s) could not be read while it went up: sent when they can be", (void *)r,
                     (unsigned long long)r->addr, (unsigned long long)n, (unsigned long long)bad);
        }
        if (ok < n) memset(G.ring_cpu + off + ok, 0, n - ok);
        if (late_check_on()) {                        // (diagnostic) how many pages the game wrote meanwhile
            uint64_t moved = 0;
            for (size_t i = 0; i < pages; i++) {
                uint64_t at = (uint64_t)i * 4096, len = n - at < 4096 ? n - at : 4096;
                if (at + len <= ok && g->page_hash[i] && bytes_hash(src + at, len) != g->page_hash[i]) moved++;
            }
            static int lg;
            if (moved && lg++ < 40)
                hlog("own: late check: buffer %p at %llx (%llu B, bind %#x): %llu of %zu pages written while it went up", (void *)r, (unsigned long long)r->addr,
                     (unsigned long long)n, r->bd.BindFlags, (unsigned long long)moved, pages);
        }
        if (ts0) ts3 = now_s();
        late_note(r, off, n);
        res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyBufferRegion(g->r, 0, G.ring, off, n);
        gp_copy(n);
        g_ncp[3]++;
        if (ts0) {                                // (GUARDIANS_PROF) the slow ones, step by step
            double te = now_s();
            static int told;
            if (te - ts0 > 0.001 && now_s() > 60 && told++ < 60)
                hlog("own: prof slow buffer upload: %p at %llx, %llu B (usage %u bind %#x cpu %#x misc %#x, made %.1f s before): room %.2f ms, check %.2f, copy %.2f, hash and record %.2f ms", (void *)r,
                     (unsigned long long)r->addr, (unsigned long long)n, r->bd.Usage, r->bd.BindFlags, r->bd.CPUAccessFlags, r->bd.MiscFlags, te - r->made_t,
                     (ts1 - ts0) * 1e3, (ts2 - ts1) * 1e3, (ts3 - ts2) * 1e3, (te - ts3) * 1e3);
        }
        prof_end(PB_UPLOAD_BUF, pt_up);
    } else {
        D3D12_RESOURCE_DESC d = g->r->GetDesc();
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(g->subs);
        std::vector<UINT> rows(g->subs);
        std::vector<UINT64> rowbytes(g->subs);
        UINT64 total = 0;
        G.d3d->GetCopyableFootprints(&d, 0, g->subs, 0, fp.data(), rows.data(), rowbytes.data(), &total);
        uint64_t base = ring_alloc(total, 512);
        g_up_bytes[1] += total;
        if (xc) G.untile_bytes_frame += total;
        res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT s = 0; s < g->subs; s++) {
            if (xc && !xg_mip_present(xc, s % (res_mips(r) ? res_mips(r) : 1), src)) { missing++; continue; }
            if (xc) {
                static volatile int32_t traced;
                if (__atomic_add_fetch(&traced, 1, __ATOMIC_RELAXED) <= 40)
                    hlog("own: untile %p sub %u/%u: %ux%u fmt %u mips %u array %u misc %x tile %u pitch %u from %p to ring+%llx row pitch %u rows %u (ring %llu)",
                         (void *)r, s, g->subs, r->t2.Width, r->t2.Height, r->t2.Format, r->t2.MipLevels, r->t2.ArraySize, r->t2.MiscFlags, r->tile,
                         r->pitch, (const void *)src, (unsigned long long)(base + fp[s].Offset), fp[s].Footprint.RowPitch, rows[s], (unsigned long long)total);
                if (!xg_untile(xc, s, src, G.ring_cpu + base + fp[s].Offset, fp[s].Footprint.RowPitch, fp[s].Footprint.RowPitch * rows[s])) {
                    static volatile int32_t n;
                    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
                        hlog("own: untiling subresource %u of texture %p (tile %u) failed", s, (void *)r, r->tile);
                }
                G.untiled++;
            }
            size_t soff; UINT rp, dp;
            res_sub_layout(r, s, &soff, &rp, &dp);
            UINT depth = xc ? 0 : fp[s].Footprint.Depth;
            for (UINT z = 0; z < depth; z++)
                for (UINT y = 0; y < rows[s]; y++)
                    memcpy(G.ring_cpu + base + fp[s].Offset + (size_t)z * fp[s].Footprint.RowPitch * rows[s] + (size_t)y * fp[s].Footprint.RowPitch,
                           src + soff + (size_t)z * dp + (size_t)y * rp, (size_t)(rowbytes[s] < rp ? rowbytes[s] : rp));
            D3D12_TEXTURE_COPY_LOCATION dst = {}, from = {};
            dst.pResource = g->r; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = s;
            from.pResource = G.ring; from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint = fp[s];
            from.PlacedFootprint.Offset += base;
            static int xg_dry = -1;                   // GUARDIANS_XG_DRY=1 (test): untile, but leave the texture as it was
            if (xg_dry < 0) { char v[8] = {}; xg_dry = env_get("GUARDIANS_XG_DRY", v, sizeof v) && v[0] == '1'; }
            if (!(xc && xg_dry)) l->CopyTextureRegion(&dst, 0, 0, 0, &from, NULL);
        }
    }
    xg_release(xc);
    G.uploads++;
    if (!g->buffer) g->dirty = false;             // (a buffer: before its bytes were read)
    g->retry_at = 0;
    if (xc && missing) {                          // the rest when the title has streamed it in
        g->dirty = true;
        g->retry_at = G.frames + 30;
        G.mips_waiting++;
    }
    if (g_reupload > 0 && g->buffer) g_uploaded_big.push_back(r);
}
// Textures the title makes over the same memory that cannot share one D3D12 resource keep each other's contents up to
// date (2026-12-16). The half-resolution depth (1920x1080 R32 at title memory 12c870000) is a depth target the game
// samples and, over the same memory, the UAV its compute (CS 5d665da8) writes the downsampled depth through: one
// memory on the console, but D3D12 has no resource that is both a depth target and a UAV, so res_gpu made two and the
// water read only the depth target's clear (0, infinitely far in reversed Z: the water took itself for bottomless and
// drew its deep color, black - the frozen pool in mission 1). Now each GPU write over a title address notes its
// resource (alias_wrote), and a resource over that address used afterwards gets the newest one's contents first
// (alias_sync: a copy, when the two are the same size and format family). GUARDIANS_ALIAS_SYNC=0: as before.
struct AliasLast { GpuRes *g; uint64_t epoch, addr; };   // (entries stay for good: resources point at them)
static std::unordered_map<uint64_t, AliasLast> g_alias_last;      // title address -> the resource written there last
static uint64_t g_alias_epoch;
static uint32_t g_alias_last_gen = 1;             // bumped when an address gets its first writer
static int64_t g_alias_copies, g_alias_skipped;
static bool alias_sync_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = !(env_get("GUARDIANS_ALIAS_SYNC", v, sizeof v) && v[0] == '0'); if (!on) hlog("own: GUARDIANS_ALIAS_SYNC=0: aliased textures keep separate contents"); }
    return on > 0;
}
static void alias_wrote(GxResource *r) {
    if (!r || r->dim != 3 || !r->addr || !r->g || !r->g->r || !alias_sync_on()) return;
    if (!r->alias || r->alias->addr != r->addr) {
        auto ins = g_alias_last.try_emplace(r->addr);
        if (ins.second) { g_alias_last_gen++; ins.first->second.addr = r->addr; }
        r->alias = &ins.first->second;
    }
    AliasLast &a = *r->alias;
    if (a.g != r->g) tab_moved_here();
    a.g = r->g;
    a.epoch = ++g_alias_epoch;
    r->g->alias_epoch = a.epoch;
}
static void alias_sync(DList *l, GxResource *r) {
    if (!r || r->dim != 3 || !r->addr) return;
    if (!r->alias || r->alias->addr != r->addr) {
        if (r->alias_none == g_alias_last_gen) return;
        auto it = g_alias_last.find(r->addr);
        if (it == g_alias_last.end()) { r->alias = NULL; r->alias_none = g_alias_last_gen; return; }
        r->alias = &it->second;
    }
    AliasLast &a = *r->alias;
    if (!a.g) return;                               // (who wrote it is gone)
    if (!r->g || !r->g->r) res_gpu(r);              // (its GPU side made now, so the copy comes before any upload)
    if (!r->g || !r->g->r) return;
    if (a.g == r->g || !a.g->r || r->g->alias_epoch >= a.epoch) return;
    D3D12_RESOURCE_DESC sd = a.g->r->GetDesc(), dd = r->g->r->GetDesc();
    bool depth = ((sd.Flags | dd.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    bool fam = sd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && dd.Dimension == sd.Dimension && fmt_typeless(sd.Format) == fmt_typeless(dd.Format) &&
               sd.SampleDesc.Count == dd.SampleDesc.Count && sd.DepthOrArraySize == dd.DepthOrArraySize;
    bool whole = fam && sd.Width == dd.Width && sd.Height == dd.Height && sd.MipLevels == dd.MipLevels;
    bool part = fam && !depth && sd.MipLevels == 1 && dd.MipLevels == 1 && sd.DepthOrArraySize == 1;
    r->g->alias_epoch = a.epoch;                   // (looked at once per write, copied or not)
    if (!whole && !part) {
        if (g_alias_skipped++ < 12)
            hlog("own: alias sync at %llx: %llux%u format %u (flags %x) not copied from %llux%u format %u (flags %x): not alike", (unsigned long long)r->addr,
                 (unsigned long long)dd.Width, dd.Height, (unsigned)dd.Format, (unsigned)dd.Flags, (unsigned long long)sd.Width, sd.Height, (unsigned)sd.Format, (unsigned)sd.Flags);
        return;
    }
    res_barrier(l, a.g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    res_barrier(l, r->g, D3D12_RESOURCE_STATE_COPY_DEST);
    if (whole) l->CopyResource(r->g->r, a.g->r);
    else {
        D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
        dl.pResource = r->g->r; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
        sl.pResource = a.g->r; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
        D3D12_BOX box = {0, 0, 0, (UINT)(sd.Width < dd.Width ? sd.Width : dd.Width), sd.Height < dd.Height ? sd.Height : dd.Height, 1};
        l->CopyTextureRegion(&dl, 0, 0, 0, &sl, &box);
    }
    r->g->gpu_written = true;
    r->g->dirty = false;
    r->g->dots_in = a.g->dots_in == a.g->r ? r->g->r : nullptr;
    r->g->depth_epoch++;                           // (a depth shadow taken from it is out of date)
    if (g_alias_copies++ < 12)
        hlog("own: alias sync at %llx: %llux%u format %u (flags %x) gets the contents of %llux%u format %u (flags %x), written over the same memory after it (%s)",
             (unsigned long long)r->addr, (unsigned long long)dd.Width, dd.Height, (unsigned)dd.Format, (unsigned)dd.Flags, (unsigned long long)sd.Width, sd.Height,
             (unsigned)sd.Format, (unsigned)sd.Flags, whole ? "whole" : "the part both have");
}
static void alias_last_forget(GpuRes *g) {
    if (!g || !g->alias_epoch) return;             // (never written through alias_wrote)
    for (auto &e : g_alias_last) if (e.second.g == g) e.second.g = NULL;
}
static void res_gpu_free(GxResource *r) {
    if (!r->g) return;
    const ParQuiet quiet;
    std::lock_guard<std::mutex> lk(G.lock);
    if (G.last_sc == r) G.last_sc = NULL;
    if (r->prep) par_forget(r);
    if (r->g->refs > 1) { r->g->refs--; r->g = NULL; return; }     // its alias still uses it
    alias_last_forget(r->g);
    if (r->g->alias_addr) {
        auto it = g_alias.find(r->g->alias_addr);
        if (it != g_alias.end() && it->second == r->g) { g_alias.erase(it); g_alias_gen++; }
    }
    if (r->g->own_heap) {                         // a shared draw-argument buffer: resource, heap and memory in that order
        gfx_bury(new OwnSharedBox(r->g->r, r->g->own_heap, r->cpu));
        r->g->r = NULL; r->g->own_heap = NULL;
        r->cpu = NULL;                             // (the box frees it)
    }
    if (r->g->r) {
        if (r->g->pool_key && !r->g->shared) pool_put(r->g->r, r->g->state, r->g->pool_key);   // for the next one like it
        else gfx_bury(r->g->r);
    }
    if (r->g->shadow) gfx_bury(r->g->shadow);
    for (int k = 0; k < 3; k++) if (r->g->rbs[k]) gfx_bury(r->g->rbs[k]);
    if (r->g->twin) gfx_bury(r->g->twin);
    if (r->g->shift) gfx_bury(r->g->shift);
    if (r->g->args) gfx_bury(r->g->args);
    untile_forget(r->g);
    delete r->g;
    r->g = NULL;
}
static uint64_t frames_now() { return G.frames; }
static void alias_forget(GxResource *r) {
    if (!r->g || !r->addr) return;
    const ParQuiet quiet;
    std::lock_guard<std::mutex> lk(G.lock);
    if (!r->g || !r->g->alias_addr || r->g->refs > 1) return;       // (an alias still uses it)
    auto it = g_alias.find(r->g->alias_addr);
    if (it != g_alias.end() && it->second == r->g) { g_alias.erase(it); g_alias_gen++; }
}
static void res_mark_dirty(GxResource *r) {
    r->version++;
    if (r->g) {
        r->g->dirty = true;
        if (!r->g->page_frame.empty()) std::fill(r->g->page_frame.begin(), r->g->page_frame.end(), 0u);   // every page looked at again
        r->g->chk_frame = 0;
    }
    tab_moved();                                  // (last: a table made from what was there before this is not kept)
}
// AVX2 (every CPU the port runs on has it; checked once, else the scalar loop below). XXH3's accumulate step: each
// 64-bit lane adds its word (halves swapped) and the product of its key-mixed halves. For change detection only.
__attribute__((target("avx2"), noinline)) static uint64_t bytes_hash_avx2(const uint8_t *p, size_t n) {
    __m256i a0 = _mm256_set_epi64x(0x9E3779B97F4A7C15ll, 0xC2B2AE3D27D4EB4Fll, 0x165667B19E3779F9ll, 0x27D4EB2F165667C5ll);
    __m256i a1 = _mm256_set_epi64x(0x85EBCA77C2B2AE63ll, 0x9E3779B185EBCA87ll, 0xC2B2AE3D27D4EB4Fll, 0x165667B19E3779F9ll);
    const __m256i k0 = _mm256_set_epi64x(0x1cad21f72c81017cll, 0xbe4ba423396cfeb8ll, 0xdb979083e96dd4dell, 0x1f67b3b7a4a44072ll);
    const __m256i k1 = _mm256_set_epi64x(0x78e5c0cc4ee679cbll, 0x2172ffcc7dd05a82ll, 0x8e2443f7744608b8ll, 0x4c263a81e69035e0ll);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m256i d0 = _mm256_loadu_si256((const __m256i *)(p + i)), d1 = _mm256_loadu_si256((const __m256i *)(p + i + 32));
        __m256i x0 = _mm256_xor_si256(d0, k0), x1 = _mm256_xor_si256(d1, k1);
        a0 = _mm256_add_epi64(a0, _mm256_shuffle_epi32(d0, 0x4e));
        a1 = _mm256_add_epi64(a1, _mm256_shuffle_epi32(d1, 0x4e));
        a0 = _mm256_add_epi64(a0, _mm256_mul_epu32(x0, _mm256_srli_epi64(x0, 32)));
        a1 = _mm256_add_epi64(a1, _mm256_mul_epu32(x1, _mm256_srli_epi64(x1, 32)));
    }
    uint64_t w[8];
    _mm256_storeu_si256((__m256i *)w, a0);
    _mm256_storeu_si256((__m256i *)(w + 4), a1);
    uint64_t h = n * 0x9E3779B97F4A7C15ull;
    for (int k = 0; k < 8; k++) { h ^= w[k] + 0x165667B19E3779F9ull * (k + 1); h *= 0xC2B2AE3D27D4EB4Full; h ^= h >> 31; }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 29);
}
static int g_avx2 = -1;
__attribute__((noinline)) static uint64_t bytes_hash(const uint8_t *p, size_t n) {
    if (__builtin_expect(g_avx2 < 0, 0)) g_avx2 = __builtin_cpu_supports("avx2") ? 1 : 0;
    if (g_avx2) return bytes_hash_avx2(p, n);
    uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * 0x9E3779B97F4A7C15ull; b = (b ^ w1) * 0x9E3779B97F4A7C15ull;
        c = (c ^ w2) * 0x9E3779B97F4A7C15ull; d = (d ^ w3) * 0x9E3779B97F4A7C15ull;
        a ^= a >> 29; b ^= b >> 29; c ^= c >> 29; d ^= d >> 29;
    }
    for (; i < n; i++) a = (a ^ p[i]) * 0x100000001B3ull;
    return a ^ (b * 3) ^ (c * 5) ^ (d * 7) ^ n;
}
// Before the GPU uses bytes [off, off + n) of a buffer: pages the CPU changed since they went up go up again.
// the readable part of a buffer's CPU memory (whole unless the title's allocation ends first), once a frame
// how much of [p, p + n) is readable from its start: region by region (VirtualQuery once per region; once per page
// was ~2.5 ms for each new 1 MiB buffer over memory the title had only partly committed - two a frame)
static uint64_t readable_prefix(const uint8_t *p, uint64_t n) {
    uint64_t ok = 0;                              // page by page (no VirtualQuery: see readable)
    while (ok < n && readable(p + ok, 1)) ok = (((uint64_t)(p + ok) | 4095) + 1) - (uint64_t)p;
    return ok < n ? ok : n;
}
static uint64_t res_cpu_len(GpuRes *g, const uint8_t *src, uint64_t total) {
    if (g->cpu_len_frame != UINT64_MAX && G.frames - g->cpu_len_frame < 120 && g->cpu_len_src == src &&
        g->cpu_len_faults == __atomic_load_n(&g_read_faults, __ATOMIC_RELAXED)) return g->cpu_len;
    g->cpu_len_faults = __atomic_load_n(&g_read_faults, __ATOMIC_RELAXED);
    uint64_t ok = total, mine = own_extent(src, total);
    if (total && (mine != total || !readable(src, 1) || !readable(src + total - 1, 1))) {
        ok = readable_prefix(src, mine);
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: buffer memory at %p ends after %llu of its %llu B: the rest is left as it is", (const void *)src, (unsigned long long)ok,
                 (unsigned long long)total);
    }
    g->cpu_len = ok; g->cpu_len_frame = G.frames; g->cpu_len_src = src;
    return ok;
}
static bool so_live(const GpuRes *g) { return g && !g->so_rng.empty() && g->so_frame + 1 >= G.frames; }
// A large buffer nothing of which has changed for 300 frames (the level's meshes and its data: 36 MB a frame in mission 2):
// the pages a draw reads are looked at by the copiers (page_look), not here while the draws are recorded. What they find
// changed goes up in front of the submission that reads it (dw_fix), and the buffer is looked at here again from the next
// frame on (geo_looked). The game's rings change every frame, so they never come here. GUARDIANS_GEO_LATE=0: always here.
static uint64_t g_geo_late_n, g_geo_late_hits;
static bool geo_late_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_GEO_LATE", v, sizeof v) && v[0] == '0') && copy_later(); }
    return on == 1;
}
static bool geo_late(GxResource *r, GpuRes *g, uint64_t off, uint64_t n) {
    if (!geo_late_on() || !g || !g->r || g->dirty || g->shared || g->in_ring || g->gpu_written || g->changed_at + 300 > G.frames || g->page_hash.empty() ||
        so_live(g)) return false;
    // (readable since before this list began: then a fix may go in front of it)
    if (g->state != D3D12_RESOURCE_STATE_GENERIC_READ || (g->moved_gen == G.list_gen && G.open)) return false;
    const uint8_t *src = res_cpu(r);
    uint64_t total = r->addr ? res_cpu_len(g, src, r->bd.ByteWidth) : r->bd.ByteWidth;
    if (off >= total) return false;
    if (off + n > total) n = total - off;
    size_t p0 = off / 4096, p1 = (off + n - 1) / 4096;
    if (p1 >= g->page_hash.size()) return false;
    const uint32_t frame = (uint32_t)(G.frames + 1);
    for (size_t p = p0; p <= p1; p++) if (!g->page_frame[p]) return false;   // (marked changed)
    for (size_t p = p0; p <= p1;) {
        if (g->page_frame[p] == frame) { p++; continue; }   // (looked at already in this frame)
        size_t e = p;
        while (e <= p1 && e - p < 32 && g->page_frame[e] != frame) g->page_frame[e++] = frame;
        const uint64_t from = p * 4096, len = (e * 4096 < total ? e * 4096 : total) - from;
        cp_add(NULL, src + from, len, (uint64_t) new PageLook{r, g, &g->page_hash[p], g->r, from, G.submitted + 1});
        g_geo_late_n += e - p;
        p = e;
    }
    return true;
}
// (the frame's end, its copies and looks done) the buffers the copiers found changed. The objects are still there: a
// released one is freed 16 frames later.
static void geo_looked() {
    std::lock_guard<std::mutex> lk(g_late_lock);
    for (const PageHit &x : g_geo_changed) {
        g_geo_late_hits++;
        if (!x.r->g || x.r->g != x.g) continue;
        if (x.g->changed_at != G.frames) {
            static int lg;
            if (lg++ < 12) hlog("own: buffer %p (%u B at %llx, bind %#x) changed after 300 still frames", (void *)x.r, x.r->bd.ByteWidth,
                                (unsigned long long)x.r->addr, x.r->bd.BindFlags);
            std::fill(x.g->page_frame.begin(), x.g->page_frame.end(), 0u);
            x.g->chk_frame = 0;
            tab_moved();
        }
        x.g->changed_at = G.frames;
    }
    g_geo_changed.clear();
}
static void res_sync_buffer(DList *l, GxResource *r, uint64_t off, uint64_t n, bool every_use = false) {
    PROF(PB_SYNC);
    GpuRes *g = r->g;
    if (!g || !g->buffer || !g->r || !n || g->shared) return;
    if (g->in_ring && ring_read(l, r, g)) return;
    const uint8_t *src = res_cpu(r);
    uint64_t total = r->addr ? res_cpu_len(g, src, r->bd.ByteWidth) : r->bd.ByteWidth;
    if (!total) return;
    if (off >= total) return;
    if (off + n > total) n = total - off;
    uint32_t frame = (uint32_t)(G.frames + 1);
    if (g->page_hash.empty()) {                     // the GPU wrote it before it ever went up: its bytes are the GPU's
        if (!g->gpu_written) return;
        size_t pages = (total + 4095) / 4096;
        g->page_hash.resize(pages);
        g->page_frame.assign(pages, frame);
        for (size_t i = 0; i < pages; i++) g->page_hash[i] = bytes_hash(src + i * 4096, total - i * 4096 < 4096 ? total - i * 4096 : 4096);
        return;
    }
    size_t p0 = off / 4096, p1 = (off + n - 1) / 4096, run = SIZE_MAX;
    bool small = !every_use && p1 - p0 < 4;         // a window: looked at on every use (a ring is written many times a frame)
    // every_use (vertex / index data kept on the GPU): each page once per command list, as a copy per list was before
    uint32_t stamp = every_use ? (G.list_gen | 0x80000000u) : frame;
    auto flush = [&](size_t a, size_t b) {          // pages [a, b] up
        uint64_t from = a * 4096, bytes = ((b + 1) * 4096 < total ? (b + 1) * 4096 : total) - from;
        uint64_t o = ring_alloc(bytes, 256);
        if (!safe_copy(G.ring_cpu + o, src + from, bytes)) {   // the memory went away meanwhile: nothing goes up now, and
            for (size_t q = a; q <= b; q++) { g->page_hash[q] = 0; g->page_frame[q] = 0; }   // the pages count as not sent
            g->chk_frame = 0;
            static volatile int32_t lg;
            if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 12)
                hlog("own: buffer %p at %llx: pages %zu..%zu could not be read: sent when they can be", (void *)r, (unsigned long long)r->addr, a, b);
            return;
        }
        res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_DEST);
        if (so_live(g)) {                          // around what stream output wrote this frame (gx_so.inl)
            uint64_t at = from, end = from + bytes;
            while (at < end) {
                uint64_t stop = end, skip_to = 0;
                for (const auto &q : g->so_rng) {
                    if (q.second <= at || q.first >= end) continue;
                    if (q.first <= at) { if (q.second > skip_to) skip_to = q.second; }
                    else if (q.first < stop) stop = q.first;
                }
                if (skip_to) { at = skip_to; continue; }
                l->CopyBufferRegion(g->r, at, G.ring, o + (at - from), stop - at);
                at = stop;
            }
        } else l->CopyBufferRegion(g->r, from, G.ring, o, bytes);
        gp_copy(bytes);
        g->changed_at = G.frames;
        g_ncp[0]++;
        G.cpu_rewrites++;
        static volatile int32_t logged;
        int32_t k = __atomic_add_fetch(&logged, 1, __ATOMIC_RELAXED);
        if (k <= 40 || (k & (k - 1)) == 0)
            hlog("own: page sync %p (%u B, bind 0x%x, usage %u, gpu-written %d, addr %llx): bytes %llu..%llu up (asked %llu+%llu); %d so far",
                 (void *)r, r->bd.ByteWidth, r->bd.BindFlags, r->bd.Usage, (int)g->gpu_written, (unsigned long long)r->addr,
                 (unsigned long long)from, (unsigned long long)(from + bytes), (unsigned long long)off, (unsigned long long)n, (int)k);
    };
    if (g_prof_on > 1) g_sync_calls[g->gpu_written][small]++;
    bool gpu = g->gpu_written;
    bool once = gpu || !small;                       // each page looked at (at most) once a frame (once a list)
    if (gpu) stamp = frame;
    if (once && g->chk_frame == stamp && p0 >= g->chk_lo && p1 <= g->chk_hi) return;
    if (once) {
        if (g->chk_frame == stamp && p0 <= g->chk_hi + 1 && p1 + 1 >= g->chk_lo) {
            if (p0 < g->chk_lo) g->chk_lo = p0;
            if (p1 > g->chk_hi) g->chk_hi = p1;
        } else { g->chk_frame = stamp; g->chk_lo = p0; g->chk_hi = p1; }
    }
    // Buffers the GPU writes: a quarter of their pages looked at each frame, for what the CPU may have written there. One the
    // CPU has not touched for 300 frames is left to the copiers (geo_looked: a change brings the looks back here).
    const bool still = gpu && geo_late_on() && g->changed_at + 300 <= G.frames;
    uint64_t looked = 0, changed = 0;
    for (size_t p = p0; p <= p1 && p < g->page_hash.size(); p++) {
        bool up = false;
        bool look = gpu ? g->page_frame[p] == 0 || (g->page_frame[p] != frame && ((frame + p) & 3) == 0)
                        : small || g->page_frame[p] != stamp;
        if (look && still && g->page_frame[p]) {
            g->page_frame[p] = frame;
            cp_add(NULL, src + p * 4096, total - p * 4096 < 4096 ? total - p * 4096 : 4096, (uint64_t) new PageLook{r, g, &g->page_hash[p], NULL, p * 4096, 0});
        } else if (look) {
            g->page_frame[p] = gpu ? frame : stamp;
            looked++;
            uint64_t h = bytes_hash(src + p * 4096, total - p * 4096 < 4096 ? total - p * 4096 : 4096);
            if (g_prof_on > 1) g_sync_pages[g->gpu_written][small]++;
            if (h != HASH_FAULT && h != g->page_hash[p]) { g->page_hash[p] = h; up = true; changed++; if (g_prof_on > 1) g_sync_changed[g->gpu_written]++; }
        }
        if (up && run == SIZE_MAX) run = p;
        if (!up && run != SIZE_MAX) { flush(run, p - 1); run = SIZE_MAX; }
    }
    if (run != SIZE_MAX) flush(run, (p1 < g->page_hash.size() ? p1 : g->page_hash.size() - 1));
    sync_top(r, looked, changed, r->bd.ByteWidth, r->bd.BindFlags, gpu, r->addr);
}

// ---------------------------------------------------------------------------------------------------------------
// Views -> D3D12 descriptors (CPU heap; made when first bound)
struct GpuView {
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    uint32_t index;
    bool made;
    ID3D12Resource *for_res;                     // the resource the descriptor was made for
    float lod;                                   // the min LOD it was made with (SRVs)
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud;         // UAVs: the description (made again with a counter, gds_view)
};
// The console's GDS counters. A shader's imm_atomic_alloc / consume on UAV slot N counts in GDS dword N (no counter of
// the view's own: the game's views are not flagged for one), which the game resets each frame with WriteGDS. Here:
// one D3D12 UAV counter per slot (4 KiB apart, the counter alignment) in one buffer; a structured view bound at a
// counted slot is made again with that counter.
static const UINT N_GDS = 32;
static ID3D12Resource *g_gds;
static D3D12_RESOURCE_STATES g_gds_state;
static bool gds_ready() {
    if (g_gds) return true;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = N_GDS * 4096; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&g_gds))) {
        g_gds = NULL;
        return false;
    }
    g_gds_state = D3D12_RESOURCE_STATE_COMMON;
    return true;
}
static void gds_barrier(DList *l, D3D12_RESOURCE_STATES want) {
    if (g_gds_state == want) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_gds; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = g_gds_state; b.Transition.StateAfter = want;
    l->ResourceBarrier(1, &b);
    g_gds_state = want;
}
static D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc_of(GxView *v, GpuRes *g) {
    const D3D11_SHADER_RESOURCE_VIEW_DESC *s = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    GxResource *r = v->res;
    UINT f = s->Format ? s->Format : res_format(r);
    d.Format = fmt_srv_of(f);
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    UINT dim = s->ViewDimension;
    if (!s->Format && !dim) dim = r->dim == 1 ? 1 : r->dim == 2 ? 2 : r->dim == 3 ? 4 : 8;
    switch (dim) {
    case 1: case 11: {   // BUFFER, BUFFEREX
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = s->Buffer.FirstElement;
        d.Buffer.NumElements = s->Buffer.NumElements;
        if (dim == 11 && (s->BufferEx.Flags & 1)) { d.Format = DXGI_FORMAT_R32_TYPELESS; d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW; }
        else if (!s->Format && (r->bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)) {
            d.Format = DXGI_FORMAT_UNKNOWN; d.Buffer.StructureByteStride = r->bd.StructureByteStride;
        }
        if (!d.Buffer.NumElements) {
            UINT stride = d.Buffer.StructureByteStride ? d.Buffer.StructureByteStride : 4;
            d.Buffer.NumElements = r->bd.ByteWidth / stride;
        }
        break;
    }
    case 2: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D; d.Texture1D.MostDetailedMip = s->Texture1D.MostDetailedMip; d.Texture1D.MipLevels = s->Texture1D.MipLevels; break;
    case 3: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY; d.Texture1DArray.MostDetailedMip = s->Texture1DArray.MostDetailedMip;
        d.Texture1DArray.MipLevels = s->Texture1DArray.MipLevels; d.Texture1DArray.FirstArraySlice = s->Texture1DArray.FirstArraySlice;
        d.Texture1DArray.ArraySize = s->Texture1DArray.ArraySize; break;
    case 4: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MostDetailedMip = s->Texture2D.MostDetailedMip; d.Texture2D.MipLevels = s->Texture2D.MipLevels; break;
    case 5: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray.MostDetailedMip = s->Texture2DArray.MostDetailedMip;
        d.Texture2DArray.MipLevels = s->Texture2DArray.MipLevels; d.Texture2DArray.FirstArraySlice = s->Texture2DArray.FirstArraySlice;
        d.Texture2DArray.ArraySize = s->Texture2DArray.ArraySize; break;
    case 6: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS; break;
    case 7: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY; d.Texture2DMSArray.FirstArraySlice = s->Texture2DMSArray.FirstArraySlice;
        d.Texture2DMSArray.ArraySize = s->Texture2DMSArray.ArraySize; break;
    case 8: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; d.Texture3D.MostDetailedMip = s->Texture3D.MostDetailedMip; d.Texture3D.MipLevels = s->Texture3D.MipLevels; break;
    case 9: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; d.TextureCube.MostDetailedMip = s->TextureCube.MostDetailedMip; d.TextureCube.MipLevels = s->TextureCube.MipLevels; break;
    case 10: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; d.TextureCubeArray.MostDetailedMip = s->TextureCubeArray.MostDetailedMip;
        d.TextureCubeArray.MipLevels = s->TextureCubeArray.MipLevels; d.TextureCubeArray.First2DArrayFace = s->TextureCubeArray.First2DArrayFace;
        d.TextureCubeArray.NumCubes = s->TextureCubeArray.NumCubes; break;
    default: d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = (UINT)-1; break;
    }
    {
        float lod = view_lod(v);
        if (lod > 0.0f) switch (d.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D: d.Texture1D.ResourceMinLODClamp = lod; break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: d.Texture1DArray.ResourceMinLODClamp = lod; break;
        case D3D12_SRV_DIMENSION_TEXTURE2D: d.Texture2D.ResourceMinLODClamp = lod; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: d.Texture2DArray.ResourceMinLODClamp = lod; break;
        case D3D12_SRV_DIMENSION_TEXTURE3D: d.Texture3D.ResourceMinLODClamp = lod; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE: d.TextureCube.ResourceMinLODClamp = lod; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: d.TextureCubeArray.ResourceMinLODClamp = lod; break;
        default: break;
        }
    }
    // a view dimension that does not fit the resource (an invalid SRV removed the device): the resource's own, whole
    bool fits = r->dim == 1 ? d.ViewDimension == D3D12_SRV_DIMENSION_BUFFER
              : r->dim == 2 ? (d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D || d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY)
              : r->dim == 3 ? (d.ViewDimension >= D3D12_SRV_DIMENSION_TEXTURE2D && d.ViewDimension <= D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) ||
                              d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY
              : d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D;
    if (!fits) {
        static volatile int32_t n;
        if (dim && __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: SRV dimension %u on a resource of dimension %u (format %u, desc format %u): the resource's own used",
                 (unsigned)dim, r->dim, res_format(r), s->Format);
        D3D12_SHADER_RESOURCE_VIEW_DESC w = {};
        w.Format = d.Format;
        w.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (r->dim == 1) { w.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; w.Format = DXGI_FORMAT_R32_TYPELESS;
                           w.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW; w.Buffer.NumElements = r->bd.ByteWidth / 4; }
        else if (r->dim == 2) { w.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY; w.Texture1DArray.MipLevels = (UINT)-1;
                                w.Texture1DArray.ArraySize = r->t1.ArraySize ? r->t1.ArraySize : 1; }
        else if (r->dim == 3) { w.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; w.Texture2DArray.MipLevels = (UINT)-1;
                                w.Texture2DArray.ArraySize = r->t2.ArraySize ? r->t2.ArraySize : 1;
                                if (r->t2.SampleDesc.Count > 1) { w.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                                    w.Texture2DMSArray.ArraySize = w.Texture2DArray.ArraySize; } }
        else { w.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; w.Texture3D.MipLevels = (UINT)-1; }
        if (fmt_is_depth(w.Format)) w.Format = fmt_srv_of(w.Format);
        return w;
    }
    (void)g;
    // a stencil view reads plane 1 (D3D12 refuses plane 0 for these formats: the debug layer removed the device)
    if (d.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT || d.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT) {
        if (d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) d.Texture2D.PlaneSlice = 1;
        else if (d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) d.Texture2DArray.PlaneSlice = 1;
    }
    return d;
}
static bool view_desc_ok_for(GxView *v) { return v && v->res; }
// the descriptor of a view (made if needed); false if the resource has no GPU resource
static bool view_cpu_make(GxView *v, D3D12_CPU_DESCRIPTOR_HANDLE *out);
static inline bool view_cpu(GxView *v, D3D12_CPU_DESCRIPTOR_HANDLE *out) {
    if (!v || !v->res) return false;
    const GpuRes *g = v->res->g;
    const GpuView *gv = (const GpuView *)v->gpu;
    if (g && g->r && gv && gv->made && gv->for_res == g->r &&
        gv->lod == (v->kind == 0 ? view_lod(v) : 0.0f)) { *out = gv->h; return true; }
    return view_cpu_make(v, out);
}
static bool view_cpu_make(GxView *v, D3D12_CPU_DESCRIPTOR_HANDLE *out) {
    if (!view_desc_ok_for(v)) return false;
    GpuRes *g = res_gpu(v->res);
    if (!g->r) return false;
    GpuView *gv = (GpuView *)v->gpu;
    if (!gv) { gv = new GpuView(); v->gpu = gv; }
    float lod = v->kind == 0 ? view_lod(v) : 0.0f;
    if (gv->made && gv->for_res == g->r && gv->lod == lod) { *out = gv->h; return true; }
    if (gv->made) tab_moved_here(); else tab_moved_ready();   // (another descriptor than before / its first)
    if (gv->made) {                               // its resource changed: a new slot (lists not played yet may read the old one)
        G.desc_grave.push_back({G.submitted + 1, v->kind, gv->index});
        gv->made = false;
    }
    if (!gv->made) {
        if (v->kind == 2) gv->index = desc_alloc(G.free_rtv, G.next_rtv, 1 << 16);
        else if (v->kind == 3) gv->index = desc_alloc(G.free_dsv, G.next_dsv, 1 << 14);
        else gv->index = desc_alloc(G.free_view, G.next_view, 1 << 18);
        if (gv->index == ~0u) return false;
        gv->h = v->kind == 2 ? heap_cpu(G.cpu_rtv, G.inc_rtv, gv->index) : v->kind == 3 ? heap_cpu(G.cpu_dsv, G.inc_dsv, gv->index)
                                                                            : heap_cpu(G.cpu_view, G.inc_view, gv->index);
    }
    GxResource *r = v->res;
    UINT rf = res_format(r);
    gv->lod = lod;
    if (v->kind == 0) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d = srv_desc_of(v, g);
        G.d3d->CreateShaderResourceView(g->r, &d, gv->h);
    } else if (v->kind == 1) {
        const D3D11_UNORDERED_ACCESS_VIEW_DESC *s = (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)v->desc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = s->Format ? s->Format : (DXGI_FORMAT)rf;
        switch (s->ViewDimension) {
        case 1: d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; d.Buffer.FirstElement = s->Buffer.FirstElement;
            d.Buffer.NumElements = s->Buffer.NumElements;
            if (s->Buffer.Flags & 1) { d.Format = DXGI_FORMAT_R32_TYPELESS; d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW; }
            else if (!s->Format && (r->bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)) { d.Format = DXGI_FORMAT_UNKNOWN; d.Buffer.StructureByteStride = r->bd.StructureByteStride; }
            break;
        case 2: d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D; d.Texture1D.MipSlice = s->Texture1D.MipSlice; break;
        case 3: d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY; d.Texture1DArray.MipSlice = s->Texture1DArray.MipSlice;
            d.Texture1DArray.FirstArraySlice = s->Texture1DArray.FirstArraySlice; d.Texture1DArray.ArraySize = s->Texture1DArray.ArraySize; break;
        case 4: d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; d.Texture2D.MipSlice = s->Texture2D.MipSlice; break;
        case 5: d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray.MipSlice = s->Texture2DArray.MipSlice;
            d.Texture2DArray.FirstArraySlice = s->Texture2DArray.FirstArraySlice; d.Texture2DArray.ArraySize = s->Texture2DArray.ArraySize; break;
        case 8: d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D; d.Texture3D.MipSlice = s->Texture3D.MipSlice;
            d.Texture3D.FirstWSlice = s->Texture3D.FirstWSlice; d.Texture3D.WSize = s->Texture3D.WSize; break;
        default: d.ViewDimension = g->buffer ? D3D12_UAV_DIMENSION_BUFFER : D3D12_UAV_DIMENSION_TEXTURE2D;
            if (g->buffer) { d.Format = DXGI_FORMAT_R32_TYPELESS; d.Buffer.NumElements = r->bd.ByteWidth / 4; d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW; }
            break;
        }
        if ((d.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) != g->buffer ||
            (r->dim == 4) != (d.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D)) {
            static volatile int32_t n;
            if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
                hlog("own: UAV dimension %u on a resource of dimension %u: the resource's own used", (unsigned)s->ViewDimension, r->dim);
            D3D12_UNORDERED_ACCESS_VIEW_DESC w = {};
            w.Format = d.Format;
            if (g->buffer) { w.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; w.Format = DXGI_FORMAT_R32_TYPELESS; w.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW; }
            else if (r->dim == 4) { w.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D; w.Texture3D.WSize = (UINT)-1; }
            else if (r->dim == 2) w.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
            else w.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            d = w;
        }
        if (d.ViewDimension == D3D12_UAV_DIMENSION_BUFFER && !d.Buffer.NumElements) {
            UINT stride = d.Buffer.StructureByteStride ? d.Buffer.StructureByteStride : 4;
            d.Buffer.NumElements = r->bd.ByteWidth / stride;
        }
        G.d3d->CreateUnorderedAccessView(g->r, NULL, &d, gv->h);
        gv->ud = d;
    } else if (v->kind == 2) {
        const D3D11_RENDER_TARGET_VIEW_DESC *s = (const D3D11_RENDER_TARGET_VIEW_DESC *)v->desc;
        D3D12_RENDER_TARGET_VIEW_DESC d = {};
        d.Format = s->Format ? s->Format : (DXGI_FORMAT)rf;
        switch (s->ViewDimension) {
        case 4: d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; d.Texture2D.MipSlice = s->Texture2D.MipSlice; break;
        case 5: d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray.MipSlice = s->Texture2DArray.MipSlice;
            d.Texture2DArray.FirstArraySlice = s->Texture2DArray.FirstArraySlice; d.Texture2DArray.ArraySize = s->Texture2DArray.ArraySize; break;
        case 6: d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS; break;
        case 8: d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D; d.Texture3D.MipSlice = s->Texture3D.MipSlice;
            d.Texture3D.FirstWSlice = s->Texture3D.FirstWSlice; d.Texture3D.WSize = s->Texture3D.WSize; break;
        default: d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; break;
        }
        if (g->buffer || (r->dim == 4) != (d.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D) ||
            ((d.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS) != (r->dim == 3 && r->t2.SampleDesc.Count > 1))) {
            static volatile int32_t n;
            if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
                hlog("own: RTV dimension %u on a resource of dimension %u: the resource's own used", (unsigned)s->ViewDimension, r->dim);
            d.ViewDimension = r->dim == 4 ? D3D12_RTV_DIMENSION_TEXTURE3D : (r->dim == 3 && r->t2.SampleDesc.Count > 1)
                            ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
            memset(&d.Texture2D, 0, sizeof d.Texture3D);
            if (r->dim == 4) d.Texture3D.WSize = (UINT)-1;
        }
        if (g->buffer) { gv->made = false; return false; }
        G.d3d->CreateRenderTargetView(g->r, &d, gv->h);
    } else {
        const D3D11_DEPTH_STENCIL_VIEW_DESC *s = (const D3D11_DEPTH_STENCIL_VIEW_DESC *)v->desc;
        D3D12_DEPTH_STENCIL_VIEW_DESC d = {};
        d.Format = fmt_dsv(s->Format ? s->Format : rf);
        d.Flags = (D3D12_DSV_FLAGS)s->Flags;
        switch (s->ViewDimension) {
        case 3: d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D; d.Texture2D.MipSlice = s->Texture2D.MipSlice; break;
        case 4: d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray.MipSlice = s->Texture2DArray.MipSlice;
            d.Texture2DArray.FirstArraySlice = s->Texture2DArray.FirstArraySlice; d.Texture2DArray.ArraySize = s->Texture2DArray.ArraySize; break;
        case 5: d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS; break;
        default: d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D; break;
        }
        G.d3d->CreateDepthStencilView(g->r, &d, gv->h);
    }
    gv->made = true;
    gv->for_res = g->r;
    *out = gv->h;
    return true;
}
static void view_gpu_free(GxView *v) {
    GpuView *gv = (GpuView *)v->gpu;
    if (!gv) return;
    const ParQuiet quiet;
    std::lock_guard<std::mutex> lk(G.lock);
    if (gv->made) G.desc_grave.push_back({G.submitted + 1, v->kind, gv->index});   // free once the GPU is past it
    delete gv;
    v->gpu = NULL;
}
// (g_samp_epoch, gx.cpp: moved on when a sampler object gets its descriptor, or one goes (gx.cpp obj_free))
// Surfaces seen at a shallow angle (the ground from a few meters ahead on) with 16x anisotropic filtering. The game asks for 2x, 4x or 8x,
// or none, to spare the console: its ground was sharp in a small circle around the player and smeared sideways beyond it. Raised where
// the game filters that way already and for smooth tiling textures; not for clamped ones (the screen's own pictures) or comparisons
// (shadow maps). GUARDIANS_ANISO=<n>: at least that ratio; 0: as the game asks.
static void sampler_aniso(D3D12_SAMPLER_DESC *d) {
    static int want = -1;
    if (want < 0) {
        char v[8];
        want = env_get("GUARDIANS_ANISO", v, sizeof v) ? atoi(v) : 16;
        if (want < 0 || want > 16) want = 16;
        if (want) hlog("own: anisotropic filtering: at least %dx", want); else hlog("own: anisotropic filtering: as the game asks");
    }
    if (want < 2) return;
    auto tiles = [](D3D12_TEXTURE_ADDRESS_MODE m) { return m == D3D12_TEXTURE_ADDRESS_MODE_WRAP || m == D3D12_TEXTURE_ADDRESS_MODE_MIRROR; };
    if (d->Filter == D3D12_FILTER_ANISOTROPIC) d->MaxAnisotropy = std::max(d->MaxAnisotropy, (UINT)want);
    else if (d->Filter == D3D12_FILTER_MIN_MAG_MIP_LINEAR && tiles(d->AddressU) && tiles(d->AddressV) && d->MaxLOD > 0.0f) {
        d->Filter = D3D12_FILTER_ANISOTROPIC;
        d->MaxAnisotropy = (UINT)want;
    }
}
static D3D12_CPU_DESCRIPTOR_HANDLE sampler_cpu(GxState *s) {
    if (!s) return G.null_samp;
    if (s->samp_index) return heap_cpu(G.cpu_samp, G.inc_samp, s->samp_index);
    uint32_t i = desc_alloc(G.free_samp, G.next_samp, 2048);
    if (i == ~0u) return G.null_samp;
    s->samp_index = i;
    __atomic_add_fetch(&g_samp_epoch, 1, __ATOMIC_RELAXED);
    D3D12_SAMPLER_DESC d;
    memcpy(&d, s->desc, sizeof d);              // D3D11_SAMPLER_DESC and D3D12_SAMPLER_DESC share their layout
    sampler_aniso(&d);
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap_cpu(G.cpu_samp, G.inc_samp, i);
    G.d3d->CreateSampler(&d, h);
    return h;
}

// ---------------------------------------------------------------------------------------------------------------
// Context render state
enum { ST_VS = 0, ST_HS = 1, ST_DS = 2, ST_GS = 3, ST_PS = 4, ST_CS = 5 };
struct StageState {
    GxShader *shader;
    GxResource *cb[N_CBV];
    UINT cb_off[N_CBV], cb_num[N_CBV];          // cb_off in bytes: Halo binds constants at 4-byte (not 16-byte) offsets
    GxView *srv[N_SRV];
    UINT srv_count;                              // highest bound slot + 1
    GxState *samp[N_SAMP];
    uint64_t last_sh[N_SAMP];                    // stage_tables: the sampler descriptors of its last table (a cache)
    GxState *last_sp[N_SAMP];                    // ... the sampler objects and their descriptor slots then
    uint32_t last_si[N_SAMP];
    uint32_t last_sbase, last_samp_gen;
    bool last_samp_ok;
    uint32_t last_samp_epoch;
    uint32_t last_sk;                            // ... how many samplers that table holds
    // moved on with every change of its constants / resources (bind_cb, bind_srv, binds_moved), and the tables its last draw
    // used: still right while neither these nor g_tab_epoch moved, in the same command list
    uint32_t cb_rev, srv_rev;
    struct Last { const GxShader *sh; uint32_t rev, epoch, gen, base; } last_cb, last_srv;
};
struct RState {
    StageState st[6];
    GxView *uav[N_UAV];
    uint32_t uav_off[N_UAV];                     // compute UAVs bound at a byte offset (packets with flag 0x80)
    uint32_t ud[16];                             // CSSetShaderUserData: read by the shaders as cb13 (shader_rewrite.c)
    GxView *gfx_uav[N_UAV];                      // OMSetRenderTargetsAndUnorderedAccessViews: the pixel shaders' UAVs
    GxLayout *layout;
    GxResource *vb[16];
    UINT vb_stride[16], vb_off[16];
    GxResource *ib;
    UINT ib_fmt, ib_off;
    GxView *rtv[8];
    UINT nrtv;
    GxView *dsv;
    GxState *blend, *depth, *raster;
    float blend_factor[4];
    UINT sample_mask, stencil_ref;
    D3D12_VIEWPORT vp[16];
    UINT nvp;
    D3D12_RECT sc[16];
    UINT nsc;
    GxQuery *pred;                               // SetPredication: the game's draws skipped when its result equals pred_value
    BOOL pred_value;
    GxResource *so[4];                           // SOSetTargets: stream-output buffers (gx_so.inl)
    UINT so_off[4];                              // their offsets (0xffffffff: on from where the last output stopped)
    uint32_t so_new;                             // bit i: so_off[i] given, put into its counter at the next draw
    uint32_t so_new_was;                         // (GUARDIANS_SO_LOG) so_new at the last stream-output draw
};
static void *const *g_vt_def_ptr();
// only our own objects are bound: anything else (a signature not as assumed) is reported once and ignored
static bool is_ours(const void *p) {
    if (!p) return true;
    uintptr_t a = (uintptr_t)p;
    if (a < 0x10000 || (a & 7) || a > 0x7fffffffffffull) return false;    // small numbers: a signature not as assumed
    void *const *vt = *(void *const *const *)p;
    void *const *lo = &g_vt[0][0];
    return (vt >= lo && vt < lo + VT_TYPES * VT_SLOTS) || vt == g_vt_def_ptr();
}
// While a bundle replays, every binding it changes is logged (the field and what it held, with that object's reference)
// so gx_defer.inl can put them back afterwards (bundle_undo)
struct BindUndo { GxObj **field; GxObj *was; bool counted; };   // counted: what is bound now took a reference
static thread_local std::vector<BindUndo> *g_bind_undo;
// A bundle that holds its objects (hold_list) is running: what it binds needs no reference of its own - the bundle keeps it
// for as long as it runs, and every one of its bindings is undone at its end. (Two atomic operations per binding.)
static thread_local bool g_bind_held;
static thread_local bool g_bind_free;             // a drawing thread's own state: plain pointers (gx_par.inl)
// the list whose objects are being collected on this run (gx_defer.inl: hold_list), and the list running now (for the log)
static std::vector<GxObj *> *g_hold;
static const GxCmdList *g_list_now;
static void late_use(GxObj *v) {
    int64_t n = __atomic_add_fetch(&g_late_uses, 1, __ATOMIC_RELAXED);
    if (n > 24) return;
    const GxCmdList *l = g_list_now;
    hlog("own: an object the game had released was bound again (%p, class %u, references %lld): %s, flags %x, finished %llu frames ago, run %llu times", (void *)v,
         (unsigned)v->cls, (long long)v->refs, l ? "by a command list" : "by the game itself", l ? l->flags : 0u,
         l ? (unsigned long long)(frames_now() - l->finished_frame) : 0ull, l ? (unsigned long long)l->runs : 0ull);
}
template <class T> static void set_ref(T *&slot, T *v) {
    if (g_bind_free) { if (slot != v && is_ours(v)) slot = v; return; }
    if (g_hold && v) g_hold->push_back((GxObj *)v);
    if (slot == v) return;
    if (!is_ours(v)) {
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8) {
            char site[96];
            where((uint64_t)__builtin_return_address(0), site, sizeof site);
            hlog("own: a binding got %p, not one of our objects (from %s) - ignored", (void *)v, site);
        }
        return;
    }
    if (g_bind_undo && g_bind_held) {
        if (v && v->dying) late_use(v);
        g_bind_undo->push_back({(GxObj **)&slot, slot, false});
        slot = v;
        return;
    }
    if (v) { if (v->dying) late_use(v); obj_addref(v); }
    T *old = slot;
    slot = v;
    if (g_bind_undo) g_bind_undo->push_back({(GxObj **)&slot, old, true});   // its reference goes with the log entry
    else if (old) obj_release(old);
}
// constants / resources of every stage put back some other way (after a bundle, after a list with restore)
static void binds_moved(RState *rs) { for (StageState &st : rs->st) { st.cb_rev++; st.srv_rev++; } }
static inline void bind_cb(RState *rs, int st, UINT slot, GxResource *b, UINT off, UINT num) {
    StageState &s = rs->st[st];
    if (s.cb[slot] != b || s.cb_off[slot] != off) s.cb_rev++;
    set_ref(s.cb[slot], b);
    s.cb_off[slot] = off;
    s.cb_num[slot] = num;
}
static RState *ctx_rs(GxContext *c) {
    if (!c->rs) { c->rs = new RState(); memset((void *)c->rs, 0, sizeof *c->rs); c->rs->sample_mask = 0xffffffff; }
    return c->rs;
}

// ---------------------------------------------------------------------------------------------------------------
// Pipelines
static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
static D3D12_PRIMITIVE_TOPOLOGY draw_topology(GxContext *c, D3D12_PRIMITIVE_TOPOLOGY_TYPE *type) {
    uint64_t ds = *(const uint64_t *)((const uint8_t *)c + 0x170);
    uint32_t hi = (uint32_t)(ds >> 32), prim = (hi >> 9) & 0x3f;
    D3D12_PRIMITIVE_TOPOLOGY t;
    switch (prim) {
    case 1: t = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; break;
    case 2: t = D3D_PRIMITIVE_TOPOLOGY_LINELIST; break;
    case 3: t = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
    case 6: t = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
    case 9: t = (D3D12_PRIMITIVE_TOPOLOGY)(33 + ((hi >> 20) & 0xff)); break;   // patch list, control points from bit 20
    case 10: t = D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ; break;
    case 11: t = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ; break;
    case 12: t = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ; break;
    case 13: t = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ; break;
    default: t = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
    }
    if (t == D3D_PRIMITIVE_TOPOLOGY_POINTLIST) *type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    else if (t == D3D_PRIMITIVE_TOPOLOGY_LINELIST || t == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP || t == D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ ||
             t == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ) *type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    else if (t >= 33) *type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    else *type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    return t;
}
#include "gx_link.inl"
static std::unordered_set<ID3D12PipelineState *> g_pso_null_slot;   // pipelines reading input slot LINK_NULL_SLOT
static D3D12_SHADER_BYTECODE bc(GxShader *s) { D3D12_SHADER_BYTECODE b = {s ? s->code : NULL, s ? s->len : 0}; return b; }
static bool g_exp_depth_always;                   // GUARDIANS_EXP=4 (test): the depth test of chosen draws off
static bool g_so_on;                              // GUARDIANS_SO_VS (dump frame): this draw's SV_Position streamed out
#include "gx_psocache.inl"
static std::string layout_text(const D3D12_INPUT_ELEMENT_DESC *e, UINT n) {
    std::string t;
    for (UINT i = 0; i < n && i < 20; i++) {
        char b[96];
        snprintf(b, sizeof b, "%s%s%u(f%u s%u o%u%s)", i ? " " : "", e[i].SemanticName ? e[i].SemanticName : "?", e[i].SemanticIndex, (unsigned)e[i].Format,
                 e[i].InputSlot, e[i].AlignedByteOffset, e[i].InputSlotClass ? " inst" : "");
        t += b;
    }
    return t;
}
static volatile int64_t g_draws_no_pso;
// indirect draws: arguments read by the CPU at the draw (drawn directly; dropped when they read 0), or left on the GPU
static volatile int64_t g_ind_cpu, g_ind_cpu_empty, g_ind_gpu, g_ind_shared;
// (diagnostic) the dropped ones' argument bytes, read again when the frame is presented: filled in after the draw?
struct IndDrop { const uint8_t *p; uint32_t n; };
static std::vector<IndDrop> g_ind_drops;
static int64_t g_ind_late_filled, g_ind_late_checked;
static int g_list_depth_now();                    // gx_defer.inl: command lists being replayed on this thread
static void bind_scan_ctx();
// the same for keys that live only in memory: a word a step (fnv's byte a step was 9% of the render thread)
static inline uint64_t kmix(uint64_t h, uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
// A pipeline's key: the game's objects (each shader by its bytecode as made for D3D12, the layout, the states) and the
// formats. The same objects always make the same description (gfx_desc), so the key names it.
static uint64_t gfx_key(const RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, const DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf, UINT samples,
                        bool so, bool depth_always) {
    uint64_t h = 1469598103934665603ull;
    h = fnv(h, &so, 1);
    for (int s = 0; s < 5; s++) { uint64_t k = rs->st[s].shader ? rs->st[s].shader->hash : 0; h = fnv(h, &k, 8); }
    if (rs->st[ST_GS].shader && rs->st[ST_GS].shader->so_hash) h = fnv(h, &rs->st[ST_GS].shader->so_hash, 8);   // (gx_so.inl)
    uint64_t lk = rs->layout ? rs->layout->hash : 0;
    h = fnv(h, &lk, 8);
    const void *states[3] = {rs->blend, rs->depth, rs->raster};
    for (auto *p : states) { uint64_t k = p ? ((const GxState *)p)->hash : 0; h = fnv(h, &k, 8); }
    h = fnv(h, &rs->sample_mask, 4);
    h = fnv(h, &ptype, 4);
    h = fnv(h, rtf, sizeof(DXGI_FORMAT) * nrt);
    h = fnv(h, &nrt, 4);
    h = fnv(h, &dsf, 4);
    h = fnv(h, &samples, 4);
    h = fnv(h, &depth_always, 1);
    return h;
}
static void so_desc(const GxShader *gs, D3D12_STREAM_OUTPUT_DESC &so);   // (gx_so.inl)
// Its D3D12 description. logs: 0 at a draw (with the draw's bindings), 1 made ahead by the cache's threads (the shader
// fixes only), 2 none.
static void gfx_desc(const RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, const DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf, UINT samples,
                     bool depth_always, D3D12_GRAPHICS_PIPELINE_STATE_DESC &d, GfxDescMem &m, int logs) {
    memset(&d, 0, sizeof d);
    d.pRootSignature = G.rs_gfx;
    d.VS = bc(rs->st[ST_VS].shader); d.HS = bc(rs->st[ST_HS].shader); d.DS = bc(rs->st[ST_DS].shader);
    d.GS = bc(rs->st[ST_GS].shader); d.PS = bc(rs->st[ST_PS].shader);
    so_desc(rs->st[ST_GS].shader, d.StreamOutput);   // a geometry shader made with stream output: its layout
    {   // the pixel shader reads inputs the vertex stage does not write (gx_link.inl)
        const GxShader *pre = rs->st[ST_GS].shader ? rs->st[ST_GS].shader : rs->st[ST_DS].shader ? rs->st[ST_DS].shader : rs->st[ST_VS].shader;
        std::string what;
        if (pre && rs->st[ST_PS].shader && ps_link_fix(pre, rs->st[ST_PS].shader, m.ps_linked, &what)) {
            d.PS.pShaderBytecode = m.ps_linked.data();
            d.PS.BytecodeLength = m.ps_linked.size();
            static volatile int32_t lg;
            if (logs < 2 && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 40)
                hlog("own: pixel shader %016llx reads %s, which %s %016llx does not write: read as 0%s", (unsigned long long)rs->st[ST_PS].shader->hash,
                     what.c_str(), pre == rs->st[ST_VS].shader ? "vertex shader" : "the last vertex stage", (unsigned long long)pre->hash,
                     logs == 1 ? " (a pipeline made ahead)" : "");
        }
    }
    // blend
    d.BlendState.AlphaToCoverageEnable = FALSE;
    d.BlendState.IndependentBlendEnable = FALSE;
    for (int i = 0; i < 8; i++) {
        D3D12_RENDER_TARGET_BLEND_DESC &b = d.BlendState.RenderTarget[i];
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD; b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    if (rs->blend) {
        const D3D11_BLEND_DESC *b = (const D3D11_BLEND_DESC *)rs->blend->desc;
        d.BlendState.AlphaToCoverageEnable = b->AlphaToCoverageEnable;
        d.BlendState.IndependentBlendEnable = b->IndependentBlendEnable;
        for (int i = 0; i < 8; i++) {
            const D3D11_RENDER_TARGET_BLEND_DESC &s = b->RenderTarget[b->IndependentBlendEnable ? i : 0];
            D3D12_RENDER_TARGET_BLEND_DESC &t = d.BlendState.RenderTarget[i];
            t.BlendEnable = s.BlendEnable; t.SrcBlend = (D3D12_BLEND)s.SrcBlend; t.DestBlend = (D3D12_BLEND)s.DestBlend;
            t.BlendOp = (D3D12_BLEND_OP)s.BlendOp; t.SrcBlendAlpha = (D3D12_BLEND)s.SrcBlendAlpha;
            t.DestBlendAlpha = (D3D12_BLEND)s.DestBlendAlpha; t.BlendOpAlpha = (D3D12_BLEND_OP)s.BlendOpAlpha;
            t.RenderTargetWriteMask = s.RenderTargetWriteMask;
        }
    }
    d.SampleMask = rs->sample_mask;
    // rasterizer
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    d.RasterizerState.DepthClipEnable = TRUE;
    if (rs->raster) {
        const D3D11_RASTERIZER_DESC *r = (const D3D11_RASTERIZER_DESC *)rs->raster->desc;
        d.RasterizerState.FillMode = (D3D12_FILL_MODE)r->FillMode; d.RasterizerState.CullMode = (D3D12_CULL_MODE)r->CullMode;
        d.RasterizerState.FrontCounterClockwise = r->FrontCounterClockwise; d.RasterizerState.DepthBias = r->DepthBias;
        d.RasterizerState.DepthBiasClamp = r->DepthBiasClamp; d.RasterizerState.SlopeScaledDepthBias = r->SlopeScaledDepthBias;
        if (dsf == DXGI_FORMAT_D16_UNORM) d.RasterizerState.SlopeScaledDepthBias *= shadow_scale();   // (the live shadow maps)
        d.RasterizerState.DepthClipEnable = r->DepthClipEnable; d.RasterizerState.MultisampleEnable = r->MultisampleEnable;
        d.RasterizerState.AntialiasedLineEnable = r->AntialiasedLineEnable;
    }
    // depth-stencil (same layout in D3D11 and D3D12)
    d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.DepthStencilState.StencilReadMask = d.DepthStencilState.StencilWriteMask = 0xff;
    D3D12_DEPTH_STENCILOP_DESC so = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace = so;
    if (rs->depth) memcpy(&d.DepthStencilState, rs->depth->desc, sizeof d.DepthStencilState);
    if (depth_always) d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    if (dsf == DXGI_FORMAT_UNKNOWN) { d.DepthStencilState.DepthEnable = FALSE; d.DepthStencilState.StencilEnable = FALSE; }
    // input layout
    if (rs->layout && !rs->layout->elems.empty()) {
        d.InputLayout.pInputElementDescs = (const D3D12_INPUT_ELEMENT_DESC *)rs->layout->elems.data();
        d.InputLayout.NumElements = (UINT)rs->layout->elems.size();
    }
    std::vector<D3D12_INPUT_ELEMENT_DESC> &ie = m.ie;  // vertex shader inputs the layout does not provide: read 0 (gx_link.inl)
    std::vector<SigElem> vin;
    if (rs->st[ST_VS].shader && sig_of(rs->st[ST_VS].shader, true, vin)) {
        std::string what;
        UINT added = 0;
        for (const SigElem &e : vin) {
            if (e.sysval) continue;                    // SV_VertexID, SV_InstanceID: made by the input assembler
            bool have = false;
            for (UINT i = 0; i < d.InputLayout.NumElements && !have; i++)
                have = d.InputLayout.pInputElementDescs[i].SemanticIndex == e.index && !_stricmp(d.InputLayout.pInputElementDescs[i].SemanticName, e.name);
            if (have) continue;
            if (ie.empty()) ie.assign(d.InputLayout.pInputElementDescs, d.InputLayout.pInputElementDescs + d.InputLayout.NumElements);
            m.names.push_back(e.name);
            D3D12_INPUT_ELEMENT_DESC x = {NULL, e.index, e.comptype == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : e.comptype == 2 ? DXGI_FORMAT_R32G32B32A32_SINT
                                          : DXGI_FORMAT_R32G32B32A32_FLOAT, LINK_NULL_SLOT, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
            ie.push_back(x);
            added++;
            char b[80];
            snprintf(b, sizeof b, "%s%s%u", what.empty() ? "" : ", ", e.name, e.index);
            what += b;
        }
        if (!ie.empty()) {
            for (UINT i = 0, k = 0; i < ie.size(); i++)    // the added elements' names (kept in m, set once all are in)
                if (!ie[i].SemanticName) ie[i].SemanticName = m.names[k++].c_str();
            d.InputLayout.pInputElementDescs = ie.data();
            d.InputLayout.NumElements = (UINT)ie.size();
            static volatile int32_t lg;
            if (logs < 2 && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 40) {
                hlog("own: vertex shader %016llx reads %s, which its input layout (%u elements) does not provide: read as 0%s",
                     (unsigned long long)rs->st[ST_VS].shader->hash, what.c_str(), (unsigned)(ie.size() - added), logs == 1 ? " (a pipeline made ahead)" : "");
                std::string vt;
                for (const SigElem &e : vin) { char b[64]; snprintf(b, sizeof b, "%s%s%u", vt.empty() ? "" : " ", e.name, e.index); vt += b; }
                hlog("own:   its inputs: %s; the layout %p: %s", vt.c_str(), (void *)rs->layout,
                     layout_text(ie.data(), (UINT)(ie.size() - added)).c_str());
                if (logs == 0) {
                    hlog("own:   drawn %s (recorded at game+0x%llx); VB strides %u %u %u %u; PS %016llx",
                         g_list_depth_now() ? "from a command list" : "directly", g_list_depth_now() ?
                         (unsigned long long)(g_replay_ra >= 0x140000000ull ? g_replay_ra - 0x140000000ull : g_replay_ra) : 0ull,
                         rs->vb_stride[0], rs->vb_stride[1], rs->vb_stride[2], rs->vb_stride[3],
                         rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
                    if (rs->layout) hlog("own:   the layout was made with the input signature: %s", rs->layout->made_sig.c_str());
                    if (lg <= 12) { hlog("own:   the last binding events on the immediate context:"); bind_dump(); bind_scan_ctx(); }
                }
            }
        }
    }
    d.PrimitiveTopologyType = ptype;
    d.NumRenderTargets = nrt;
    for (UINT i = 0; i < nrt; i++) d.RTVFormats[i] = rtf[i];
    d.DSVFormat = dsf;
    d.SampleDesc.Count = samples ? samples : 1;
}
static ID3D12PipelineState *gfx_pso_find(RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf, UINT samples) {
    uint64_t h = gfx_key(rs, ptype, rtf, nrt, dsf, samples, g_so_on, g_exp_depth_always);
    auto it = G.psos.find(h);
    if (it != G.psos.end()) return it->second;
    bool plain = !g_so_on && !g_exp_depth_always;   // (the test switches' pipelines are not kept)
    const SlScope slow(SL_PSO);
    ID3D12PipelineState *pre = NULL;
    bool ns = false;
    uint64_t check = 0;
    bool have = plain && pc_take(h, &pre, &ns, &check);   // made ahead at start (gx_psocache.inl)
    if (have && !check) {                          // from a recipe: these objects through this engine
        if (ns) g_pso_null_slot.insert(pre);
        G.psos[h] = pre;
        return pre;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
    GfxDescMem m;
    gfx_desc(rs, ptype, rtf, nrt, dsf, samples, g_exp_depth_always, d, m, 0);
    if (have) {                                    // from the first cache format: only while its description is this engine's
        if (pc_desc_hash(d) == check) {
            pc_note_gfx(h, rs, ptype, rtf, nrt, dsf, samples);   // (now a recipe)
            if (ns) g_pso_null_slot.insert(pre);
            G.psos[h] = pre;
            return pre;
        }
        pre->Release();
        pc_stale();
    }
    const std::vector<D3D12_INPUT_ELEMENT_DESC> &ie = m.ie;
    ID3D12PipelineState *p = NULL;
    static D3D12_SO_DECLARATION_ENTRY so_entry = {0, "SV_POSITION", 0, 0, 4, 0};
    static UINT so_stride = 16;
    if (g_so_on) { d.StreamOutput.pSODeclaration = &so_entry; d.StreamOutput.NumEntries = 1; d.StreamOutput.pBufferStrides = &so_stride;
                   d.StreamOutput.NumStrides = 1; d.StreamOutput.RasterizedStream = 0; }
    HRESULT hr = d.VS.pShaderBytecode ? G.d3d->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), (void **)&p) : E_INVALIDARG;
    if (FAILED(hr)) {
        p = NULL;
        G.pso_failed++;
        if (G.pso_failed <= 24)
            hlog("own: graphics pipeline failed hr=0x%08lx (VS %p %zu B, PS %p, GS %p, HS %p, DS %p, layout %u elements, %u RT fmt %u, DSV %u, topology type %u)",
                 (unsigned long)hr, (void *)rs->st[ST_VS].shader, rs->st[ST_VS].shader ? rs->st[ST_VS].shader->len : 0,
                 (void *)rs->st[ST_PS].shader, (void *)rs->st[ST_GS].shader, (void *)rs->st[ST_HS].shader, (void *)rs->st[ST_DS].shader,
                 d.InputLayout.NumElements, nrt, nrt ? (unsigned)rtf[0] : 0, (unsigned)dsf, (unsigned)ptype);
        if (G.pso_failed <= 24)
            hlog("own:   its layout: %s; VS %016llx PS %016llx", layout_text(d.InputLayout.pInputElementDescs, d.InputLayout.NumElements).c_str(),
                 rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull,
                 rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
        if (G.pso_failed <= 24) {                  // its shaders, for offline reading (git-ignored dump folder)
            CreateDirectoryW(std::wstring(g_dir).append(L"data\\logs\\dump").c_str(), NULL);
            for (int k = 0; k < 2; k++) {
                GxShader *sh = rs->st[k ? ST_PS : ST_VS].shader;
                if (!sh) continue;
                wchar_t path[MAX_PATH + 64];
                swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\fail-%ls-%016llx.dxbc", g_dir, k ? L"ps" : L"vs", (unsigned long long)sh->hash);
                FILE *f = _wfopen(path, L"wb");
                if (f) { fwrite(sh->code, 1, sh->len, f); fclose(f); }
            }
        }
    } else {
        G.pso_made++;
        if (plain) pc_note_gfx(h, rs, ptype, rtf, nrt, dsf, samples);   // a recipe for the next start
    }
    if (p && !ie.empty()) g_pso_null_slot.insert(p);
    G.psos[h] = p;
    return p;
}
// The same inputs mixed quickly, and the answers kept: gfx_key is the key of the cache file (it must stay as it is), and
// took longer to make than everything else here. ns: does the pipeline read LINK_NULL_SLOT.
struct PsoQuick { uint64_t key; ID3D12PipelineState *p; bool ns; };
static PsoQuick g_pso_quick[16384];
static inline PsoQuick *pso_quick(uint64_t h) {   // the pipeline's entry, or NULL
    const uint32_t at = (uint32_t)(h ^ h >> 32);
    for (uint32_t k = 0; k < 4; k++) { PsoQuick &e = g_pso_quick[(at + k) & 16383]; if (e.key == h && e.p) return &e; }
    return NULL;
}
static uint64_t pso_quick_key(const RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, const DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf, UINT samples) {
    uint64_t h = kmix(0x70736f2066617374ull, (uint64_t)ptype | (uint64_t)nrt << 8 | (uint64_t)dsf << 16 | (uint64_t)samples << 32 | (uint64_t)g_so_on << 48 | (uint64_t)g_exp_depth_always << 49);
    for (int s = 0; s < 5; s++) h = kmix(h, rs->st[s].shader ? rs->st[s].shader->hash : 0);
    if (rs->st[ST_GS].shader) h = kmix(h, rs->st[ST_GS].shader->so_hash);
    h = kmix(h, rs->layout ? rs->layout->hash : 0);
    h = kmix(h, rs->blend ? rs->blend->hash : 0);
    h = kmix(h, rs->depth ? rs->depth->hash : 0);
    h = kmix(h, rs->raster ? rs->raster->hash : 0);
    h = kmix(h, rs->sample_mask);
    for (UINT i = 0; i < nrt; i++) h = kmix(h, (uint64_t)rtf[i]);
    return h;
}
static ID3D12PipelineState *gfx_pso(RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf, UINT samples, bool *ns) {
    const uint64_t h = pso_quick_key(rs, ptype, rtf, nrt, dsf, samples);
    if (const PsoQuick *e = pso_quick(h)) { *ns = e->ns; return e->p; }
    ID3D12PipelineState *p = gfx_pso_find(rs, ptype, rtf, nrt, dsf, samples);
    *ns = p && g_pso_null_slot.count(p);
    if (p) {
        const uint32_t at = (uint32_t)(h ^ h >> 32);
        uint32_t k = 0;
        while (k < 4 && g_pso_quick[(at + k) & 16383].p) k++;
        g_pso_quick[(at + (k < 4 ? k : (at >> 14) & 3)) & 16383] = PsoQuick{h, p, *ns};
    }
    return p;
}
static ID3D12PipelineState *cs_pso(GxShader *cs) {
    if (!cs) return NULL;
    uint64_t h = fnv(0xc0ffee, &cs->hash, 8);       // (the bytecode as made for D3D12: nothing else in its description)
    auto it = G.psos.find(h);
    if (it != G.psos.end()) return it->second;
    const SlScope slow(SL_PSO);
    {
        ID3D12PipelineState *pre = NULL; bool ns = false; uint64_t check = 0;
        if (pc_take(h, &pre, &ns, &check)) { pc_note_cs(h, cs); G.psos[h] = pre; return pre; }
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = G.rs_cs;
    d.CS = bc(cs);
    ID3D12PipelineState *p = NULL;
    HRESULT hr = G.d3d->CreateComputePipelineState(&d, __uuidof(ID3D12PipelineState), (void **)&p);
    if (FAILED(hr)) {
        p = NULL;
        G.pso_failed++;
        if (G.pso_failed <= 24) hlog("own: compute pipeline failed hr=0x%08lx (CS %p, %zu bytes)", (unsigned long)hr, (void *)cs, cs->len);
    } else {
        G.pso_made++;
        pc_note_cs(h, cs);
    }
    G.psos[h] = p;
    return p;
}

// ---------------------------------------------------------------------------------------------------------------
// Binding at draw / dispatch time
// A buffer's contents for this draw: a copy in the upload ring (small, CPU-written) or the buffer itself.
// GUARDIANS_PROF=2: the buffer copies by use (vertex / index / shader resource / other) and memory (title / ours): bytes, copies,
// and bytes the same as that buffer window's last copy this frame
static uint64_t g_sn_bytes[4][2], g_sn_n[4][2], g_sn_same[4][2];
static std::unordered_map<uint64_t, uint64_t> g_sn_last;
static uint64_t g_sn_frame;
// GUARDIANS_PROF=2: whether the game changes bytes after the draw that copied them, before the frame ends (if it never
// does, the copies could be made later, off the game's thread): each copy's source hashed again at the present
struct LateSrc { const uint8_t *p; uint64_t n, h; int kind; const GxResource *r; uint32_t version; };   // kind: 0 title vertex/index, 1 title constants, 2 our (Map) constants
static std::vector<LateSrc> g_late_src;
static uint64_t g_late_bytes[3], g_late_changed[3], g_late_n[3], g_late_cn[3];
// GUARDIANS_LATE_CHECK=1 (diagnostic): the same without the rest of GUARDIANS_PROF=2, every 5 s in the log: does the game
// write a draw's constants or vertices after it has issued it? (The console's GPU reads them later; here they are copied
// when the draw is recorded.) Constants of 2 KiB and more are left out: their windows reach past what is written.
static bool late_check_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_LATE_CHECK", v, sizeof v) && v[0] == '1'; }
    return on == 1;
}
static void late_src_note(const uint8_t *p, uint64_t n, int kind, const GxResource *r = NULL) {
    if ((g_prof_on < 2 && !late_check_on()) || g_late_src.size() > 200000) return;
    if (late_check_on() && kind && n >= 2048) return;
    g_late_src.push_back({p, n, bytes_hash(p, n), kind, r, r ? r->version : 0});
}
static void late_src_check() {
    if (g_prof_on < 2 && !late_check_on()) return;
    for (const LateSrc &x : g_late_src) {
        if (x.r && x.r->version != x.version) continue;   // (mapped again since: its next contents)
        uint64_t h = bytes_hash(x.p, x.n);
        g_late_bytes[x.kind] += x.n; g_late_n[x.kind]++;
        if (h != x.h) {
            g_late_changed[x.kind] += x.n; g_late_cn[x.kind]++;
            static int lg;
            if (late_check_on() && lg++ < 24)
                hlog("own: late check: %s at %p (%llu B) changed between its draw and the frame's end (frame %llu)", x.kind == 0 ? "vertices / indices" : x.kind == 1 ? "title constants" : "mapped constants",
                     (const void *)x.p, (unsigned long long)x.n, (unsigned long long)G.frames);
        }
    }
    g_late_src.clear();
    static uint64_t told;
    if (late_check_on() && G.frames >= told + 600) {
        told = G.frames;
        hlog("own: late check: vertices / indices %llu of %llu changed after their draw, title constants %llu of %llu, mapped constants %llu of %llu",
             (unsigned long long)g_late_cn[0], (unsigned long long)g_late_n[0], (unsigned long long)g_late_cn[1], (unsigned long long)g_late_n[1],
             (unsigned long long)g_late_cn[2], (unsigned long long)g_late_n[2]);
    }
}
static void snap_census(GxResource *r, uint64_t off, uint64_t n, D3D12_RESOURCE_STATES st) {
    int u = st == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER ? 0 : st == D3D12_RESOURCE_STATE_INDEX_BUFFER ? 1 : st == D3D12_RESOURCE_STATE_GENERIC_READ ? 2 : 3;
    int m = r->addr ? 0 : 1;
    g_sn_bytes[u][m] += n; g_sn_n[u][m]++;
    if (g_sn_frame != G.frames) { g_sn_last.clear(); g_sn_frame = G.frames; }
    uint64_t key = (uint64_t)(uintptr_t)r * 0x9E3779B97F4A7C15ull ^ off * 0xC2B2AE3D27D4EB4Full ^ n;
    uint64_t h = bytes_hash(res_cpu(r) + off, n);
    auto it = g_sn_last.find(key);
    if (it != g_sn_last.end() && it->second == h) g_sn_same[u][m] += n;
    g_sn_last[key] = h;
}
static void snap_census_log(uint64_t frames) {
    static uint64_t lb[4][2], ln[4][2], ls[4][2];
    static const char *const U[4] = {"vertex", "index", "shader resource", "other"};
    for (int u = 0; u < 4; u++)
        for (int m = 0; m < 2; m++) {
            if (g_sn_n[u][m] == ln[u][m]) continue;
            hlog("own: prof buffer copies, %s, %s memory: %.0f a frame, %.2f MB (%.2f MB the same as their last copy)", U[u], m ? "our" : "title",
                 (double)(g_sn_n[u][m] - ln[u][m]) / frames, (double)(g_sn_bytes[u][m] - lb[u][m]) / frames / 1048576.0,
                 (double)(g_sn_same[u][m] - ls[u][m]) / frames / 1048576.0);
        }
    memcpy(lb, g_sn_bytes, sizeof lb); memcpy(ln, g_sn_n, sizeof ln); memcpy(ls, g_sn_same, sizeof ls);
}
// Vertex and index data in the title's memory is copied once a frame (a mesh is drawn in the depth, shadow and color passes:
// in several command lists). GUARDIANS_SNAP_FRAME=0: once a list, as before. GUARDIANS_SNAP_CHECK=1 (diagnostic): the
// bytes of every repeated copy compared with the frame's first one, counted in the log.
static bool snap_frame_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_SNAP_FRAME", v, sizeof v) && v[0] == '0'); }
    return on == 1;
}
static void snap_check(uint64_t key, const uint8_t *p, uint64_t n, bool hit) {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_SNAP_CHECK", v, sizeof v) && v[0] == '1'; }
    if (!on) return;
    static std::unordered_map<uint64_t, uint64_t> seen;
    static uint64_t frame = ~0ull, n_new, b_new, n_rep, b_rep, n_bad, b_bad, n_hit, logged;
    if (frame != G.frames) { frame = G.frames; seen.clear(); }
    uint64_t h = bytes_hash(p, n);
    auto ins = seen.try_emplace(key, h);
    if (hit) n_hit++;
    if (ins.second) { n_new++; b_new += n; }
    else {
        n_rep++; b_rep += n;
        if (ins.first->second != h) { n_bad++; b_bad += n; ins.first->second = h; }
    }
    if (G.frames >= logged + 300) {
        logged = G.frames;
        hlog("own: snap check: vertex / index windows: first of their frame %llu (%llu MB), again in it %llu (%llu MB; %llu from the cache), of those changed since: %llu (%llu KB)",
             (unsigned long long)n_new, (unsigned long long)(b_new >> 20), (unsigned long long)n_rep, (unsigned long long)(b_rep >> 20), (unsigned long long)n_hit,
             (unsigned long long)n_bad, (unsigned long long)(b_bad >> 10));
    }
}
static bool buffer_address(DList *l, GxResource *r, uint64_t offset, uint64_t want, D3D12_GPU_VIRTUAL_ADDRESS *va,
                           uint64_t *size, D3D12_RESOURCE_STATES state) {
    if (!r || r->dim != 1) return false;
    uint64_t n = r->bd.ByteWidth > offset ? r->bd.ByteWidth - offset : 0;
    if (want && want < n) n = want;
    if (!n) return false;
    GpuRes *g = r->g;
    // GUARDIANS_VB_RESIDENT=1 (test): vertex and index data in the title's memory, 2 KiB and up, kept on the GPU, its pages
    // looked at once per command list and only the changed ones sent, instead of a copy per list.
    static int resident = -1;                     // (measured 2026-11-24: ring 77 -> 46 MB a frame, CPU the same, GPU 7.5 -> 8.8 ms: off)
    if (resident < 0) { char v[8]; resident = env_get("GUARDIANS_VB_RESIDENT", v, sizeof v) && v[0] == '1' ? 1 : 0; }
    bool keep = resident && r->addr && n >= 2048 && (!g || !g->gpu_written) &&
                (state == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER || state == D3D12_RESOURCE_STATE_INDEX_BUFFER);
    if (!keep && (!g || !g->gpu_written) && !so_live(g) && !r->own_shared && r->bd.ByteWidth <= SNAPSHOT_MAX) {   // (shared args: read live)
        uint64_t key = kmix(kmix(kmix(kmix(1469598103934665603ull, (uint64_t)r), offset), n), r->version);
        uint64_t hit;
        const bool geo = r->addr && (state == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER || state == D3D12_RESOURCE_STATE_INDEX_BUFFER);
        SnapCache &cache = geo && snap_frame_on() ? g_snap_frame : g_snap_cache;
        const bool found = cache.find(key, &hit);
        if (geo) snap_check(key, res_cpu(r) + offset, n, found);
        if (found) { *va = G.ring_gpu + hit; *size = n; return true; }
        PROF(PB_SNAP);
        if (g_prof_on > 1) { snap_census(r, offset, n, state); if (r->addr) late_src_note(res_cpu(r) + offset, n, 0); }
        uint64_t o = ring_alloc(n, 256);
        if (r->addr && copy_later() && (state == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER || state == D3D12_RESOURCE_STATE_INDEX_BUFFER))
            cp_add(G.ring_cpu + o, res_cpu(r) + offset, n, g_prof_on > 1 ? bytes_hash(res_cpu(r) + offset, n) | 1 : 0);
        else title_snapshot(G.ring_cpu + o, res_cpu(r) + offset, n, r->addr != 0);
        chk_ring(o, n, res_cpu(r) + offset);
        if (!offset) late_note(r, o, n);
        cache.put(key, o);
        *va = G.ring_gpu + o;
        *size = n;
        G.snapshots++;
        G.snap_bytes += n;
        return true;
    }
    g = res_gpu(r);
    if (!g->r) return false;
    res_upload_q(l, r);
    // Vertex and index windows of a large buffer: looked at (its pages hashed) at their first use in the frame, as the small
    // ones are copied once a frame; the bytes a window was drawn with do not change before the frame is over.
    const bool win = !keep && r->addr && !g->gpu_written && snap_frame_on() &&
                     (state == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER || state == D3D12_RESOURCE_STATE_INDEX_BUFFER);
    uint64_t wkey = 0, whit;
    if (win) {
        wkey = kmix(kmix(kmix(kmix(0x77696e646f77ull, (uint64_t)r), offset), n), r->version);
        const bool seen = g_snap_frame.find(wkey, &whit);
        snap_check(wkey, res_cpu(r) + offset, n, seen);
        if (seen) wkey = 0;
    }
    if (!win || (wkey && !geo_late(r, g, offset, n))) res_sync_buffer(l, r, offset, n, keep);
    if (wkey) g_snap_frame.put(wkey, 0);
    res_barrier(l, g, state);
    *va = g->r->GetGPUVirtualAddress() + offset;
    *size = n;
    return true;
}
// A small CPU-written buffer's window for a draw that reads only bytes [lo, hi) of it (vertex streams: the vertices or
// instances the draw fetches): ring room for [0, hi), only [lo, hi) copied. Same addresses as the whole window, so the
// draw's parameters (and SV_VertexID) stay as they are. Returns false when the buffer is not a snapshot one.
static bool buffer_address_range(DList *l, GxResource *r, uint64_t offset, uint64_t lo, uint64_t hi, D3D12_GPU_VIRTUAL_ADDRESS *va, uint64_t *size) {
    if (!r || r->dim != 1) return false;
    GpuRes *g = r->g;
    if ((g && g->gpu_written) || so_live(g) || r->bd.ByteWidth > SNAPSHOT_MAX) return false;
    uint64_t total = r->bd.ByteWidth > offset ? r->bd.ByteWidth - offset : 0;
    if (hi > total) hi = total;
    if (lo >= hi) return false;
    uint64_t key = kmix(kmix(kmix(kmix(kmix(0x7672616e67650001ull, (uint64_t)r), offset), lo), hi), r->version);
    uint64_t hit;
    SnapCache &cache = r->addr && snap_frame_on() ? g_snap_frame : g_snap_cache;
    const bool found = cache.find(key, &hit);
    if (r->addr) snap_check(key, res_cpu(r) + offset + lo, hi - lo, found);
    if (found) { *va = G.ring_gpu + hit; *size = hi; return true; }
    PROF(PB_SNAP);
    uint64_t o = ring_alloc(hi, 256);
    if (r->addr) late_src_note(res_cpu(r) + offset + lo, hi - lo, 0, r);
    if (r->addr && copy_later())                  // vertex data in the title's memory: copied by the worker
        cp_add(G.ring_cpu + o + lo, res_cpu(r) + offset + lo, hi - lo, g_prof_on > 1 ? bytes_hash(res_cpu(r) + offset + lo, hi - lo) | 1 : 0);
    else title_snapshot(G.ring_cpu + o + lo, res_cpu(r) + offset + lo, hi - lo, r->addr != 0);
    chk_ring(o, hi, res_cpu(r) + offset, lo);
    cache.put(key, o);
    *va = G.ring_gpu + o;
    *size = hi;
    G.snapshots++;
    G.snap_bytes += hi - lo;
    return true;
}
// the lowest and highest index of a draw's indices (16 or 32 bit); false if a strip's cut value is among them
__attribute__((target("avx2"))) static bool index_range_avx2(const uint8_t *p, uint64_t count, bool wide, uint32_t *mn, uint32_t *mx) {
    uint64_t i = 0;
    if (!wide) {
        const uint16_t *q = (const uint16_t *)p;
        __m256i vmn = _mm256_set1_epi16(-1), vmx = _mm256_setzero_si256();
        for (; i + 16 <= count; i += 16) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(q + i));
            vmn = _mm256_min_epu16(vmn, v); vmx = _mm256_max_epu16(vmx, v);
        }
        alignas(32) uint16_t a[16], b[16];
        _mm256_store_si256((__m256i *)a, vmn); _mm256_store_si256((__m256i *)b, vmx);
        uint32_t lo = 0xffff, hi = 0;
        for (int k = 0; k < 16; k++) { if (a[k] < lo) lo = a[k]; if (b[k] > hi) hi = b[k]; }
        if (i == 0) { lo = 0xffff; hi = 0; }
        for (; i < count; i++) { uint32_t v = q[i]; if (v < lo) lo = v; if (v > hi) hi = v; }
        *mn = lo; *mx = hi;
        return hi != 0xffff;
    }
    const uint32_t *q = (const uint32_t *)p;
    __m256i vmn = _mm256_set1_epi32(-1), vmx = _mm256_setzero_si256();
    for (; i + 8 <= count; i += 8) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(q + i));
        vmn = _mm256_min_epu32(vmn, v); vmx = _mm256_max_epu32(vmx, v);
    }
    alignas(32) uint32_t a[8], b[8];
    _mm256_store_si256((__m256i *)a, vmn); _mm256_store_si256((__m256i *)b, vmx);
    uint32_t lo = 0xffffffffu, hi = 0;
    for (int k = 0; k < 8; k++) { if (a[k] < lo) lo = a[k]; if (b[k] > hi) hi = b[k]; }
    if (i == 0) { lo = 0xffffffffu; hi = 0; }
    for (; i < count; i++) { uint32_t v = q[i]; if (v < lo) lo = v; if (v > hi) hi = v; }
    *mn = lo; *mx = hi;
    return hi != 0xffffffffu;
}
static GpuRes *g_cur_dsv;                         // the draw's depth buffer (also sampled: read-only depth)
static bool g_dsv_shadow;                         // ... written and sampled: the shaders read its shadow copy
static void raw_barrier(DList *l, ID3D12Resource *r, D3D12_RESOURCE_STATES &cur, D3D12_RESOURCE_STATES want) {
    if (cur == want) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter = want;
    l->ResourceBarrier(1, &b);
    gp_bar(l, r, cur, want);
    g_gp_barriers++;
    cur = want;
}
static ID3D12Resource *depth_shadow(DList *l, GpuRes *g) {
    if (!g || !g->r) return NULL;
    if (!g->shadow) {
        D3D12_RESOURCE_DESC d = g->r->GetDesc();
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                  __uuidof(ID3D12Resource), (void **)&g->shadow))) {
            g->shadow = NULL;
            return NULL;
        }
        g->shadow_state = D3D12_RESOURCE_STATE_COPY_DEST;
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: depth buffer %p sampled while it is written: its shaders read a copy (%llux%u)", (void *)g->r, (unsigned long long)d.Width, d.Height);
    }
    if (g->shadow_epoch != g->depth_epoch) {
        res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
        raw_barrier(l, g->shadow, g->shadow_state, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyResource(g->shadow, g->r);
        g_gp_depth++;
        g_ncp[4]++;
        g->shadow_epoch = g->depth_epoch;
        G.depth_copies++;
    }
    raw_barrier(l, g->shadow, g->shadow_state,
                (D3D12_RESOURCE_STATES)(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
    return g->shadow;
}
// Constants the GPU wrote, bound at an offset that is not 256-aligned: copied on the GPU into this scratch (default
// heap, a ring; each use goes through COPY_DEST, so a reuse waits for the reads before it)
static ID3D12Resource *g_cbs;
static D3D12_RESOURCE_STATES g_cbs_state;
// The shared draw-argument buffers are system memory, and the GPU's front end read every draw's 20 bytes over PCIe (14000 draws
// a frame in heavy scenes). The draws read a copy in video memory, made by the GPU once per submission and again after the GPU
// wrote the buffer. It runs after everything in the submission was recorded, so it has what the CPU wrote for those draws.
// GUARDIANS_ARGS_VRAM=0: read where they are.
static volatile int64_t g_args_copies;
static bool args_vram_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_ARGS_VRAM", v, sizeof v) && v[0] == '0'); }
    return on && g_ab;
}
static inline bool args_ready(const GpuRes *g) { return g->args && g->args_epoch == g->wepoch && g->args_gen == G.list_gen; }
static bool args_local(DList *l, const GxResource *r, GpuRes *g) {
    if (!r->own_shared || !g || !g->r || !g->shared || !args_vram_on()) return false;
    if (args_ready(g)) return true;
    const uint64_t n = g->r->GetDesc().Width;
    if (!g->args) {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = n; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource),
                                                  (void **)&g->args))) { g->args = NULL; return false; }
        g->args_state = D3D12_RESOURCE_STATE_COMMON;
    }
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    raw_barrier(l, g->args, g->args_state, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyBufferRegion(g->args, 0, g->r, 0, n);
    raw_barrier(l, g->args, g->args_state, D3D12_RESOURCE_STATE_GENERIC_READ);
    g->args_epoch = g->wepoch;
    g->args_gen = G.list_gen;
    g_args_copies++;
    return true;
}
static uint64_t g_cbs_head;
static const uint64_t CBS_CAP = 8ull << 20;
// Constants the GPU wrote, bound at an offset D3D12 cannot bind (not a multiple of 256; Halo's are multiples of 4): the
// buffer's 64 shifted copies (GpuRes::shift), made at the first such use after the GPU wrote it - one set of barriers -
// instead of a copy and three barriers per draw (two GPU-culled 64 KiB buffers: ~800 draws a frame, most of the
// frame's ~2400 barriers). Buffers up to 64 KiB. GUARDIANS_SHIFT_CBV=0: a copy per draw (cbs_copy).
static bool shift_cbv_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = env_get("GUARDIANS_SHIFT_CBV", v, sizeof v) && v[0] == '0' ? 0 : 1; }
    return on == 1;
}
static bool shift_cbv(DList *l, GpuRes *g, uint64_t off, uint64_t n, D3D12_GPU_VIRTUAL_ADDRESS *va) {
    if (!shift_cbv_on() || !g->buffer || g->shared || g->bytes > (64u << 10) || (off & 3) || off + n > g->bytes) return false;
    const uint64_t slot = (g->bytes + 512 + 255) & ~255ull;
    if (!g->shift) {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = slot * 64; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource),
                                                  (void **)&g->shift))) { g->shift = NULL; return false; }
        g->shift_state = D3D12_RESOURCE_STATE_COMMON;
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: constants the GPU writes, bound at 4-byte offsets (buffer %p, %llu B): 64 shifted copies (%llu KiB)", (void *)g->r,
                 (unsigned long long)g->bytes, (unsigned long long)(slot * 64 >> 10));
    }
    if (g->shift_epoch != g->wepoch) {
        res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
        raw_barrier(l, g->shift, g->shift_state, D3D12_RESOURCE_STATE_COPY_DEST);
        for (uint64_t k = 0; k < 64; k++) l->CopyBufferRegion(g->shift, k * slot + 4 * k, g->r, 0, g->bytes);
        raw_barrier(l, g->shift, g->shift_state, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        g->shift_epoch = g->wepoch;
    }
    uint64_t sft = (256 - (off & 255)) & 255;     // the copy where offset off lands on a 256-byte boundary
    *va = g->shift->GetGPUVirtualAddress() + (sft / 4) * slot + sft + off;
    return true;
}
// GUARDIANS_PROF=2: the buffers behind the copies of constants at odd offsets
struct CbsTop { uint64_t n, bytes; GxResource *r; uint32_t offs_seen; uint64_t last_off; };
static std::unordered_map<GpuRes *, CbsTop> g_cbs_top;
static void cbs_census(GxResource *r, uint64_t off, uint64_t n) {
    CbsTop &t = g_cbs_top[r->g];
    t.n++; t.bytes += n; t.r = r;
    if (t.last_off != off) t.offs_seen++;
    t.last_off = off;
}
static void cbs_census_log(uint64_t frames) {
    std::vector<std::pair<GpuRes *, CbsTop>> v(g_cbs_top.begin(), g_cbs_top.end());
    std::sort(v.begin(), v.end(), [](const std::pair<GpuRes *, CbsTop> &a, const std::pair<GpuRes *, CbsTop> &b) { return a.second.n > b.second.n; });
    for (size_t k = 0; k < v.size() && k < 6; k++) {
        const CbsTop &t = v[k].second;
        GxResource *r = t.r;
        hlog("own: prof odd-offset constants %zu: %.0f copies a frame (%.1f KB each) from buffer %p at %llx (%u B, bind 0x%x, usage %u, misc 0x%x, shared %d), offset changed %.0f times a frame, last %llu",
             k, t.n / (double)frames, t.n ? t.bytes / 1024.0 / t.n : 0.0, (void *)r, (unsigned long long)r->addr, r->bd.ByteWidth, r->bd.BindFlags, r->bd.Usage,
             r->bd.MiscFlags, (int)v[k].first->shared, t.offs_seen / (double)frames, (unsigned long long)t.last_off);
    }
    g_cbs_top.clear();
}
static bool cbs_copy(DList *l, GpuRes *src, uint64_t off, uint64_t n, D3D12_GPU_VIRTUAL_ADDRESS *va) {
    if (!g_cbs) {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = CBS_CAP; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&g_cbs))) {
            g_cbs = NULL;
            return false;
        }
        g_cbs_state = D3D12_RESOURCE_STATE_COMMON;
    }
    uint64_t size = (n + 255) & ~255ull;
    if (off + n > src->bytes) return false;
    if (g_cbs_head + size > CBS_CAP) g_cbs_head = 0;
    uint64_t o = g_cbs_head;
    g_cbs_head += size;
    res_barrier(l, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_cbs; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (g_cbs_state != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition.StateBefore = g_cbs_state; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        l->ResourceBarrier(1, &b);
    }
    l->CopyBufferRegion(g_cbs, o, src->r, off, n);
    chk_ring(CHK_CBS + o, size, (const uint8_t *)src + (off << 8));
    gp_copy(n);
    g_ncp[2]++;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    l->ResourceBarrier(1, &b);
    g_cbs_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    *va = g_cbs->GetGPUVirtualAddress() + o;
    return true;
}
// The video-memory twin of a small shared UAV buffer (see GpuRes::twin): the title's bytes copied in before the
// dispatch, the dispatch's results copied back after it (the title and later GPU reads see them). A light-binning
// dispatch's counter (256 bytes, 4800 atomics a frame) took 3 ms of a 10 ms GPU frame over PCIe. GUARDIANS_TWIN=0: off.
static const uint64_t TWIN_MAX = 64 << 10;
static std::vector<GpuRes *> g_twin_out;
static bool twin_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = env_get("GUARDIANS_TWIN", v, sizeof v) && v[0] == '0' ? 0 : 1; }
    return on > 0;
}
static bool twin_in(DList *l, GpuRes *g) {
    if (!g->twin) {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC d = g->r->GetDesc();
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource),
                                                  (void **)&g->twin))) { g->twin = NULL; return false; }
        g->twin_state = D3D12_RESOURCE_STATE_COMMON;
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: shared buffer %p (%llu B, in the title's memory) gets a video-memory twin for its dispatches", (void *)g->r, (unsigned long long)g->bytes);
    }
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    raw_barrier(l, g->twin, g->twin_state, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyBufferRegion(g->twin, 0, g->r, 0, g->bytes);
    g_ncp[1]++;
    raw_barrier(l, g->twin, g->twin_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return true;
}
static void twin_out(DList *l) {
    for (GpuRes *g : g_twin_out) {
        if (!g->twin) continue;
        raw_barrier(l, g->twin, g->twin_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyBufferRegion(g->r, 0, g->twin, 0, g->bytes);
    }
    g_twin_out.clear();
}
static uint64_t g_cb_slot_use[6][15], g_cb_tables[6];   // GUARDIANS_PROF=2: constant-buffer slots declared, per stage
static void cb_census(GxResource *cb, uint64_t off, uint64_t n, int stage);
static void cbs_census_log(uint64_t frames);
static bool cb_log_match(const StageState &st) {
    static char want[24] = {1};
    if (want[0] == 1) { want[0] = 0; env_get("GUARDIANS_CB_LOG", want, sizeof want); }
    if (!want[0] || !st.shader) return false;
    char hx[24];
    snprintf(hx, sizeof hx, "%016llx", (unsigned long long)st.shader->hash);
    return !strncmp(hx, want, strlen(want));
}
static void cb_log(const StageState &st) {
    static char want[24] = {1};
    static int uses;
    if (want[0] == 1) { want[0] = 0; env_get("GUARDIANS_CB_LOG", want, sizeof want); }
    if (!want[0] || !st.shader) return;
    char hx[24];
    snprintf(hx, sizeof hx, "%016llx", (unsigned long long)st.shader->hash);
    if (strncmp(hx, want, strlen(want))) return;
    if (++uses > 3 && uses % 500) return;
    for (UINT i = 0; i < N_CBV; i++) {
        GxResource *cb = st.cb[i];
        if (!st.shader->cb_vec4[i] || !cb || cb->dim != 1) continue;
        uint64_t off = st.cb_off[i];
        if (off + 64 > cb->bd.ByteWidth) continue;
        const uint32_t *w = (const uint32_t *)(res_cpu(cb) + off);
        hlog("own: cb log %s cb%u (+%llu, %u vec4): %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x", hx, i,
             (unsigned long long)off, st.shader->cb_vec4[i], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12],
             w[13], w[14], w[15]);
    }
    for (UINT i = 0; i < st.shader->srv_used && i < N_SRV && i < st.srv_count; i++) {   // and its shader resources
        GxView *v = st.srv[i];
        if (!v || !v->res) continue;
        GpuRes *g = v->res->g;
        D3D12_HEAP_PROPERTIES hp = {};
        D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE;
        if (g && g->r) g->r->GetHeapProperties(&hp, &hf);
        hlog("own: cb log %s t%u: resource %p dim %d addr %llx (%u B), heap type %d pool %d, gpu-written %d shared %d", hx, i, (void *)v->res,
             v->res->dim, (unsigned long long)v->res->addr, v->res->dim == 1 ? v->res->bd.ByteWidth : 0u, (int)hp.Type, (int)hp.MemoryPoolPreference,
             g ? (int)g->gpu_written : -1, g ? (int)g->shared : -1);
    }
}
static uint64_t g_uav_lost;                       // compute outputs at an offset without a view: their writes were left out (the status line)
// A small structured buffer's copy in the upload ring, starting on a multiple of its record size: D3D12 views count from the
// ring's start in whole records. The copies used to start on multiples of 256 only, and a view whose copy did not happen
// to fall on a whole record was left out: the shader read an empty buffer in all but one frame in E / gcd(E, 256). The list
// of the lights that cast shadows (t34 of the lit pixel shaders, records of 144 bytes) was there one frame in nine: what
// those lights light - an ice wall, doors, rocks - was black and flashed lit for single frames (2026-12-12).
// GUARDIANS_SRV_RECORDS=0: as before.
static bool srv_record_copy_on() {
    static int on = -1;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_SRV_RECORDS", v, sizeof v) && v[0] == '0'); }
    return on == 1;
}
static uint64_t srv_record_copy(GxResource *r, uint64_t elem) {
    uint64_t key = kmix(kmix(kmix(0x7265636f72640001ull, (uint64_t)r), elem), r->version), o = 0;
    if (g_snap_cache.find(key, &o)) return o;
    uint64_t n = r->bd.ByteWidth;
    o = (ring_alloc(n + elem, 256) + elem - 1) / elem * elem;
    if (!safe_copy(G.ring_cpu + o, res_cpu(r), n)) {     // (memory that ends early: what is there, zeros after it)
        uint64_t ok = readable_prefix(res_cpu(r), n);
        memcpy(G.ring_cpu + o, res_cpu(r), ok);
        memset(G.ring_cpu + o + ok, 0, n - ok);
    }
    chk_ring(o, n, res_cpu(r));
    g_snap_cache.put(key, o);
    G.snapshots++;
    G.snap_bytes += n;
    return o;
}
static GxShader *g_cb_shader;                       // the stage's shader (set by stage_tables for the census)
static UINT g_cb_slot;
// Depth targets' HTILE ranges (gx.cpp htile_expand) and what a shader reading one gets: every tile "expanded", so it reads
// the depth itself (2026-12-16). The buffers: upload-heap memory filled once with the expanded value, one per value.
struct HtileRange { uint64_t addr, bytes; uint32_t value; };
static std::vector<HtileRange> g_htile;
static std::mutex g_htile_lock;
static void htile_note(uint64_t addr, uint64_t bytes, uint32_t value) {
    std::lock_guard<std::mutex> g(g_htile_lock);
    for (HtileRange &h : g_htile)
        if (h.addr == addr) { if (bytes > h.bytes) h.bytes = bytes; h.value = value; return; }
    g_htile.push_back({addr, bytes, value});
}
static bool htile_srv(GxView *v, ID3D12Resource **rout, D3D12_SHADER_RESOURCE_VIEW_DESC *dout) {
    GxResource *r = v->res;
    if (!r || r->dim != 1 || !r->addr || r->htile_value == 1) return false;
    if (!r->htile_value) {                        // looked up once per buffer (the depth targets are placed at the start)
        std::lock_guard<std::mutex> g(g_htile_lock);
        r->htile_value = 1;
        for (const HtileRange &h : g_htile)
            if (r->addr >= h.addr && r->addr < h.addr + h.bytes) { r->htile_value = h.value; break; }
        if (r->htile_value == 1) return false;
    }
    uint32_t value = r->htile_value;
    static const uint64_t BYTES = 8u << 20;
    static ID3D12Resource *bufs[2];               // [0] Z only, [1] with stencil
    int k = value == 0xfffff3ffu ? 1 : 0;
    if (!bufs[k]) {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = BYTES; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        uint32_t *p = NULL;
        D3D12_RANGE none = {0, 0};
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, __uuidof(ID3D12Resource), (void **)&bufs[k])) ||
            FAILED(bufs[k]->Map(0, &none, (void **)&p)) || !p) {
            if (bufs[k]) { bufs[k]->Release(); bufs[k] = NULL; }
            return false;
        }
        for (uint64_t i = 0; i < BYTES / 4; i++) p[i] = value;
        bufs[k]->Unmap(0, NULL);
        hlog("own: HTILE read by a shader (buffer %p at %llx): it reads every tile as expanded (%08x)", (void *)r, (unsigned long long)r->addr, value);
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC d = srv_desc_of(v, NULL);
    if (d.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return false;
    uint64_t elem = d.Buffer.StructureByteStride ? d.Buffer.StructureByteStride : 4;
    if (d.Format != DXGI_FORMAT_UNKNOWN && d.Format != DXGI_FORMAT_R32_TYPELESS) { UINT bpe, blk; fmt_info(d.Format, &bpe, &blk); elem = bpe ? bpe : 4; }
    d.Buffer.FirstElement = 0;                    // (the same value everywhere)
    if ((uint64_t)d.Buffer.NumElements * elem > BYTES) d.Buffer.NumElements = (UINT)(BYTES / elem);
    *rout = bufs[k];
    *dout = d;
    return true;
}
// A plain R32 texture the title makes over a depth buffer's memory to read its depth (2026-12-16): the half-resolution
// depth downsample (CS 5d665da8) reads the 3840x2160 D32S8 depth buffer through a 3840x2176 R32 texture over the same
// memory (title 102710000). A separate D3D12 resource cannot see another's memory and the two cannot be copied (other
// formats), so the downsample read zeros: the half-resolution depth and its smaller levels were 0 everywhere (the
// water took itself for bottomless: black). Such a view, on a texture the GPU never wrote itself, goes onto the depth
// buffer's depth plane instead (its shadow copy while that buffer is the draw's depth target). GUARDIANS_ALIAS_SYNC=0: off.
static bool alias_depth_srv(DList *l, GxView *v, ID3D12Resource **rout, D3D12_SHADER_RESOURCE_VIEW_DESC *dout) {
    GxResource *r = v->res;
    if (!r || r->dim != 3 || !r->addr || !r->g || r->g->gpu_written || g_alias.empty() || !alias_sync_on()) return false;
    if (r->dsa_none == g_alias_gen) return false;   // looked up before, and nothing in g_alias changed since
    const uint32_t none = r->dsa_none;
    r->dsa_none = g_alias_gen;
    auto it = g_alias.find(r->addr);              // the GPU side made first over that memory
    GpuRes *dg = it != g_alias.end() ? it->second : NULL;
    if (!dg || dg == r->g || !dg->r) return false;
    D3D12_RESOURCE_DESC dd = dg->r->GetDesc();
    if (!(dd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.DepthOrArraySize != 1 ||
        dd.SampleDesc.Count != 1 || (dd.Format != DXGI_FORMAT_R32G8X24_TYPELESS && dd.Format != DXGI_FORMAT_R32_TYPELESS))
        return false;
    const D3D11_SHADER_RESOURCE_VIEW_DESC *s = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
    UINT vf = s->Format ? s->Format : res_format(r);
    if ((vf != DXGI_FORMAT_R32_FLOAT && vf != DXGI_FORMAT_R32_TYPELESS) || (s->ViewDimension != 0 && s->ViewDimension != 4) || r->t2.Width != dd.Width ||
        r->t2.Height < dd.Height) {
        r->dsa_none = none;                       // (this view's answer, not the texture's)
        return false;
    }
    r->dsa_none = none;
    ID3D12Resource *src = dg->r;
    if (dg == g_cur_dsv) { if (!(src = depth_shadow(l, dg))) return false; }
    else res_barrier(l, dg, (D3D12_RESOURCE_STATES)(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    *rout = src;
    *dout = d;
    static volatile int32_t n;
    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 4)
        hlog("own: alias depth view at %llx: the %ux%u R32 texture reads the %llux%u depth buffer's depth plane%s", (unsigned long long)r->addr, r->t2.Width,
             r->t2.Height, (unsigned long long)dd.Width, dd.Height, dg == g_cur_dsv ? " (its copy: it is the draw's depth target)" : "");
    return true;
}
static uint64_t g_tex_unready_binds;              // (diagnostic) texture bindings sampled before their first untiling finished
// Constant windows the CPU writes are copied when the list is closed (gfx_submit), not at the draw: one copy per
// window and list, shared by every draw of the list that binds it. The game binds its constants before it has finished
// writing them - fine on the console, whose GPU reads them when it runs the list. Copied at the draw, mission 1's
// ending cutscene had Halsey's bone palette half-written for the depth pass and further along for the G-buffer pass:
// her face triangles landed a hair apart, failed the G-buffer pass's depth test (greater-or-equal against the depth
// pass) and showed the icy rock behind her. Writes the console orders with the GPU (UpdateSubresource, DMA copies, a
// command list's recorded Map writes) and Map(WRITE_DISCARD) (a new buffer for the draws after it) take the pending
// copies of that buffer first (cb_late_take).
// Off by default (GUARDIANS_CB_LATE=1 turns it on): it did not change the cutscene's face patches it was made for
// (2026-12-16: the bones the face reads were the same in both passes), and it changes how every constant reaches the GPU.
struct CbLate { const GxResource *r; uint8_t *d; const uint8_t *s; uint64_t n; };
static std::vector<CbLate> g_cb_late;
static std::unordered_map<uint64_t, uint64_t> g_cb_late_at;   // (buffer, offset, size, generation) -> its place in the ring
static std::unordered_set<const GxResource *> g_cb_late_res;
static uint64_t g_cb_late_gen, g_cb_late_n, g_cb_late_taken;
static bool cb_late_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_CB_LATE", v, sizeof v) && v[0] == '1'; if (on) hlog("own: GUARDIANS_CB_LATE=1: constants copied when their list closes"); }
    return on > 0;
}
static void cb_late_flush() {                      // (gfx_submit) the list's windows, as they are now
    for (const CbLate &c : g_cb_late) {
        if (copy_later()) cp_add(c.d, c.s, c.n, 0);
        else if (!safe_copy(c.d, c.s, (size_t)c.n)) memset(c.d, 0, (size_t)c.n);
    }
    g_cb_late.clear();
    g_cb_late_at.clear();
    g_cb_late_res.clear();
}
// a write is about to change r's bytes: the windows of it this list still has to copy are copied first (as they are
// now); binds after the write get copies of their own (the generation in the key)
static void cb_late_take(const GxResource *r) {
    if (!r || g_cb_late_res.empty() || !g_cb_late_res.count(r)) return;
    for (size_t i = 0; i < g_cb_late.size();) {
        if (g_cb_late[i].r != r) { i++; continue; }
        if (!safe_copy(g_cb_late[i].d, g_cb_late[i].s, (size_t)g_cb_late[i].n)) memset(g_cb_late[i].d, 0, (size_t)g_cb_late[i].n);
        g_cb_late[i] = g_cb_late.back();
        g_cb_late.pop_back();
        g_cb_late_taken++;
    }
    g_cb_late_res.erase(r);
    g_cb_late_gen++;
}
// GUARDIANS_LOG_TEX=<w>x<h> (test): which texture of that size (one of ours, not in title memory) is drawn into and which
// is read, each change logged (gx.cpp's render-target binding calls it too) - and, one frame in 120, every quad the HUD's
// shader draws: where it is, its bounds, its first textures.
static UINT g_tex_log_w, g_tex_log_h;
static bool tex_log_on() {
    static int on = -1;
    if (on < 0) { char t[24] = {}; on = env_get("GUARDIANS_LOG_TEX", t, sizeof t) && sscanf(t, "%ux%u", &g_tex_log_w, &g_tex_log_h) == 2; }
    return on > 0;
}
static void tex_log(const char *what, const GxView *v, uint64_t sh) {
    if (!tex_log_on() || !v || !v->res || v->res->dim != 3 || v->res->t2.Width != g_tex_log_w || v->res->t2.Height != g_tex_log_h || v->res->addr) return;
    static std::unordered_map<uint64_t, uint64_t> last;          // (view, shader, use, D3D12 resource) -> the frame it was seen last
    uint64_t k = (uint64_t)v * 31 ^ sh ^ (uint64_t)(what[0] == 'd') << 60 ^ (uint64_t)(v->res->g ? v->res->g->r : NULL) << 7;
    auto it = last.find(k);
    if (it == last.end() || G.frames > it->second + 30)
        hlog("own: tex log: frame %llu: %s view %p of texture %p (D3D12 %p) shader %016llx%s", (unsigned long long)G.frames, what, (const void *)v, (void *)v->res,
             v->res->g ? (void *)v->res->g->r : NULL, (unsigned long long)sh, it == last.end() ? "" : " (again)");
    last[k] = G.frames;
}
static void tex_log_quads(const StageState &st) {
    static uint64_t frame, next;
    if (!st.shader || st.shader->hash != 0x066bcba54f0f7ba5ull || !st.cb[7] || st.cb[7]->dim != 1 || st.cb_off[7] + 240 > st.cb[7]->bd.ByteWidth) return;
    if (G.frames != frame) {
        if (G.frames < next) return;
        frame = G.frames; next = frame + 120;
    }
    const float *f = (const float *)(res_cpu(st.cb[7]) + st.cb_off[7]);
    std::string t;
    char b[160];
    for (UINT i = 0; i < 3; i++) {
        const GxView *v = st.srv[i];
        if (!v || !v->res || v->res->dim != 3) { t += " -"; continue; }
        snprintf(b, sizeof b, " t%u %ux%u fmt %u at %llx", i, v->res->t2.Width, v->res->t2.Height, (unsigned)v->res->t2.Format, (unsigned long long)v->res->addr);
        t += b;
    }
    hlog("own: tex log: frame %llu: HUD quad at %g,%g scale %g,%g bounds %g %g %g %g:%s", (unsigned long long)G.frames, f[12], f[13], f[0], f[5], f[56], f[57], f[58], f[59], t.c_str());
}
// GUARDIANS_TABLE_STATS=1 (diagnostic): how often a stage's resources / constants are those of its last table in the same
// command list, or of any table in it; and, for constants in the title's memory bound again in the same list at the same
// place, whether their bytes had changed (on the console the GPU reads them when the draw runs: they must not)
static struct { int on = -1; uint32_t gen; std::unordered_set<uint64_t> srv, cbv; std::unordered_map<uint64_t, uint64_t> cb;
                uint64_t n, srv_last, srv_seen, cbv_last, cbv_seen, rep[2], changed[2], slots, frames; } TS;
static void table_stats(StageState &st, int stage) {
    if (TS.on < 0) { char v[8] = {}; TS.on = env_get("GUARDIANS_TABLE_STATS", v, sizeof v) && v[0] == '1'; }
    if (!TS.on || !st.shader) return;
    static uint64_t ls[6], lc[6];
    if (TS.gen != G.list_gen) { TS.gen = G.list_gen; TS.srv.clear(); TS.cbv.clear(); TS.cb.clear(); memset(ls, 0, sizeof ls); memset(lc, 0, sizeof lc); }
    uint64_t h = 1, c = 2;
    for (int w = 0; w < 2; w++)
        for (uint64_t m = st.shader->srv_mask[w]; m; m &= m - 1) { UINT i = w * 64 + (UINT)__builtin_ctzll(m); h = kmix(kmix(h, i), (uint64_t)st.srv[i]); TS.slots++; }
    for (uint32_t m = st.shader->cb_mask; m; m &= m - 1) {
        UINT i = (UINT)__builtin_ctz(m);
        GxResource *cb = st.cb[i];
        c = kmix(kmix(kmix(kmix(c, i), (uint64_t)cb), st.cb_off[i]), st.shader->cb_vec4[i]);
        if (!cb || cb->dim != 1 || !cb->addr || (cb->g && cb->g->gpu_written)) continue;
        uint64_t n = st.shader->cb_vec4[i] * 16ull, off = st.cb_off[i];
        if (off >= cb->bd.ByteWidth) continue;
        if (off + n > cb->bd.ByteWidth) n = cb->bd.ByteWidth - off;
        uint64_t b = bytes_hash((const uint8_t *)cb->addr + off, n), k = kmix(kmix(kmix(3, (uint64_t)cb), off), n);
        auto ins = TS.cb.try_emplace(k, b);
        if (ins.second) continue;
        TS.rep[n >= 2048]++;
        if (ins.first->second != b) { TS.changed[n >= 2048]++; ins.first->second = b; }
    }
    TS.n++;
    if (ls[stage] == h) TS.srv_last++;
    if (lc[stage] == c) TS.cbv_last++;
    ls[stage] = h; lc[stage] = c;
    if (!TS.srv.insert(h).second) TS.srv_seen++;
    if (!TS.cbv.insert(c).second) TS.cbv_seen++;
    if (G.frames >= TS.frames + 300) {
        TS.frames = G.frames;
        hlog("own: table stats: %llu tables (%.1f resource slots each); resources as the stage's last %.1f%%, as any in the list %.1f%%; constants as the last %.1f%%, as any %.1f%%; "
             "title constants bound again: %llu under 2 KiB (%llu changed), %llu larger (%llu changed)", (unsigned long long)TS.n, (double)TS.slots / TS.n, 100.0 * TS.srv_last / TS.n,
             100.0 * TS.srv_seen / TS.n, 100.0 * TS.cbv_last / TS.n, 100.0 * TS.cbv_seen / TS.n, (unsigned long long)TS.rep[0], (unsigned long long)TS.changed[0],
             (unsigned long long)TS.rep[1], (unsigned long long)TS.changed[1]);
        TS.n = TS.srv_last = TS.srv_seen = TS.cbv_last = TS.cbv_seen = TS.slots = 0;
    }
}
// One constant buffer of a stage for the next draw or dispatch: its bytes where the GPU reads them, its view in out.cd.
// live: the next use must come here again even when nothing seems to have changed. false: nothing bound (a null view).
struct CbBind { D3D12_CONSTANT_BUFFER_VIEW_DESC cd; bool live; };
static bool cb_bind(DList *l, StageState &st, UINT i, bool compute, int stage, const uint32_t *ud, CbBind &out) {
        // Constants: the window (up to 64 KiB from the bound offset) copied into the ring, 256-byte aligned as D3D12
        // wants - Halo binds constants at 16-byte offsets inside big arenas (an unaligned CBV removed the device).
        GxResource *cb = st.cb[i];
        bool done = false;
        out.live = false;
        if (cb && cb->dim == 1) {
            uint64_t off = st.cb_off[i], total = cb->bd.ByteWidth;
            uint64_t n = off < total ? total - off : 0;
            if (n > 65536) n = 65536;
            uint64_t decl = st.shader ? (uint64_t)st.shader->cb_vec4[i] * 16 : 0;
            if (!decl) n = 0;                       // the shader does not read it
            else if (n > decl) n = decl;
            if (n && (!cb->g || !cb->g->gpu_written) && cb_late_on()) {   // written by the CPU: copied when the list closes
                out.live = true;
                uint64_t key = fnv(fnv(fnv(fnv(0x63626c6174650001ull, &cb, 8), &off, 8), &n, 8), &g_cb_late_gen, 8), o;
                auto it = g_cb_late_at.find(key);
                if (it != g_cb_late_at.end()) o = it->second;
                else {
                    o = ring_alloc(n, 256);
                    ring_tail(o, n);
                    g_cb_late.push_back({cb, G.ring_cpu + o, res_cpu(cb) + off, n});
                    g_cb_late_at[key] = o;
                    g_cb_late_res.insert(cb);
                    g_cb_late_n++;
                    G.snapshots++;
                    G.snap_bytes += n;
                }
                D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {G.ring_gpu + o, (UINT)((n + 255) & ~255ull)};
                out.cd = cd;
                done = true;
            } else if (n && (!cb->g || !cb->g->gpu_written)) {
                if (g_prof_on > 1) { g_cb_shader = st.shader; g_cb_slot = i; cb_census(cb, off, n, stage); }
                // The copy this list already has of the same bytes, when nothing can have changed them: engine-owned
                // memory changes only through Map / UpdateSubresource / copies (its version); title memory, 2 KiB and up,
                // by its bytes' hash (cheaper than copying them into the write-combined ring again). Most draws bind
                // the same 24 KiB vertex constants as the draw before them: 55 of 66 MB a frame were repeats.
                uint64_t o = 0, key = 0;
                bool reuse = false;
                if (cb->addr && n < 2048) {
                    // Small ones in the title's memory, bound again in this command list at the same place: the copy it has
                    // (the GPU would read them when the draw runs, so the game cannot change them in between; 19.9 million
                    // such binds looked at, none had changed). Larger windows do change: they reach past what is written.
                    static int again = -1;
                    if (again < 0) { char v[8]; again = !(env_get("GUARDIANS_CB_AGAIN", v, sizeof v) && v[0] == '0'); }
                    if (again) { key = kmix(kmix(kmix(0x6362736d616c6c01ull, (uint64_t)cb), off), n); reuse = g_snap_cache.find(key, &o); }
                    else out.live = true;
                } else if (!cb->addr) {
                    key = kmix(kmix(kmix(kmix(0x6362636263626362ull, (uint64_t)cb), off), n), cb->version);
                    reuse = g_snap_cache.find(key, &o);
                } else if (n >= 2048) {
                    out.live = true;                  // looked at on every use
                    uint64_t h = bytes_hash(res_cpu(cb) + off, n);
                    if (h != HASH_FAULT) {
                        key = kmix(kmix(kmix(kmix(0x6362000163620001ull, (uint64_t)cb), off), n), h);
                        reuse = g_snap_cache.find(key, &o);
                    }
                }
                if (!reuse) {
                    o = ring_alloc(n, 256);
                    late_src_note(res_cpu(cb) + off, n, cb->addr ? 1 : 2, cb);
                    title_snapshot(G.ring_cpu + o, res_cpu(cb) + off, n, cb->addr != 0);
                    ring_tail(o, n);
                    chk_ring(o, n, res_cpu(cb) + off);
                    if (key) g_snap_cache.put(key, o);
                    G.snapshots++;
                    G.snap_bytes += n;
                }
                D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {G.ring_gpu + o, (UINT)((n + 255) & ~255ull)};
                out.cd = cd;
                done = true;
            } else if (n && cb->g && cb->g->r && (off & 255) == 0) {        // written by the GPU: the buffer itself
                res_sync_buffer(l, cb, off, n);
                res_barrier(l, cb->g, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {cb->g->r->GetGPUVirtualAddress() + off, (UINT)((n + 255) & ~255ull)};
                out.cd = cd;
                done = true;
            } else if (n && cb->g && cb->g->r) {          // written by the GPU at an offset D3D12 cannot bind: a GPU copy
                if (g_prof_on > 1) cbs_census(cb, off, n);
                res_sync_buffer(l, cb, off, n);
                D3D12_GPU_VIRTUAL_ADDRESS va;
                out.live = true;
                if (shift_cbv(l, cb->g, off, n, &va) || cbs_copy(l, cb->g, off, n, &va)) {
                    D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {va, (UINT)((n + 255) & ~255ull)};
                    out.cd = cd;
                    done = true;
                }
                static volatile int32_t w;
                if (__atomic_add_fetch(&w, 1, __ATOMIC_RELAXED) <= 4)
                    hlog("own: constant buffer %p written by the GPU, bound at offset %llu: copied to an aligned place (%s)", (void *)cb,
                         (unsigned long long)off, done ? "done" : "FAILED");
            }
        }
        if (!done && compute && i == 13 && ud && st.shader && st.shader->cb_vec4[13]) {   // the user data (cb13)
            uint64_t o = ring_alloc(256, 256);
            memset(G.ring_cpu + o, 0, 256);
            memcpy(G.ring_cpu + o, ud, 64);
            D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {G.ring_gpu + o, 256};
            out.cd = cd;
            done = true;
        }
        return done;
}
// One shader resource of a stage: uploaded, synced and in the right state; its descriptor is a copy of src, or made from
// r and d (mk). live: as above.
struct SrvBind { D3D12_CPU_DESCRIPTOR_HANDLE src; ID3D12Resource *r; D3D12_SHADER_RESOURCE_VIEW_DESC d; bool mk, live; };
static void srv_bind(DList *l, GxView *v, SrvBind &o) {
        o.mk = o.live = false;
        D3D12_CPU_DESCRIPTOR_HANDLE src;
        if (v && v->res && v->res->dim == 1 && v->res->htile_value != 1 && !g_htile.empty() && htile_srv(v, &o.r, &o.d)) { o.mk = true; return; }   // a depth target's HTILE: all expanded
        if (v && v->res && v->res->dim == 1 && (!v->res->g || !v->res->g->gpu_written) && v->res->bd.ByteWidth <= SNAPSHOT_MAX) {
            // a small CPU-written buffer: an SRV on this draw's copy in the upload ring
            D3D12_GPU_VIRTUAL_ADDRESS va; uint64_t n;
            D3D12_SHADER_RESOURCE_VIEW_DESC d = srv_desc_of(v, NULL);
            uint64_t elem = d.Buffer.StructureByteStride ? d.Buffer.StructureByteStride : 4;
            if (d.Format != DXGI_FORMAT_UNKNOWN && d.Format != DXGI_FORMAT_R32_TYPELESS) { UINT bpe, blk; fmt_info(d.Format, &bpe, &blk); elem = bpe; }
            if (256 % elem && srv_record_copy_on()) {   // records whose size does not divide 256: a copy that starts on one
                d.Buffer.FirstElement += srv_record_copy(v->res, elem) / elem;
                o.mk = true; o.r = G.ring; o.d = d;
                return;
            }
            if (buffer_address(l, v->res, 0, 0, &va, &n, D3D12_RESOURCE_STATE_GENERIC_READ)) {
                // the copy starts at ring offset (va - ring base): express FirstElement in elements from the ring start
                uint64_t off = va - G.ring_gpu;
                if (off % elem == 0) {
                    d.Buffer.FirstElement += off / elem;
                    o.mk = true; o.r = G.ring; o.d = d;
                    return;
                }
            }
            o.src = G.null_srv;
            return;
        }
        if (v && g_dsv_shadow && v->res->g == g_cur_dsv) {
            alias_sync(l, v->res);
            ID3D12Resource *sh = depth_shadow(l, g_cur_dsv);
            if (sh) {
                D3D12_SHADER_RESOURCE_VIEW_DESC sd = srv_desc_of(v, v->res->g);
                o.mk = true; o.r = sh; o.d = sd;
            } else o.src = G.null_srv;
            o.live = true;                        // (a copy of the depth buffer, taken again after each draw that writes it)
            return;
        }
        if (v && view_cpu(v, &src)) {
            if (v->res->dim == 1 && v->res->addr && v->res->bd.StructureByteStride) {
                const D3D11_SHADER_RESOURCE_VIEW_DESC *sd = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
                if (sd->ViewDimension == D3D11_SRV_DIMENSION_BUFFER && sd->Buffer.NumElements)
                    g_up_need = ((uint64_t)sd->Buffer.FirstElement + sd->Buffer.NumElements) * v->res->bd.StructureByteStride;
            }
            if (v->res->dim == 3 && alias_depth_srv(l, v, &o.r, &o.d)) { o.mk = o.live = true; g_up_need = 0; return; }
            if (v->res->dim == 3) alias_sync(l, v->res);
            res_upload_q(l, v->res);
            if (v->res->dim == 3 && v->res->g && v->res->g->ujob && v->res->g->sub_up.empty() && !v->res->g->gpu_written &&
                !v->res->g->soft_mip && !untile_now(l, v, v->res, v->res->g)) {
                // sampled before any of it reached the GPU: its untiling is still on a worker (and over untile_now's budget)
                g_tex_unready_binds++;
                static volatile int32_t lg;
                if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 60)
                    hlog("own: [tex] frame %llu: texture %p (%ux%u, %u mips, format %u, at %llx) sampled while its first untiling is still running",
                         (unsigned long long)G.frames, (void *)v->res, v->res->t2.Width, v->res->t2.Height, v->res->t2.MipLevels, (unsigned)v->res->t2.Format,
                         (unsigned long long)v->res->addr);
            }
            if (v->res->dim == 1) {
                // (the whole buffer looked at already in this list, and nothing moved since: most uses)
                GpuRes *bg = v->res->g;
                const uint64_t tag = (uint64_t)G.list_gen << 32 | g_tab_epoch;
                const uint64_t need = g_up_need ? g_up_need : ~0ull;   // (0: all of it)
                if (bg->sync_tag != tag || need > bg->sync_need) {
                    const TabWatch sw;
                    if (!geo_late(v->res, bg, 0, v->res->bd.ByteWidth)) res_sync_buffer(l, v->res, 0, v->res->bd.ByteWidth);
                    bg->sync_tag = sw.quiet() ? (uint64_t)G.list_gen << 32 | (uint32_t)(sw.epoch + (g_tab_own - sw.own)) : 0;
                    bg->sync_need = need;
                }
            }
            g_up_need = 0;
            D3D12_RESOURCE_STATES want = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (v->res->g == g_cur_dsv) want |= D3D12_RESOURCE_STATE_DEPTH_READ;   // sampled while bound for depth
            res_barrier(l, v->res->g, want);
            if (v->res->dim == 3 && !view_cpu(v, &src)) src = G.null_srv;   // (its mips may have come up just now: another clamp)
            o.src = src;
            // looked at again at its next use: a texture still on its way up, or one whose memory another one was written over
            const GpuRes *g = v->res->g;
            if (g->dirty || g->ujob || (v->res->alias && v->res->alias->g && v->res->alias->g != g)) o.live = true;
        } else { o.src = G.null_srv; if (v) o.live = true; }
}
static inline uint64_t srv_bind_key(uint64_t h, UINT i, const SrvBind &o) {
    if (!o.mk) return kmix(kmix(h, i), o.src.ptr);
    const uint64_t *w = (const uint64_t *)&o.d;
    h = kmix(kmix(h, i | 0x100), (uint64_t)o.r);
    for (size_t k = 0; k < sizeof o.d / 8; k++) h = kmix(h, w[k]);
    return h;
}
// Tables made in the open command list, by key: first by what is bound (good while g_tab_epoch stands still), then by the
// descriptors that came out (good for the whole list: a descriptor table does not change once it is made)
struct TabCache {
    static const uint32_t N = 1 << 14;
    struct E { uint64_t key; uint32_t base, epoch, gen, pad; };
    E e[N];
    E *find(uint64_t key) {
        for (uint32_t i = (uint32_t)(key ^ key >> 32) & (N - 1), k = 0; k < 16; i = (i + 1) & (N - 1), k++) {
            if (e[i].gen != G.list_gen) return NULL;
            if (e[i].key == key) return &e[i];
        }
        return NULL;
    }
    void put(uint64_t key, uint32_t base, uint32_t epoch) {
        for (uint32_t i = (uint32_t)(key ^ key >> 32) & (N - 1), k = 0; k < 16; i = (i + 1) & (N - 1), k++)
            if (e[i].gen != G.list_gen || e[i].key == key) { e[i] = E{key, base, epoch, G.list_gen, 0}; return; }
    }
};
static TabCache g_tab_bound, g_tab_made;
static uint32_t stage_samplers(StageState &st);
static std::unordered_map<uint64_t, std::vector<uint64_t>> g_chk_samp;   // (GUARDIANS_PAR_CHECK) a sampler table's GPU handle -> its descriptors
static uint64_t chk_addr(uint64_t va) {           // an address in the ring: what is copied there; any other: itself
    uint64_t o;
    if (va >= G.ring_gpu && va < G.ring_gpu + G.ring_cap) o = va - G.ring_gpu;
    else if (g_cbs && va >= g_cbs->GetGPUVirtualAddress() && va < g_cbs->GetGPUVirtualAddress() + CBS_CAP) o = CHK_CBS + (va - g_cbs->GetGPUVirtualAddress());
    else return kmix(1, va);
    auto it = g_chk_ring.upper_bound(o);
    if (it == g_chk_ring.begin()) return 2;
    --it;
    if (o >= it->second.end) return 3;
    return kmix(kmix(4, it->second.src + (o - it->first)), it->second.lo);
}
static uint64_t chk_srv(const SrvBind &b) {
    if (!b.mk) return kmix(5, b.src.ptr);
    D3D12_SHADER_RESOURCE_VIEW_DESC d = b.d;
    uint64_t h = kmix(6, (uint64_t)b.r);
    if (b.r == G.ring && d.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        uint64_t elem = d.Buffer.StructureByteStride ? d.Buffer.StructureByteStride : 4;
        if (d.Format != DXGI_FORMAT_UNKNOWN && d.Format != DXGI_FORMAT_R32_TYPELESS) { UINT bpe, blk; fmt_info(d.Format, &bpe, &blk); elem = bpe; }
        h = kmix(h, chk_addr(G.ring_gpu + d.Buffer.FirstElement * elem));
        d.Buffer.FirstElement = 0;
    }
    const uint64_t *w = (const uint64_t *)&d;
    for (size_t k = 0; k < sizeof d / 8; k++) h = kmix(h, w[k]);
    return h;
}
static void chk_cb_table(uint32_t base, uint32_t mask, uint32_t ok, const CbBind *o) {
    if (!chk_on()) return;
    std::lock_guard<std::mutex> g(g_chk_lock);
    uint64_t h = 7;
    for (uint32_t m = mask; m; m &= m - 1) {
        const UINT i = (UINT)__builtin_ctz(m);
        h = kmix(h, i | 0x100);
        h = ok >> i & 1 ? kmix(kmix(h, chk_addr(o[i].cd.BufferLocation)), o[i].cd.SizeInBytes) : kmix(h, 8);
    }
    g_chk_tab[base] = h;
}
static void chk_srv_table(uint32_t base, const uint64_t *mask, const SrvBind *o) {
    if (!chk_on()) return;
    std::lock_guard<std::mutex> g(g_chk_lock);
    uint64_t h = 9;
    for (int x = 0; x < 2; x++) for (uint64_t m = mask[x]; m; m &= m - 1) { const UINT i = x * 64 + (UINT)__builtin_ctzll(m); h = kmix(kmix(h, i), chk_srv(o[i])); }
    g_chk_tab[base] = h;
}
static const char *const CHK_WHAT[12] = {"pipeline", "targets", "viewports", "scissors", "blend / stencil / topology", "constants", "resources", "samplers", "vertices", "indices", "arguments", "kind"};
static void chk_draw(std::vector<ChkDraw> *out, const RState *rs, const EmitCache &E, const D3D12_VERTEX_BUFFER_VIEW *vbv, UINT nvb, const D3D12_INDEX_BUFFER_VIEW *ibv, int k, UINT a, UINT b, UINT cc,
                     INT d, UINT e, const void *ind, uint64_t ind_off) {
    ChkDraw x = {};
    std::lock_guard<std::mutex> g(g_chk_lock);
    x.vs = rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0;
    x.ps = rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0;
    x.h[0] = (uint64_t)E.pso;
    x.h[1] = kmix(kmix(E.nrt, E.has_ds), E.has_ds ? E.dsv.ptr ^ (uint64_t)E.dsv_res : 0);
    for (UINT i = 0; i < E.nrt && i < 8; i++) x.h[1] = kmix(x.h[1], E.rtv[i].ptr ^ (uint64_t)E.rtv_res[i]);
    x.h[2] = E.nvp; for (UINT i = 0; i < E.nvp; i++) for (int q = 0; q < 3; q++) x.h[2] = kmix(x.h[2], ((const uint64_t *)&E.vp[i])[q]);
    x.h[3] = E.nsc; for (UINT i = 0; i < E.nsc; i++) for (int q = 0; q < 2; q++) x.h[3] = kmix(x.h[3], ((const uint64_t *)&E.sc[i])[q]);
    x.h[4] = kmix(kmix(kmix(kmix(0, ((const uint64_t *)E.bf)[0]), ((const uint64_t *)E.bf)[1]), E.sref), (uint64_t)E.topo);
    for (int s = 0; s < 5; s++) {
        const GxShader *sh = rs->st[s].shader;
        if (!sh) continue;
        auto tab = [&](int root, uint64_t heap_gpu0, UINT inc) {
            const uint32_t at = (uint32_t)((E.tab[root] - heap_gpu0) / inc);
            auto it = g_chk_tab.find(at);
            return it == g_chk_tab.end() ? 0xbadull : it->second;
        };
        if (sh->cb_mask) x.h[5] = kmix(kmix(x.h[5], s), tab(s * 3, heap_gpu(G.gpu_view, G.inc_view, 0).ptr, G.inc_view));
        if (sh->srv_used) x.h[6] = kmix(kmix(x.h[6], s), tab(s * 3 + 1, heap_gpu(G.gpu_view, G.inc_view, 0).ptr, G.inc_view));
        if (sh->samp_mask) {
            auto it = g_chk_samp.find(E.tab[s * 3 + 2]);
            x.h[7] = kmix(x.h[7], s);
            const uint32_t k = 32 - __builtin_clz(sh->samp_mask);
            if (it == g_chk_samp.end() || it->second.size() < k) x.h[7] = kmix(x.h[7], 0xbadull);
            else for (uint32_t i = 0; i < k; i++) x.h[7] = kmix(x.h[7], it->second[i]);
        }
    }
    for (UINT i = 0; i < nvb; i++) if (vbv[i].SizeInBytes) x.h[8] = kmix(kmix(kmix(x.h[8], i), chk_addr(vbv[i].BufferLocation)), (uint64_t)vbv[i].SizeInBytes << 32 | vbv[i].StrideInBytes);
    if (ibv && ibv->SizeInBytes) x.h[9] = kmix(chk_addr(ibv->BufferLocation), (uint64_t)ibv->SizeInBytes << 32 | ibv->Format);
    x.h[10] = kmix(kmix(kmix(a, b), cc), (uint64_t)(uint32_t)d << 32 | e);
    if (ind) x.h[10] = kmix(x.h[10], ind == G.ring ? chk_addr(G.ring_gpu + ind_off) : kmix((uint64_t)ind, ind_off));
    x.h[11] = (uint64_t)k;
    for (int s = 0; s < 5 && !x.soft; s++) {      // one of its textures went from its small mips to the whole of it (or came up) in this frame
        const GxShader *sh = rs->st[s].shader;
        for (int q = 0; sh && q < 2; q++) for (uint64_t m = sh->srv_mask[q]; m; m &= m - 1) {
            const UINT i = q * 64 + (UINT)__builtin_ctzll(m);
            const GxView *v = i < rs->st[s].srv_count ? rs->st[s].srv[i] : NULL;
            if (v && v->res && v->res->g && v->res->g->soft_moved == G.frames) x.soft = true;
        }
    }
    out->push_back(x);
}
static inline void gfx_table(DList *l, UINT root, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    if (EC.tab[root] == h.ptr) return;
    EC.tab[root] = h.ptr;
    l->SetGraphicsRootDescriptorTable(root, h);
}
// A graphics stage's tables for the next draw. Nearly every draw repeats resources another draw of the same list had (95 %)
// and half repeat its constants too: those tables are used again instead of being written again, descriptor by descriptor,
// here and by the players.
static void stage_tables_gfx(DList *l, StageState &st, int s) {
    GxShader *sh = st.shader;
    uint64_t pt = prof_begin();
    if (TS.on) table_stats(st, s);
    cb_log(st);
    const uint32_t gen = G.list_gen;
    if (sh->cb_mask && st.last_cb.sh == sh && st.last_cb.rev == st.cb_rev && st.last_cb.epoch == g_tab_epoch && st.last_cb.gen == gen) {
        gfx_table(l, s * 3 + RS_CBV, heap_gpu(G.gpu_view, G.inc_view, st.last_cb.base));
        g_tab_n[0][0]++;
    } else if (sh->cb_mask) {
        bool keeps = true;
        uint64_t h = 0x7461626c65636231ull;
        for (uint32_t m = sh->cb_mask; m; m &= m - 1) {
            const UINT i = (UINT)__builtin_ctz(m);
            h = kmix(kmix(h, (uint64_t)st.cb[i] ^ (uint64_t)i << 56), (uint64_t)st.cb_off[i] << 32 | sh->cb_vec4[i]);
        }
        uint32_t base;
        TabCache::E *e = g_tab_bound.find(h);
        uint32_t stamp = g_tab_epoch;
        if (e && e->epoch == stamp) { base = e->base; g_tab_n[0][0]++; }
        else {
            CbBind o[N_CBV];
            bool live = false;
            const TabWatch tw;
            uint32_t ok = 0;
            uint64_t k = 0x7461626c65636232ull;
            for (uint32_t m = sh->cb_mask; m; m &= m - 1) {
                const UINT i = (UINT)__builtin_ctz(m);
                if (cb_bind(l, st, i, false, s, NULL, o[i])) { ok |= 1u << i; k = kmix(kmix(k, o[i].cd.BufferLocation), o[i].cd.SizeInBytes | (uint64_t)i << 32); }
                else k = kmix(k, i | 0x100);
                live = live || o[i].live;
            }
            if ((e = g_tab_made.find(k))) { base = e->base; g_tab_n[0][1]++; }
            else {
                base = gv_alloc(32 - (uint32_t)__builtin_clz(sh->cb_mask));
                for (uint32_t m = sh->cb_mask; m; m &= m - 1) {
                    const UINT i = (UINT)__builtin_ctz(m);
                    D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, base + i);
                    if (ok >> i & 1) l->MkCbv(&o[i].cd, dst); else l->CopyDesc(dst, G.null_cbv);
                }
                g_tab_made.put(k, base, 0);
                chk_cb_table(base, sh->cb_mask, ok, o);
                g_tab_n[0][2]++;
                if (prof_on()) {
                    static D3D12_GPU_VIRTUAL_ADDRESS was[6][N_CBV];
                    g_cb_tabs[s]++;
                    for (uint32_t m = ok; m; m &= m - 1) {
                        const UINT i = (UINT)__builtin_ctz(m);
                        if (was[s][i] != o[i].cd.BufferLocation) { g_cb_moved[s][i]++; was[s][i] = o[i].cd.BufferLocation; }
                    }
                }
            }
            const uint32_t now = tw.epoch;
            if (!tw.still()) live = true;         // (the next draw with these makes sure, and keeps it)
            if (!live) g_tab_bound.put(h, base, now);
            keeps = !live;
            stamp = now;
        }
        st.last_cb = {keeps ? sh : NULL, st.cb_rev, stamp, gen, base};
        gfx_table(l, s * 3 + RS_CBV, heap_gpu(G.gpu_view, G.inc_view, base));
    }
    prof_end(PB_CBV, pt);
    pt = prof_begin();
    if (sh->srv_used && st.last_srv.sh == sh && st.last_srv.rev == st.srv_rev && st.last_srv.epoch == g_tab_epoch && st.last_srv.gen == gen && !g_dsv_shadow) {
        gfx_table(l, s * 3 + RS_SRV, heap_gpu(G.gpu_view, G.inc_view, st.last_srv.base));
        g_tab_n[1][0]++;
    } else if (sh->srv_used) {
        bool keeps = true;
        const bool texlog = tex_log_on();
        const UINT nsrv = st.srv_count < N_SRV ? st.srv_count : N_SRV;
        uint64_t h = 0x7461626c65737231ull;
        for (int w = 0; w < 2; w++)
            for (uint64_t m = sh->srv_mask[w]; m; m &= m - 1) {
                const UINT i = w * 64 + (UINT)__builtin_ctzll(m);
                h = kmix(h, (uint64_t)(i < nsrv ? st.srv[i] : NULL) ^ (uint64_t)i << 56);
            }
        uint32_t base;
        TabCache::E *e = g_dsv_shadow ? NULL : g_tab_bound.find(h);
        uint32_t stamp = g_tab_epoch;
        if (e && e->epoch == stamp && !texlog) { base = e->base; g_tab_n[1][0]++; }
        else {
            SrvBind o[N_SRV];
            bool live = g_dsv_shadow;
            const TabWatch tw;
            uint64_t k = 0x7461626c65737232ull;
            for (int w = 0; w < 2; w++)
                for (uint64_t m = sh->srv_mask[w]; m; m &= m - 1) {
                    const UINT i = w * 64 + (UINT)__builtin_ctzll(m);
                    GxView *v = i < nsrv ? st.srv[i] : NULL;
                    if (texlog) { tex_log("read through", v, sh->hash); if (!i) tex_log_quads(st); }
                    srv_bind(l, v, o[i]);
                    live = live || o[i].live;
                    k = srv_bind_key(k, i, o[i]);
                }
            if ((e = g_tab_made.find(k))) { base = e->base; g_tab_n[1][1]++; }
            else {
                base = gv_alloc(sh->srv_used < N_SRV ? sh->srv_used : N_SRV);
                for (int w = 0; w < 2; w++)
                    for (uint64_t m = sh->srv_mask[w]; m; m &= m - 1) {
                        const UINT i = w * 64 + (UINT)__builtin_ctzll(m);
                        D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, base + i);
                        if (o[i].mk) l->MkSrv(o[i].r, &o[i].d, dst); else l->CopyDesc(dst, o[i].src);
                    }
                g_tab_made.put(k, base, 0);
                chk_srv_table(base, sh->srv_mask, o);
                g_tab_n[1][2]++;
            }
            const uint32_t now = tw.epoch;
            if (!tw.still()) live = true;         // (the next draw with these makes sure, and keeps it)
            if (!live) g_tab_bound.put(h, base, now);
            keeps = !live;
            stamp = now;
        }
        st.last_srv = {keeps && !texlog && !g_dsv_shadow ? sh : NULL, st.srv_rev, stamp, gen, base};
        gfx_table(l, s * 3 + RS_SRV, heap_gpu(G.gpu_view, G.inc_view, base));
    }
    prof_end(PB_SRV, pt);
    PROF(PB_SAMP);
    if (sh->samp_mask) gfx_table(l, s * 3 + RS_SAMP, heap_gpu(G.gpu_samp, G.inc_samp, stage_samplers(st)));
}
static void stage_tables(DList *l, StageState &st, bool compute, UINT root_base, GxView **uavs,
                         const uint32_t *ud = NULL, const uint32_t *uav_off = NULL) {
    // constant buffers
    UINT nwrite = st.shader ? (st.shader->srv_used < N_SRV ? st.shader->srv_used : N_SRV) : N_SRV;
    if (!G.tier3) nwrite = N_SRV;
    uint32_t base = gv_alloc(compute || !G.tier3 ? N_CBV + N_SRV + (compute ? N_UAV : 0) : N_CBV + nwrite);
    uint64_t pt = prof_begin();
    if (TS.on) table_stats(st, compute ? 5 : (int)(root_base / 3));
    cb_log(st);
    if (g_prof_on > 1 && st.shader) {
        int sg = compute ? 5 : (int)(root_base / 3);
        for (UINT i = 0; i < N_CBV; i++) if (st.shader->cb_vec4[i]) g_cb_slot_use[sg][i]++;
        g_cb_tables[sg]++;
    }
    for (uint32_t cbm = G.tier3 && st.shader ? st.shader->cb_mask | (compute && ud ? 1u << 13 : 0u) : (1u << N_CBV) - 1; cbm; cbm &= cbm - 1) {
        const UINT i = (UINT)__builtin_ctz(cbm);   // (the others are not read: left unwritten)
        D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, base + i);
        CbBind o;
        if (cb_bind(l, st, i, compute, compute ? 5 : (int)(root_base / 3), ud, o)) l->MkCbv(&o.cd, dst);
        else l->CopyDesc(dst, G.null_cbv);
    }
    // shader resources: only the slots the shader declares get a descriptor (the rest of the table is never read; resource
    // binding tier 3 lets it stay unwritten) - writing all 128 for every stage of every draw was most of a frame's CPU time
    prof_end(PB_CBV, pt);
    pt = prof_begin();
    UINT nsrv = st.srv_count < N_SRV ? st.srv_count : N_SRV;
    const bool texlog = tex_log_on();
    const bool declared = G.tier3 && st.shader;
    for (int w = 0; w < 2; w++)
    for (uint64_t sm = declared ? st.shader->srv_mask[w] : ~0ull; sm; sm &= sm - 1) {
        const UINT i = w * 64 + (UINT)__builtin_ctzll(sm);
        D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, base + N_CBV + i);
        GxView *v = i < nsrv ? st.srv[i] : NULL;
        if (texlog) { tex_log("read through", v, st.shader ? st.shader->hash : 0); if (!i) tex_log_quads(st); }
        SrvBind o;
        srv_bind(l, v, o);
        if (o.mk) l->MkSrv(o.r, &o.d, dst); else l->CopyDesc(dst, o.src);
    }
    prof_end(PB_SRV, pt);
    if (compute) {
        for (UINT i = 0; i < N_UAV; i++) {
            D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, base + N_CBV + N_SRV + i);
            GxView *v = uavs && (!st.shader || (st.shader->uav_used >> i & 1)) ? uavs[i] : NULL;
            D3D12_CPU_DESCRIPTOR_HANDLE src;
            if (v && v->res && cb_log_match(st)) {      // GUARDIANS_CB_LOG: the shader's UAVs too
                static int n;
                if (n++ < 12) {
                    D3D12_HEAP_PROPERTIES hp = {};
                    D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE;
                    GpuRes *g = res_gpu(v->res);
                    if (g->r) g->r->GetHeapProperties(&hp, &hf);
                    const D3D11_UNORDERED_ACCESS_VIEW_DESC *u = (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)v->desc;
                    hlog("own: cb log u%u: resource %p dim %d addr %llx bytes %llu, heap type %d pool %d page %d, gpu-written %d shared %d; view fmt %u dim %u first %u n %u flags %u (offset %u)",
                         i, (void *)v->res, v->res->dim, (unsigned long long)v->res->addr, (unsigned long long)g->bytes, (int)hp.Type,
                         (int)hp.MemoryPoolPreference, (int)hp.CPUPageProperty, (int)g->gpu_written, (int)g->shared, u->Format, u->ViewDimension,
                         u->Buffer.FirstElement, u->Buffer.NumElements, u->Buffer.Flags, uav_off ? uav_off[i] : 0u);
                }
            }
            if (v && view_cpu(v, &src)) {
                {   // a small shared buffer: its video-memory twin
                    GpuRes *vg = v->res->g;
                    const GpuView *gv0 = (const GpuView *)v->gpu;
                    if (vg->shared && !v->res->own_shared && vg->buffer && vg->bytes <= TWIN_MAX && twin_on() && !(uav_off && uav_off[i]) && gv0 &&
                        gv0->ud.ViewDimension == D3D12_UAV_DIMENSION_BUFFER && !(st.shader && (st.shader->counter_uavs >> i & 1)) && twin_in(l, vg)) {
                        l->MkUav(vg->twin, NULL, &gv0->ud, dst);
                        vg->gpu_written = true;
                        g_twin_out.push_back(vg);
                        continue;
                    }
                }
                res_upload(l, v->res);
                alias_sync(l, v->res);
                res_barrier(l, v->res->g, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (!v->res->g->gpu_written) note_first_gpu_write(v->res, "a compute UAV");
                watch_write(v->res, "a compute UAV", st.shader ? st.shader->hash : 0, 0);
                alias_wrote(v->res);
                v->res->g->gpu_written = true;
                uint32_t uoff = uav_off ? uav_off[i] : 0;
                const GpuView *gvo = (const GpuView *)v->gpu;
                if (uoff && gvo && gvo->ud.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC d = gvo->ud;
                    uint64_t elem = d.Buffer.StructureByteStride ? d.Buffer.StructureByteStride : 4;
                    if (d.Format != DXGI_FORMAT_UNKNOWN && d.Format != DXGI_FORMAT_R32_TYPELESS) { UINT bpe, blk; fmt_info(d.Format, &bpe, &blk); elem = bpe; }
                    bool raw = (d.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
                    bool ok = uoff % elem == 0 && (!raw || uoff % 16 == 0);
                    if (ok) {
                        d.Buffer.FirstElement += uoff / elem;
                        uint64_t total = v->res->g->bytes / elem;
                        if (d.Buffer.FirstElement >= total) ok = false;
                        else if (d.Buffer.FirstElement + d.Buffer.NumElements > total) d.Buffer.NumElements = (UINT)(total - d.Buffer.FirstElement);
                    }
                    if (ok) {
                        // The view goes straight into the table. (It was made in a scratch slot first: one slot was taken
                        // for all 8 outputs, so u1-u7 were written over other views' descriptors, and while no slot had
                        // been freed yet - a level load - none was taken and the outputs were left out.)
                        ID3D12Resource *counter = NULL;
                        if (st.shader && (st.shader->counter_uavs >> i & 1) && i < N_GDS && gds_ready()) {
                            gds_barrier(l, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            d.Buffer.CounterOffsetInBytes = (UINT64)i * 4096;
                            counter = g_gds;
                        }
                        l->MkUav(v->res->g->r, counter, &d, dst);
                        continue;
                    } else {
                        g_uav_lost++;
                        static int lw;
                        if (lw++ < 12)
                            hlog("own: compute UAV u%u at byte offset %u: no view (element %llu bytes, raw %d) - its writes left out; CS %016llx, buffer %p at %llx (%u B, bind %#x misc %#x), "
                                 "view first %u count %u", i, uoff, (unsigned long long)elem, (int)raw, st.shader ? (unsigned long long)st.shader->hash : 0ull, (void *)v->res,
                                 (unsigned long long)v->res->addr, v->res->bd.ByteWidth, v->res->bd.BindFlags, v->res->bd.MiscFlags, (unsigned)gvo->ud.Buffer.FirstElement, gvo->ud.Buffer.NumElements);
                        l->CopyDesc(dst, G.null_uav);
                        continue;
                    }
                } else if (st.shader && (st.shader->counter_uavs >> i & 1) && i < N_GDS && gds_ready()) {
                    const GpuView *gv = (const GpuView *)v->gpu;
                    if (gv && gv->ud.ViewDimension == D3D12_UAV_DIMENSION_BUFFER && gv->ud.Buffer.StructureByteStride) {
                        gds_barrier(l, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        D3D12_UNORDERED_ACCESS_VIEW_DESC d = gv->ud;
                        d.Buffer.CounterOffsetInBytes = (UINT64)i * 4096;
                        l->MkUav(v->res->g->r, g_gds, &d, dst);
                        static volatile int32_t lg;
                        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
                            hlog("own: shader %016llx counts on u%u: GDS counter %u on its view (stride %u, %u elements)",
                                 (unsigned long long)st.shader->hash, i, i, d.Buffer.StructureByteStride, d.Buffer.NumElements);
                        continue;
                    } else {
                        static volatile int32_t n;
                        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
                            hlog("own: shader %016llx counts on u%u, but the view there is not a structured buffer (dimension %u, stride %u)",
                                 (unsigned long long)st.shader->hash, i, gv ? (unsigned)gv->ud.ViewDimension : 0u, gv ? gv->ud.Buffer.StructureByteStride : 0u);
                    }
                }
                G.d3d->CopyDescriptorsSimple(1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else l->CopyDesc(dst, G.null_uav);
        }
    }
    PROF(PB_SAMP);
    const uint32_t sbase = stage_samplers(st);
    if (compute) {
        l->SetComputeRootDescriptorTable(0, heap_gpu(G.gpu_view, G.inc_view, base));
        l->SetComputeRootDescriptorTable(1, heap_gpu(G.gpu_view, G.inc_view, base + N_CBV));
        l->SetComputeRootDescriptorTable(2, heap_gpu(G.gpu_samp, G.inc_samp, sbase));
        l->SetComputeRootDescriptorTable(3, heap_gpu(G.gpu_view, G.inc_view, base + N_CBV + N_SRV));
    } else {
        l->SetGraphicsRootDescriptorTable(root_base + RS_CBV, heap_gpu(G.gpu_view, G.inc_view, base));
        l->SetGraphicsRootDescriptorTable(root_base + RS_SRV, heap_gpu(G.gpu_view, G.inc_view, base + N_CBV));
        l->SetGraphicsRootDescriptorTable(root_base + RS_SAMP, heap_gpu(G.gpu_samp, G.inc_samp, sbase));
    }
}
// The samplers a stage's shader declares (the first k of its 16 slots): a table per combination, k descriptors long - the
// shader-visible sampler heap holds 2048, so tables of 16 filled it after 128 combinations, and each time it was begun again
// the CPU waited for the GPU (mission 1's cutscenes did that every few seconds; now: samp_heap_full). The stage's last table first.
// A table starts at least 16 before the heap's end (the root signature's range is 16 long).
static inline uint32_t samp_count(const StageState &st) { return st.shader && st.shader->samp_mask ? 32 - __builtin_clz(st.shader->samp_mask) : N_SAMP; }
static uint32_t stage_samplers(StageState &st) {
    const uint32_t k = samp_count(st);
    bool same_samp = st.last_samp_ok && st.last_samp_gen == G.samp_gen;
    if (same_samp && st.last_sk >= k && st.last_samp_epoch == g_samp_epoch && !memcmp(st.samp, st.last_sp, sizeof st.samp)) return st.last_sbase;
    D3D12_CPU_DESCRIPTOR_HANDLE sh[N_SAMP];
    for (UINT i = 0; i < N_SAMP && same_samp; i++)                    // the same objects, their slots unchanged: the same descriptors
        same_samp = st.samp[i] == st.last_sp[i] && (st.samp[i] ? st.samp[i]->samp_index : 0u) == st.last_si[i] && (!st.samp[i] || st.samp[i]->samp_index);
    if (same_samp) for (UINT i = 0; i < N_SAMP; i++) sh[i].ptr = (SIZE_T)st.last_sh[i];
    else {
        same_samp = st.last_samp_ok && st.last_samp_gen == G.samp_gen;
        for (UINT i = 0; i < N_SAMP; i++) { sh[i] = sampler_cpu(st.samp[i]); same_samp = same_samp && sh[i].ptr == st.last_sh[i]; }
        for (UINT i = 0; i < N_SAMP; i++) { st.last_sp[i] = st.samp[i]; st.last_si[i] = st.samp[i] ? st.samp[i]->samp_index : 0u; }
    }
    st.last_samp_epoch = g_samp_epoch;
    if (same_samp && st.last_sk >= k) return st.last_sbase;
    uint64_t key = kmix(1469598103934665603ull, k);
    for (UINT i = 0; i < k; i++) key = kmix(key, sh[i].ptr);
    uint32_t sbase;
    auto it = G.samp_tables.find(key);
    if (it != G.samp_tables.end()) sbase = it->second;
    else {
        if (G.gs_next + k + N_SAMP > samp_half_end()) samp_heap_full();   // (the range of 16 stays inside the heap)
        sbase = G.gs_next; G.gs_next += k;
        for (UINT i = 0; i < k; i++)
            G.d3d->CopyDescriptorsSimple(1, heap_cpu(G.gpu_samp, G.inc_samp, sbase + i), sh[i], D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        G.samp_tables[key] = sbase;
        if (chk_on()) { std::lock_guard<std::mutex> g(g_chk_lock); std::vector<uint64_t> &v = g_chk_samp[heap_gpu(G.gpu_samp, G.inc_samp, sbase).ptr]; v.clear(); for (UINT i = 0; i < k; i++) v.push_back(sh[i].ptr); }
    }
    for (UINT i = 0; i < N_SAMP; i++) st.last_sh[i] = sh[i].ptr;
    st.last_sbase = sbase; st.last_samp_gen = G.samp_gen; st.last_samp_ok = true; st.last_sk = k;
    return sbase;
}
#include "gx_gpuprof.inl"
// constant-buffer census (GUARDIANS_PROF): bytes copied by size class and stage, and how many of them repeat the
// bytes the same (buffer, offset, size) had at its last copy in this frame
static uint64_t g_cb_bytes[7], g_cb_n[7], g_cb_stage[6], g_cb_dup;
static std::unordered_map<uint64_t, uint64_t> g_cb_last;
static uint64_t g_cb_last_frame;
struct CbTop { uint64_t bytes, n, offs_changed, last_off; uint32_t slot; int stage; uint64_t vs; uint64_t addr; uint32_t width; };
static std::unordered_map<uint64_t, CbTop> g_cb_top;
static void cb_census(GxResource *cb, uint64_t off, uint64_t n, int stage) {
    {
        uint64_t key = (uint64_t)(uintptr_t)cb ^ ((uint64_t)g_cb_slot << 56) ^ ((uint64_t)stage << 60) ^ (n << 20);
        CbTop &t = g_cb_top[key];
        t.bytes += n; t.n++;
        if (t.n > 1 && t.last_off != off) t.offs_changed++;
        t.last_off = off; t.slot = g_cb_slot; t.stage = stage; t.vs = g_cb_shader ? g_cb_shader->hash : 0; t.addr = cb->addr; t.width = cb->bd.ByteWidth;
    }
    int k = n <= 256 ? 0 : n <= 1024 ? 1 : n <= 4096 ? 2 : n <= 16384 ? 3 : n <= 32768 ? 4 : n < 65536 ? 5 : 6;
    g_cb_bytes[k] += n; g_cb_n[k]++;
    g_cb_stage[stage < 6 ? stage : 5] += n;
    if (g_cb_last_frame != G.frames) { g_cb_last.clear(); g_cb_last_frame = G.frames; }
    uint64_t key = (uint64_t)(uintptr_t)cb * 0x9E3779B97F4A7C15ull ^ off * 0xC2B2AE3D27D4EB4Full ^ n;
    uint64_t h = bytes_hash(res_cpu(cb) + off, n);
    auto it = g_cb_last.find(key);
    if (it != g_cb_last.end() && it->second == h) g_cb_dup += n;
    g_cb_last[key] = h;
}
static void prof_cb_log(uint64_t frames) {
    snap_census_log(frames);
    cbs_census_log(frames);
    {
        static uint64_t lb[3], lc[3], ln[3], lcn[3];
        static const char *const K[3] = {"title vertex/index", "title constants", "our (mapped) constants"};
        for (int k = 0; k < 3; k++)
            hlog("own: prof copied bytes changed before the frame's end, %s: %.2f of %.2f MB a frame (%.0f of %.0f copies)", K[k],
                 (g_late_changed[k] - lc[k]) / (double)frames / 1048576.0, (g_late_bytes[k] - lb[k]) / (double)frames / 1048576.0,
                 (double)(g_late_cn[k] - lcn[k]) / frames, (double)(g_late_n[k] - ln[k]) / frames);
        memcpy(lb, g_late_bytes, sizeof lb); memcpy(lc, g_late_changed, sizeof lc); memcpy(ln, g_late_n, sizeof ln); memcpy(lcn, g_late_cn, sizeof lcn);
        static int64_t lw, lwn;
        int64_t w = __atomic_load_n(&g_dw_late_bytes, __ATOMIC_RELAXED), wn = __atomic_load_n(&g_dw_late_n, __ATOMIC_RELAXED);
        hlog("own: prof vertex/index bytes changed between the draw and the copier's copy: %.3f MB a frame (%.1f copies)", (w - lw) / (double)frames / 1048576.0,
             (double)(wn - lwn) / frames);
        lw = w; lwn = wn;
    }
    {
        static const char *const SN[6] = {"VS", "HS", "DS", "GS", "PS", "CS"};
        for (int sg = 0; sg < 6; sg++) {
            if (!g_cb_tables[sg]) continue;
            char line[400]; int m = 0;
            for (int i = 0; i < 15; i++) m += snprintf(line + m, sizeof line - m, " b%d %.0f%%", i, 100.0 * g_cb_slot_use[sg][i] / g_cb_tables[sg]);
            hlog("own: prof constant slots declared, %s (%llu tables):%s", SN[sg], (unsigned long long)g_cb_tables[sg], line);
        }
    }
    static uint64_t lb[7], ln[7], ls[6], ld;
    double f = (double)frames;
    hlog("own: prof constants per frame: <=256 %.1f MB (%.0f), <=1K %.1f MB (%.0f), <=4K %.1f MB (%.0f), <=16K %.1f MB (%.0f), <=32K %.1f MB (%.0f), <64K %.1f MB (%.0f), 64K %.1f MB (%.0f); "
         "VS %.1f HS %.1f DS %.1f GS %.1f PS %.1f CS %.1f MB; same bytes as their last copy %.1f MB",
         (g_cb_bytes[0] - lb[0]) / f / 1048576.0, (g_cb_n[0] - ln[0]) / f, (g_cb_bytes[1] - lb[1]) / f / 1048576.0, (g_cb_n[1] - ln[1]) / f,
         (g_cb_bytes[2] - lb[2]) / f / 1048576.0, (g_cb_n[2] - ln[2]) / f, (g_cb_bytes[3] - lb[3]) / f / 1048576.0, (g_cb_n[3] - ln[3]) / f,
         (g_cb_bytes[4] - lb[4]) / f / 1048576.0, (g_cb_n[4] - ln[4]) / f, (g_cb_bytes[5] - lb[5]) / f / 1048576.0, (g_cb_n[5] - ln[5]) / f,
         (g_cb_bytes[6] - lb[6]) / f / 1048576.0, (g_cb_n[6] - ln[6]) / f,
         (g_cb_stage[0] - ls[0]) / f / 1048576.0, (g_cb_stage[1] - ls[1]) / f / 1048576.0, (g_cb_stage[2] - ls[2]) / f / 1048576.0,
         (g_cb_stage[3] - ls[3]) / f / 1048576.0, (g_cb_stage[4] - ls[4]) / f / 1048576.0, (g_cb_stage[5] - ls[5]) / f / 1048576.0,
         (g_cb_dup - ld) / f / 1048576.0);
    memcpy(lb, g_cb_bytes, sizeof lb); memcpy(ln, g_cb_n, sizeof ln); memcpy(ls, g_cb_stage, sizeof ls); ld = g_cb_dup;
    std::vector<std::pair<uint64_t, CbTop>> v(g_cb_top.begin(), g_cb_top.end());
    std::sort(v.begin(), v.end(), [](const std::pair<uint64_t, CbTop> &x, const std::pair<uint64_t, CbTop> &y) { return x.second.bytes > y.second.bytes; });
    for (size_t k = 0; k < v.size() && k < 8; k++) {
        const CbTop &t = v[k].second;
        hlog("own: prof constants top %zu: stage %d slot %u, %.1f MB a frame in %.0f copies of %llu B; buffer at %llx (%u B), offset changed %.0f times a frame, last %llu; shader %016llx",
             k, t.stage, t.slot, t.bytes / f / 1048576.0, t.n / f, (unsigned long long)(t.n ? t.bytes / t.n : 0), (unsigned long long)t.addr, t.width,
             t.offs_changed / f, (unsigned long long)t.last_off, (unsigned long long)t.vs);
    }
    g_cb_top.clear();
}
static bool g_warned_deferred;
static bool ctx_live(GxContext *c) {
    if (!G.ready) return false;
    if (c->deferred) {
        if (!g_warned_deferred) { g_warned_deferred = true; hlog("own: deferred context recording not done yet - their commands are dropped"); }
        return false;
    }
    return true;
}
enum DrawKind { DK_DRAW, DK_INDEXED, DK_INSTANCED, DK_INDEXED_INSTANCED, DK_INDIRECT };
// Draw(Indexed)InstancedIndirect(buffer, offset) (slots 40 / 41): rd_draw with DK_INDIRECT
// reads these (D3D12's draw argument layouts are D3D11's)
static thread_local GxResource *g_ind_args;
static thread_local uint64_t g_ind_call_ra;
static int g_list_depth_now();
// (dump frame) a GPU-written vertex buffer's bytes as the GPU holds them at the draw: copied into a readback buffer,
// logged by dump_vb_gpu_log once the frame is done (its CPU memory can be all zero while the GPU's copy has the data)
struct DumpVbGpu { ID3D12Resource *rb; int q; UINT slot; uint32_t bytes; GxResource *r; };
static std::vector<DumpVbGpu> g_dump_vb_gpu;
static void dump_vb_gpu(DList *l, int q, UINT slot, GxResource *r, UINT off) {
    if (g_dump_vb_gpu.size() >= 64) return;
    uint64_t n = r->g->bytes > off ? r->g->bytes - off : 0;
    if (n > (1u << 20)) n = 1u << 20;
    if (!n) return;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = n; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *rb = NULL;
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&rb))) return;
    res_barrier(l, r->g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(rb, 0, r->g->r, off, n);
    res_barrier(l, r->g, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    g_dump_vb_gpu.push_back({rb, q, slot, (uint32_t)n, r});
}
static void dump_vb_gpu_log() {
    for (DumpVbGpu &d : g_dump_vb_gpu) {
        const uint8_t *p = NULL;
        D3D12_RANGE rr = {0, d.bytes};
        if (SUCCEEDED(d.rb->Map(0, &rr, (void **)&p)) && p) {
            size_t nz = 0;
            for (size_t j = 0; j + 4 <= d.bytes; j += 4) if (*(const uint32_t *)(p + j)) nz++;
            const float *f = (const float *)p;
            const uint32_t *u = (const uint32_t *)p;
            size_t same = 0;
            for (size_t j = 0; j + 4 <= d.bytes; j += 4) same += *(const uint32_t *)(p + j) == u[0];
            hlog("own: dump draw %d VB%u %p ON THE GPU: %zu nonzero words in the first %u bytes; %g %g %g %g | %g %g %g %g; words %08x %08x %08x %08x, %zu equal the first",
                 d.q, d.slot, (void *)d.r, nz, d.bytes, f[0], f[1], f[2], f[3], d.bytes >= 32 ? f[4] : 0.0, d.bytes >= 32 ? f[5] : 0.0, d.bytes >= 32 ? f[6] : 0.0,
                 d.bytes >= 32 ? f[7] : 0.0, u[0], d.bytes >= 8 ? u[1] : 0u, d.bytes >= 12 ? u[2] : 0u, d.bytes >= 16 ? u[3] : 0u, same);
            D3D12_RANGE none = {0, 0};
            d.rb->Unmap(0, &none);
        }
        d.rb->Release();
    }
    g_dump_vb_gpu.clear();
}
// (dump frame) every mip of a texture (array slice 0) as the GPU holds it, logged by dump_tex_gpu_log: nonzero bytes per mip
struct DumpTexGpu { ID3D12Resource *rb; int q; UINT slot; GxView *v; UINT mips; UINT64 total; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16]; UINT rows[16]; UINT64 rowb[16]; };
static std::vector<DumpTexGpu> g_dump_tex_gpu;
static void dump_tex_gpu(DList *l, int q, UINT slot, GxView *v) {
    if (g_dump_tex_gpu.size() >= 48) return;
    GpuRes *g = v->res->g;
    D3D12_RESOURCE_DESC rd = g->r->GetDesc();
    DumpTexGpu t = {};
    t.q = q; t.slot = slot; t.v = v;
    t.mips = rd.MipLevels < 16 ? rd.MipLevels : 16;
    UINT64 total = 0;
    G.d3d->GetCopyableFootprints(&rd, 0, t.mips, 0, t.fp, t.rows, t.rowb, &total);
    {   // what the game's memory holds there (tiled bytes, so only a count): about the size of all mips
        UINT bpe = 4, blk = 1;
        fmt_info(rd.Format, &bpe, &blk);
        uint64_t bytes = (uint64_t)rd.Width * rd.Height * (bpe ? bpe : 4) / ((uint64_t)blk * blk) * 4 / 3, nz = 0, unread = 0;
        const uint8_t *p = v->res->addr ? (const uint8_t *)v->res->addr : NULL;
        for (uint64_t o = 0; p && o < bytes; o += 4096) {
            uint8_t page[4096];
            uint64_t n = bytes - o < 4096 ? bytes - o : 4096;
            if (!safe_copy(page, p + o, n)) { unread += n; continue; }
            for (uint64_t j = 0; j < n; j++) nz += page[j] != 0;
        }
        hlog("own: dump draw %d PS t%u %p (%llux%u, format %u, %u mips, resource dim %u, tile %u, addr %llx): in the game's memory %llu of %llu bytes nonzero, %llu unreadable; copyable size %llu",
             q, slot, (void *)v->res, (unsigned long long)rd.Width, rd.Height, (unsigned)rd.Format, rd.MipLevels, (unsigned)rd.Dimension, v->res->tile,
             (unsigned long long)v->res->addr, (unsigned long long)nz, (unsigned long long)bytes, (unsigned long long)unread, (unsigned long long)total);
    }
    if (!total || total == ~0ull) return;
    t.total = total;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&t.rb);
    if (FAILED(hr)) { hlog("own: dump draw %d PS t%u: readback buffer of %llu bytes not made (hr %08x)", q, slot, (unsigned long long)total, (unsigned)hr); return; }
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT m = 0; m < t.mips; m++) {
        D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
        dl.pResource = t.rb; dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dl.PlacedFootprint = t.fp[m];
        sl.pResource = g->r; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = m;
        l->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);
    }
    res_barrier(l, g, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g_dump_tex_gpu.push_back(t);
}
static void dump_tex_gpu_log() {
    for (DumpTexGpu &t : g_dump_tex_gpu) {
        const uint8_t *p = NULL;
        D3D12_RANGE rr = {0, (SIZE_T)t.total};
        if (FAILED(t.rb->Map(0, &rr, (void **)&p)) || !p) { hlog("own: dump draw %d PS t%u: readback not mapped", t.q, t.slot); t.rb->Release(); continue; }
        const D3D11_SHADER_RESOURCE_VIEW_DESC *s = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)t.v->desc;
        char line[1200];
        int m = snprintf(line, sizeof line, "own: dump draw %d PS t%u %p (%ux%u, format %u, %u mips; view dim %u most detailed %u count %u, view min LOD %g, resource min LOD %g) ON THE GPU, nonzero bytes per mip:",
                         t.q, t.slot, (void *)t.v->res, t.v->res->t2.Width, t.v->res->t2.Height, (unsigned)t.v->res->t2.Format, t.mips, (unsigned)s->ViewDimension,
                         s->Texture2D.MostDetailedMip, s->Texture2D.MipLevels, t.v->min_lod, t.v->res->min_lod);
        for (UINT k = 0; k < t.mips && m < (int)sizeof line - 40; k++) {
            uint64_t nz = 0, all = 0;
            for (UINT y = 0; y < t.rows[k]; y++) {
                const uint8_t *row = p + t.fp[k].Offset + (UINT64)y * t.fp[k].Footprint.RowPitch;
                for (UINT64 x = 0; x < t.rowb[k]; x++) nz += row[x] != 0;
                all += t.rowb[k];
            }
            m += snprintf(line + m, sizeof line - m, " %u:%llu/%llu", k, (unsigned long long)nz, (unsigned long long)all);
        }
        if (t.mips >= 1 && t.fp[0].Footprint.Format != DXGI_FORMAT_UNKNOWN && (t.rowb[0] / (t.fp[0].Footprint.Width ? t.fp[0].Footprint.Width : 1)) == 4) {
            // 32-bit texels: how uniform is mip 0 (a target that only got its clear is one value), and a few samples
            std::unordered_map<uint32_t, uint32_t> seen;
            uint32_t first = *(const uint32_t *)(p + t.fp[0].Offset), same = 0, looked = 0;
            for (UINT y = 0; y < t.rows[0]; y += 17)
                for (UINT x = 0; x < t.fp[0].Footprint.Width; x += 13) {
                    uint32_t w = *(const uint32_t *)(p + t.fp[0].Offset + (UINT64)y * t.fp[0].Footprint.RowPitch + x * 4ull);
                    looked++; same += w == first;
                    if (seen.size() < 4096) seen[w]++;
                }
            m += snprintf(line + m, sizeof line - m, "; mip 0: %u of %u samples equal the first texel %08x, %zu distinct values; GPU side %p resource %p",
                          same, looked, first, seen.size(), (void *)t.v->res->g, t.v->res->g ? (void *)t.v->res->g->r : NULL);
        }
        hlog("%s", line);
        if (t.mips >= 1 && t.rows[0] * t.rowb[0] <= (4u << 20)) {   // small textures: mip 0 as raw rows (data\logs\dump\tex-<draw>-t<slot>-<w>x<h>-f<fmt>.bin)
            wchar_t path[MAX_PATH + 96];
            swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\tex-%d-t%u-%ux%u-f%u.bin", g_dir, t.q, t.slot, t.fp[0].Footprint.Width,
                     t.rows[0], (unsigned)t.v->res->t2.Format);
            if (FILE *f = _wfopen(path, L"wb")) {
                for (UINT y = 0; y < t.rows[0]; y++) fwrite(p + t.fp[0].Offset + (UINT64)y * t.fp[0].Footprint.RowPitch, 1, (size_t)t.rowb[0], f);
                fclose(f);
            }
        }
        D3D12_RANGE none = {0, 0};
        t.rb->Unmap(0, &none);
        t.rb->Release();
    }
    g_dump_tex_gpu.clear();
}
static void note_first_gpu_write(GxResource *r, const char *how) {   // (diagnostic) draw-arguments buffers
    {   // GUARDIANS_GPUW_LOG=1 (diagnostic): every buffer's first GPU write (what wrote it), not only draw arguments
        static int all = -1;
        if (all < 0) { char v[8] = {}; all = env_get("GUARDIANS_GPUW_LOG", v, sizeof v) && v[0] == '1'; }
        static volatile int32_t na;
        if (all && r && r->dim == 1 && __atomic_add_fetch(&na, 1, __ATOMIC_RELAXED) <= 3000)
            hlog("own: gpuw: buffer %p at %llx (%u B, bind %#x, misc %#x) first written by the GPU: %s (%s)", (void *)r, (unsigned long long)r->addr,
                 r->bd.ByteWidth, r->bd.BindFlags, r->bd.MiscFlags, how, g_list_depth_now() ? "from a command list" : "directly");
    }
    if (!r || r->dim != 1 || !(r->bd.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS)) return;
    static volatile int32_t n;
    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) > 40) return;
    char made[64];
    where(r->made_ra, made, sizeof made);
    hlog("own: draw-arguments buffer %p (%u B, made at %s) first written by the GPU: %s (%s)", (void *)r, r->bd.ByteWidth, made, how,
         g_list_depth_now() ? "from a command list" : "directly");
}
#include "gx_argtrace.inl"
#include "gx_fillwatch.inl"
static thread_local UINT g_ind_off;
static thread_local bool g_ind_indexed;
#include "gx_bbox.inl"
#include "gx_so.inl"
static ID3D12CommandSignature *g_sig_draw[2];
// GUARDIANS_LUMA=1 (diagnostic): each frame's (VS, PS) pairs with their draw counts, first render target and blend,
// kept for the last 160 frames, so a flash the brightness probe finds (gx.cpp luma_read) can be told apart by what
// was drawn in it: fsl_report lists the pairs new in the flash frames or drawn much more often than just before.
struct FslKey { uint64_t vs, ps; bool operator<(const FslKey &o) const { return vs != o.vs ? vs < o.vs : ps < o.ps; } };
struct FslVal { uint32_t draws, rtw, rth, rtf, nrt, blend, src, dst, op; };
static int g_fsl_on = -1;
static std::map<FslKey, FslVal> g_fsl_cur;
static std::mutex g_fsl_lock;
static std::deque<std::pair<uint64_t, std::map<FslKey, FslVal>>> g_fsl_frames;
static bool fsl_on() {
    if (g_fsl_on < 0) { char v[8]; g_fsl_on = env_get("GUARDIANS_LUMA", v, sizeof v) && v[0] == '2' ? 1 : 0; }
    return g_fsl_on == 1;
}
// a frame dump of the next frame asked for (gx_dump.inl's dump_present arms it): GUARDIANS_LUMA_DUMP=<seconds> (the
// first flash after that time, gx.cpp luma_read) or GUARDIANS_DUMP_ON_PS=<hash> (the first draw with that pixel
// shader after 60 s, fsl_note)
static volatile LONG g_luma_dump_req;
static void fsl_note(RState *rs) {
    if (!fsl_on()) return;
    FslKey k{rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0, rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0};
    {   // every shader drawn with, once: its bytecode to data\logs\shaders (offline reading)
        static std::set<uint64_t> saved;
        for (int s = 0; s < 2; s++) {
            GxShader *sh = rs->st[s ? ST_PS : ST_VS].shader;
            if (!sh || !saved.insert(sh->hash ^ (uint64_t)s).second) continue;
            std::wstring dir = std::wstring(g_dir) + L"data\\logs\\shaders";
            CreateDirectoryW(dir.c_str(), NULL);
            wchar_t path[MAX_PATH + 64];
            swprintf(path, sizeof path / sizeof *path, L"%ls\\%ls-%016llx.dxbc", dir.c_str(), s ? L"ps" : L"vs", (unsigned long long)sh->hash);
            FILE *f = _wfopen(path, L"wb");
            if (f) { fwrite(sh->code, 1, sh->len, f); fclose(f); }
        }
        static std::vector<uint64_t> dump_ps;     // (a comma list: the first of them drawn)
        static bool dump_ps_read;
        static double dump_ps_after = 60;         // GUARDIANS_DUMP_ON_PS_AFTER=<seconds>
        if (!dump_ps_read) {
            dump_ps_read = true;
            char v[200] = {};
            if (env_get("GUARDIANS_DUMP_ON_PS", v, sizeof v))
                for (char *t = strtok(v, ","); t; t = strtok(NULL, ",")) dump_ps.push_back(strtoull(t, NULL, 16));
            if (env_get("GUARDIANS_DUMP_ON_PS_AFTER", v, sizeof v)) dump_ps_after = atof(v);
        }
        if (!dump_ps.empty() && std::find(dump_ps.begin(), dump_ps.end(), k.ps) != dump_ps.end() && now_s() > dump_ps_after) {
            dump_ps.clear();                      // once
            InterlockedExchange(&g_luma_dump_req, 1);
            hlog("own: PS %016llx drawn: a frame dump of the next frame asked for (GUARDIANS_DUMP_ON_PS)", (unsigned long long)k.ps);
        }
    }
    FslVal &v = g_fsl_cur[k];
    if (!v.draws) {
        GxResource *r = rs->nrtv && rs->rtv[0] ? rs->rtv[0]->res : NULL;
        if (r && r->dim == 3) { v.rtw = r->t2.Width; v.rth = r->t2.Height; v.rtf = (uint32_t)res_format(r); }
        v.nrt = rs->nrtv;
        const D3D11_BLEND_DESC *bd = rs->blend ? (const D3D11_BLEND_DESC *)rs->blend->desc : NULL;
        if (bd) { v.blend = bd->RenderTarget[0].BlendEnable; v.src = bd->RenderTarget[0].SrcBlend; v.dst = bd->RenderTarget[0].DestBlend; v.op = bd->RenderTarget[0].BlendOp; }
    }
    v.draws++;
}
static void fsl_frame_end(uint64_t frame) {
    if (!fsl_on()) return;
    std::lock_guard<std::mutex> g(g_fsl_lock);
    g_fsl_frames.emplace_back(frame, std::move(g_fsl_cur));
    g_fsl_cur.clear();
    while (g_fsl_frames.size() > 160) g_fsl_frames.pop_front();
}
// a flash in frames [f0, f1]: the pairs drawn then but not in frames [f0 - 40, f0 - 6], or many times more often
static void fsl_report(uint64_t f0, uint64_t f1) {
    std::map<FslKey, FslVal> in, before;
    int nin = 0, nbefore = 0;
    {
        std::lock_guard<std::mutex> g(g_fsl_lock);
        for (auto &fr : g_fsl_frames) {
            bool a = fr.first >= f0 && fr.first <= f1, b = fr.first + 40 >= f0 && fr.first + 6 <= f0;
            if (!a && !b) continue;
            (a ? nin : nbefore)++;
            for (auto &kv : fr.second) {
                FslVal &t = (a ? in : before)[kv.first];
                uint32_t d = t.draws;
                t = kv.second;
                t.draws = d + kv.second.draws;
            }
        }
    }
    hlog("own: [luma] flash in frames %llu-%llu (%d of them kept; %d frames before): the shaders new or much busier in it:",
         (unsigned long long)f0, (unsigned long long)f1, nin, nbefore);
    int n = 0;
    for (auto &kv : in) {
        auto it = before.find(kv.first);
        double a = nin ? (double)kv.second.draws / nin : 0, b = it != before.end() && nbefore ? (double)it->second.draws / nbefore : 0;
        if (b > 0 && a < b * 2 + 2) continue;
        if (++n > 40) break;
        const FslVal &v = kv.second;
        hlog("own:   VS %016llx PS %016llx: %.1f draws a frame (before %.1f), rt0 %ux%u fmt %u (%u targets), blend %u src %u dst %u op %u",
             (unsigned long long)kv.first.vs, (unsigned long long)kv.first.ps, a, b, v.rtw, v.rth, v.rtf, v.nrt, v.blend, v.src, v.dst, v.op);
    }
    if (!n) hlog("own:   (none)");
}
// GUARDIANS_FLARE_DIAG=1 (diagnostic): a lens flare's occlusion test (VS ...c7ad7ce4: 4 vertices, a count query
// counting) projected on the CPU as its vertex shader does - world = cb4 row (cb9[3].x * 3 + j) . (v0 * cb9[0] + cb9[1])
// + cb4 row .w - cb8[7], clip = cb8[19..22] . world - and its pixel area kept for flare_diag_tick (gx_query.inl)
static void flare_quad_note(RState *rs, DrawKind k, UINT a, UINT b) {
    if (!flare_diag_on() || k != DK_DRAW || a != 4) return;
    const StageState &st = rs->st[ST_VS];
    if (!st.shader || (uint32_t)st.shader->hash != 0xc7ad7ce4u || OQ.active.size() != 1) return;
    GxResource *c4 = st.cb[4], *c8 = st.cb[8], *c9 = st.cb[9], *vb = rs->vb[0];
    if (!c4 || !c8 || !c9 || !vb || !rs->layout || rs->layout->elems.empty() || c4->dim != 1 || c8->dim != 1 || c9->dim != 1 || vb->dim != 1) return;
    const D3D11_INPUT_ELEMENT_DESC &el = rs->layout->elems[0];
    static int told;
    if (!told++) {
        std::string t;
        for (size_t i = 0; i < rs->layout->elems.size(); i++) {
            const D3D11_INPUT_ELEMENT_DESC &x = rs->layout->elems[i];
            char s[120];
            snprintf(s, sizeof s, " [%s%u fmt %u slot %u +%u]", i < rs->layout->names.size() ? rs->layout->names[i].c_str() : "?", x.SemanticIndex,
                     (unsigned)x.Format, x.InputSlot, x.AlignedByteOffset);
            t += s;
        }
        hlog("own: flare test draw: layout%s; vb0 %u B stride %u offset %u; cb4 +%u cb8 +%u cb9 +%u", t.c_str(), vb->bd.ByteWidth, rs->vb_stride[0],
             rs->vb_off[0], st.cb_off[4], st.cb_off[8], st.cb_off[9]);
    }
    if (el.InputSlot != 0 || !rs->vb_stride[0]) return;
    uint64_t vo = (uint64_t)rs->vb_off[0] + (uint64_t)b * rs->vb_stride[0] + el.AlignedByteOffset, vn = 3ull * rs->vb_stride[0] + 12;
    if (st.cb_off[9] + 64 > c9->bd.ByteWidth || st.cb_off[8] + 23 * 16 > c8->bd.ByteWidth || vo + vn > vb->bd.ByteWidth) return;
    const float *C9 = (const float *)(res_cpu(c9) + st.cb_off[9]), *C8 = (const float *)(res_cpu(c8) + st.cb_off[8]);
    int32_t base = ((const int32_t *)C9)[12] * 3;
    if (base < 0 || st.cb_off[4] + (uint64_t)(base + 3) * 16 > c4->bd.ByteWidth) return;
    const float *C4 = (const float *)(res_cpu(c4) + st.cb_off[4]) + base * 4;
    float px[4], py[4];
    for (int i = 0; i < 4; i++) {
        const float *v = (const float *)(res_cpu(vb) + vo + (uint64_t)i * rs->vb_stride[0]);
        float m[3] = {v[0] * C9[0] + C9[4], v[1] * C9[1] + C9[5], v[2] * C9[2] + C9[6]}, w[4];
        for (int j = 0; j < 3; j++) w[j] = m[0] * C4[j * 4] + m[1] * C4[j * 4 + 1] + m[2] * C4[j * 4 + 2] + C4[j * 4 + 3] - C8[7 * 4 + j];
        w[3] = 1;
        float cl[4];
        for (int r = 0; r < 4; r++) cl[r] = w[0] * C8[(19 + r) * 4] + w[1] * C8[(19 + r) * 4 + 1] + w[2] * C8[(19 + r) * 4 + 2] + C8[(19 + r) * 4 + 3];
        if (!(cl[3] > 1e-6f)) return;              // (a corner behind the camera: not measured)
        px[i] = (cl[0] / cl[3] * 0.5f + 0.5f) * rs->vp[0].Width + rs->vp[0].TopLeftX;
        py[i] = (0.5f - cl[1] / cl[3] * 0.5f) * rs->vp[0].Height + rs->vp[0].TopLeftY;
    }
    auto tri = [&](int p, int q, int r) { return fabsf((px[q] - px[p]) * (py[r] - py[p]) - (px[r] - px[p]) * (py[q] - py[p])) * 0.5f; };
    float area = tri(0, 1, 2) + tri(1, 3, 2);      // (a strip: 0 1 2, 1 3 2)
    float x0 = std::min(std::min(px[0], px[1]), std::min(px[2], px[3])), x1 = std::max(std::max(px[0], px[1]), std::max(px[2], px[3]));
    float y0 = std::min(std::min(py[0], py[1]), std::min(py[2], py[3])), y1 = std::max(std::max(py[0], py[1]), std::max(py[2], py[3]));
    float vx0 = rs->vp[0].TopLeftX, vy0 = rs->vp[0].TopLeftY, vx1 = vx0 + rs->vp[0].Width, vy1 = vy0 + rs->vp[0].Height;
    float on = std::max(0.f, std::min(x1, vx1) - std::max(x0, vx0)) * std::max(0.f, std::min(y1, vy1) - std::max(y0, vy0));
    std::lock_guard<std::mutex> g(g_fq_lock);
    g_fq[OQ.active[0]] = FlareQuad{area, on, G.frames};
}
static void light_test_note(RState *rs, DrawKind k, UINT a, UINT b) {   // (GUARDIANS_LIGHT_DIAG, gx_query.inl)
    if (!light_diag_on() || k != DK_DRAW || a != 60) return;
    const StageState &st = rs->st[ST_VS];
    if (!st.shader || (uint32_t)st.shader->hash != 0x04375bc1u || OQ.active.size() != 1) return;
    GxResource *c4 = st.cb[4], *c8 = st.cb[8], *c9 = st.cb[9], *vb = rs->vb[0];
    static int told;
    if (!c4 || !c8 || !c9 || !vb || !rs->layout || rs->layout->elems.empty() || !rs->vb_stride[0]) {
        if (told++ < 4) hlog("own: light test draw with something unbound: cb4 %p cb8 %p cb9 %p vb %p stride %u", (void *)c4, (void *)c8, (void *)c9, (void *)vb, rs->vb_stride[0]);
        return;
    }
    const D3D11_INPUT_ELEMENT_DESC &el = rs->layout->elems[0];
    uint64_t vo = (uint64_t)rs->vb_off[0] + (uint64_t)b * rs->vb_stride[0] + el.AlignedByteOffset, vn = 59ull * rs->vb_stride[0] + (el.Format == DXGI_FORMAT_R16G16B16A16_SNORM ? 8 : 12);
    static int bad;
    if (st.cb_off[9] + 64 > c9->bd.ByteWidth || st.cb_off[8] + 23 * 16 > c8->bd.ByteWidth || vo + vn > vb->bd.ByteWidth) {
        if (bad++ < 6) hlog("own: light test draw past a buffer's end: cb9 +%u of %u, cb8 +%u of %u, vb +%llu + %llu of %u (stride %u, offset %u, start %u, element +%u fmt %u)", st.cb_off[9],
                            c9->bd.ByteWidth, st.cb_off[8], c8->bd.ByteWidth, (unsigned long long)vo, (unsigned long long)vn, vb->bd.ByteWidth, rs->vb_stride[0], rs->vb_off[0], b,
                            el.AlignedByteOffset, (unsigned)el.Format);
        return;
    }
    const float *C9 = (const float *)(res_cpu(c9) + st.cb_off[9]), *C8 = (const float *)(res_cpu(c8) + st.cb_off[8]);
    int32_t base = ((const int32_t *)C9)[12] * 3;
    if (base < 0 || st.cb_off[4] + (uint64_t)(base + 3) * 16 > c4->bd.ByteWidth) {
        if (bad++ < 6) hlog("own: light test draw with a bad instance: cb9[3].x / 3 = %d (cb9 +%u of %u: %g %g %g %g), cb4 +%u of %u", base / 3, st.cb_off[9], c9->bd.ByteWidth, C9[0], C9[1], C9[2],
                            C9[12], st.cb_off[4], c4->bd.ByteWidth);
        return;
    }
    const float *C4 = (const float *)(res_cpu(c4) + st.cb_off[4]) + base * 4;
    LightTest t = {{C4[3], C4[7], C4[11]}, 0, 1e9f, 1e9f, -1e9f, -1e9f, -1e9f, 1e9f, rs->vp[0].Width, rs->vp[0].Height, 0, G.frames, G.draws};
    for (int i = 0; i < 60; i++) {
        const uint8_t *vp = res_cpu(vb) + vo + (uint64_t)i * rs->vb_stride[0];
        float v[3];
        if (el.Format == DXGI_FORMAT_R16G16B16A16_SNORM) for (int j = 0; j < 3; j++) v[j] = std::max(-1.f, ((const int16_t *)vp)[j] / 32767.f);
        else memcpy(v, vp, 12);
        float m[3] = {v[0] * C9[0] + C9[4], v[1] * C9[1] + C9[5], v[2] * C9[2] + C9[6]}, w[3], cl[4], rr = 0;
        for (int j = 0; j < 3; j++) { float o = m[0] * C4[j * 4] + m[1] * C4[j * 4 + 1] + m[2] * C4[j * 4 + 2]; rr += o * o; w[j] = o + C4[j * 4 + 3] - C8[7 * 4 + j]; }
        t.r = std::max(t.r, sqrtf(rr));
        for (int r = 0; r < 4; r++) cl[r] = w[0] * C8[(19 + r) * 4] + w[1] * C8[(19 + r) * 4 + 1] + w[2] * C8[(19 + r) * 4 + 2] + C8[(19 + r) * 4 + 3];
        if (!(cl[3] > 1e-6f)) { t.behind++; continue; }
        float x = (cl[0] / cl[3] * 0.5f + 0.5f) * t.vpw, y = (0.5f - cl[1] / cl[3] * 0.5f) * t.vph, z = cl[2] / cl[3];
        t.x0 = std::min(t.x0, x); t.x1 = std::max(t.x1, x); t.y0 = std::min(t.y0, y); t.y1 = std::max(t.y1, y);
        t.znear = std::max(t.znear, z); t.zfar = std::min(t.zfar, z);
    }
    if (told < 8) {
        told++;
        const int16_t *q = (const int16_t *)(res_cpu(vb) + vo);
        hlog("own: light test draw: first corners %d %d %d / %d %d %d / %d %d %d; projected %.0f,%.0f..%.0f,%.0f depth %.6f..%.6f behind %d", q[0], q[1], q[2], q[4], q[5], q[6], q[8], q[9], q[10],
             t.x0, t.y0, t.x1, t.y1, t.zfar, t.znear, t.behind);
        hlog("own: light test draw: stride %u offset %u start %u, element fmt %u +%u; cb9 %.3f %.3f %.3f / %.3f %.3f %.3f; cb4 rows %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f",
             rs->vb_stride[0], rs->vb_off[0], b, (unsigned)el.Format, el.AlignedByteOffset, C9[0], C9[1], C9[2], C9[4], C9[5], C9[6], C4[0], C4[1], C4[2], C4[3], C4[4], C4[5],
             C4[6], C4[7], C4[8], C4[9], C4[10], C4[11]);
    }
    g_lt[OQ.active[0]] = t;
}
// A draw the engine leaves out, counted by the line that did ("own: draws left out", every 10 s). An occlusion test
// around it would count 0 - "hidden" - for something that was never drawn: it answers "visible" instead.
static struct { int line; uint64_t n, in_query; uint32_t vs, ps, count; } g_drop[16];
static void draw_dropped(int line, const RState *rs, UINT count) {
    uint32_t vs = rs->st[ST_VS].shader ? (uint32_t)rs->st[ST_VS].shader->hash : 0, ps = rs->st[ST_PS].shader ? (uint32_t)rs->st[ST_PS].shader->hash : 0;
    qt("X dropped at line %d: VS %08x PS %08x a %u in-queries %zu", line, vs, ps, count, OQ.active.size());
    for (GxQuery *q : OQ.active) q->oq_drew_not = true;
    for (auto &d : g_drop) {
        if (d.line && d.line != line) continue;
        d.line = line; d.n++; d.vs = vs; d.ps = ps; d.count = count;
        if (!OQ.active.empty()) d.in_query++;
        return;
    }
}
static void drop_status() {                       // the status thread
    static uint64_t last;
    uint64_t sum = 0;
    for (auto &d : g_drop) sum += d.n;
    if (sum == last) return;
    last = sum;
    std::string t;
    for (auto &d : g_drop) {
        if (!d.line) break;
        char b[160];
        snprintf(b, sizeof b, " line %d: %llu (%llu in an occlusion test; last VS %08x PS %08x, %u)", d.line, (unsigned long long)d.n, (unsigned long long)d.in_query, d.vs, d.ps, d.count);
        t += b;
    }
    hlog("own: draws left out:%s", t.c_str());
}
// any per-draw diagnostic on (looked at once a frame: some arm themselves at a time given)
// A draw that can change nothing is left out: no color, depth or stencil written, no UAV, no stream output, and no query
// of the GPU's counting it. The game's occlusion tests are such draws - a box per group of instances, ~1500 a frame in mission 2,
// between a Begin and an End of a query that is not issued (gx_query.inl, mode 3). GUARDIANS_DRAW_NOTHING=1 (test): drawn.
static uint64_t g_draws_nothing;
static bool state_writes_color(const GxState *b, UINT nrt) {
    if (!b) return true;
    const D3D11_BLEND_DESC *d = (const D3D11_BLEND_DESC *)b->desc;
    for (UINT i = 0; i < nrt && i < 8; i++) if (d->RenderTarget[d->IndependentBlendEnable ? i : 0].RenderTargetWriteMask & 15) return true;
    return false;
}
static bool state_writes_depth(const GxState *z) {
    if (!z) return true;                          // (D3D11's default: tested and written)
    const D3D11_DEPTH_STENCIL_DESC *d = (const D3D11_DEPTH_STENCIL_DESC *)z->desc;
    if (d->DepthEnable && d->DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO) return true;
    if (!d->StencilEnable || !d->StencilWriteMask) return false;
    for (const D3D11_DEPTH_STENCILOP_DESC &f : {d->FrontFace, d->BackFace})
        if (f.StencilFailOp != D3D11_STENCIL_OP_KEEP || f.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP || f.StencilPassOp != D3D11_STENCIL_OP_KEEP) return true;
    return false;
}
static bool g_null_uavs;                          // the fixed table of null UAVs is written
static bool draw_does_nothing(const RState *rs) {
    static int on = -1;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_DRAW_NOTHING", v, sizeof v) && v[0] == '1'); }
    if (!on) return false;
    if (rs->dsv && state_writes_depth(rs->depth)) return false;
    if (rs->st[ST_PS].shader && rs->nrtv && state_writes_color(rs->blend, rs->nrtv)) {
        for (UINT i = 0; i < rs->nrtv && i < 8; i++) if (rs->rtv[i]) return false;
    }
    if (rs->st[ST_GS].shader && rs->st[ST_GS].shader->so_hash) return false;
    for (int s = 0; s < 5; s++) if (rs->st[s].shader && rs->st[s].shader->uav_used) return false;
    return !oq_counting();
}
static bool draw_diag() {
    static uint64_t frame = ~0ull;
    static bool on;
    if (frame != G.frames) {
        frame = G.frames;
        on = bbox_on() || flare_diag_on() || light_diag_on() || fsl_on() || qt_on() || g_so_log || gp_on() || dump_capturing() || nan_watch_on() || g_exp_mode_global > 0;
    }
    return on || dump_capturing();
}
static void rd_draw(GxContext *c, DrawKind k, UINT a, UINT b, UINT cc, INT d, UINT e) {
    if (!ctx_live(c)) return;
    if (!a || ((k == DK_INSTANCED || k == DK_INDEXED_INSTANCED) && !b)) return;      // nothing to draw
    if (PW *w = t_pw) return par_draw(*w, c, (int)k, a, b, cc, d, e);   // a drawing thread, ahead of its turn
    RState *rs = ctx_rs(c);
    if (draw_does_nothing(rs) && !draw_diag()) { g_draws_nothing++; return; }
    const ParStop stop;
    lc_break(0);
    std::lock_guard<std::mutex> lk(G.lock);
    PROF(PB_DRAW);
    { static bool joined; if (!joined) { joined = true; smp_join('R'); } }
    if (!rs->st[ST_VS].shader) return draw_dropped(__LINE__, rs, a);
    if (g_watch_on == 2) {   // GUARDIANS_WATCH_BUFFERS=all: vertex buffers drawn for the first time, per frame (bursts = objects switched on)
        static uint64_t frame = ~0ull;
        static std::vector<std::pair<uint32_t, double>> firsts;   // size, age
        static double last_line;
        if (frame != G.frames) {
            if (!firsts.empty() && (firsts.size() >= 8 || now_s() - last_line > 1)) {
                std::string line;
                size_t shown = 0;
                for (auto &f : firsts) { if (shown++ >= 24) break; char q[48]; snprintf(q, sizeof q, " %u(%.0fs)", f.first, f.second); line += q; }
                hlog("own: watch: frame %llu: %zu vertex buffer(s) drawn for the first time (bytes(age)):%s", (unsigned long long)frame, firsts.size(), line.c_str());
                last_line = now_s();
            }
            firsts.clear();
            frame = G.frames;
        }
        GxResource *v0 = rs->vb[0];
        if (v0 && v0->watch == 3) {
            v0->watch = 4;
            firsts.push_back({v0->bd.ByteWidth, now_s() - v0->made_t});
            static FILE *fd;   // every first draw, for offline study: data\logs\first-draws.txt
            if (!fd) { fd = _wfopen((std::wstring(g_dir) + L"data\\logs\\first-draws.txt").c_str(), L"w"); if (fd) fprintf(fd, "# time frame bytes address age-s vs ps count site list-depth\n"); }
            if (fd) {
                fprintf(fd, "%.3f %llu %u %llx %.1f %016llx %016llx %u %llx %d\n", now_s(), (unsigned long long)G.frames, v0->bd.ByteWidth, (unsigned long long)v0->addr,
                        now_s() - v0->made_t, (unsigned long long)rs->st[ST_VS].shader->hash,
                        rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull, a, (unsigned long long)draw_site_now(), (int)g_list_depth_now());
                fflush(fd);
            }
        }
    } else if (g_watch_on > 0) {   // GUARDIANS_WATCH_BUFFERS: a watched mesh's first draw with each vertex shader, and its draws per second
        GxResource *w[3] = {rs->vb[0], rs->vb[1], rs->ib};
        static std::set<std::pair<GxResource *, uint64_t>> seen;
        static std::map<std::pair<GxResource *, uint64_t>, uint32_t> per_s;
        static double next_s;
        uint64_t vs = rs->st[ST_VS].shader->hash;
        for (int i = 0; i < 3; i++)
            if (w[i] && w[i]->watch) {
                if (i == 2 && (w[0] && w[0]->watch)) continue;
                per_s[{w[i], vs}]++;
                if (seen.insert({w[i], vs}).second && seen.size() < 400)
                    hlog("own: watch: buffer %p (%u B at %llx) drawn as %s with VS %016llx PS %016llx for the first time, %.2f s after it was made: %u %s x %u, start %u, base %d, frame %llu",
                         (void *)w[i], w[i]->bd.ByteWidth, (unsigned long long)w[i]->addr, i == 2 ? "index buffer" : i ? "VB1" : "VB0",
                         (unsigned long long)vs, rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull, now_s() - w[i]->made_t,
                         a, k == DK_INDEXED || k == DK_INDEXED_INSTANCED ? "indices" : "vertices", (k == DK_INSTANCED || k == DK_INDEXED_INSTANCED) ? b : 1u,
                         k == DK_INSTANCED || k == DK_INDEXED_INSTANCED ? cc : b, d, (unsigned long long)G.frames);
                w[i]->watch = 2;
            }
        double t = now_s();
        if (t >= next_s) {
            if (!per_s.empty()) {
                std::string line;
                for (auto &kv : per_s) { char q[96]; snprintf(q, sizeof q, " %p/%016llx %u", (void *)kv.first.first, (unsigned long long)kv.first.second, kv.second); line += q; }
                hlog("own: watch: draws since the last line (buffer/VS count):%s", line.c_str());
                per_s.clear();
            }
            next_s = t + 1;
        }
    }
    if (G.draws_in_part >= PART_DRAWS && !g_par_batch) gfx_cut();
    gfx_reserve();
    DList *l = gfx_list();
    if (!l) return draw_dropped(__LINE__, rs, a);
    if (dump_capturing() && rs->st[ST_PS].shader && rs->dsv && rs->dsv->res && rs->dsv->res->g) {   // GUARDIANS_DUMP_SRV_PS: its stencil
        static char want[24] = {1};
        if (want[0] == 1) { want[0] = 0; env_get("GUARDIANS_DUMP_SRV_PS", want, sizeof want); }
        char hx[24];
        snprintf(hx, sizeof hx, "%016llx", (unsigned long long)rs->st[ST_PS].shader->hash);
        if (want[0] && !strncmp(hx, want, strlen(want))) dump_stencil(l, rs->dsv->res->g, "stencil-before");
    }
    {
        GxResource *more[7] = {};
        for (UINT k = 1; k < rs->nrtv && k < 8; k++) more[k - 1] = rs->rtv[k] && rs->rtv[k]->res ? rs->rtv[k]->res : NULL;
        dump_target(l, rs->nrtv && rs->rtv[0] && rs->rtv[0]->res ? rs->rtv[0]->res : rs->dsv ? rs->dsv->res : NULL, "draw", more);
    }
    if (dump_capturing()) dump_run(l, rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0);
    if (nan_watch_on()) nan_run(l, rs);
    g_in_draw = true;
    g_draw_broken = false;
    struct Guard { ~Guard() { g_in_draw = false; g_cur_dsv = NULL; } } guard;
    // targets
    uint64_t pt_targets = prof_begin();
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[8], dsv;
    ID3D12Resource *rtv_res[8] = {};
    DXGI_FORMAT rtf[8] = {};
    UINT nrt = 0, samples = 1;
    for (UINT i = 0; i < rs->nrtv && i < 8; i++) {
        GxView *v = rs->rtv[i];
        if (!v || !view_cpu(v, &rtv[nrt])) continue;
        alias_sync(l, v->res);
        res_barrier(l, v->res->g, D3D12_RESOURCE_STATE_RENDER_TARGET);
        watch_write(v->res, "a render target", rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0, rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0);
        alias_wrote(v->res);
        v->res->g->gpu_written = true;
        const D3D11_RENDER_TARGET_VIEW_DESC *s = (const D3D11_RENDER_TARGET_VIEW_DESC *)v->desc;
        rtf[nrt] = s->Format ? s->Format : (DXGI_FORMAT)res_format(v->res);
        if (v->res->dim == 3 && v->res->t2.SampleDesc.Count > 1) samples = v->res->t2.SampleDesc.Count;
        if (v->res->cls == C_RESOURCE && v->res->is_swapchain) G.last_sc = v->res;
        rtv_res[nrt] = v->res->g->r;
        nrt++;
        if (i + 1 > nrt && false) break;
    }
    DXGI_FORMAT dsf = DXGI_FORMAT_UNKNOWN;
    bool has_ds = rs->dsv && view_cpu(rs->dsv, &dsv);
    bool ds_ro = has_ds && (((const D3D11_DEPTH_STENCIL_VIEW_DESC *)rs->dsv->desc)->Flags & D3D11_DSV_READ_ONLY_DEPTH);
    g_dsv_shadow = false;
    for (int s = 0; has_ds && !ds_ro && s < 5 && !g_dsv_shadow; s++) {
        if (!rs->st[s].shader) continue;
        for (int w = 0; w < 2 && !g_dsv_shadow; w++)
            for (uint64_t m = G.tier3 ? rs->st[s].shader->srv_mask[w] : ~0ull; m; m &= m - 1) {
                const GxView *v = rs->st[s].srv[w * 64 + __builtin_ctzll(m)];
                if (v && v->res == rs->dsv->res) { g_dsv_shadow = true; break; }
            }
    }
    if (has_ds) {
        g_cur_dsv = rs->dsv->res->g;
        alias_sync(l, rs->dsv->res);
        if (!ds_ro || !(rs->dsv->res->g->state & D3D12_RESOURCE_STATE_DEPTH_READ)) res_barrier(l, rs->dsv->res->g, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        rs->dsv->res->g->gpu_written = true;
        if (!ds_ro) watch_write(rs->dsv->res, "a depth target", rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0, rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0);
        if (!ds_ro) alias_wrote(rs->dsv->res);
        const D3D11_DEPTH_STENCIL_VIEW_DESC *s = (const D3D11_DEPTH_STENCIL_VIEW_DESC *)rs->dsv->desc;
        dsf = fmt_dsv(s->Format ? s->Format : res_format(rs->dsv->res));
        if (dsf == DXGI_FORMAT_D16_UNORM) {
            static volatile int32_t n;
            if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
                hlog("own: draw into a D16 depth target %p at %llx (%ux%u), %u colour targets", (void *)rs->dsv->res, (unsigned long long)rs->dsv->res->addr,
                     rs->dsv->res->t2.Width, rs->dsv->res->t2.Height, rs->nrtv);
        }
        if (rs->dsv->res->dim == 3 && rs->dsv->res->t2.SampleDesc.Count > 1) samples = rs->dsv->res->t2.SampleDesc.Count;
    }
    prof_end(PB_TARGETS, pt_targets);
    D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype;
    D3D12_PRIMITIVE_TOPOLOGY topo = draw_topology(c, &ptype);
    // GUARDIANS_EXP (test, dump frame only): for the title's colour-pass draws (VS 034de769...), 1 = no pixel shader,
    // 2 = also the depth prepass's vertex shader (bd12e90d...): which stage loses their triangles
    static int exp_mode = -1;
    GxResource *exp_dsv_after = NULL;
    static GxShader *exp_prepass_vs;
    if (exp_mode < 0) { char v[8] = {}; exp_mode = env_get("GUARDIANS_EXP", v, sizeof v) ? v[0] - '0' : 0; g_exp_mode_global = exp_mode; }
    GxShader *exp_saved[5] = {};
    bool exp_on = false;
    if (exp_mode > 0 && exp_mode <= 8 && rs->st[ST_VS].shader) {
        if (rs->st[ST_VS].shader->hash == 0xbd12e90d696a7fcfull) exp_prepass_vs = rs->st[ST_VS].shader;
        g_exp_depth_always = false;
        if (dump_capturing() && (rs->st[ST_VS].shader->hash == 0x034de76908995fc0ull || rs->st[ST_VS].shader->hash == 0x04b75bade70750caull)) {
            exp_on = true;
            for (int s = 0; s < 5; s++) exp_saved[s] = rs->st[s].shader;
            rs->st[ST_PS].shader = NULL;
            if (exp_mode == 2 && exp_prepass_vs) rs->st[ST_VS].shader = exp_prepass_vs;
            if (exp_mode == 4) { rs->st[ST_PS].shader = exp_saved[ST_PS]; g_exp_depth_always = true; }
            static bool exp6_done;
            if (exp_mode == 6 || exp_mode == 7) {
                rs->st[ST_PS].shader = exp_mode == 7 ? NULL : exp_saved[ST_PS];
                if (exp_mode == 7 && exp_prepass_vs) rs->st[ST_VS].shader = exp_prepass_vs;
                if (!exp6_done && rs->dsv && exp_saved[ST_VS]->hash == 0x034de76908995fc0ull) {
                    exp6_done = true;
                    g_exp_depth_always = true;
                    exp_dsv_after = rs->dsv->res;
                    dump_shot(l, rs->dsv->res, "dsv-before");
                }
            }
            if (exp_mode == 3) {
                for (GxResource *r : {rs->vb[0], rs->ib})
                    if (r && r->g) { r->g->gpu_written = false; r->g->dirty = true; res_upload(l, r); }
                rs->st[ST_PS].shader = exp_saved[ST_PS];
            }
        }
    }
    struct ExpGuard { RState *rs; GxShader **saved; bool on; ~ExpGuard() { if (on) for (int s = 0; s < 5; s++) rs->st[s].shader = saved[s]; } }
        exp_guard{rs, exp_saved, exp_on};
    bool so_this = !(rs->st[ST_GS].shader && rs->st[ST_GS].shader->so_hash) && dump_so_wanted(rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0);
    g_so_on = so_this;
    uint64_t pt_pso = prof_begin();
    bool pso_null_slot = false;
    ID3D12PipelineState *pso = gfx_pso(rs, ptype, rtf, nrt, dsf, samples, &pso_null_slot);
    prof_end(PB_PSO, pt_pso);
    g_so_on = false;
    if (!pso) { __atomic_add_fetch(&g_draws_no_pso, 1, __ATOMIC_RELAXED); return draw_dropped(__LINE__, rs, a); }
    if (!EC.valid) {
        memset(&EC, 0, sizeof EC);
        EC.valid = true;
        EC.sref = ~0u;
        EC.topo = (D3D12_PRIMITIVE_TOPOLOGY)-1;
        EC.nrt = ~0u;
        memset(EC.bf, 0xff, sizeof EC.bf);        // not known: set by the first draw (a part may follow another in one D3D12 list)
    }
    if (EC.root != G.rs_gfx) { l->SetGraphicsRootSignature(G.rs_gfx); EC.root = G.rs_gfx; }
    for (int s = 0; s < 5; s++) if (rs->st[s].shader) { if (G.tier3 && !cb_late_on()) stage_tables_gfx(l, rs->st[s], s); else stage_tables(l, rs->st[s], false, s * 3, NULL); }
    uint32_t uav_decl = 0;                        // the UAV slots the draw's shaders declare
    for (int s = 0; s < 5; s++) if (rs->st[s].shader) uav_decl |= rs->st[s].shader->uav_used;
    bool any_uav = false;
    for (UINT i = 0; i < N_UAV && !any_uav; i++) any_uav = rs->gfx_uav[i] != NULL && (uav_decl >> i & 1);
    if (!any_uav) {                               // none bound: the fixed table of null views
        if (!g_null_uavs) {
            g_null_uavs = true;
            for (UINT i = 0; i < N_UAV; i++)
                G.d3d->CopyDescriptorsSimple(1, heap_cpu(G.gpu_view, G.inc_view, GV_FIXED + i), G.null_uav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        gfx_table(l, 15, heap_gpu(G.gpu_view, G.inc_view, GV_FIXED));
    } else {   // the graphics UAVs (u0-7, all stages): bound views, null views for the rest (an unset table is undefined)
        PROF(PB_GUAV);
        uint32_t ub = gv_alloc(N_UAV);
        for (UINT i = 0; i < N_UAV; i++) {
            D3D12_CPU_DESCRIPTOR_HANDLE dst = heap_cpu(G.gpu_view, G.inc_view, ub + i), src;
            GxView *v = (uav_decl >> i & 1) ? rs->gfx_uav[i] : NULL;
            if (v && v->res && view_cpu(v, &src)) {
                res_upload(l, v->res);
                alias_sync(l, v->res);
                res_barrier(l, v->res->g, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                alias_wrote(v->res);
                if (!v->res->g->gpu_written) {
                    char how[96];
                    snprintf(how, sizeof how, "a graphics UAV u%u (VS %016llx PS %016llx)", i, rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull,
                             rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
                    note_first_gpu_write(v->res, how);
                    watch_write(v->res, "a graphics UAV", rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0, rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0);
                }
                v->res->g->gpu_written = true;
                l->CopyDesc(dst, src);
            } else l->CopyDesc(dst, G.null_uav);
        }
        gfx_table(l, 15, heap_gpu(G.gpu_view, G.inc_view, ub));
    }
    // written: DEPTH_WRITE (a copy for its shadow, or an earlier read-only draw, may have left it elsewhere); read-only:
    // DEPTH_WRITE or the sampled DEPTH_READ state the tables chose
    if (has_ds && (ds_ro ? !(g_cur_dsv->state & D3D12_RESOURCE_STATE_DEPTH_READ) && g_cur_dsv->state != D3D12_RESOURCE_STATE_DEPTH_WRITE
                         : g_cur_dsv->state != D3D12_RESOURCE_STATE_DEPTH_WRITE))
        res_barrier(l, g_cur_dsv, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (has_ds && !ds_ro && !g_dsv_shadow) g_cur_dsv->depth_epoch++;
    // read-only depth, writable stencil: the stencil plane (subresources of plane 1) must be DEPTH_WRITE while the depth
    // plane stays as the tables put it (the debug layer: "invalid for use as a stencil-write"); back after the draw
    std::vector<D3D12_RESOURCE_BARRIER> stencil_back;
    if (has_ds && ds_ro && g_cur_dsv->state != D3D12_RESOURCE_STATE_DEPTH_WRITE &&
        !(((const D3D11_DEPTH_STENCIL_VIEW_DESC *)rs->dsv->desc)->Flags & D3D11_DSV_READ_ONLY_STENCIL) &&
        (dsf == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || dsf == DXGI_FORMAT_D24_UNORM_S8_UINT)) {
        D3D12_RESOURCE_DESC rd = g_cur_dsv->r->GetDesc();
        UINT mips = rd.MipLevels ? rd.MipLevels : 1, slices = rd.DepthOrArraySize ? rd.DepthOrArraySize : 1;
        std::vector<D3D12_RESOURCE_BARRIER> to;
        for (UINT k = 0; k < mips * slices; k++) {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = g_cur_dsv->r;
            b.Transition.Subresource = mips * slices + k;          // plane 1
            b.Transition.StateBefore = g_cur_dsv->state; b.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            to.push_back(b);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            stencil_back.push_back(b);
        }
        l->ResourceBarrier((UINT)to.size(), to.data());
    }
    // vertex / index buffers
    uint64_t pt_vb = prof_begin();
    D3D12_VERTEX_BUFFER_VIEW vbv[16] = {};
    UINT nvb = 0;
    // The vertices and instances the draw fetches (not for indirect draws: their counts are on the GPU). A small
    // CPU-written vertex buffer was copied from its bound offset to its end for every draw: 28 MB a frame.
    // An indirect draw whose arguments the CPU wrote: read here and drawn directly (the vertex ranges are known then,
    // and no ExecuteIndirect). Arguments the GPU wrote stay on the GPU.
    if (k == DK_INDIRECT && g_ind_args && g_ind_args->own_shared && at_on() && (uint64_t)g_ind_off + 20 <= g_ind_args->bd.ByteWidth) {
        // (diagnostic) a shared argument buffer: the GPU reads it when the draw runs; the trace counts draws whose bytes
        // say "nothing" now (live memory: what the CPU wrote and the GPU's finished passes), to spot ones never filled
        const uint32_t *w = (const uint32_t *)(res_cpu(g_ind_args) + g_ind_off);
        if (!w[0] || !w[1]) at_drop(g_ind_args, rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0);
    }
    if (k == DK_INDIRECT && g_ind_args && g_ind_args->dim == 1 && !g_ind_args->own_shared && !(g_ind_args->g && g_ind_args->g->gpu_written) &&
        (uint64_t)g_ind_off + (g_ind_indexed ? 20 : 16) <= g_ind_args->bd.ByteWidth) {
        uint32_t w[5] = {};
        if (safe_copy((uint8_t *)w, res_cpu(g_ind_args) + g_ind_off, g_ind_indexed ? 20 : 16)) {
            if (g_ind_indexed) { k = DK_INDEXED_INSTANCED; a = w[0]; b = w[1]; cc = w[2]; d = (INT)w[3]; e = w[4]; }
            else { k = DK_INSTANCED; a = w[0]; b = w[1]; cc = w[2]; d = (INT)w[3]; }
            __atomic_add_fetch(&g_ind_cpu, 1, __ATOMIC_RELAXED);
            if (g_ind_args->g && g_ind_args->g->shared) __atomic_add_fetch(&g_ind_shared, 1, __ATOMIC_RELAXED);
            if (!a || !b) {                               // nothing to draw
                if (g_ind_drops.size() < 4096) g_ind_drops.push_back({res_cpu(g_ind_args) + g_ind_off, g_ind_indexed ? 20u : 16u});
                at_drop(g_ind_args, rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0);
                int64_t n = __atomic_add_fetch(&g_ind_cpu_empty, 1, __ATOMIC_RELAXED);
                if (n <= 12 || (n & (n - 1)) == 0) {
                    char made[64], drawn[64];
                    where(g_ind_args->made_ra, made, sizeof made);
                    where(g_list_depth_now() ? g_replay_ra : g_ind_call_ra, drawn, sizeof drawn);
                    const D3D11_BUFFER_DESC &bd = g_ind_args->bd;
                    // (diagnostic) the bytes read, how much of the buffer holds anything, and where the game's +0x30 points
                    uint32_t nz = 0, nd = bd.ByteWidth / 4;
                    const uint32_t *all = (const uint32_t *)res_cpu(g_ind_args);
                    for (uint32_t q = 0; q < nd; q++) nz += all[q] != 0;
                    hlog("own: indirect draw %lld with CPU-read arguments 0 (buffer %p addr %llx, %u B usage %u bind %#x cpu %#x misc %#x stride %u, made at "
                         "%s; offset %u, has GPU side %d; drawn %s at %s; VS %016llx): dropped; read %u %u %u %d %u; buffer dwords set %u of %u; "
                         "+0x30 %llx, ours %p", (long long)n, (void *)g_ind_args,
                         (unsigned long long)g_ind_args->addr, bd.ByteWidth, bd.Usage, bd.BindFlags, bd.CPUAccessFlags, bd.MiscFlags, bd.StructureByteStride, made,
                         g_ind_off, g_ind_args->g ? 1 : 0, g_list_depth_now() ? "from a command list" : "directly", drawn,
                         rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull, w[0], w[1], w[2], (int)w[3], w[4], nz, nd,
                         (unsigned long long)g_ind_args->x30, (void *)all);
                }
                return;
            }
        }
    }
    bool vknown = false;
    uint64_t vlo = 0, vhi = 0, ilo = 0, ihi = 1;
    if (k == DK_DRAW) { vlo = b; vhi = (uint64_t)b + a; vknown = true; }
    else if (k == DK_INSTANCED) { vlo = cc; vhi = (uint64_t)cc + a; ilo = (UINT)d; ihi = (uint64_t)(UINT)d + b; vknown = true; }
    else if ((k == DK_INDEXED || k == DK_INDEXED_INSTANCED) && rs->ib && rs->ib->dim == 1 && (!rs->ib->g || !rs->ib->g->gpu_written) && g_avx2 > 0) {
        bool wide = rs->ib_fmt == 1 || rs->ib_fmt == DXGI_FORMAT_R32_UINT;
        uint64_t start = k == DK_INDEXED ? b : cc, isz = wide ? 4 : 2, o = rs->ib_off + start * isz;
        uint32_t mn, mx;
        if (a && o + (uint64_t)a * isz <= rs->ib->bd.ByteWidth && index_range_avx2(res_cpu(rs->ib) + o, a, wide, &mn, &mx)) {
            int64_t lo = (int64_t)d + mn, hi = (int64_t)d + mx + 1;
            if (lo >= 0 && hi > lo) {
                vlo = (uint64_t)lo; vhi = (uint64_t)hi; vknown = true;
                if (k == DK_INDEXED_INSTANCED) { ilo = e; ihi = (uint64_t)e + b; }
            }
        }
    }
    if (rs->layout && !rs->layout->summed) {
        GxLayout *y = rs->layout;
        for (const D3D11_INPUT_ELEMENT_DESC &el : y->elems) {
            if (el.InputSlot >= 16) continue;
            y->slots |= 1u << el.InputSlot;
            if (el.InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA) { y->inst |= 1u << el.InputSlot; y->step[el.InputSlot] = el.InstanceDataStepRate; }
        }
        y->summed = true;
    }
    const uint32_t per_inst = vknown && rs->layout ? rs->layout->inst : 0;   // the slots with per-instance data, and their step rates
    const uint32_t *step = rs->layout ? rs->layout->step : NULL;
    for (UINT i = 0; i < 16; i++) {
        if (!rs->vb[i]) continue;
        D3D12_GPU_VIRTUAL_ADDRESS va; uint64_t n;
        bool ranged = false;
        if (vknown && rs->vb_stride[i]) {
            uint64_t st = rs->vb_stride[i], lo, hi;
            if (per_inst >> i & 1) {
                uint64_t sr = step[i] ? step[i] : 0;
                if (!sr) { lo = 0; hi = 1; }                         // step rate 0: element 0 for every instance
                else { lo = ilo / sr; hi = (ihi + sr - 1) / sr; }
            } else { lo = vlo; hi = vhi; }
            ranged = hi > lo && buffer_address_range(l, rs->vb[i], rs->vb_off[i], lo * st, hi * st + 64, &va, &n);   // (+64: an element past its stride)
        }
        if (ranged || buffer_address(l, rs->vb[i], rs->vb_off[i], 0, &va, &n, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)) {
            vbv[i].BufferLocation = va; vbv[i].SizeInBytes = (UINT)n; vbv[i].StrideInBytes = rs->vb_stride[i];
        }
        nvb = i + 1;
    }
    if (nvb) l->IASetVertexBuffers(0, nvb, vbv);
    prof_end(PB_VBIB, pt_vb);
    if (pso_null_slot) {                          // inputs no layout element provided (gx_link.inl): an empty view reads 0
        D3D12_VERTEX_BUFFER_VIEW z = {};
        l->IASetVertexBuffers(LINK_NULL_SLOT, 1, &z);
    }
    if (rs->layout) {                             // a slot the layout reads with nothing behind it: why
        for (uint32_t want = rs->layout->slots; want; want &= want - 1) {
            const UINT i = (UINT)__builtin_ctz(want);
            if (vbv[i].SizeInBytes) continue;
            static volatile int32_t w;
            if (__atomic_add_fetch(&w, 1, __ATOMIC_RELAXED) <= 24) {
                GxResource *r = rs->vb[i];
                hlog("own: draw (kind %d, %u) reads VB%u with nothing behind it: bound %p dim %d bytes %u offset %u stride %u; ctx %p VS %016llx",
                     k, a, i, (void *)r, r ? (int)r->dim : -1, r ? r->bd.ByteWidth : 0u, rs->vb_off[i], rs->vb_stride[i], (void *)c,
                     rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull);
            }
        }
    }
    ID3D12Resource *ind_res = NULL;
    uint64_t ind_off = 0;
    D3D12_INDEX_BUFFER_VIEW chk_ibv = {};
    if (k == DK_INDIRECT) {                       // the arguments: the buffer itself when the GPU wrote it, else its bytes now
        UINT stride = g_ind_indexed ? 20 : 16;
        ID3D12CommandSignature *&sig = g_sig_draw[g_ind_indexed];
        if (!sig) {
            D3D12_INDIRECT_ARGUMENT_DESC ad = {};
            ad.Type = g_ind_indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
            D3D12_COMMAND_SIGNATURE_DESC sd = {stride, 1, &ad, 0};
            if (FAILED(G.d3d->CreateCommandSignature(&sd, NULL, __uuidof(ID3D12CommandSignature), (void **)&sig))) sig = NULL;
        }
        GxResource *args = g_ind_args;
        if (!sig || !args) return draw_dropped(__LINE__, rs, a);
        GpuRes *ag = res_gpu(args);
        if (ag && ag->gpu_written && ag->r && !ag->shared) {
            __atomic_add_fetch(&g_ind_gpu, 1, __ATOMIC_RELAXED);
            res_barrier(l, ag, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            ind_res = ag->r;
            ind_off = g_ind_off;
        } else {
            D3D12_GPU_VIRTUAL_ADDRESS va; uint64_t n;
            if (buffer_address(l, args, g_ind_off, stride, &va, &n, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)) {
                if (va >= G.ring_gpu && va < G.ring_gpu + G.ring_cap) { ind_res = G.ring; ind_off = va - G.ring_gpu; }
                else if (ag && ag->r) { ind_res = args_local(l, args, ag) ? ag->args : ag->r; ind_off = g_ind_off; }
            }
        }
        if (!ind_res) return draw_dropped(__LINE__, rs, a);
    }
    if (k == DK_INDEXED || k == DK_INDEXED_INSTANCED || (k == DK_INDIRECT && g_ind_indexed)) {
        D3D12_GPU_VIRTUAL_ADDRESS va; uint64_t n;
        if (!rs->ib) return draw_dropped(__LINE__, rs, a);
        // A small CPU-written index buffer is copied for the draw: only the indices it reads (from its start index, which
        // becomes 0). The copy used to run from the bound offset to the buffer's end: 8 MB a frame for ~2600 draws.
        UINT isz = (rs->ib_fmt == 1 || rs->ib_fmt == DXGI_FORMAT_R32_UINT) ? 4 : 2;
        uint64_t ioff = rs->ib_off, iwant = 0;
        bool exact = false;
        if (k != DK_INDIRECT && rs->ib->dim == 1 && (!rs->ib->g || !rs->ib->g->gpu_written) && rs->ib->bd.ByteWidth <= SNAPSHOT_MAX) {
            uint64_t start = k == DK_INDEXED ? b : cc;
            uint64_t o = rs->ib_off + start * isz, want = (uint64_t)a * isz;
            if (o < rs->ib->bd.ByteWidth && want) { ioff = o; iwant = want; exact = true; }
        }
        if (!buffer_address(l, rs->ib, ioff, iwant, &va, &n, D3D12_RESOURCE_STATE_INDEX_BUFFER)) return draw_dropped(__LINE__, rs, a);
        if (exact) { if (k == DK_INDEXED) b = 0; else cc = 0; }
        D3D12_INDEX_BUFFER_VIEW ibv = {va, (UINT)n, (rs->ib_fmt == 1 || rs->ib_fmt == DXGI_FORMAT_R32_UINT) ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
        l->IASetIndexBuffer(&ibv);
        chk_ibv = ibv;
    }
    if (g_draw_broken) {                          // the rings ran out in the middle: this draw is left out
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 4) hlog("own: a draw was left out (a submission while it was recorded)");
        gfx_list();
        return draw_dropped(__LINE__, rs, a);
    }
    PROF(PB_EMIT);
    {
        ID3D12Resource *dres = has_ds && rs->dsv->res->g ? rs->dsv->res->g->r : NULL, **rres = rtv_res;
        bool same = EC.nrt == nrt && EC.has_ds == has_ds && (!has_ds || (EC.dsv.ptr == dsv.ptr && EC.dsv_res == dres));
        for (UINT i = 0; same && i < nrt; i++) same = EC.rtv[i].ptr == rtv[i].ptr && EC.rtv_res[i] == rres[i];
        if (gp_on()) {
            g_gp_sh[0] = rs->st[ST_PS].shader; g_gp_sh[1] = rs->st[ST_VS].shader;
            GxResource *t0 = NULL;
            for (UINT i = 0; i < rs->nrtv && i < 8 && !t0; i++) if (rs->rtv[i] && rs->rtv[i]->res) t0 = rs->rtv[i]->res;
            if (!t0 && has_ds) t0 = rs->dsv->res;
            gp_mark(l, 'd', !same, rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0, t0, has_ds, nrt,
                    rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0, a, b);
        }
        if (!same) {
            l->OMSetRenderTargets(nrt, nrt ? rtv : NULL, FALSE, has_ds ? &dsv : NULL);
            EC.nrt = nrt; EC.has_ds = has_ds; EC.dsv = has_ds ? dsv : D3D12_CPU_DESCRIPTOR_HANDLE{}; EC.dsv_res = dres;
            for (UINT i = 0; i < nrt; i++) { EC.rtv[i] = rtv[i]; EC.rtv_res[i] = rres[i]; }
        }
    }
    const int larger = has_ds && rs->dsv->res->g ? rs->dsv->res->g->scale : 1;       // into a live shadow map (gx_shadowres.inl)
    D3D12_VIEWPORT lvp[16];
    const D3D12_VIEWPORT *vp = shadow_vp((const D3D12_VIEWPORT *)rs->vp, rs->nvp, larger, lvp);
    if (rs->nvp && (EC.nvp != rs->nvp || memcmp(EC.vp, vp, rs->nvp * sizeof(D3D12_VIEWPORT)))) {
        l->RSSetViewports(rs->nvp, vp);
        EC.nvp = rs->nvp;
        memcpy(EC.vp, vp, rs->nvp * sizeof(D3D12_VIEWPORT));
    }
    {
        bool scissor = rs->raster && ((const D3D11_RASTERIZER_DESC *)rs->raster->desc)->ScissorEnable;
        D3D12_RECT full[16];
        const D3D12_RECT *sc;
        UINT n;
        if (scissor && rs->nsc) { n = rs->nsc; sc = shadow_sc((const D3D12_RECT *)rs->sc, n, larger, full); }
        else {
            n = rs->nvp ? rs->nvp : 1;
            for (UINT i = 0; i < n; i++) full[i] = {0, 0, 16384, 16384};
            sc = full;
        }
        if (EC.nsc != n || memcmp(EC.sc, sc, n * sizeof(D3D12_RECT))) {
            l->RSSetScissorRects(n, sc);
            EC.nsc = n;
            memcpy(EC.sc, sc, n * sizeof(D3D12_RECT));
        }
    }
    if (memcmp(EC.bf, rs->blend_factor, sizeof EC.bf)) { l->OMSetBlendFactor(rs->blend_factor); memcpy(EC.bf, rs->blend_factor, sizeof EC.bf); }
    if (EC.sref != rs->stencil_ref) { l->OMSetStencilRef(rs->stencil_ref); EC.sref = rs->stencil_ref; }
    if (EC.pso != pso) { l->SetPipelineState(pso); EC.pso = pso; }
    if (EC.topo != topo) { l->IASetPrimitiveTopology(topo); EC.topo = topo; }
    const bool diag = draw_diag();
    int q = diag ? dump_draw_begin(l, rs, k, a, b, topo, nrt, rtf[0], dsf, nvb, vbv[0].SizeInBytes) : -1;
    if (diag) dump_bbox(rs, q, k, a, b, d);
    if (so_this) dump_so_begin(l, q);
    if (q >= 0 && rs->st[ST_PS].shader) {          // GUARDIANS_DUMP_SRV_PS=<hash prefix>: that pixel shader's 2D textures as it reads them
        static char want[24] = {1};
        if (want[0] == 1) { want[0] = 0; env_get("GUARDIANS_DUMP_SRV_PS", want, sizeof want); }
        char hx[24];
        snprintf(hx, sizeof hx, "%016llx", (unsigned long long)rs->st[ST_PS].shader->hash);
        if (want[0] && !strncmp(hx, want, strlen(want))) {
            for (UINT i = 0; i < N_SRV; i++) {
                GxView *v = rs->st[ST_PS].srv[i];
                if (!v || !v->res || v->res->dim != 3 || !v->res->g || v->res->g == g_cur_dsv) continue;
                char w[48];
                snprintf(w, sizeof w, "srv-q%d-t%u", q, i);
                dump_shot(l, v->res, w);
                res_barrier(l, v->res->g, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
    }
    if (q >= 0 && dump_pair_first(rs)) {            // the first 2 draws of each shader pair in the dump frame: their inputs
        for (UINT i = 0; i < 3; i++) {
            GxResource *r = rs->vb[i];
            if (!r || r->dim != 1) continue;
            const uint8_t *p = res_cpu(r) + rs->vb_off[i];
            size_t n = r->bd.ByteWidth > rs->vb_off[i] ? r->bd.ByteWidth - rs->vb_off[i] : 0, nz = 0;
            for (size_t j = 0; j < n && j < (1u << 20); j += 4) if (*(const uint32_t *)(p + j)) nz++;
            const float *f = (const float *)p;
            hlog("own: dump draw %d VB%u %p addr %llx (%s, %u B, stride %u, offset %u): %zu nonzero words in the first MiB; %g %g %g %g",
                 q, i, (void *)r, (unsigned long long)r->addr, r->addr ? "title memory" : "ours", r->bd.ByteWidth, rs->vb_stride[i], rs->vb_off[i],
                 nz, n >= 16 ? f[0] : 0.0, n >= 16 ? f[1] : 0.0, n >= 16 ? f[2] : 0.0, n >= 16 ? f[3] : 0.0);
            if (r->g && r->g->buffer && r->g->r && r->g->gpu_written) dump_vb_gpu(l, q, i, r, rs->vb_off[i]);   // what the GPU holds
        }
        // the tone mapper (PS b5d6e7...): the game code that issued it (return addresses on this thread's stack)
        if (rs->st[ST_PS].shader && rs->st[ST_PS].shader->hash == 0xb5d6e71aae4505edull) {
            char chain[768] = "";
            int m = 0, found = 0;
            const uint64_t *sp = (const uint64_t *)__builtin_frame_address(0);
            for (int i = 0; i < 65536 && found < 24; i++) {
                if (!readable(sp + i, 8)) break;
                uint64_t r = sp[i];
                if (r >= 0x140000000ull && r < 0x146639000ull) {      // the game image (fixed base)
                    m += snprintf(chain + m, sizeof chain - m, " game+%llx", (unsigned long long)(r - 0x140000000ull));
                    found++;
                }
            }
            hlog("own: dump draw %d (tone map) issued from:%s; recorded at game+%llx", q, chain,
                 (unsigned long long)(g_replay_ra >= 0x140000000ull ? g_replay_ra - 0x140000000ull : g_replay_ra));
        }
        // ... and its constants on this thread's stack (the struct they are built in): watch its cb2[0].x
        static bool scanned;
        if (!scanned && rs->st[ST_PS].shader && rs->st[ST_PS].shader->hash == 0xb5d6e71aae4505edull && rs->st[ST_PS].cb[2]) {
            scanned = true;
            const uint8_t *pat = res_cpu(rs->st[ST_PS].cb[2]) + rs->st[ST_PS].cb_off[2] + 32;
            ULONG_PTR slo = 0, shi = 0;
            GetCurrentThreadStackLimits(&slo, &shi);
            for (const uint8_t *q2 = (const uint8_t *)(((ULONG_PTR)__builtin_frame_address(0) - 0x10000) & ~15ull); q2 + 32 <= (const uint8_t *)shi; q2 += 16) {
                if (!readable(q2, 32) || memcmp(q2, pat, 32)) continue;
                hlog("own: tone-map constants on this stack at %p (frame %p, %s our frame); cb2[0].x %08x", (const void *)q2, __builtin_frame_address(0),
                     q2 > (const uint8_t *)__builtin_frame_address(0) ? "above" : "below", *(const uint32_t *)(q2 - 32));
                if (*(const uint32_t *)(q2 - 32) == 0xff800000u) { watch_start((uint64_t)(q2 - 32)); break; }
            }
        }
        {   // the pixel shader's constant windows too (cb-dNNN-ps-cbN.bin)
            GxShader *ps = rs->st[ST_PS].shader;
            for (UINT i = 0; ps && i < N_CBV; i++) {
                GxResource *cb = rs->st[ST_PS].cb[i];
                if (!ps->cb_vec4[i] || !cb || cb->dim != 1) continue;
                wchar_t path[MAX_PATH + 64];
                swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\cb-d%03d-ps-cb%u.bin", g_dir, q, i);
                FILE *fo = _wfopen(path, L"wb");
                if (!fo) continue;
                uint64_t n = ps->cb_vec4[i] * 16ull, tot = cb->bd.ByteWidth, o = rs->st[ST_PS].cb_off[i];
                if (o + n > tot) n = o < tot ? tot - o : 0;
                fwrite(res_cpu(cb) + o, 1, n, fo);
                fclose(fo);
                hlog("own: dump draw %d PS cb%u (%u vec4) %p at byte %llu, gpu-written %d", q, i, ps->cb_vec4[i], (void *)cb,
                     (unsigned long long)o, cb->g ? (int)cb->g->gpu_written : -1);
            }
        }
        GxShader *vs = rs->st[ST_VS].shader;
        if (rs->nvp) {
            const D3D11_RASTERIZER_DESC *rd = rs->raster ? (const D3D11_RASTERIZER_DESC *)rs->raster->desc : NULL;
            const uint32_t *rw = rs->raster ? (const uint32_t *)rs->raster->desc : NULL;
            hlog("own: dump draw %d exact viewport depth %a-%a (%08x %08x); raster words %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x; clamp %a",
                 q, rs->vp[0].MinDepth, rs->vp[0].MaxDepth, *(const uint32_t *)&rs->vp[0].MinDepth, *(const uint32_t *)&rs->vp[0].MaxDepth,
                 rw ? rw[0] : 0, rw ? rw[1] : 0, rw ? rw[2] : 0, rw ? rw[3] : 0, rw ? rw[4] : 0, rw ? rw[5] : 0, rw ? rw[6] : 0, rw ? rw[7] : 0,
                 rw ? rw[8] : 0, rw ? rw[9] : 0, rd ? rd->DepthBiasClamp : 0.0);
        }
        hlog("own: dump draw %d viewport %u: %g %g %g %g depth %g-%g; index format %u offset %u; layout %u elements; raster %p scissor %d",
             q, rs->nvp, rs->nvp ? rs->vp[0].TopLeftX : 0.0, rs->nvp ? rs->vp[0].TopLeftY : 0.0, rs->nvp ? rs->vp[0].Width : 0.0,
             rs->nvp ? rs->vp[0].Height : 0.0, rs->nvp ? rs->vp[0].MinDepth : 0.0, rs->nvp ? rs->vp[0].MaxDepth : 0.0, rs->ib_fmt, rs->ib_off,
             rs->layout ? (unsigned)rs->layout->elems.size() : 0u, (void *)rs->raster, rs->raster ? (int)((const D3D11_RASTERIZER_DESC *)rs->raster->desc)->ScissorEnable : -1);
        for (UINT i = 0; rs->layout && i < rs->layout->elems.size(); i++) {
            const D3D11_INPUT_ELEMENT_DESC &e = rs->layout->elems[i];
            hlog("own: dump draw %d   element %u: %s%u format %u slot %u offset %u class %u", q, i, e.SemanticName, e.SemanticIndex, e.Format,
                 e.InputSlot, e.AlignedByteOffset, e.InputSlotClass);
        }
        for (int k = 0; k < 2; k++) {
            GxResource *r = k ? rs->ib : rs->vb[0];
            GpuRes *g = r ? r->g : NULL;
            if (g) hlog("own: dump draw %d %s GPU copy %p state 0x%x gpu-written %d dirty %d version %u", q, k ? "IB" : "VB0", (void *)g->r,
                        (unsigned)g->state, (int)g->gpu_written, (int)g->dirty, (unsigned)r->version);
        }
        if (rs->dsv) {
            int sampled = 0;
            for (UINT i = 0; i < N_SRV; i++) if (rs->st[ST_PS].srv[i] && rs->st[ST_PS].srv[i]->res == rs->dsv->res) sampled++;
            const D3D11_DEPTH_STENCIL_VIEW_DESC *dd = (const D3D11_DEPTH_STENCIL_VIEW_DESC *)rs->dsv->desc;
            hlog("own: dump draw %d DSV %p of %p (fmt %u, flags %u, dim %u) GPU state 0x%x; sampled by the PS %d times", q, (void *)rs->dsv,
                 (void *)rs->dsv->res, dd->Format, dd->Flags, dd->ViewDimension, rs->dsv->res->g ? (unsigned)rs->dsv->res->g->state : 0u, sampled);
            const uint32_t *du = (const uint32_t *)dd;
            hlog("own: dump draw %d   DSV words %u %u %u %u %u %u; resource %ux%u array %u mips %u fmt %u", q, du[0], du[1], du[2], du[3], du[4],
                 du[5], rs->dsv->res->t2.Width, rs->dsv->res->t2.Height, rs->dsv->res->t2.ArraySize, rs->dsv->res->t2.MipLevels,
                 rs->dsv->res->t2.Format);
            for (UINT i = 0; i < N_SRV; i++) {
                GxView *v = rs->st[ST_PS].srv[i];
                if (!v || v->res != rs->dsv->res) continue;
                const uint32_t *w = (const uint32_t *)v->desc;
                hlog("own: dump draw %d   PS t%u views it: SRV words %u %u %u %u %u %u %u", q, i, w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
            }
        }
        {   // the start of VB0 (from its offset) and of the index buffer, for offline emulation
            struct { GxResource *r; UINT off; const char *name; } bufs[2] = {{rs->vb[0], rs->vb_off[0], "vb0"}, {rs->ib, rs->ib_off, "ib"}};
            for (auto &bf : bufs) {
                if (!bf.r || bf.r->dim != 1 || bf.off >= bf.r->bd.ByteWidth) continue;
                wchar_t path[MAX_PATH + 64];
                swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\%hs-d%03d.bin", g_dir, bf.name, q);
                FILE *fo = _wfopen(path, L"wb");
                if (!fo) continue;
                size_t n = bf.r->bd.ByteWidth - bf.off;
                if (n > (4u << 20)) n = 4u << 20;
                fwrite(res_cpu(bf.r) + bf.off, 1, n, fo);
                fclose(fo);
            }
        }
        hlog("own: dump draw %d IB %p (addr %llx, %u B, gpu-written %d) layout %p", q, (void *)rs->ib, rs->ib ? (unsigned long long)rs->ib->addr : 0ull,
             rs->ib ? rs->ib->bd.ByteWidth : 0u, rs->ib && rs->ib->g ? (int)rs->ib->g->gpu_written : -1, (void *)rs->layout);
        hlog("own: dump draw %d arguments: kind %d a %u b %u c %u d %d e %u; draw state %016llx; context %p%s", q, (int)k, a, b, cc, d, e,
             (unsigned long long)*(const uint64_t *)((const uint8_t *)c + 0x170), (void *)c, c->deferred ? " (deferred)" : "");
        for (UINT i = 0; i < N_SRV; i++) {
            GxView *v = rs->st[ST_PS].srv[i];
            if (!v || !v->res) continue;
            GxResource *r = v->res;
            const D3D11_SHADER_RESOURCE_VIEW_DESC *sd = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
            hlog("own: dump draw %d   PS t%u: %s dim %u view fmt %u res fmt %u %ux%u tile %u addr %llx gpu-written %d", q, i,
                 r->dim == 1 ? "buffer" : "texture", sd->ViewDimension, sd->Format, res_format(r),
                 r->dim == 3 ? r->t2.Width : r->dim == 1 ? r->bd.ByteWidth : 0u, r->dim == 3 ? r->t2.Height : 0u, r->tile,
                 (unsigned long long)r->addr, r->g ? (int)r->g->gpu_written : -1);
        }
        {   // GUARDIANS_DUMP_TEX_PS=<hash prefix>: each mip of that pixel shader's textures, as the GPU holds them (bindings resolved here)
            static char want[24] = {1};
            if (want[0] == 1) { want[0] = 0; env_get("GUARDIANS_DUMP_TEX_PS", want, sizeof want); }
            char hx[24];
            snprintf(hx, sizeof hx, "%016llx", rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
            static int done_draws;
            if (want[0] && !strncmp(hx, want, strlen(want)) && done_draws++ < 2)
                for (UINT i = 0; i < N_SRV; i++) {
                    GxView *v = rs->st[ST_PS].srv[i];
                    if (v && v->res && v->res->dim == 3 && v->res->g && v->res->g->r && v->res->g != g_cur_dsv) dump_tex_gpu(l, q, i, v);
                    else if (v && v->res && v->res->dim == 3)
                        hlog("own: dump draw %d PS t%u %p not read back: GPU side %p, D3D12 resource %p, addr %llx, dirty %d, subresources up %zu (version %u), retry at frame %llu (now %llu)",
                             q, i, (void *)v->res, (void *)v->res->g, v->res->g ? (void *)v->res->g->r : NULL, (unsigned long long)v->res->addr,
                             v->res->g ? (int)v->res->g->dirty : -1, v->res->g ? v->res->g->sub_up.size() : 0, v->res->g ? v->res->g->sub_up_version : 0,
                             v->res->g ? (unsigned long long)v->res->g->retry_at : 0ull, (unsigned long long)G.frames);
                }
        }
        hlog("own: dump draw %d HS %016llx DS %016llx GS %016llx", q,
             rs->st[ST_HS].shader ? (unsigned long long)rs->st[ST_HS].shader->hash : 0ull,
             rs->st[ST_DS].shader ? (unsigned long long)rs->st[ST_DS].shader->hash : 0ull,
             rs->st[ST_GS].shader ? (unsigned long long)rs->st[ST_GS].shader->hash : 0ull);
        hlog("own: dump draw %d scissor %u: %ld %ld %ld %ld; VS %016llx PS %016llx", q, rs->nsc, rs->nsc ? rs->sc[0].left : 0L,
             rs->nsc ? rs->sc[0].top : 0L, rs->nsc ? rs->sc[0].right : 0L, rs->nsc ? rs->sc[0].bottom : 0L, vs ? (unsigned long long)vs->hash : 0ull,
             rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
        for (int k = 0; k < 2; k++) {                  // the shaders, for offline reading (git-ignored dump folder)
            GxShader *sh = rs->st[k ? ST_PS : ST_VS].shader;
            if (!sh) continue;
            wchar_t path[MAX_PATH + 64];
            swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\%ls-%016llx.dxbc", g_dir, k ? L"ps" : L"vs", (unsigned long long)sh->hash);
            CreateDirectoryW(std::wstring(g_dir).append(L"data\\logs\\dump").c_str(), NULL);
            FILE *f = _wfopen(path, L"wb");
            if (f) { fwrite(sh->code, 1, sh->len, f); fclose(f); }
        }
        for (UINT i = 0; vs && i < N_CBV; i++) {
            if (!vs->cb_vec4[i]) continue;
            GxResource *cb = rs->st[ST_VS].cb[i];
            if (!cb) { hlog("own: dump draw %d VS cb%u (%u vec4): not bound", q, i, vs->cb_vec4[i]); continue; }
            const float *f = (const float *)(res_cpu(cb) + rs->st[ST_VS].cb_off[i]);
            hlog("own: dump draw %d VS cb%u (%u vec4) %p (%s, usage %u, %u B) at byte %u: %g %g %g %g | %g %g %g %g", q, i, vs->cb_vec4[i], (void *)cb,
                 cb->addr ? "title memory" : "ours", cb->bd.Usage, cb->bd.ByteWidth, rs->st[ST_VS].cb_off[i], f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
            {   // the window as the shader sees it, for offline comparison
                wchar_t path[MAX_PATH + 64];
                swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\cb-d%03d-vs-cb%u.bin", g_dir, q, i);
                FILE *fo = _wfopen(path, L"wb");
                if (fo) {
                    uint64_t n = vs->cb_vec4[i] * 16ull, tot = cb->bd.ByteWidth, o = rs->st[ST_VS].cb_off[i];
                    if (o + n > tot) n = o < tot ? tot - o : 0;
                    fwrite(res_cpu(cb) + o, 1, n, fo);
                    fclose(fo);
                }
            }
            const uint32_t *u = (const uint32_t *)f;
            if (vs->cb_vec4[i] >= 4)
                hlog("own: dump draw %d VS cb%u row 3 as integers: %u %u %u %u", q, i, u[12], u[13], u[14], u[15]);
            if (vs->cb_vec4[i] >= 23)
                for (int row = 19; row <= 22; row++)
                    hlog("own: dump draw %d VS cb%u row %d: %g %g %g %g", q, i, row, f[row * 4], f[row * 4 + 1], f[row * 4 + 2], f[row * 4 + 3]);
        }
    }
    if (g_dred_marks) {
        wchar_t mk[80];
        int n = swprintf(mk, 80, L"draw %llu VS %016llx PS %016llx", (unsigned long long)G.draws,
                         rs->st[ST_VS].shader ? (unsigned long long)rs->st[ST_VS].shader->hash : 0ull,
                         rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
        l->SetMarker(0, mk, (UINT)(n + 1) * 2);
    }
    bool game_so = rs->st[ST_GS].shader && so_bind(l, rs, k, a, b);   // its geometry shader streams out into the SOSetTargets buffers (gx_so.inl)
    if (g_so_log) {
        if (game_so && so_log_on()) hlog("own: so-draw f%llu kind %d a %u b %u c %u d %d e %u", (unsigned long long)G.frames, (int)k, a, b, cc, d, e);
        so_log_reads(rs, (int)k, a, b, cc, d, e);
    }
    bool predicated = oq_predicate_begin(l, rs->pred, rs->pred_value);   // under the game's SetPredication: skipped on the GPU (gx_query.inl)
    if (diag) {
        flare_quad_note(rs, k, a, b);              // (GUARDIANS_FLARE_DIAG)
        light_test_note(rs, k, a, b);              // (GUARDIANS_LIGHT_DIAG)
        fsl_note(rs);                             // (GUARDIANS_LUMA)
    }
    if (diag && qt_on()) {
        const D3D11_DEPTH_STENCIL_DESC *z = rs->depth ? (const D3D11_DEPTH_STENCIL_DESC *)rs->depth->desc : NULL;
        const D3D11_RASTERIZER_DESC *rz = rs->raster ? (const D3D11_RASTERIZER_DESC *)rs->raster->desc : NULL;
        qt("D %llu pred %d v %d applied %d in-queries %zu VS %08x PS %08x dsv %p(fmt %u) rt %u | kind %d a %u b %u c %u d %d e %u | depth %d func %d write %d "
           "stencil %d | cull %d clip %d bias %d | vp %.0fx%.0f z %.3f..%.3f", (unsigned long long)G.draws, rs->pred ? rs->pred->oq_slot : -1,
           (int)rs->pred_value, (int)predicated, OQ.active.size(), rs->st[ST_VS].shader ? (unsigned)rs->st[ST_VS].shader->hash : 0u,
           rs->st[ST_PS].shader ? (unsigned)rs->st[ST_PS].shader->hash : 0u, (void *)rs->dsv, (unsigned)dsf, rs->nrtv, (int)k, a, b, cc, d, e,
           z ? (int)z->DepthEnable : -1, z ? (int)z->DepthFunc : -1, z ? (int)z->DepthWriteMask : -1, z ? (int)z->StencilEnable : -1,
           rz ? (int)rz->CullMode : -1, rz ? (int)rz->DepthClipEnable : -1, rz ? rz->DepthBias : 0, rs->vp[0].Width, rs->vp[0].Height, rs->vp[0].MinDepth,
           rs->vp[0].MaxDepth);
    }
    if (g_chk_out) chk_draw(g_chk_out, rs, EC, vbv, nvb, &chk_ibv, (int)k, a, b, cc, d, e, ind_res, ind_off);
    switch (k) {
    case DK_DRAW: l->DrawInstanced(a, 1, b, 0); break;
    case DK_INDEXED: l->DrawIndexedInstanced(a, 1, b, d, 0); break;
    case DK_INSTANCED: l->DrawInstanced(a, b, cc, (UINT)d); break;
    case DK_INDEXED_INSTANCED: l->DrawIndexedInstanced(a, b, cc, d, e); break;
    case DK_INDIRECT:
        if (gp_on()) gp_args(l, ind_res, ind_off, ind_res == G.ring ? NULL : res_gpu(g_ind_args));
        l->ExecuteIndirect(g_sig_draw[g_ind_indexed], 1, ind_res, ind_off, NULL, 0);
        break;
    }
    if (predicated) oq_predicate_end(l);
    gp_after(l);
    if (game_so) so_unbind(l);
    if (!stencil_back.empty()) l->ResourceBarrier((UINT)stencil_back.size(), stencil_back.data());
    dump_draw_end(l, q);
    if (so_this) dump_so_end(l);
    if (exp_dsv_after) dump_shot(l, exp_dsv_after, "dsv-after");
    if (exp_mode == 9 && q >= 0) {                // inf / NaN counts after every draw into an R11G11B10 target
        static int rgba8 = -1;                    // GUARDIANS_PROBE_RGBA8=1: only RGBA8 targets (the HUD's), their probed pixel
        if (rgba8 < 0) { char v[8] = {}; rgba8 = env_get("GUARDIANS_PROBE_RGBA8", v, sizeof v) && v[0] == '1'; }
        for (UINT i = 0; i < rs->nrtv && i < 8; i++)
            if (rs->rtv[i] && rs->rtv[i]->res &&
                (rgba8 ? (rtf[i] >= DXGI_FORMAT_R8G8B8A8_TYPELESS && rtf[i] <= DXGI_FORMAT_R8G8B8A8_UINT)
                       : (rtf[i] == DXGI_FORMAT_R11G11B10_FLOAT || rtf[i] == DXGI_FORMAT_R16_FLOAT))) {
                char w[48];
                snprintf(w, sizeof w, "q%03d-rt%u-%016llx", q, i, rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull);
                dump_shot(l, rs->rtv[i]->res, w, true);
            }
    }
    {   // GUARDIANS_DSV_AFTER=<q>,<q>,... (dump frame): the depth buffer after those draws of the dump frame
        static std::vector<int> want;
        static int got = -1;
        if (got < 0) {
            char v[256] = {};
            got = env_get("GUARDIANS_DSV_AFTER", v, sizeof v) ? 1 : 0;
            for (char *p = v; got && *p;) { want.push_back(atoi(p)); while (*p && *p != ',') p++; if (*p) p++; }
        }
        if (q >= 0 && has_ds && std::find(want.begin(), want.end(), q) != want.end()) {
            char w[48];
            snprintf(w, sizeof w, "dsv-after-q%04d", q);
            dump_shot(l, rs->dsv->res, w);
        }
    }
    if (exp_mode == 8 && q >= 0 && has_ds && !nrt && q < 64) {   // the depth after each depth-only draw of the dump frame
        char w[48];
        snprintf(w, sizeof w, "pre-after-q%03d-%s", q, rs->st[ST_VS].shader ? "vs" : "none");
        dump_shot(l, rs->dsv->res, w);
    }
    G.draws++;
    G.draws_in_part++;
    if (++G.draws_in_list >= 2000 && !g_par_batch) gfx_submit();
}
// DispatchIndirect: the three group counts at a byte offset of a buffer, read by the GPU (ExecuteIndirect)
static ID3D12CommandSignature *g_sig_dispatch;
static void rd_dispatch(GxContext *c, UINT x, UINT y, UINT z, GxResource *args = NULL, UINT args_off = 0) {
    const ParStop stop;
    lc_break(1);
    PROF(PB_DISPATCH);
    if (!ctx_live(c)) return;
    std::lock_guard<std::mutex> lk(G.lock);
    RState *rs = ctx_rs(c);
    g_twin_out.clear();                           // (a dispatch that returned early: its twins hold the title's bytes still)
    {   // GUARDIANS_SKIP_CS=<hash prefix> (test): that compute shader's dispatches left out
        static char skip[24] = {1};
        if (skip[0] == 1) { skip[0] = 0; env_get("GUARDIANS_SKIP_CS", skip, sizeof skip); }
        if (skip[0] && rs->st[ST_CS].shader) {
            char hx[24];
            snprintf(hx, sizeof hx, "%016llx", (unsigned long long)rs->st[ST_CS].shader->hash);
            if (!strncmp(hx, skip, strlen(skip))) return;
        }
    }
    ID3D12PipelineState *pso = cs_pso(rs->st[ST_CS].shader);
    if (!pso || (!args && (!x || !y || !z)) || (args && (args->dim != 1 || args_off + 12 > args->bd.ByteWidth))) {
        at_dispatch(rs, !pso ? "skipped (no pipeline)" : args ? "skipped (bad indirect arguments)" : "skipped (0 groups)");
        return;
    }
    if (args && !g_sig_dispatch) {
        D3D12_INDIRECT_ARGUMENT_DESC a = {};
        a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sd = {12, 1, &a, 0};
        if (FAILED(G.d3d->CreateCommandSignature(&sd, NULL, __uuidof(ID3D12CommandSignature), (void **)&g_sig_dispatch))) {
            hlog("own: the dispatch command signature could not be made: DispatchIndirect left out");
            g_sig_dispatch = NULL;
        }
    }
    if (args && !g_sig_dispatch) return;
    gfx_reserve();
    DList *l = gfx_list();
    if (!l) return;
    {
        GxResource *t = NULL;
        for (UINT i = 0; i < N_UAV && !t; i++) if (rs->uav[i] && rs->uav[i]->res && rs->uav[i]->res->dim != 1) t = rs->uav[i]->res;
        if (t) dump_target(l, t, "cs");
    }
    if (dump_capturing()) {                       // the dispatch, its UAVs and SRVs
        char line[2048];
        int m = snprintf(line, sizeof line, "own: dump ev dispatch CS %016llx (%u %u %u%s):", rs->st[ST_CS].shader ? (unsigned long long)rs->st[ST_CS].shader->hash : 0ull,
                         x, y, z, args ? " indirect" : "");
        for (UINT i = 0; i < N_UAV; i++)
            if (rs->uav[i] && rs->uav[i]->res)
                m += snprintf(line + m, sizeof line - m, " u%u=%p@%llx(dim %u fmt %u %u)", i, (void *)rs->uav[i]->res, (unsigned long long)rs->uav[i]->res->addr,
                              rs->uav[i]->res->dim,
                              res_format(rs->uav[i]->res), rs->uav[i]->res->dim == 1 ? rs->uav[i]->res->bd.ByteWidth : rs->uav[i]->res->t2.Width);
        for (UINT i = 0; i < N_SRV && m < 900; i++)
            if (rs->st[ST_CS].srv[i] && rs->st[ST_CS].srv[i]->res)
                m += snprintf(line + m, sizeof line - m, " t%u=%p@%llx(fmt %u %ux%u)", i, (void *)rs->st[ST_CS].srv[i]->res,
                              (unsigned long long)rs->st[ST_CS].srv[i]->res->addr, res_format(rs->st[ST_CS].srv[i]->res),
                              rs->st[ST_CS].srv[i]->res->dim == 1 ? rs->st[ST_CS].srv[i]->res->bd.ByteWidth : rs->st[ST_CS].srv[i]->res->t2.Width,
                              rs->st[ST_CS].srv[i]->res->dim == 1 ? 0u : rs->st[ST_CS].srv[i]->res->t2.Height);
        for (UINT i = 0; i < N_SRV && m < 1000; i++) {   // buffer views: format, dimension, first element, count
            GxView *v = rs->st[ST_CS].srv[i];
            if (!v || !v->res || v->res->dim != 1) continue;
            const D3D11_SHADER_RESOURCE_VIEW_DESC *s = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
            m += snprintf(line + m, sizeof line - m, " [t%u vf %u dim %u first %u n %u]", i, s->Format, s->ViewDimension, s->Buffer.FirstElement, s->Buffer.NumElements);
        }
        for (UINT i = 0; i < N_UAV && m < 1200; i++) {   // UAVs: view format, dimension, first, count, flags; the packet's byte offset
            GxView *v = rs->uav[i];
            if (!v || !v->res) continue;
            const D3D11_UNORDERED_ACCESS_VIEW_DESC *u = (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)v->desc;
            m += snprintf(line + m, sizeof line - m, " [u%u vf %u dim %u first %u n %u fl %u off %u]", i, u->Format, u->ViewDimension, u->Buffer.FirstElement,
                          u->Buffer.NumElements, u->Buffer.Flags, rs->uav_off[i]);
        }
        hlog("%s", line);
        GxShader *cs = rs->st[ST_CS].shader;
        static std::unordered_set<uint64_t> saved;
        if (cs && saved.insert(cs->hash).second) {   // the compute shaders, for offline reading (git-ignored dump folder)
            wchar_t path[MAX_PATH + 64];
            swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\cs-%016llx.dxbc", g_dir, (unsigned long long)cs->hash);
            CreateDirectoryW(std::wstring(g_dir).append(L"data\\logs\\dump").c_str(), NULL);
            FILE *f = _wfopen(path, L"wb");
            if (f) { fwrite(cs->code, 1, cs->len, f); fclose(f); }
        }
    }
    g_in_draw = true;
    g_draw_broken = false;
    struct Guard { ~Guard() { g_in_draw = false; } } guard;
    at_dispatch(rs, args ? "run (indirect)" : "run");
    l->SetComputeRootSignature(G.rs_cs);
    {   // GUARDIANS_FORCE_INST=2 (test): the draw-argument fill writes instance count 1 into every record (mask all ones)
        static int force = -1;
        if (force < 0) { char v[8] = {}; force = env_get("GUARDIANS_FORCE_INST", v, sizeof v) ? v[0] - '0' : 0; }
        if (force == 2 && rs->st[ST_CS].shader && rs->st[ST_CS].shader->hash == 0xb7acbd0cde66b897ull) {
            uint32_t ud[16];
            memcpy(ud, rs->ud, sizeof ud);
            ud[4] = 0xffffffffu;
            stage_tables(l, rs->st[ST_CS], true, 0, rs->uav, ud, rs->uav_off);
        } else stage_tables(l, rs->st[ST_CS], true, 0, rs->uav, rs->ud, rs->uav_off);
    }
    if (late_on()) {
        for (UINT i = 0; i < N_SRV; i++) {
            GxView *v = rs->st[ST_CS].srv[i];
            if (v && v->res && v->res->dim == 1 && v->res->g && !v->res->g->gpu_written)
                v->res->g->late_hash = bytes_hash(res_cpu(v->res), v->res->bd.ByteWidth) | 1;
        }
    }
    if (g_draw_broken) { gfx_list(); return; }
    if (gp_on()) { g_gp_sh[0] = rs->st[ST_CS].shader; g_gp_sh[1] = NULL; }
    if (gp_on()) gp_mark(l, 'c', false, rs->st[ST_CS].shader ? rs->st[ST_CS].shader->hash : 0, NULL, false, 0, 0, x, y * 65536 + z);
    l->SetPipelineState(pso);
    EC.pso = NULL;                                // (a compute pipeline: the next draw sets its own again)
    if (g_dred_marks) {
        wchar_t mk[64];
        int n = swprintf(mk, 64, L"dispatch %llu CS %016llx", (unsigned long long)G.dispatches,
                         rs->st[ST_CS].shader ? (unsigned long long)rs->st[ST_CS].shader->hash : 0ull);
        l->SetMarker(0, mk, (UINT)(n + 1) * 2);
    }
    if (args) {
        // the arguments: the buffer itself when the GPU wrote it, else a snapshot of its title memory in the ring
        ID3D12Resource *ar = NULL;
        uint64_t ao = 0;
        GpuRes *ag = args->g;
        if (ag && ag->gpu_written && ag->r) {
            res_barrier(l, ag, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            ar = ag->r;
            ao = args_off;
        } else {
            D3D12_GPU_VIRTUAL_ADDRESS va; uint64_t n;
            if (buffer_address(l, args, args_off, 12, &va, &n, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)) {
                if (va >= G.ring_gpu && va < G.ring_gpu + G.ring_cap) { ar = G.ring; ao = va - G.ring_gpu; }
                else if (args->g && args->g->r) { ar = args->g->r; ao = args_off; }
            }
        }
        if (!ar || g_draw_broken) { gfx_list(); return; }
        l->ExecuteIndirect(g_sig_dispatch, 1, ar, ao, NULL, 0);
    } else { l->Dispatch(x, y, z); fw_dispatch(rs, x); }
    if (nan_watch_on()) nan_dispatch(l, rs);
    if (dump_capturing() && rs->st[ST_CS].shader) {   // GUARDIANS_DUMP_UAV_CS=<hash prefix>: its UAV textures as the GPU holds them after it
        static char want[24] = {1};
        if (want[0] == 1) { want[0] = 0; env_get("GUARDIANS_DUMP_UAV_CS", want, sizeof want); }
        char hx[24];
        snprintf(hx, sizeof hx, "%016llx", (unsigned long long)rs->st[ST_CS].shader->hash);
        if (want[0] && !strncmp(hx, want, strlen(want))) {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            l->ResourceBarrier(1, &b);
            for (UINT i = 0; i < N_UAV; i++) {
                GxView *v = rs->uav[i];
                if (v && v->res && v->res->dim == 3 && v->res->g && v->res->g->r) dump_tex_gpu(l, 7000 + (int)i, i, v);
            }
            for (UINT i = 0; i < N_SRV; i++) {     // its buffer inputs too (the HTILE), as the GPU holds them
                GxView *v = rs->st[ST_CS].srv[i];
                if (v && v->res && v->res->dim == 1 && v->res->g && v->res->g->r && v->res->g->buffer) {
                    hlog("own: dump CS input t%u: buffer %p at %llx (%u B), GPU side gpu-written %d shared %d dirty %d", i, (void *)v->res, (unsigned long long)v->res->addr,
                         v->res->bd.ByteWidth, (int)v->res->g->gpu_written, (int)v->res->g->shared, (int)v->res->g->dirty);
                    dump_vb_gpu(l, 7100 + (int)i, i, v->res, 0);
                }
            }
        }
    }
    if (!g_twin_out.empty()) twin_out(l);
    {   // GUARDIANS_DOUBLE_CS=<hash prefix> (test): that compute shader's dispatches run twice (its cost, measured)
        static char dbl[24] = {1};
        if (dbl[0] == 1) { dbl[0] = 0; env_get("GUARDIANS_DOUBLE_CS", dbl, sizeof dbl); }
        if (dbl[0] && !args && rs->st[ST_CS].shader) {
            char hx[24];
            snprintf(hx, sizeof hx, "%016llx", (unsigned long long)rs->st[ST_CS].shader->hash);
            if (!strncmp(hx, dbl, strlen(dbl))) {
                D3D12_RESOURCE_BARRIER b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                l->ResourceBarrier(1, &b);
                l->Dispatch(x, y, z);
            }
        }
    }
    gp_after(l);
    if (g_exp_mode_global == 9 && dump_capturing()) {
        static int cs_n;
        for (UINT i = 0; i < N_UAV; i++) {
            GxView *v = rs->uav[i];
            if (!v || !v->res || v->res->dim != 3 || res_format(v->res) != DXGI_FORMAT_R11G11B10_FLOAT) continue;
            char w[48];
            snprintf(w, sizeof w, "cs%03d-u%u-%016llx", cs_n, i, rs->st[ST_CS].shader ? (unsigned long long)rs->st[ST_CS].shader->hash : 0ull);
            D3D12_RESOURCE_BARRIER ub = {};
            ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            l->ResourceBarrier(1, &ub);
            dump_shot(l, v->res, w, true);
        }
        cs_n++;
    }
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    l->ResourceBarrier(1, &b);
    G.dispatches++;
    if (++G.draws_in_list >= 2000) gfx_submit();
}
static void rd_draw_indirect(GxContext *c, bool indexed, GxResource *args, UINT off) {
    if (!args) return;
    if (ctx_live(c)) fw_draw(ctx_rs(c), args, off);
    {   // GUARDIANS_FORCE_INST=1 (test): an indexed indirect draw whose instance count reads 0 is drawn once anyway
        static int force = -1;
        if (force < 0) { char v[8] = {}; force = env_get("GUARDIANS_FORCE_INST", v, sizeof v) && v[0] >= '1'; if (force) hlog("own: GUARDIANS_FORCE_INST=%s (test)", v); }
        uint32_t w[5];
        if (force && indexed && args->own_shared && (uint64_t)off + 20 <= args->bd.ByteWidth && safe_copy((uint8_t *)w, res_cpu(args) + off, 20) && w[0] && !w[1]) {
            rd_draw(c, DK_INDEXED_INSTANCED, w[0], 1, w[2], (INT)w[3], w[4]);
            return;
        }
    }
    g_ind_args = args; g_ind_off = off; g_ind_indexed = indexed;
    rd_draw(c, DK_INDIRECT, 1, 1, 0, 0, 0);
    g_ind_args = NULL;
}
static void rd_clear_rtv(GxContext *c, GxView *v, const float *color) {
    const ParStop stop;
    lc_break(2);
    if (!ctx_live(c) || !v || !color) return;
    std::lock_guard<std::mutex> lk(G.lock);
    DList *l = gfx_list();
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!l || !view_cpu(v, &h)) return;
    res_barrier(l, v->res->g, D3D12_RESOURCE_STATE_RENDER_TARGET);
    v->res->g->gpu_written = true; watch_write(v->res, "rd_clear_rtv", 0, 0); alias_wrote(v->res);
    v->res->g->dirty = false;
    if (dump_capturing())
        hlog("own: dump ev clear RTV %p of %p @%llx (format %u) to %g %g %g %g before draw %zu", (void *)v, (void *)v->res,
             (unsigned long long)v->res->addr, res_format(v->res), color[0], color[1], color[2], color[3], dump_draw_count());
    l->ClearRenderTargetView(h, color, 0, NULL);
}
// The dot pattern in the stencil's low four bits (2026-12-22). A model that gives way to a simpler version (rocks and other
// clutter at 3-4, 6-7 .. units, objects going out of range) does so by dissolving: the old version is drawn where (amount
// left, 0-15) >= the stencil's low bits, the new one where it is less, over dots that hold 0-15 in a 4x4 order. The game
// writes these dots once, with the CPU, straight into the memory of its depth targets' stencil plane (they all share one)
// and from then on keeps them: it only clears depth, and every state leaves these bits alone (write mask f0). That memory
// is not our stencil, which stayed 0: the old version was drawn whole to the very end and the rocks of a pile were gone from
// one frame to the next. So the dots go into the stencil here, at the first depth clear after the game wrote them.
// In memory they are 8x8 blocks of 64 bytes, all alike, their pixels in the order x0 y0 x1 y1 x2 y2 of the bits of x and y.
// GUARDIANS_STENCIL_DOTS=0: not (as before).
static void stencil_dots(DList *l, GxResource *r) {
    GpuRes *g = r->g;
    if (!r->planes[2] || !g || !g->r || g->dots_in == g->r) return;
    static int on = -1;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_STENCIL_DOTS", v, sizeof v) && v[0] == '0'); }
    if (!on) return;
    const UINT PITCH = 4096, ROWS = 2176;
    D3D12_RESOURCE_DESC d = g->r->GetDesc();
    if (d.Format != DXGI_FORMAT_R32G8X24_TYPELESS || d.MipLevels != 1 || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 || d.Width > PITCH || d.Height > ROWS) return;
    static ID3D12Resource *buf;                   // the dots over the largest target; a smaller one takes its corner
    if (!buf) {
        const uint64_t blocks = d.Width * d.Height / 64;
        uint8_t dot[64], other[64];
        bool any = false;
        if (!safe_copy(dot, (const uint8_t *)r->planes[2], 64)) return;
        for (uint8_t b : dot) any |= (b & 15) != 0;
        if (!any) return;                         // not written yet
        for (uint64_t at : {blocks / 3, blocks / 2, blocks - 1})
            if (!safe_copy(other, (const uint8_t *)(r->planes[2] + at * 64), 64) || memcmp(dot, other, 64)) {
                static int said;
                if (!said++) hlog("own: the stencil's memory (%llx) does not hold one pattern throughout (yet)", (unsigned long long)r->planes[2]);
                return;
            }
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (UINT64)PITCH * ROWS; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        uint8_t *p = NULL;
        D3D12_RANGE none = {0, 0};
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, __uuidof(ID3D12Resource), (void **)&buf)) ||
            FAILED(buf->Map(0, &none, (void **)&p)) || !p) {
            if (buf) { buf->Release(); buf = NULL; }
            return;
        }
        for (UINT y = 0; y < ROWS; y++)
            for (UINT x = 0; x < PITCH; x++)
                p[y * PITCH + x] = dot[(x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3] & 15;
        buf->Unmap(0, NULL);
        hlog("own: the dots models dissolve over: from the game's memory (%llx) into the stencil", (unsigned long long)r->planes[2]);
    }
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
    dl.pResource = g->r; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 1;   // plane 1, the stencil
    sl.pResource = buf; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Footprint = {DXGI_FORMAT_R8_TYPELESS, (UINT)d.Width, d.Height, 1, PITCH};
    l->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);
    g->dots_in = g->r;
}
static uint64_t g_depth_frame = ~0ull;            // the last frame that cleared a depth buffer (a 3D picture)
static void rd_clear_dsv(GxContext *c, GxView *v, UINT flags, float depth, UINT8 stencil) {
    const ParStop stop;
    lc_break(2);
    if (!ctx_live(c) || !v) return;
    std::lock_guard<std::mutex> lk(G.lock);
    g_depth_frame = G.frames;
    DList *l = gfx_list();
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!l || !view_cpu(v, &h)) return;
    if (flags & 2) v->res->g->dots_in = NULL;      // (the game never does)
    else stencil_dots(l, v->res);
    res_barrier(l, v->res->g, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    v->res->g->gpu_written = true; watch_write(v->res, "rd_clear_dsv", 0, 0); alias_wrote(v->res);
    v->res->g->dirty = false;
    l->ClearDepthStencilView(h, (D3D12_CLEAR_FLAGS)(flags & 3), depth, stencil, 0, NULL);
    v->res->g->depth_epoch++;
    if (dump_capturing())
        hlog("own: dump clear DSV %p of %p (flags %u, depth %g, stencil %u) after draw %llu", (void *)v, (void *)v->res, flags, depth,
             stencil, (unsigned long long)G.draws);
}
static void rd_clear_uav_uint(GxContext *c, GxView *v, const UINT *values) {
    const ParStop stop;
    lc_break(2);
    if (!ctx_live(c) || !v || !values) return;
    std::lock_guard<std::mutex> lk(G.lock);
    DList *l = gfx_list();
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    if (!l || !view_cpu(v, &h)) return;
    uint32_t i = gv_alloc(1);
    if (v->res->g->buffer) {
        // D3D12 clears only typed or raw buffer views: a raw view over the same range (a structured UAV clear threw
        // inside D3D12)
        const D3D11_UNORDERED_ACCESS_VIEW_DESC *s = (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)v->desc;
        UINT stride = v->res->bd.StructureByteStride ? v->res->bd.StructureByteStride : 4;
        if (s->Format && s->Format != DXGI_FORMAT_R32_TYPELESS) { UINT bpe, blk; fmt_info(s->Format, &bpe, &blk); stride = bpe; }
        if (s->Buffer.Flags & 1) stride = 4;
        D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        uint64_t first = (uint64_t)s->Buffer.FirstElement * stride / 4;
        uint64_t count = s->Buffer.NumElements ? (uint64_t)s->Buffer.NumElements * stride / 4 : v->res->bd.ByteWidth / 4 - first;
        d.Buffer.FirstElement = first;
        d.Buffer.NumElements = (UINT)count;
        static uint32_t scratch = ~0u;
        if (scratch == ~0u) scratch = desc_alloc(G.free_view, G.next_view, 1 << 18);
        h = heap_cpu(G.cpu_view, G.inc_view, scratch);
        G.d3d->CreateUnorderedAccessView(v->res->g->r, NULL, &d, h);
    }
    G.d3d->CopyDescriptorsSimple(1, heap_cpu(G.gpu_view, G.inc_view, i), h, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    res_barrier(l, v->res->g, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    v->res->g->gpu_written = true; watch_write(v->res, "rd_clear_uav_uint", 0, 0); alias_wrote(v->res);
    v->res->g->dirty = false;
    l->ClearUnorderedAccessViewUint(heap_gpu(G.gpu_view, G.inc_view, i), h, v->res->g->r, values, 0, NULL);
}
static void rd_write_gds(GxContext *c, UINT dword, UINT n, const UINT *vals) {
    const ParStop stop;
    lc_break(11);
    if (!ctx_live(c) || !vals || !n || dword >= N_GDS) return;
    std::lock_guard<std::mutex> lk(G.lock);
    DList *l = gfx_list();
    if (!l || !gds_ready()) return;
    if (dword + n > N_GDS) n = N_GDS - dword;
    uint64_t o = ring_alloc(n * 4, 256);
    memcpy(G.ring_cpu + o, vals, n * 4);
    l = gfx_list();
    gds_barrier(l, D3D12_RESOURCE_STATE_COPY_DEST);
    for (UINT k = 0; k < n; k++) l->CopyBufferRegion(g_gds, (UINT64)(dword + k) * 4096, G.ring, o + k * 4, 4);
}
static bool res_cpu_reads(const GxResource *r) {
    return r->dim == 1 && r->bd.Usage == D3D11_USAGE_STAGING && (r->bd.CPUAccessFlags & D3D11_CPU_ACCESS_READ);
}
static void res_queue_readback(DList *l, GxResource *r) {
    GpuRes *g = r->g;
    if (!g || !g->buffer || !res_cpu_reads(r)) return;
    // the slot: an empty one, else the oldest (one the GPU may still be copying into: the queue keeps them in order,
    // and a slot whose copy is not done is never read)
    int k = 0;
    for (int i = 0; i < 3; i++) {
        if (!g->rbs[i]) { k = i; break; }
        if (g->rbseq[i] < g->rbseq[k]) k = i;
    }
    if (!g->rbs[k]) {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = g->bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                  __uuidof(ID3D12Resource), (void **)&g->rbs[k]))) { g->rbs[k] = NULL; return; }
        if (!g->rb) g->rb = g->rbs[k];
    }
    res_barrier(l, g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(g->rbs[k], 0, g->r, 0, g->bytes);
    g->rbf[k] = G.submitted + 1;                 // the open list's submission
    g->rbseq[k] = ++g->rb_next;
    g->rb_fence = g->rbf[k];
}
// Map(READ) of a staging buffer the GPU copied into: its bytes into title memory, as D3D11 does it - the bytes of the
// LAST copy into it. With D3D11_MAP_FLAG_DO_NOT_WAIT and that copy not done yet: DXGI_ERROR_WAS_STILL_DRAWING and
// nothing changes; without the flag: wait for that copy.
// The exposure (2026-12-01): the game copies its exposure data into one of 8 staging buffers a frame (game+0x5db4bf,
// the ring index at game+0x4d86748) and reads the same one right after with DO_NOT_WAIT (game+0x946d2c); while it is
// "still drawing" it tries the one before, and so on - so it gets the newest copy the GPU has finished, a frame or two
// old. Here Map always succeeded and gave the copy from 8 frames before (the newest FINISHED copy of that buffer),
// which the game took as this frame's: its auto-exposure (game+0x946b78) chased data 8+ frames late, overshot and
// swung - whole frames saturated yellow / orange, then nearly black, about once a second in combat (recorded play
// of 2026-11-30). GUARDIANS_READBACK_OLD=1: that old way (test); GUARDIANS_READBACK_WAIT=1: always wait.
static HRESULT rd_readback(GxResource *r, bool dont_wait) {
    const ParStop stop;
    if (!r->g || !r->g->rb) return S_OK;                // never copied into by the GPU: the title's own bytes
    PROF(PB_READBACK);
    std::lock_guard<std::mutex> lk(G.lock);
    GpuRes *g = r->g;
    static int wait_always = -1, old_way = -1;
    if (wait_always < 0) { char v[8]; wait_always = env_get("GUARDIANS_READBACK_WAIT", v, sizeof v) && v[0] == '1'; }
    if (old_way < 0) { char v[8]; old_way = env_get("GUARDIANS_READBACK_OLD", v, sizeof v) && v[0] == '1'; }
    if (old_way && !g->rb_fence) return S_OK;
    uint64_t done = G.fence->GetCompletedValue();
    int slot = -1, newest = -1;
    for (int i = 0; i < 3; i++) {
        if (!g->rbs[i] || !g->rbseq[i]) continue;
        if (newest < 0 || g->rbseq[i] > g->rbseq[newest]) newest = i;
        if (g->rbf[i] <= done && g->rbseq[i] > g->rb_given && (slot < 0 || g->rbseq[i] > g->rbseq[slot])) slot = i;
    }
    if (newest < 0) return S_OK;
    if (!old_way) {
        if (g->rbseq[newest] == g->rb_given) return S_OK;   // the last copy's bytes are in title memory already
        slot = newest;
        if (g->rbf[slot] > done) {
            if (dont_wait && !wait_always) { G.readbacks_busy++; return DXGI_ERROR_WAS_STILL_DRAWING; }
            if (G.submitted < g->rbf[slot]) gfx_submit();
            gfx_wait(g->rbf[slot]);
        }
    } else if (wait_always > 0 || (slot < 0 && !g->rb_given)) {
        slot = newest;
        if (G.submitted < g->rbf[slot]) gfx_submit();
        gfx_wait(g->rbf[slot]);
    }
    // GUARDIANS_RB_LOG=1 (diagnostic): every Map(READ) of a staging buffer as a "[rb]" line - which copy it got (or
    // none newer: the title's bytes stay), how many submissions old, and the first and last 16 bytes as floats
    static int rb_log = -1;
    if (rb_log < 0) { char v[8]; rb_log = env_get("GUARDIANS_RB_LOG", v, sizeof v) && v[0] == '1'; }
    if (rb_log) {
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 60000) {
            const float *t = (const float *)res_cpu(r);
            UINT nf = r->bd.ByteWidth / 4;
            if (slot < 0)
                hlog("own: [rb] frame %llu %p: none newer finished (newest copy from submission %llu, done %llu): the title's bytes stay: %g %g %g %g | %g %g %g %g",
                     (unsigned long long)G.frames, (void *)r, (unsigned long long)g->rbf[newest], (unsigned long long)done, t[0], t[1], t[2], t[3],
                     nf >= 4 ? t[nf - 4] : 0.f, nf >= 4 ? t[nf - 3] : 0.f, nf >= 4 ? t[nf - 2] : 0.f, nf >= 4 ? t[nf - 1] : 0.f);
            else {
                void *q = NULL;
                D3D12_RANGE rr0 = {0, (SIZE_T)g->bytes};
                if (SUCCEEDED(g->rbs[slot]->Map(0, &rr0, &q)) && q) {
                    const float *f = (const float *)q;
                    hlog("own: [rb] frame %llu %p: copy %llu from submission %llu (%llu submitted, done %llu): %g %g %g %g | %g %g %g %g", (unsigned long long)G.frames,
                         (void *)r, (unsigned long long)g->rbseq[slot], (unsigned long long)g->rbf[slot], (unsigned long long)G.submitted,
                         (unsigned long long)done, f[0], f[1], f[2], f[3], nf >= 4 ? f[nf - 4] : 0.f, nf >= 4 ? f[nf - 3] : 0.f, nf >= 4 ? f[nf - 2] : 0.f,
                         nf >= 4 ? f[nf - 1] : 0.f);
                    D3D12_RANGE none0 = {0, 0};
                    g->rbs[slot]->Unmap(0, &none0);
                }
            }
        }
    }
    if (slot < 0) return S_OK;                      // (old way) nothing newer finished yet: the title keeps the last values
    g->rb_given = g->rbseq[slot];
    if (g->rbseq[slot] == g->rb_next) g->rb_fence = 0;
    void *p = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)g->bytes};
    if (SUCCEEDED(g->rbs[slot]->Map(0, &rr, &p)) && p) {
        memcpy(res_cpu(r), p, r->bd.ByteWidth < g->bytes ? r->bd.ByteWidth : g->bytes);
        static volatile int32_t lg;
        int32_t k = __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED);
        if (k == 300) {                           // one whole readback (census mode)
            wchar_t path[MAX_PATH + 64];
            swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\readback-own.bin", g_dir);
            FILE *fo = _wfopen(path, L"wb");
            if (fo) { fwrite(p, 1, r->bd.ByteWidth, fo); fclose(fo); }
        }
        if (k <= 4 || (k & (k - 1)) == 0) {
            const float *f = (const float *)p;
            const uint32_t *u = (const uint32_t *)p;
            hlog("own: readback %d of %p (%u B): %g %g %g %g %g %g %g %g | words %08x %08x %08x %08x", k, (void *)r, r->bd.ByteWidth, f[0], f[1], f[2],
                 f[3], f[4], f[5], f[6], f[7], u[0], u[1], u[2], u[3]);
        }
        D3D12_RANGE none = {0, 0};
        g->rbs[slot]->Unmap(0, &none);
        G.readbacks++;
    }
    return S_OK;
}
static void rd_copy_resource(GxContext *c, GxResource *dst, GxResource *src) {
    const ParStop stop;
    lc_break(3);
    if (!ctx_live(c) || !dst || !src) return;
    if (dump_capturing()) hlog("own: dump ev copy %p <- %p (GPU sides %p <- %p, resources %p <- %p)", (void *)dst, (void *)src, (void *)dst->g, (void *)src->g, dst->g ? (void *)dst->g->r : NULL, src->g ? (void *)src->g->r : NULL);
    std::lock_guard<std::mutex> lk(G.lock);
    DList *l = gfx_list();
    GpuRes *d = res_gpu(dst), *s = res_gpu(src);
    if (!l || !d->r || !s->r) return;
    alias_sync(l, src);
    res_upload(l, src);
    if (src->dim == 1) res_sync_buffer(l, src, 0, src->bd.ByteWidth);
    res_barrier(l, s, D3D12_RESOURCE_STATE_COPY_SOURCE);
    res_barrier(l, d, D3D12_RESOURCE_STATE_COPY_DEST);
    if (d->buffer && s->buffer) l->CopyBufferRegion(d->r, 0, s->r, 0, d->bytes < s->bytes ? d->bytes : s->bytes);
    else if (!d->buffer && !s->buffer && d->subs == s->subs) l->CopyResource(d->r, s->r);
    else {
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 4) hlog("own: CopyResource of unlike resources skipped (dim %u <- %u)", dst->dim, src->dim);
        return;
    }
    if (!d->gpu_written) note_first_gpu_write(dst, "a copy");
    watch_write(dst, "a copy", 0, 0);
    alias_wrote(dst);
    d->gpu_written = true;
    d->dirty = false;
    d->depth_epoch++;
    if (res_cpu_reads(dst)) {
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 4)
            hlog("own: copy into CPU-read staging %p from %p (dim %u, %u B, addr %llx, gpu-written %d, usage %u)", (void *)dst, (void *)src, src->dim,
                 src->dim == 1 ? src->bd.ByteWidth : 0u, (unsigned long long)src->addr, s->gpu_written ? 1 : 0, src->dim == 1 ? src->bd.Usage : 0u);
    }
    res_queue_readback(l, dst);
    dump_shot(l, dst, "copy");
}
// CopySubresourceRegion(1): a box (or the whole source subresource) to (x, y, z) of the destination subresource
static void rd_copy_region(GxContext *c, GxResource *dst, UINT dsub, UINT x, UINT y, UINT z, GxResource *src, UINT ssub, const D3D11_BOX *box) {
    const ParStop stop;
    lc_break(3);
    if (!ctx_live(c) || !dst || !src) return;
    if (dump_capturing()) {
        const float *f = (const float *)res_cpu(src);
        hlog("own: dump ev copy region %p (dim %u, %u B) sub %u at %u,%u,%u <- %p (dim %u, %u B, gpu-written %d) sub %u box %d [%u..%u) src floats %g %g %g %g",
             (void *)dst, dst->dim, dst->dim == 1 ? dst->bd.ByteWidth : 0u, dsub, x, y, z, (void *)src, src->dim, src->dim == 1 ? src->bd.ByteWidth : 0u,
             src->g ? (int)src->g->gpu_written : -1, ssub, box ? 1 : 0, box ? box->left : 0u, box ? box->right : 0u, f[0], f[1], f[2], f[3]);
    }
    std::lock_guard<std::mutex> lk(G.lock);
    DList *l = gfx_list();
    GpuRes *d = res_gpu(dst), *s = res_gpu(src);
    if (!l || !d->r || !s->r) return;
    alias_sync(l, src);
    alias_sync(l, dst);
    res_upload(l, src);
    res_upload(l, dst);                           // a partial copy keeps the rest of the destination
    if (src->dim == 1) res_sync_buffer(l, src, box ? box->left : 0, box ? box->right - box->left : src->bd.ByteWidth);
    if (dst->dim == 1) res_sync_buffer(l, dst, 0, dst->bd.ByteWidth);
    res_barrier(l, s, D3D12_RESOURCE_STATE_COPY_SOURCE);
    res_barrier(l, d, D3D12_RESOURCE_STATE_COPY_DEST);
    if (d->buffer && s->buffer) {
        uint64_t from = box ? box->left : 0, n = box ? box->right - box->left : s->bytes;
        if (x + n > d->bytes) n = d->bytes > x ? d->bytes - x : 0;
        if (from + n > s->bytes) n = s->bytes > from ? s->bytes - from : 0;
        if (n) l->CopyBufferRegion(d->r, x, s->r, from, n);
    } else if (!d->buffer && !s->buffer) {
        D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
        dl.pResource = d->r; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = dsub;
        sl.pResource = s->r; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = ssub;
        bool depth = fmt_is_depth(res_format(dst)) || fmt_is_depth(res_format(src));
        if (depth) l->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);     // depth: whole subresources only
        else l->CopyTextureRegion(&dl, x, y, z, &sl, box ? (const D3D12_BOX *)box : NULL);
    } else return;
    if (!d->gpu_written) {
        char how[200];
        if (d->buffer && s->buffer) {
            uint64_t from = box ? box->left : 0, n = box ? box->right - box->left : s->bytes, nz = 0;
            const uint8_t *sp = res_cpu(src);
            for (uint64_t j = 0; sp && j + 4 <= n && from + j + 4 <= s->bytes && j < (4u << 20); j += 4) nz += *(const uint32_t *)(sp + from + j) != 0;
            snprintf(how, sizeof how, "a copy region from %p at %llx (bytes %llu..%llu to +%u; source gpu-written %d, %llu nonzero words in its memory)", (void *)src,
                     (unsigned long long)src->addr, (unsigned long long)from, (unsigned long long)(from + n), x, (int)s->gpu_written, (unsigned long long)nz);
        } else snprintf(how, sizeof how, "a copy region");
        note_first_gpu_write(dst, how);
        watch_write(dst, "a copy region", 0, 0);
    }
    d->gpu_written = true;
    alias_wrote(dst);
    d->dirty = false;
    d->depth_epoch++;
    res_queue_readback(l, dst);
    dump_shot(l, dst, "copyregion");
}
static uint64_t rd_flush() {
    const ParStop stop;
    lc_break(11);
    std::lock_guard<std::mutex> lk(G.lock);
    return G.ready ? gfx_submit() : 0;
}
// the next submission's value (what a fence inserted now completes with)
static uint64_t rd_pending_value() {
    const ParStop stop;
    lc_break(8);
    std::lock_guard<std::mutex> lk(G.lock);
    return G.submitted + 1;
}
static bool rd_fence_pending(uint64_t v) {
    if (!G.ready) return false;
    if (G.fence->GetCompletedValue() >= v) return false;
    // already submitted: only the GPU is left - no lock (the game polls ~3 million times a second while it waits, and
    // each poll took the renderer's lock from its own thread)
    if (v <= __atomic_load_n(&G.submitted, __ATOMIC_ACQUIRE)) return true;
    const ParStop stop;
    std::lock_guard<std::mutex> lk(G.lock);
    if (v > G.submitted && G.open) gfx_submit();             // the game waits on it: send what it waits for
    if (v > G.submitted) return false;                          // nothing recorded for it: done
    return G.fence->GetCompletedValue() < v;
}
// Present: the swap-chain buffer the game rendered last, copied into our back buffer (same size and format)
// ---- the output pass: what is done to the title's picture before it reaches the screen. SDR (hdr=off): the
// title's sRGB-encoded picture decoded and encoded again with the BT.709 camera curve (deeper
// shadows than the picture as it is). A compute pass into a texture of our own, copied to the back buffer.
// GUARDIANS_OUTPUT=raw: the picture as it is.
static const char OUT_HLSL[] =
    "Texture2D<float4> src : register(t0);\n"
    "RWTexture2D<float4> dst : register(u0);\n"
    "SamplerState lin_clamp : register(s0);\n"
    "cbuffer C : register(b0) { uint mode; float paper, peak, black; float2 ssize, dsize; };\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "  if (id.x >= (uint)dsize.x || id.y >= (uint)dsize.y) return;\n"
    "  float k = min(dsize.x / ssize.x, dsize.y / ssize.y);\n"
    "  float2 fit = ssize * k, off = floor((dsize - fit) * 0.5);\n"
    "  float2 uv = ((float2)id.xy + 0.5 - off) / fit;\n"
    "  if (any(uv < 0.0) || any(uv > 1.0)) { dst[id.xy] = float4(0, 0, 0, 1); return; }\n"
    "  float4 c = all(dsize == ssize) ? src[id.xy] : src.SampleLevel(lin_clamp, uv, 0);\n"
    "  if (mode == 0) { dst[id.xy] = c; return; }\n"
    "  float3 x = saturate(c.rgb);\n"
    "  float3 lin = x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);\n"
    "  float3 o = saturate(lin < 0.018 ? lin * 4.5 : 1.099 * pow(lin, 0.45) - 0.099);\n"
    "  if (mode == 2) {\n"
    "    float b = pow(black / paper, 1.0 / 2.2); b = b / (1.0 - b);\n"
    "    float3 nits = pow((o + b) / (1.0 + b), 2.2) * paper;\n"
    "    float3 r = float3(dot(float3(0.627404, 0.329283, 0.043313), nits), dot(float3(0.069097, 0.919540, 0.011362), nits),\n"
    "                      dot(float3(0.016391, 0.088013, 0.895595), nits));\n"
    "    float3 y = pow(saturate(r * 0.0001), 0.1593017578125);\n"
    "    o = pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);\n"
    "  }\n"
    "  dst[id.xy] = float4(o, c.a);\n"
    "}\n";
static struct { int mode = -1; ID3D12RootSignature *rs; ID3D12PipelineState *pso; ID3D12Resource *tex; UINT w, h; bool failed, raw; float paper, peak, black; } OPASS;
bool gx_output_hdr_settings(float *paper, float *peak, float *black);   // gx.cpp: the player's settings (hdr=on)
static bool out_ready(ID3D12Resource *bb) {
    if (OPASS.mode < 0) {
        char v[16] = {};
        OPASS.mode = env_get("GUARDIANS_OUTPUT", v, sizeof v) && !strcmp(v, "raw") ? 0 : 1;
        OPASS.raw = OPASS.mode == 0;
        if (OPASS.mode && gx_output_hdr_settings(&OPASS.paper, &OPASS.peak, &OPASS.black)) OPASS.mode = 2;
        if (OPASS.mode == 2) hlog("own: output pass: HDR10 (paper white %g nits, black %g, peak %g)", OPASS.paper, OPASS.black, OPASS.peak);
        else hlog("own: output pass: %s", OPASS.mode ? "SDR (sRGB -> BT.709 camera curve)" : "the picture as it is (GUARDIANS_OUTPUT=raw)");
    }
    if (OPASS.failed) return false;
    if (!OPASS.pso) {
        OPASS.failed = true;
        HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
        typedef HRESULT (WINAPI *compile_t)(const void *, SIZE_T, const char *, const void *, void *, const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
        compile_t compile = m ? (compile_t)(void *)GetProcAddress(m, "D3DCompile") : NULL;
        if (!compile) { hlog("own: output pass: d3dcompiler_47.dll not found - the picture goes out as it is"); return false; }
        ID3DBlob *code = NULL, *err = NULL;
        HRESULT hr = compile(OUT_HLSL, sizeof OUT_HLSL - 1, "output", NULL, NULL, "main", "cs_5_0", 0, 0, &code, &err);
        if (FAILED(hr)) {
            hlog("own: output pass: compile hr=0x%08lx %s", (unsigned long)hr, err ? (const char *)err->GetBufferPointer() : "");
            if (err) err->Release();
            return false;
        }
        D3D12_DESCRIPTOR_RANGE rg[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER rp[2] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rg;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[1].Constants.ShaderRegister = 0; rp[1].Constants.Num32BitValues = 8;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC smp = {};
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.MaxLOD = D3D12_FLOAT32_MAX;
        smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd = {2, rp, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ID3DBlob *sig = NULL;
        typedef HRESULT (WINAPI *ser_t)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
        ser_t ser = (ser_t)(void *)GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature");
        if (!ser || FAILED(ser(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
            FAILED(G.d3d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&OPASS.rs))) {
            hlog("own: output pass: root signature not made");
            return false;
        }
        sig->Release();
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = OPASS.rs;
        pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
        hr = G.d3d->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&OPASS.pso);
        code->Release();
        if (FAILED(hr)) { hlog("own: output pass: pipeline hr=0x%08lx", (unsigned long)hr); OPASS.pso = NULL; return false; }
        OPASS.failed = false;
    }
    D3D12_RESOURCE_DESC bd = bb->GetDesc();
    if (!OPASS.tex || OPASS.w != bd.Width || OPASS.h != bd.Height) {
        if (OPASS.tex) gfx_bury(OPASS.tex);
        OPASS.tex = NULL;
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC d = bd;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, __uuidof(ID3D12Resource), (void **)&OPASS.tex))) {
            hlog("own: output pass: texture %llux%u not made", (unsigned long long)bd.Width, bd.Height);
            OPASS.failed = true;
            return false;
        }
        OPASS.w = (UINT)bd.Width; OPASS.h = bd.Height;
    }
    return true;
}
// the pass itself: the title's picture (src) through the shader into OPASS.tex, left in COPY_SOURCE
static void out_pass(DList *l, GxResource *src) {
    GpuRes *g = src->g;
    res_barrier(l, g, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = OPASS.tex; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    l->ResourceBarrier(1, &b);
    uint32_t base = gv_alloc(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    G.d3d->CreateShaderResourceView(g->r, &sv, heap_cpu(G.gpu_view, G.inc_view, base));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
    uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    G.d3d->CreateUnorderedAccessView(OPASS.tex, NULL, &uv, heap_cpu(G.gpu_view, G.inc_view, base + 1));
    l->SetComputeRootSignature(OPASS.rs);
    l->SetComputeRootDescriptorTable(0, heap_gpu(G.gpu_view, G.inc_view, base));
    D3D12_RESOURCE_DESC sdsc = g->r->GetDesc();
    float sz[4] = {(float)sdsc.Width, (float)sdsc.Height, (float)OPASS.w, (float)OPASS.h};
    UINT k[8] = {(UINT)OPASS.mode, 0, 0, 0, 0, 0, 0, 0};
    memcpy(&k[1], &OPASS.paper, 4); memcpy(&k[2], &OPASS.peak, 4); memcpy(&k[3], &OPASS.black, 4);
    memcpy(&k[4], sz, 16);
    l->SetComputeRoot32BitConstants(1, 8, k, 0);
    l->SetPipelineState(OPASS.pso);
    EC.pso = NULL;
    l->Dispatch((OPASS.w + 7) / 8, (OPASS.h + 7) / 8, 1);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    l->ResourceBarrier(1, &b);
}
void rd_gpu_idle() {
    const ParStop stop;
    std::lock_guard<std::mutex> lk(G.lock);
    if (!G.ready) return;
    gfx_submit();
    gfx_wait(G.submitted);
}
// nothing of the game's to show yet: a clear of the back buffer, presented the same way
static bool rd_present_clear(const float c[4]) {
    const ParStop stop;
    std::lock_guard<std::mutex> lk(G.lock);
    if (!G.ready) return false;
    DList *l = gfx_list();
    if (!l) return false;
    l->BackbufferClear(c);
    gfx_submit();
    return true;
}
volatile uint64_t g_frame_draws;                   // draws in the last presented frame (guardians_frame_draws)
// The first 3D picture after a loading screen is not shown; the last loading picture stays one frame longer. The game draws
// it before the scene's camera is in place and before its own black cover for the fade is up (the start screen: a flat blue
// piece of a planet, seen from the middle of the map). The game means it for one frame; here the next frame is the one that
// gets the scene's textures and pipelines, so it stood for 0.3 s (2026-12-22). GUARDIANS_FIRST_PICTURE=1 shows it.
static bool first_picture() {
    static int on = -1;
    static uint64_t last;
    if (on < 0) { char v[8]; on = !(env_get("GUARDIANS_FIRST_PICTURE", v, sizeof v) && v[0] == '1'); }
    if (g_depth_frame != G.frames) return false;
    const bool first = G.frames - last > 8;
    last = G.frames;
    if (!first || !on) return false;
    static int said;
    if (said++ < 40) hlog("own: frame %llu: the first 3D picture after loading, not shown", (unsigned long long)G.frames);
    return true;
}
static bool rd_present_copy(ID3D12Resource *bb) {
    const ParStop stop;
    if (g_reupload < 0) { char v[8]; g_reupload = env_get("GUARDIANS_REUPLOAD", v, sizeof v) && v[0] == '1'; if (g_reupload) hlog("own: GUARDIANS_REUPLOAD: large buffers uploaded every frame"); }
    std::lock_guard<std::mutex> lk(G.lock);
    if (!G.ready || !G.last_sc || !G.last_sc->g || !G.last_sc->g->r) return false;
    DList *l = gfx_list();
    if (!l) return false;
    if (nan_watch_on()) { nan_present(); l = gfx_list(); }
    dump_present(l, G.last_sc);
    l = gfx_list();
    gp_frame_end(l);
    bool pass = out_ready(bb);
    const bool hold = first_picture() && pass && OPASS.tex;   // (OPASS.tex holds the last picture shown)
    if (hold) {}
    else if (pass) out_pass(l, G.last_sc);
    else res_barrier(l, G.last_sc->g, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->BackbufferCopy(pass ? OPASS.tex : G.last_sc->g->r, G.frames);   // into the back buffer current when it is played
    fsl_frame_end(G.frames);                      // (GUARDIANS_LUMA: this frame's shaders kept for the flash report)
    untile_release_held();
    late_src_check();
    if (!g_ind_drops.empty()) {                   // (diagnostic) the dropped indirect draws' arguments now
        int64_t filled = 0;
        for (const IndDrop &x : g_ind_drops) {
            uint32_t w[5] = {};
            if (safe_copy((uint8_t *)w, x.p, x.n) && w[0] && w[1]) filled++;
        }
        g_ind_late_checked += (int64_t)g_ind_drops.size();
        g_ind_late_filled += filled;
        static int64_t logged;
        if (filled && logged++ < 20)
            hlog("own: indirect draws dropped this frame with arguments 0: %zu, of them %lld have arguments by the present (written after the draw was recorded)",
                 g_ind_drops.size(), (long long)filled);
        g_ind_drops.clear();
    }
    at_frame_end();
    fw_frame_end();
    gfx_submit();
    cp_wait(cp_flush());                          // (dw_present would wait for the copies next anyway)
    geo_looked();
    G.frames++;
    g_snap_frame.clear();
    {   // the last frame's draws (the host's input recordings tell menus, videos and play apart by them)
        static uint64_t draws_then;
        g_frame_draws = G.draws - draws_then;
        draws_then = G.draws;
    }
    tex_audit_tick();
    tex_watch_tick();
    flare_diag_tick();
    G.untile_bytes_frame = 0;
    gp_report();
    gp_frame_start();
    if (g_reupload > 0) { for (GxResource *r : g_uploaded_big) if (r->g) r->g->dirty = true; g_uploaded_big.clear(); }
    return true;
}

#include "gx_dump.inl"
#include "gx_nanwatch.inl"
