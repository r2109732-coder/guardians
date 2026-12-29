// gx.cpp - the Guardians engine's own D3D11.X device for Halo 5 (GUARDIANS_ENGINE=own), over D3D12.
//
// Stage 1 skeleton (2026-11-23): every Halo 5 interface exists as a vtable of stubs (gx_vt.h), every slot
// answers (unimplemented ones log their first call with the caller and return 0, or E_NOTIMPL for Create* / Check* /
// QueryInterface); creation methods return real objects that keep their descriptions; the DMA engine works on the CPU
// (zlib LZDecompressMemory, copies between title-memory buffers); fences complete at once; queries answer at once
// (occlusion: visible); DXGIXPresentArray presents a cleared frame on the game's window. The context records nothing
// yet. Goal of this stage: Halo 5 boots and runs its title on our objects; drawing comes next.
//
// Object layout (the console's, which the game may read): +0 vtable, +8 reference count, +0x10 device. Contexts carry
// their method table in the object at +0x3d0 (the game calls through it) and the resource-packet pointers at +0x40
// (write) / +0x48 (end) that its inline fast paths use (BeginResourceBatch points them at the game's buffer).
#define WIDL_EXPLICIT_AGGREGATE_RETURNS        // mingw: D3D12 methods that return structures, MSVC-style
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <math.h>
#include <mutex>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <set>
#include <algorithm>
#include <deque>
#include <condition_variable>
#include <tlhelp32.h>
#include <functional>
#include <zlib.h>
#include "gx_vt.h"
#include "engine.h"

// ---------------------------------------------------------------------------------------------------------------
// Vtables: one per interface type, in Halo 5's slot order. Every slot starts as a stub that reports itself.
static void *g_vt[VT_TYPES][VT_SLOTS];
static const char *g_vt_name[VT_TYPES][VT_SLOTS];  // our function in each slot (SET), for the log
static void *g_vt_def[VT_SLOTS];             // deferred contexts: the recorders (gx_defer.inl)
static uint8_t *g_stub_code;
static volatile int64_t g_unimpl_calls[VT_TYPES][VT_SLOTS];

static uint64_t unimpl(uint32_t id, uint64_t ra) {
    unsigned t = id >> 16, s = id & 0xffff;
    int64_t n = __atomic_add_fetch(&g_unimpl_calls[t][s], 1, __ATOMIC_RELAXED);
    if (n == 1 || n == 100 || n == 10000 || n == 1000000) {
        char site[96];
        where(ra, site, sizeof site);
        hlog("own: %s slot %u not implemented - call %lld, from %s", vt_iface[t], s, (long long)n, site);
    }
    // the device's unknown slots fail (one may be meant to make an object), and so does an unknown QueryInterface (slot
    // 0 everywhere); other unknown slots return 0
    if (t == VT_DEVICE || s == 0) return E_NOTIMPL;
    return 0;
}
// sub rsp, 0x28 / mov ecx, id / mov rdx, [rsp+0x28] (return address) / mov rax, unimpl / call rax / add rsp, 0x28 / ret
static void *make_stub(unsigned type, unsigned slot) {
    static const uint8_t t[31] = {0x48, 0x83, 0xec, 0x28, 0xb9, 0, 0, 0, 0, 0x48, 0x8b, 0x54, 0x24, 0x28, 0x48, 0xb8,
                                  0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xd0, 0x48, 0x83, 0xc4, 0x28, 0xc3};
    uint8_t *c = g_stub_code + 32 * (type * VT_SLOTS + slot);
    memcpy(c, t, sizeof t);
    uint32_t id = (type << 16) | slot;
    uint64_t f = (uint64_t)&unimpl;
    memcpy(c + 5, &id, 4);
    memcpy(c + 16, &f, 8);
    return c;
}
#define SET(type, slot, fn) (g_vt[type][slot] = (void *)(fn), g_vt_name[type][slot] = #fn)

// ---------------------------------------------------------------------------------------------------------------
// Objects
enum Cls : uint32_t {
    C_DEVICE = 1, C_CONTEXT, C_COMPUTE, C_DMA, C_RESOURCE, C_VIEW, C_SHADER, C_LAYOUT, C_LINKAGE, C_STATE, C_QUERY,
    C_CMDLIST, C_DXGIDEV, C_ADAPTER, C_OUTPUT, C_FACTORY, C_SWAPCHAIN,
};
struct GxDevice;
// The game reads some object fields directly (the XDK's layout): +0x20 and +0x30 of a resource hold the
// address of its memory - the game writes constants straight into buffers there (own2: a 48-byte buffer whose +0x20
// held our {dim, ByteWidth} became a write to 0x3000000000). Every object keeps +0x20..+0x40 as the XDK's: zero unless
// known; our own fields start at +0x40.
struct GxObj {
    void **vtbl;
    volatile int64_t refs;
    GxDevice *dev;
    uint32_t type;
    uint16_t cls, dying;                // dying: its last reference is gone, waiting to be freed (obj_die)
    uint64_t x20, x28, x30, x38;
};
static_assert(sizeof(GxObj) == 0x40, "object header");
// Batch records (SetFastResourcesFromBatch_Debug) hold the 32 bytes the game copies from an object at +0x20 (the XDK
// keeps the hardware descriptor there). Ours: +0x20 a tag (views, samplers) or the memory address (resources, which
// the game also writes through), +0x28 the object itself - so a record names its object.
static const uint64_t TAG_VIEW = 0x5745495658475547ull, TAG_STATE = 0x4554415453584755ull;
static void obj_init(GxObj *o, GxDevice *dev, unsigned type, Cls cls) {
    o->vtbl = g_vt[type];
    o->refs = 1;
    o->dev = dev;
    o->type = type;
    o->cls = cls;
    o->x28 = (uint64_t)o;
    if (cls == C_VIEW) { o->x20 = TAG_VIEW; o->x30 = TAG_VIEW; o->x38 = (uint64_t)o; }   // SRV batch records copy +0x30..+0x50
    if (cls == C_STATE) o->x20 = TAG_STATE;
}
static volatile int64_t g_live[32], g_made[32];

struct GxResource : GxObj {
    uint32_t dim;                       // D3D11_RESOURCE_DIMENSION: 1 buffer, 2 / 3 / 4 texture 1D / 2D / 3D
    D3D11_BUFFER_DESC bd;
    struct GpuRes *g;                   // its D3D12 side (gx_render.inl)
    uint64_t addr;                      // placement: title memory / ESRAM address (0 = our own memory)
    struct AliasLast *alias;            // alias_sync: who wrote its memory last (NULL: not looked up, or nobody)
    uint32_t alias_none, dsa_none;      // ... nobody as of that count of writers; alias_depth_srv: no, as of that count
    uint32_t htile_value;               // htile_srv: 0 not looked at yet, 1 not an HTILE, else the value it reads as
    uint32_t version;                   // Map / UpdateSubresource count (snapshot reuse within a command list)
    float min_lod;                      // SetResourceMinLOD: its views sample no finer mip (the game's texture streaming)
    D3D11_TEXTURE1D_DESC t1;
    D3D11_TEXTURE2D_DESC t2;
    D3D11_TEXTURE3D_DESC t3;
    uint64_t planes[4];                 // placement renderable: the plane addresses the game gave
    uint32_t tile, pitch;               // placement tile mode / pitch as given
    uint8_t *cpu;                       // our memory for non-placement resources (Map, UpdateSubresource, initial data)
    size_t cpu_size;
    char name[48];
    bool is_swapchain;
    struct PreMake *pre;                // its D3D12 resource, being made ahead on a thread (gx_render.inl pm_*)
    uint64_t made_ra;                   // (diagnostic) where the game made it
    uint8_t watch;                      // (diagnostic, GUARDIANS_WATCH_BUFFERS) 1 watched, 2 drawn
    double made_t;                      // (diagnostic) when it was made (watched ones)
    uint8_t prep;                       // batches of bundles have it made ready before they begin (gx_par.inl)
    bool own_shared;                    // draw-argument buffer: cpu is VirtualAlloc'd memory the GPU uses too (args_shared_on)
};
struct GxView : GxObj {
    GxResource *res;
    uint32_t kind;                      // 0 SRV, 1 UAV, 2 RTV, 3 DSV
    uint8_t desc[32];
    void *gpu;                          // its descriptor (gx_render.inl)
    float min_lod;                      // SetShaderResourceViewMinLOD
};
struct GxShader : GxObj {
    uint32_t stage;                     // device slot that made it (12 VS, 13 GS, 15 PS, 16 HS, 17 DS, 18 CS)
    uint8_t *code;
    size_t len;
    uint64_t hash;
    uint32_t cb_vec4[15];               // declared size of each constant buffer (16-byte units), 0 = not used
    uint32_t counter_uavs;              // UAV slots with imm_atomic_alloc / consume (the console's GDS counters)
    uint32_t srv_used;                  // highest shader-resource slot it declares + 1 (only those get descriptors per draw)
    uint64_t srv_mask[2];               // the shader-resource slots it declares
    uint32_t cb_mask, samp_mask;        // the constant buffers it declares (cb_vec4), the samplers
    uint32_t uav_used;                  // the UAV slots it declares (a mask): only those are bound, written and ordered
    uint8_t *orig;                      // the game's own bytecode, as given (the pipeline cache's recipes: gx_psocache.inl)
    uint32_t orig_len;
    uint64_t orig_hash;
    // a geometry shader made with stream output (CreateGeometryShaderWithStreamOutput): its layout as D3D12 takes it
    // (the entries' names kept in so_names), the buffers' strides, the rasterized stream; so_hash 0: none (gx_so.inl)
    std::vector<D3D12_SO_DECLARATION_ENTRY> so_decl;
    std::vector<std::string> so_names;
    UINT so_strides[4] = {};
    UINT so_nstrides = 0, so_rast = 0;
    uint64_t so_hash = 0;
};
struct GxLayout : GxObj {
    std::vector<D3D11_INPUT_ELEMENT_DESC> elems;
    std::vector<std::string> names;
    uint64_t hash;
    std::string made_sig;               // the input signature of the bytecode it was made with (for the log)
    bool summed;                        // rd_draw: the input slots its elements read, those per instance, their step rates
    uint32_t slots, inst, step[16];
};
struct GxState : GxObj {
    uint32_t slot;                      // device slot that made it (20 blend, 21 / 70 depth, 22 raster, 23 / 67 sampler)
    uint8_t desc[264];                  // the D3D11 description (blend: 264 bytes, the others less)
    uint32_t gcn[4];                    // samplers: the hardware words of the X form
    uint64_t hash;
    uint32_t samp_index;                // samplers: its D3D12 descriptor (CPU heap), 0 = none yet
};
struct GxQuery : GxObj {
    D3D11_QUERY_DESC desc;
    bool predicate;
    // occlusion queries on the GPU (gx_query.inl): the heap slot, whether it is counting in list oq_list, its last End's
    // submission; split: its last Begin / End did not count (answered "visible")
    int32_t oq_slot;
    bool oq_active, oq_issued, oq_split, oq_drew_not;   // (drew_not: the engine left a draw inside it out)
    uint32_t oq_list;
    uint64_t oq_fence;
    uint64_t made_from;                 // the game's CreateQuery / CreatePredicate call (GUARDIANS_QUERY_SITES)
    uint64_t home;                      // where the game keeps the pointer (its out argument)
};
static void oq_forget(GxQuery *q);                // gx_query.inl
static void qs_note(int what, GxQuery *q, uint64_t caller);   // gx_query.inl (GUARDIANS_QUERY_SITES)
struct GxCmdList : GxObj {
    uint32_t flags;
    void *stream;                       // the recorded calls (gx_defer.inl)
    uint64_t finished_frame;            // G.frames at FinishCommandList (diagnostics: bundles recorded once, run every frame)
    void *recorded_on;                  // the deferred context it was recorded on
    uint64_t runs;
};
struct GxContext : GxObj {              // immediate and deferred contexts
    uint8_t *packet_write, *packet_end; // +0x40 / +0x48: the game's inline packet pointers (empty: it calls out)
    uint8_t pad1[0x3d0 - 0x50];
    void *fast[273];                    // +0x3d0: the method table the game calls through
    bool deferred;
    uint32_t flags;
    uint8_t *batch_start, *batch_save_write, *batch_save_end;
    struct RState *rs;                  // bound state (gx_render.inl)
    void *stream;                       // deferred: the calls being recorded (gx_defer.inl)
};
static_assert(offsetof(GxContext, packet_write) == 0x40, "context packet pointers");
static_assert(offsetof(GxContext, fast) == 0x3d0, "context method table");
struct GxCompute : GxObj {};
struct GxDma : GxObj {
    volatile int64_t lz, lz_fail, copies;
};
struct GxSwapChain;
struct GxOutput : GxObj {
    DXGI_GAMMA_CONTROL gamma;
};
struct GxAdapter : GxObj {};
struct GxFactory : GxObj {};
struct GxDxgiDevice : GxObj {};
struct GxSwapChain : GxObj {
    DXGI_SWAP_CHAIN_DESC1 desc;
    GxResource *buffers[3];
    uint32_t count;
};

struct GxDevice : GxObj {
    GxContext *immediate;
    GxDxgiDevice *dxgi;
    GxAdapter *adapter;
    GxOutput *output;
    GxFactory *factory;
    GxSwapChain *swapchain;
    volatile int64_t fence_next;
    // D3D12
    ID3D12Device *d3d;
    ID3D12CommandQueue *queue;
    IDXGIFactory4 *dxgi_factory;
};
static GxDevice *g_dev;

// ---------------------------------------------------------------------------------------------------------------
// IIDs
static bool iid_eq(const GUID *a, const GUID &b) { return a && !memcmp(a, &b, sizeof b); }
static const GUID IID_Unknown_ = {0x00000000, 0x0000, 0x0000, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID IID_DXGIDevice_[] = {
    {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}},
    {0x77db970f, 0x6276, 0x48ba, {0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c}},
    {0x05008617, 0xfbfd, 0x4051, {0xa7, 0x90, 0x14, 0x48, 0x84, 0xb4, 0xf6, 0xa9}},
    {0x6007896c, 0x3244, 0x4afd, {0xbf, 0x18, 0xa6, 0xd3, 0xbe, 0xda, 0x50, 0x23}}};
static const GUID IID_D3DDevice_[] = {
    {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}},    // ID3D11Device
    {0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}}};   // ID3D11Device1
static const GUID IID_Context_[] = {
    {0xc0bfa96c, 0xe089, 0x44fb, {0x8e, 0xaf, 0x26, 0xf8, 0x79, 0x61, 0x90, 0xda}},    // ID3D11DeviceContext
    {0x48800095, 0x7134, 0x4be7, {0x91, 0x86, 0xb8, 0x6b, 0xec, 0xb2, 0x64, 0x77}}};   // the X context (asked by Halo 5)
static const GUID IID_Resource_ = {0xdc8e63f3, 0xd12b, 0x4952, {0xb4, 0x7b, 0x5e, 0x45, 0x02, 0x6a, 0x86, 0x2d}};
static const GUID IID_DeviceChild_ = {0x1841e5c8, 0x16b0, 0x489b, {0xbc, 0xc8, 0x44, 0xcf, 0xb0, 0xd5, 0xde, 0xae}};
static const GUID IID_Buffer_ = {0x48570b85, 0xd1ee, 0x4fcd, {0xa2, 0x50, 0xeb, 0x35, 0x07, 0x22, 0xb0, 0x37}};
static const GUID IID_Texture1D_ = {0xf8fb5c27, 0xc6b3, 0x4f75, {0xa4, 0xc8, 0x43, 0x9a, 0xf2, 0xef, 0x56, 0x4c}};
static const GUID IID_Texture2D_ = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID IID_Texture3D_ = {0x037e866e, 0xf56d, 0x4357, {0xa8, 0xaf, 0x9d, 0xab, 0xbe, 0x6e, 0x25, 0x0e}};
static const GUID IID_DXGIAdapter_[] = {
    {0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}},
    {0x29038f61, 0x3839, 0x4626, {0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05}}};
static const GUID IID_DXGIFactory_[] = {
    {0x7b7166ec, 0x21c7, 0x44ae, {0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69}},
    {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}},
    {0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}}};
static bool iid_any(const GUID *g, const GUID *list, int n) {
    for (int i = 0; i < n; i++) if (iid_eq(g, list[i])) return true;
    return false;
}
static void log_iid(const char *who, const GUID *g) {
    static std::mutex m;
    static std::vector<GUID> seen;
    if (!g || !readable(g, sizeof *g)) return;
    std::lock_guard<std::mutex> l(m);
    for (auto &x : seen) if (!memcmp(&x, g, sizeof x)) return;
    seen.push_back(*g);
    hlog("own: %s QueryInterface {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}: E_NOINTERFACE", who,
         (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4],
         g->Data4[5], g->Data4[6], g->Data4[7]);
}

// ---------------------------------------------------------------------------------------------------------------
// Common methods: AddRef / Release / GetDevice / SetName / private data
static ULONG STDMETHODCALLTYPE obj_addref(GxObj *o) { return (ULONG)__atomic_add_fetch(&o->refs, 1, __ATOMIC_ACQ_REL); }
static void obj_free(GxObj *o);
static void obj_die(GxObj *o);
struct GxResource;
static void at_freed(GxResource *r);   // gx_argtrace.inl
static void fw_freed(GxResource *r);   // gx_fillwatch.inl
static ULONG STDMETHODCALLTYPE obj_release(GxObj *o) {
    int64_t r = __atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
    if (r == 0) obj_die(o);
    return (ULONG)(r < 0 ? 0 : r);
}
static ULONG STDMETHODCALLTYPE obj_release_keep(GxObj *o) {   // device, contexts, DXGI objects: never freed
    int64_t r = __atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
    if (r < 1) __atomic_store_n(&o->refs, 1, __ATOMIC_RELAXED);
    return (ULONG)(r < 1 ? 1 : r);
}
static void STDMETHODCALLTYPE child_get_device(GxObj *o, void **out) {
    if (!out) return;
    obj_addref(o->dev);
    *out = o->dev;
}
static HRESULT STDMETHODCALLTYPE obj_get_private(GxObj *, const GUID *, UINT *size, void *) {
    if (size) *size = 0;
    return DXGI_ERROR_NOT_FOUND;
}
static HRESULT STDMETHODCALLTYPE obj_set_private(GxObj *, const GUID *, UINT, const void *) { return S_OK; }
static HRESULT STDMETHODCALLTYPE obj_set_private_iface(GxObj *, const GUID *, const IUnknown *) { return S_OK; }
static HRESULT STDMETHODCALLTYPE res_set_name(GxResource *r, const char *name) {
    if (name && readable(name, 1)) {
        size_t i = 0;
        while (i + 1 < sizeof r->name && readable(name + i, 1) && name[i]) { r->name[i] = name[i]; i++; }
        r->name[i] = 0;
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE child_set_name(GxObj *, const char *) { return S_OK; }

static void cmdstream_free(void *p);
static void res_gpu_free(struct GxResource *r);
static void addr_index_remove(struct GxResource *r);   // the title-address index (after res_publish)
static void pm_drop(struct GxResource *r);               // gx_render.inl: a resource made ahead and never used
static void view_gpu_free(struct GxView *v);
static uint32_t g_samp_epoch;
static void obj_free(GxObj *o) {
    if (o->cls < 32) __atomic_sub_fetch(&g_live[o->cls], 1, __ATOMIC_RELAXED);
    Cls cls = (Cls)o->cls;
    if (cls == C_STATE) __atomic_add_fetch(&g_samp_epoch, 1, __ATOMIC_RELAXED);
    if (cls == C_RESOURCE || cls == C_VIEW || cls == C_SHADER || cls == C_LAYOUT || cls == C_STATE || cls == C_QUERY) {
        o->vtbl = NULL; o->x28 = 0; o->x38 = 0;   // a pointer the game kept past this is not taken for an object
    }
    switch (cls) {
    case C_RESOURCE: {
        GxResource *r = (GxResource *)o;
        at_freed(r); fw_freed(r); addr_index_remove(r); pm_drop(r);
        res_gpu_free(r);                          // (a shared argument buffer's memory goes with its D3D12 side, once the GPU is past it)
        if (r->cpu) { if (r->own_shared) VirtualFree(r->cpu, 0, MEM_RELEASE); else _aligned_free(r->cpu); }
        delete r;
        break;
    }
    case C_VIEW: { GxView *v = (GxView *)o; view_gpu_free(v); if (v->res) obj_release(v->res); delete v; break; }
    case C_SHADER: { GxShader *s = (GxShader *)o; free(s->code); free(s->orig); delete s; break; }
    case C_LAYOUT: delete (GxLayout *)o; break;
    case C_STATE: delete (GxState *)o; break;
    case C_QUERY: oq_forget((GxQuery *)o); delete (GxQuery *)o; break;
    case C_CMDLIST: { GxCmdList *l = (GxCmdList *)o; if (l->stream) cmdstream_free(l->stream); delete l; break; }
    case C_LINKAGE: delete o; break;
    default: break;                     // devices, contexts, DXGI objects stay
    }
}
// A released object is freed 16 frames later (or after a second without frames), by a thread of its own. The calls a
// command list recorded name objects without holding them: a list that ran after the game had released one of its
// vertex buffers bound freed memory, and the unbinding freed it again (heap corruption "block not busy", in
// ctx_set_vbs under ctx_execute_command_list, 92-276 s into play) - or drew with whatever object had that memory by
// then. Lists that run again and again (bundles) hold their objects themselves (gx_defer.inl: hold_list).
// GUARDIANS_QUARANTINE=0: freed at once.
static volatile int32_t g_par_active = -1;         // (GUARDIANS_DRAW_AB) how many drawing threads are in use now; -1: all
static volatile bool g_par_batch;                  // bundles are with the drawing threads (or recorded, not yet in order: gx_par.inl)
struct Grave { GxObj *o; uint64_t frame; double t; };
static std::mutex g_grave_lock;
static std::vector<Grave> g_grave;
static volatile int64_t g_late_uses, g_graves, g_grave_kept;   // dead objects bound again; waiting now; kept because bound
static uint64_t frames_now();                     // gx_render.inl
static void alias_forget(GxResource *r);          // gx_render.inl: no new texture shares a dead one's memory
static DWORD WINAPI grave_thread(void *) {
    for (;;) {
        Sleep(10);
        std::vector<Grave> due;
        uint64_t f = frames_now();
        double t = now_s();
        {
            std::lock_guard<std::mutex> g(g_grave_lock);
            size_t keep = 0;
            for (size_t i = 0; i < g_grave.size(); i++) {
                if (f - g_grave[i].frame >= 16 || (t - g_grave[i].t >= 1.0 && !g_par_batch)) due.push_back(g_grave[i]);
                else g_grave[keep++] = g_grave[i];
            }
            g_grave.resize(keep);
            __atomic_store_n(&g_graves, (int64_t)keep, __ATOMIC_RELAXED);
        }
        for (Grave &x : due) {
            if (__atomic_load_n(&x.o->refs, __ATOMIC_ACQUIRE) > 0) {   // a list bound it late: looked at again later
                __atomic_add_fetch(&g_grave_kept, 1, __ATOMIC_RELAXED);
                x.frame = f; x.t = t;
                std::lock_guard<std::mutex> g(g_grave_lock);
                g_grave.push_back(x);
                continue;
            }
            obj_free(x.o);
        }
    }
    return 0;
}
static bool quarantine_on() {
    static int on = -1;
    if (on < 0) {
        static std::mutex m;
        std::lock_guard<std::mutex> g(m);
        if (on < 0) {
            char v[8];
            int want = !(env_get("GUARDIANS_QUARANTINE", v, sizeof v) && v[0] == '0');
            if (want) { HANDLE h = CreateThread(NULL, 0, grave_thread, NULL, 0, NULL); if (h) CloseHandle(h); else want = 0; }
            hlog("own: released objects are freed %s", want ? "16 frames later" : "at once");
            on = want;
        }
    }
    return on > 0;
}
static void obj_die(GxObj *o) {
    if (o->cls == C_CMDLIST || !quarantine_on()) { obj_free(o); return; }
    if (__atomic_exchange_n(&o->dying, (uint16_t)1, __ATOMIC_ACQ_REL)) return;   // (bound late and let go again: it still waits)
    if (o->cls == C_RESOURCE) { addr_index_remove((GxResource *)o); alias_forget((GxResource *)o); }
    std::lock_guard<std::mutex> g(g_grave_lock);
    g_grave.push_back({o, frames_now(), now_s()});
}
template <class T> static T *made(T *o) {
    if (o->cls < 32) { __atomic_add_fetch(&g_live[o->cls], 1, __ATOMIC_RELAXED); __atomic_add_fetch(&g_made[o->cls], 1, __ATOMIC_RELAXED); }
    return o;
}

// ---------------------------------------------------------------------------------------------------------------
// Formats: bytes per element (per 4x4 block for block-compressed formats)
static void fmt_info(UINT f, UINT *bpe, UINT *block) {
    *block = 1;
    if ((f >= 70 && f <= 72) || (f >= 79 && f <= 81)) { *bpe = 8; *block = 4; return; }            // BC1, BC4
    if ((f >= 73 && f <= 78) || (f >= 82 && f <= 84) || (f >= 94 && f <= 99)) { *bpe = 16; *block = 4; return; }   // BC2/3/5/6/7
    if (f >= 1 && f <= 4) { *bpe = 16; return; }
    if (f >= 5 && f <= 8) { *bpe = 12; return; }
    if (f >= 9 && f <= 22) { *bpe = 8; return; }
    if (f >= 23 && f <= 47) { *bpe = 4; return; }
    if (f >= 48 && f <= 59) { *bpe = 2; return; }
    if (f >= 60 && f <= 65) { *bpe = 1; return; }
    if (f >= 85 && f <= 93) { *bpe = (f == 85 || f == 86) ? 2 : 4; return; }
    if (f == 115) { *bpe = 2; return; }
    *bpe = 4;
}
// Subresource layout of our own memory (tightly packed, mip-major per array slice)
static size_t res_sub_layout(const GxResource *r, UINT sub, size_t *offset, UINT *row, UINT *depthpitch) {
    UINT fmt, w, h, d, mips, arr;
    if (r->dim == 1) { *offset = 0; *row = r->bd.ByteWidth; *depthpitch = r->bd.ByteWidth; return r->bd.ByteWidth; }
    if (r->dim == 2) { fmt = r->t1.Format; w = r->t1.Width; h = 1; d = 1; mips = r->t1.MipLevels; arr = r->t1.ArraySize; }
    else if (r->dim == 3) { fmt = r->t2.Format; w = r->t2.Width; h = r->t2.Height; d = 1; mips = r->t2.MipLevels; arr = r->t2.ArraySize; }
    else { fmt = r->t3.Format; w = r->t3.Width; h = r->t3.Height; d = r->t3.Depth; mips = r->t3.MipLevels; arr = 1; }
    if (!mips) { mips = 1; for (UINT m = w > h ? w : h; m > 1; m >>= 1) mips++; }
    UINT bpe, block;
    fmt_info(fmt, &bpe, &block);
    size_t off = 0, want = 0;
    UINT n = 0;
    for (UINT a = 0; a < arr; a++)
        for (UINT m = 0; m < mips; m++, n++) {
            UINT mw = w >> m ? w >> m : 1, mh = h >> m ? h >> m : 1, md = d >> m ? d >> m : 1;
            UINT rp = (mw + block - 1) / block * bpe, dp = rp * ((mh + block - 1) / block);
            size_t sz = (size_t)dp * md;
            if (n == sub) { *offset = off; *row = rp; *depthpitch = dp; want = sz; }
            off += sz;
        }
    if (sub == 0xffffffff) return off;   // total
    return want;
}
static uint8_t *res_cpu(GxResource *r) {
    if (r->addr) return (uint8_t *)r->addr;
    if (!r->cpu) {
        size_t o; UINT rp, dp;
        r->cpu_size = r->dim == 1 ? r->bd.ByteWidth : res_sub_layout(r, 0xffffffff, &o, &rp, &dp);
        r->cpu = (uint8_t *)_aligned_malloc(r->cpu_size ? (r->cpu_size + 255) & ~(size_t)255 : 256, 256);
        memset(r->cpu, 0, r->cpu_size ? r->cpu_size : 256);
    }
    return r->cpu;
}
// +0x20 / +0x30: where the resource's memory is (placement address, or ours, made now)
static void res_publish(GxResource *r) {
    uint64_t a = (uint64_t)res_cpu(r);
    r->x20 = a;
    r->x30 = a;
}
// Placement resources by their title-memory range, so writes the engine makes into title memory itself (the DMA
// engine's LZDecompressMemory: how the game streams texture data in) mark every resource over those bytes for upload
// again. Without it a texture placed before its data had streamed in kept what it uploaded first (zeros, or noise).
static std::mutex g_addr_lock;
static std::multimap<uint64_t, std::pair<GxResource *, uint64_t>> g_by_addr;   // start -> (resource, bytes)
static uint64_t g_by_addr_max;                                                   // the largest size (bounds the scan back)
static uint64_t res_bytes_of(GxResource *r);
static void addr_index_add(GxResource *r) {
    if (!r->addr) return;
    uint64_t n = res_bytes_of(r);
    if (!n) return;
    std::lock_guard<std::mutex> g(g_addr_lock);
    g_by_addr.emplace(r->addr, std::make_pair(r, n));
    if (n > g_by_addr_max) g_by_addr_max = n;
}
static void addr_index_remove(GxResource *r) {
    if (!r->addr) return;
    std::lock_guard<std::mutex> g(g_addr_lock);
    auto range = g_by_addr.equal_range(r->addr);
    for (auto it = range.first; it != range.second; ++it) if (it->second.first == r) { g_by_addr.erase(it); break; }
}
static void res_mark_dirty(GxResource *r);
static int g_watch_on = -1;                         // GUARDIANS_WATCH_BUFFERS (watch_made, below)
static uint64_t draw_site_now();                    // (diagnostic) where the game made the draw being done: game offset
static void watch_dma(uint64_t a, uint64_t n, const char *how);
// every placement resource overlapping [a, a + n): marked for upload again
static void addr_written(uint64_t a, uint64_t n) {
    if (!n) return;
    watch_dma(a, n, "a DMA write");
    std::lock_guard<std::mutex> g(g_addr_lock);
    uint64_t lo = a > g_by_addr_max ? a - g_by_addr_max : 0;
    int marked = 0;
    for (auto it = g_by_addr.lower_bound(lo); it != g_by_addr.end() && it->first < a + n; ++it)
        if (it->first + it->second.second > a) { res_mark_dirty(it->second.first); marked++; }
    static volatile int32_t lg;
    if (marked && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 12)
        hlog("own: %llu bytes written at %llx by the DMA engine: %d resource(s) there go up again", (unsigned long long)n,
             (unsigned long long)a, marked);
}
static void res_initial(GxResource *r, const D3D11_SUBRESOURCE_DATA *init) {
    if (!init || !readable(init, sizeof *init)) return;
    uint8_t *base = res_cpu(r);
    UINT subs = r->dim == 1 ? 1 : 0;
    if (r->dim == 2) subs = (r->t1.MipLevels ? r->t1.MipLevels : 1) * r->t1.ArraySize;
    if (r->dim == 3) subs = (r->t2.MipLevels ? r->t2.MipLevels : 1) * r->t2.ArraySize;
    if (r->dim == 4) subs = r->t3.MipLevels ? r->t3.MipLevels : 1;
    for (UINT s = 0; s < subs; s++) {
        size_t off; UINT rp, dp;
        size_t sz = res_sub_layout(r, s, &off, &rp, &dp);
        const D3D11_SUBRESOURCE_DATA &d = init[s];
        if (!d.pSysMem) continue;
        if (r->dim == 1) { memcpy(base, d.pSysMem, sz); continue; }
        UINT rows = rp ? (UINT)(dp / rp) : 0, slices = dp ? (UINT)(sz / dp) : 0;
        for (UINT z = 0; z < slices; z++)
            for (UINT y = 0; y < rows; y++)
                memcpy(base + off + (size_t)z * dp + (size_t)y * rp,
                       (const uint8_t *)d.pSysMem + (size_t)z * (d.SysMemSlicePitch ? d.SysMemSlicePitch : dp) +
                           (size_t)y * (d.SysMemPitch ? d.SysMemPitch : rp), rp);
    }
}

// The last binding events on the immediate context (vertex shader, input layout, command lists executed), printed
// when a draw's vertex shader reads inputs its layout does not have (diagnostics)
struct BindEv { uint64_t frame; uint32_t kind; uint32_t depth; const void *obj; uint64_t ra, extra; };
static BindEv g_bind_ring[64];
static uint32_t g_bind_n;
static void bind_note(uint32_t kind, const void *obj, uint64_t ra, uint64_t extra, uint32_t depth);
static void bind_dump();
static void pc_seen(GxShader *s);                 // (gx_psocache.inl: a shader the game has made)
static HRESULT STDMETHODCALLTYPE dev_create_gs_so(GxDevice *dev, const void *code, SIZE_T len, const void *decl, UINT ndecl, const UINT *strides, UINT nstrides,
                                                 UINT rast, void *, void **out);
// the pipeline cache (gx_psocache.inl) rebuilds the game's objects from its recipes with these
static HRESULT make_shader(GxDevice *d, uint32_t stage, const void *code, SIZE_T len, void **out);
static HRESULT make_state(GxDevice *d, uint32_t slot, const void *desc, size_t size, const uint32_t *gcn, void **out);
static HRESULT STDMETHODCALLTYPE dev_create_layout(GxDevice *d, const D3D11_INPUT_ELEMENT_DESC *e, UINT n, const void *code, SIZE_T code_len, void **out);
// GUARDIANS_SHADOW_RES: the live shadow maps' width here (gx_shadowres.inl), as a multiple of the game's 1024
static int shadow_scale() {
    static int s;
    if (!s) {
        char v[16] = {};
        const int px = env_get("GUARDIANS_SHADOW_RES", v, sizeof v) ? atoi(v) : 4096;
        const int k = px >= 4096 ? 4 : px >= 2048 ? 2 : 1;
        hlog("own: live shadow maps: %d x %d (the game's: 1024 x 1024)", 1024 * k, 1024 * k);
        s = k;
    }
    return s;
}
#include "gx_render.inl"

// ---------------------------------------------------------------------------------------------------------------
// ID3D11DeviceX
static HRESULT STDMETHODCALLTYPE dev_query_interface(GxDevice *d, const GUID *riid, void **out) {
    if (!out) return E_POINTER;
    if (iid_eq(riid, IID_Unknown_) || iid_any(riid, IID_D3DDevice_, 2)) { obj_addref(d); *out = d; return S_OK; }
    if (iid_any(riid, IID_DXGIDevice_, 4)) { obj_addref(d->dxgi); *out = d->dxgi; return S_OK; }
    log_iid("ID3D11DeviceX", riid);
    *out = NULL;
    return E_NOINTERFACE;
}
static GxResource *new_resource(GxDevice *d, uint32_t dim) {
    GxResource *r = new GxResource();
    obj_init(r, d, VT_RESOURCE, C_RESOURCE);
    r->dim = dim;
    return made(r);
}
// GUARDIANS_WATCH_BUFFERS=<bytes>,<bytes>,... (diagnostic, 2026-11-27): buffers of those sizes are logged when the game
// makes them (where, from where, and the first bytes' hash) and when a draw first uses one as a vertex or index buffer
// - tells a mesh the game streamed late (made just before its first draw) from one it had and did not draw.
static std::vector<uint32_t> g_watch_sizes;
// the watched buffers' memory, compared every 2 ms: when the game (or the DMA engine) writes the mesh's bytes
struct WatchMem { uint64_t addr; uint32_t n; std::vector<uint8_t> last; int changes; };
static std::vector<WatchMem> g_watch_mem;
static std::mutex g_watch_lock;
static DWORD WINAPI watch_mem_thread(void *) {
    for (;;) {
        Sleep(2);
        std::lock_guard<std::mutex> g(g_watch_lock);
        for (WatchMem &w : g_watch_mem) {
            if (!readable((void *)w.addr, w.n)) continue;
            const uint8_t *p = (const uint8_t *)w.addr;
            if (w.last.size() == w.n && !memcmp(w.last.data(), p, w.n)) continue;
            size_t first = 0, last = 0, diff = 0;
            if (w.last.size() == w.n) {
                bool any = false;
                for (size_t i = 0; i < w.n; i++) if (w.last[i] != p[i]) { if (!any) first = i; any = true; last = i; diff++; }
            }
            if (w.changes++ < 40)
                hlog("own: watch: memory of the buffer at %llx (%u B) %s: bytes %zu..%zu (%zu differ)", (unsigned long long)w.addr, w.n,
                     w.last.empty() ? "first read" : "changed", first, last, diff);
            w.last.assign(p, p + w.n);
        }
    }
    return 0;
}
static void watch_mem_add(uint64_t addr, uint32_t n) {
    if (!addr || !n) return;
    std::lock_guard<std::mutex> g(g_watch_lock);
    for (WatchMem &w : g_watch_mem) if (w.addr == addr && w.n == n) return;
    g_watch_mem.push_back({addr, n, {}, 0});
    static bool started;
    if (!started) { started = true; HANDLE t = CreateThread(NULL, 0, watch_mem_thread, NULL, 0, NULL); if (t) CloseHandle(t); }
}
static void watch_dma(uint64_t a, uint64_t n, const char *how) {
    if (g_watch_on <= 0) return;
    std::lock_guard<std::mutex> g(g_watch_lock);
    for (WatchMem &w : g_watch_mem)
        if (a < w.addr + w.n && a + n > w.addr)
            hlog("own: watch: %s of %llu B at %llx writes over the watched buffer at %llx", how, (unsigned long long)n, (unsigned long long)a,
                 (unsigned long long)w.addr);
}
static void watch_made(GxResource *r, const char *how, uint64_t ra) {
    if (g_watch_on < 0) {
        char v[256] = {};
        g_watch_on = 0;
        if (env_get("GUARDIANS_WATCH_BUFFERS", v, sizeof v) && !strcmp(v, "all")) g_watch_on = 2;   // every buffer: first draws per frame
        else if (env_get("GUARDIANS_WATCH_BUFFERS", v, sizeof v))
            for (char *t = strtok(v, ","); t; t = strtok(NULL, ",")) { g_watch_sizes.push_back((uint32_t)strtoul(t, NULL, 0)); g_watch_on = 1; }
        if (g_watch_on) hlog("own: watching %zu buffer size(s)", g_watch_sizes.size());
    }
    if (!g_watch_on || r->dim != 1) return;
    if (g_watch_on == 2) { if (r->bd.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) { r->watch = 3; r->made_t = now_s(); } return; }
    bool hit = false;
    for (uint32_t n : g_watch_sizes) if (n == r->bd.ByteWidth) hit = true;
    if (!hit) return;
    r->watch = 1;
    r->made_t = now_s();
    watch_mem_add(r->addr, r->bd.ByteWidth);
    uint64_t h = 0;
    if (r->addr && readable((void *)r->addr, 64)) { const uint64_t *q = (const uint64_t *)r->addr; for (int i = 0; i < 8; i++) h = h * 1099511628211ull ^ q[i]; }
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 400)
        hlog("own: watch: buffer %p made (%s): %u B at %llx, bind 0x%x, usage %u, first bytes %016llx, from game+0x%llx", (void *)r, how, r->bd.ByteWidth,
             (unsigned long long)r->addr, r->bd.BindFlags, (unsigned)r->bd.Usage, (unsigned long long)h, (unsigned long long)(ra >= 0x140000000ull && ra < 0x146639000ull ? ra - 0x140000000ull : ra));
}
// Draw-argument buffers (2026-11-30). The game keeps its indirect draws' arguments in a few 64 KiB buffers (made at
// game+0x5a8eec, a linear allocator over a global buffer at game+0x51b8740): the CPU copies each object's arguments in
// through the buffer's +0x30 address (instance count 0 or 1, game+0x5a8e19), and a compute pass (CS b7acbd0cde66b897,
// game+0x8d8041) sets the instance counts - only when an object's record changes, not every frame. On the console both
// write the same memory. Here they were two copies: draws before the first pass read the CPU's 0 and were dropped, a
// buffer the pass never reached lost its draws for good (one lost ~100 a frame for 45 s), and once the GPU had written a
// buffer, the CPU's later copies went up as whole 4 KiB pages over the instance counts the GPU had set. Now such a
// buffer's memory is VirtualAlloc'd and the D3D12 buffer is placed over it (OpenExistingHeapFromAddress, like the
// title's own buffers): one copy, and indirect draws read their arguments on the GPU when they run, as the console
// does. GUARDIANS_ARGS_SHARED=0: the old way.
static bool args_shared_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_ARGS_SHARED", v, sizeof v) && v[0] == '0' ? 0 : 1; }
    return on > 0;
}
static HRESULT STDMETHODCALLTYPE dev_create_buffer(GxDevice *d, const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, void **out) {
    if (!desc) return E_INVALIDARG;
    GxResource *r = new_resource(d, 1);
    r->bd = *desc;
    r->made_ra = (uint64_t)__builtin_return_address(0);
    if ((desc->MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS) && (desc->BindFlags & D3D11_BIND_UNORDERED_ACCESS) && !desc->CPUAccessFlags &&
        desc->ByteWidth && args_shared_on()) {
        size_t bytes = ((size_t)desc->ByteWidth + 0xffff) & ~(size_t)0xffff;   // whole 64 KiB: the heap is the allocation
        if (void *p = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {   // (zeroed)
            r->cpu = (uint8_t *)p;
            r->cpu_size = desc->ByteWidth;
            r->own_shared = true;
        }
    }
    watch_made(r, "own memory", r->made_ra);
    res_initial(r, init);
    res_publish(r);
    at_made(r);
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_tex1d(GxDevice *d, const D3D11_TEXTURE1D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, void **out) {
    if (!desc) return E_INVALIDARG;
    GxResource *r = new_resource(d, 2);
    r->t1 = *desc;
    res_initial(r, init);
    res_publish(r);
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_tex2d(GxDevice *d, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, void **out) {
    if (!desc) return E_INVALIDARG;
    GxResource *r = new_resource(d, 3);
    r->t2 = *desc;
    res_initial(r, init);
    res_publish(r);
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_tex3d(GxDevice *d, const D3D11_TEXTURE3D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, void **out) {
    if (!desc) return E_INVALIDARG;
    GxResource *r = new_resource(d, 4);
    r->t3 = *desc;
    res_initial(r, init);
    res_publish(r);
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
// A GPU-only output buffer (UAV, no vertex / index / constant use, no CPU access) placed over title memory for the first
// time starts at zero: the title counts on each being a new (zeroed) GPU buffer. The luminance
// histograms (114020000) are only partly written each frame; with the memory's old bytes left in their top bins the
// exposure reduction read garbage counts (inf / NaN), and the picture came out ~1.4 stops too dark.
static std::unordered_set<uint64_t> g_zeroed;
// diagnostics: placement resources over the luminance histograms (something writes 1.0f into their top bins)
static uint64_t res_bytes_of(GxResource *r) {       // the bytes a placement resource covers in title memory
    size_t o; UINT rp, dp;
    return r->dim == 1 ? r->bd.ByteWidth : res_sub_layout(r, 0xffffffff, &o, &rp, &dp);
}
static void watch_overlap(GxResource *r, const char *what) {
    if (!r->addr) return;
    size_t o; UINT rp, dp;
    uint64_t n = r->dim == 1 ? r->bd.ByteWidth : res_sub_layout(r, 0xffffffff, &o, &rp, &dp);
    uint64_t lo = 0x114020000ull, hi = 0x114030000ull + 1248;
    if (r->addr < hi && r->addr + n > lo) {
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 40)
            hlog("own: %s %p at %llx (%llu B, dim %u, fmt %u, bind 0x%x) overlaps the histograms", what, (void *)r, (unsigned long long)r->addr,
                 (unsigned long long)n, r->dim, res_format(r), r->dim == 1 ? r->bd.BindFlags : r->dim == 3 ? r->t2.BindFlags : 0u);
    }
}
static HRESULT STDMETHODCALLTYPE dev_create_placement_buffer(GxDevice *d, const D3D11_BUFFER_DESC *desc, void *addr, void **out) {
    if (!desc) return E_INVALIDARG;
    GxResource *r = new_resource(d, 1);
    r->bd = *desc;
    r->addr = (uint64_t)addr;
    watch_made(r, "placement", (uint64_t)__builtin_return_address(0));
    res_publish(r);
    watch_overlap(r, "placement buffer");
    addr_index_add(r);
    if (addr && (desc->BindFlags & D3D11_BIND_UNORDERED_ACCESS) &&
        !(desc->BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER)) &&
        !desc->CPUAccessFlags && desc->Usage == D3D11_USAGE_DEFAULT && desc->ByteWidth && readable(addr, desc->ByteWidth)) {
        static std::mutex lk;
        std::lock_guard<std::mutex> g(lk);
        if (g_zeroed.insert((uint64_t)addr).second) {
            memset(addr, 0, desc->ByteWidth);
            static volatile int32_t lg;
            if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 12)
                hlog("own: GPU-only buffer at %p (%u B, bind 0x%x) zeroed at its first placement", addr, desc->ByteWidth, desc->BindFlags);
        }
    }
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
static void pm_queue(GxResource *r);               // gx_render.inl: its D3D12 resource made ahead
static void dump_size_seen(uint32_t w, uint32_t h);   // (gx_dump.inl: GUARDIANS_DUMP_AFTER_SIZE)
static void tex_log(const char *what, const GxView *v, uint64_t sh);   // (gx_render.inl: GUARDIANS_LOG_TEX)
static HRESULT STDMETHODCALLTYPE dev_create_placement_tex2d(GxDevice *d, const D3D11_TEXTURE2D_DESC *desc, UINT tile, UINT pitch, void *addr, void **out) {
    if (!desc) return E_INVALIDARG;
    GxResource *r = new_resource(d, 3);
    r->t2 = *desc;
    r->tile = tile; r->pitch = pitch; r->addr = (uint64_t)addr;
    if (watch_addr(r)) {   // GUARDIANS_WATCH_ADDR: the game code that made it (return addresses in the game image on this stack)
        char chain[600] = "";
        int m = 0, found = 0;
        const uint64_t *sp = (const uint64_t *)__builtin_frame_address(0);
        for (int i = 0; i < 4096 && found < 16; i++) {
            if (!readable(sp + i, 8)) break;
            uint64_t v = sp[i];
            if (v >= 0x140000000ull && v < 0x146639000ull) { m += snprintf(chain + m, sizeof chain - m, " game+%llx", (unsigned long long)(v - 0x140000000ull)); found++; }
        }
        hlog("own: watch addr %llx: placement texture %p made (%ux%u, format %u, bind 0x%x, tile %u) from game+%llx; stack:%s", (unsigned long long)r->addr, (void *)r,
             desc->Width, desc->Height, (unsigned)desc->Format, desc->BindFlags, tile, (unsigned long long)((uint64_t)__builtin_return_address(0) - 0x140000000ull), chain);
    }
    res_publish(r);
    pm_queue(r);
    watch_overlap(r, "placement texture");
    addr_index_add(r);
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_placement_tex3d(GxDevice *d, const D3D11_TEXTURE3D_DESC *desc, UINT tile, UINT pitch, void *addr, void **out) {
    if (!desc) return E_INVALIDARG;
    GxResource *r = new_resource(d, 4);
    r->t3 = *desc;
    r->tile = tile; r->pitch = pitch; r->addr = (uint64_t)addr;
    res_publish(r);
    pm_queue(r);
    watch_overlap(r, "placement texture");
    addr_index_add(r);
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
// (desc, tile mode, pitch, plane addresses: color or depth, then the metadata / stencil planes, out)
// The HTILE of a depth target the title places (its plane 1, just below the depth data): the console's depth hardware keeps
// there, per 8x8 tile, whether the tile is cleared, compressed or expanded (ZMask, bits 0-3), and the game reads it -
// its depth downsample (HemiSSAO's AoPrepareDepthBuffers1CS_Scorpio, CS 5d665da8, the One X path) takes ZMask 0 as "cleared:
// use the clear depth" and reads the depth itself only for 15, "expanded". The game writes it as "cleared" (0x3f0) with each
// depth clear, and on the console the depth hardware then marks each tile it draws into; nothing does that here, so every
// tile read as cleared forever: the half-resolution depth and its smaller levels were 0 everywhere - the water took itself
// for bottomless and drew its deep color (the black ice in mission 1), and whatever else reads them got no depth. Our
// depth buffers are never compressed (cleared tiles hold the clear depth), so every tile is "expanded": the HTILE ranges
// are noted here, and shaders that read one get a buffer that says so (htile_srv; the values AMD's own drivers use for an
// uncompressed HTILE: Z only 0xfffc000f, with stencil 0xfffff3ff). GUARDIANS_HTILE=0: the game's HTILE as it is (test).
static void dump_size_seen(uint32_t w, uint32_t h);   // (gx_dump.inl: GUARDIANS_DUMP_AFTER_SIZE)
static void htile_expand(GxResource *r) {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = !(env_get("GUARDIANS_HTILE", v, sizeof v) && v[0] == '0'); if (!on) hlog("own: GUARDIANS_HTILE=0: depth targets' HTILE left as it is"); }
    const D3D11_TEXTURE2D_DESC &t = r->t2;
    if (!on || !(t.BindFlags & D3D11_BIND_DEPTH_STENCIL) || !r->planes[1] || !r->planes[0]) return;
    UINT f = (UINT)t.Format;
    bool stencil = f == 19 || f == 20 || f == 44 || f == 45;
    if (!stencil && f != 39 && f != 40 && f != 53 && f != 55) return;
    uint64_t need = (uint64_t)((t.Width + 7) / 8) * ((t.Height + 7) / 8) * 4ull;
    uint64_t gap = r->planes[0] > r->planes[1] ? r->planes[0] - r->planes[1] : 0;
    // the HTILE runs up to the depth data when that comes right after it; else its own size, padded to whole 64 KiB
    uint64_t n = gap >= need && gap <= ((need + 65535) & ~65535ull) * 2 ? gap : (need + 65535) & ~65535ull;
    if (gap && n > gap) n = gap;                 // never into the depth data
    uint32_t v = stencil ? 0xfffff3ffu : 0xfffc000fu;
    htile_note(r->planes[1], n, v);
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
        hlog("own: HTILE of depth target %p (%ux%u, format %u) at %llx, %llu B: shaders read it as every tile expanded (%08x)", (void *)r, t.Width, t.Height, f,
             (unsigned long long)r->planes[1], (unsigned long long)n, v);
}
static HRESULT STDMETHODCALLTYPE dev_create_placement_renderable(GxDevice *d, const D3D11_TEXTURE2D_DESC *desc, UINT tile, UINT pitch, const uint64_t *planes, void **out) {
    if (!desc || !planes) return E_INVALIDARG;
    GxResource *r = new_resource(d, 3);
    r->t2 = *desc;
    r->tile = tile; r->pitch = pitch;
    if (readable(planes, 24)) { r->planes[0] = planes[0]; r->planes[1] = planes[1]; r->planes[2] = planes[2]; }
    r->addr = r->planes[0];
    if (watch_addr(r)) {   // GUARDIANS_WATCH_ADDR: the game code that made it (return addresses in the game image on this stack)
        char chain[600] = "";
        int m = 0, found = 0;
        const uint64_t *sp = (const uint64_t *)__builtin_frame_address(0);
        for (int i = 0; i < 4096 && found < 16; i++) {
            if (!readable(sp + i, 8)) break;
            uint64_t v = sp[i];
            if (v >= 0x140000000ull && v < 0x146639000ull) { m += snprintf(chain + m, sizeof chain - m, " game+%llx", (unsigned long long)(v - 0x140000000ull)); found++; }
        }
        hlog("own: watch addr %llx: renderable %p made (%ux%u, format %u, bind 0x%x, misc 0x%x, tile %u, planes %llx %llx %llx) from game+%llx; stack:%s", (unsigned long long)r->addr,
             (void *)r, desc->Width, desc->Height, (unsigned)desc->Format, desc->BindFlags, desc->MiscFlags, tile, (unsigned long long)r->planes[0], (unsigned long long)r->planes[1],
             (unsigned long long)r->planes[2], (unsigned long long)((uint64_t)__builtin_return_address(0) - 0x140000000ull), chain);
    }
    htile_expand(r);
    res_publish(r);
    pm_queue(r);
    watch_overlap(r, "placement renderable");
    addr_index_add(r);
    for (int k = 1; k < 3; k++) if (r->planes[k] >= 0x114020000ull && r->planes[k] < 0x114030500ull) hlog("own: renderable %p plane %d at %llx overlaps the histograms", (void *)r, k, (unsigned long long)r->planes[k]);
    if (out) *out = r; else obj_release(r);
    return S_OK;
}
// The description D3D11 gives a view made without one (GetDesc returns it whole): the resource's format and
// dimension, every mip, every slice. The title reads it back: its colour-grading LUT's view was made without a
// description, GetDesc said dimension 0, so the LUT's size read as 0 and the tone mapper's LUT scale (n - 1) / n
// came out -inf (game+0x5dd1f9; the picture was black).
static void default_view_desc(const GxResource *res, uint32_t kind, UINT *w) {
    UINT mips = 1;
    if (res->dim == 2) mips = res->t1.MipLevels;
    else if (res->dim == 3) mips = res->t2.MipLevels;
    else if (res->dim == 4) mips = res->t3.MipLevels;
    if (!mips) mips = 1;
    w[0] = res->dim == 2 ? (UINT)res->t1.Format : res->dim == 3 ? (UINT)res->t2.Format : res->dim == 4 ? (UINT)res->t3.Format : 0u;
    bool srv = kind == 0, dsv = kind == 3;
    if (res->dim == 1) {                          // buffers: structured ones by element, others by 32-bit word
        UINT stride = res->bd.StructureByteStride ? res->bd.StructureByteStride : 4;
        w[1] = dsv ? 0 : 1;
        w[2] = 0;
        w[3] = res->bd.ByteWidth / stride;
    } else if (res->dim == 2) {
        bool arr = res->t1.ArraySize > 1;
        w[1] = dsv ? (arr ? 2 : 1) : (arr ? 3 : 2);
        if (srv) { w[2] = 0; w[3] = mips; w[4] = 0; w[5] = res->t1.ArraySize; }
        else if (dsv) { w[2] = 0; w[3] = 0; w[4] = 0; w[5] = res->t1.ArraySize; }
        else { w[2] = 0; w[3] = 0; w[4] = res->t1.ArraySize; }
    } else if (res->dim == 3) {
        const D3D11_TEXTURE2D_DESC &t = res->t2;
        bool ms = t.SampleDesc.Count > 1, arr = t.ArraySize > 1, cube = srv && (t.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) && t.ArraySize % 6 == 0;
        if (srv) {
            if (cube) { w[1] = t.ArraySize == 6 ? 9 : 10; w[2] = 0; w[3] = mips; w[4] = 0; w[5] = t.ArraySize / 6; }
            else if (ms) { w[1] = arr ? 7 : 6; w[2] = 0; w[3] = t.ArraySize; }
            else { w[1] = arr ? 5 : 4; w[2] = 0; w[3] = mips; w[4] = 0; w[5] = t.ArraySize; }
        } else if (dsv) {                         // D3D11_DSV_DIMENSION: 3 2D, 4 2D array, 5 2DMS, 6 2DMS array; Flags 0
            w[1] = ms ? (arr ? 6 : 5) : (arr ? 4 : 3); w[2] = 0; w[3] = 0; w[4] = 0; w[5] = t.ArraySize;
            if (ms && !arr) w[3] = 0;
        } else {                                  // RTV / UAV: 4 2D, 5 2D array (RTV 6 / 7 MS)
            w[1] = ms && kind == 2 ? (arr ? 7 : 6) : (arr ? 5 : 4); w[2] = 0; w[3] = 0; w[4] = t.ArraySize;
        }
    } else if (res->dim == 4) {
        w[1] = 8;
        if (srv) { w[2] = 0; w[3] = mips; }
        else { w[2] = 0; w[3] = 0; w[4] = res->t3.Depth; }    // MipSlice, FirstWSlice, WSize
    }
}
static HRESULT make_view(GxDevice *d, GxResource *res, const void *desc, size_t dsize, uint32_t kind, void **out) {
    if (!res) return E_INVALIDARG;
    GxView *v = new GxView();
    obj_init(v, d, VT_VIEW, C_VIEW);
    v->res = res;
    obj_addref(res);
    v->kind = kind;
    if (desc && readable(desc, dsize)) memcpy(v->desc, desc, dsize);
    else default_view_desc(res, kind, (UINT *)v->desc);
    if (res->dim == 3 && (res->t2.Format == 53 || res->t2.Format == 55 || res->t2.Format == 56)) {    // 16-bit depth family
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 24) {
            const UINT *w = (const UINT *)v->desc;
            hlog("own: view kind %u on 16-bit depth texture %p at %llx (%ux%u x%u, bind %x, tile %u): desc %u %u %u %u %u %u", kind, (void *)res,
                 (unsigned long long)res->addr, res->t2.Width, res->t2.Height, res->t2.ArraySize, res->t2.BindFlags, res->tile, w[0], w[1], w[2], w[3], w[4], w[5]);
        }
    }
    made(v);
    if (out) *out = v; else obj_release(v);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_srv(GxDevice *d, GxResource *res, const void *desc, void **out) { return make_view(d, res, desc, 24, 0, out); }
static HRESULT STDMETHODCALLTYPE dev_create_uav(GxDevice *d, GxResource *res, const void *desc, void **out) { return make_view(d, res, desc, 20, 1, out); }
static HRESULT STDMETHODCALLTYPE dev_create_rtv(GxDevice *d, GxResource *res, const void *desc, void **out) { return make_view(d, res, desc, 20, 2, out); }
static HRESULT STDMETHODCALLTYPE dev_create_dsv(GxDevice *d, GxResource *res, const void *desc, void **out) { return make_view(d, res, desc, 24, 3, out); }
static HRESULT STDMETHODCALLTYPE dev_create_layout(GxDevice *d, const D3D11_INPUT_ELEMENT_DESC *e, UINT n, const void *code, SIZE_T code_len, void **out) {
    GxLayout *l = new GxLayout();
    obj_init(l, d, VT_DEVICECHILD, C_LAYOUT);
    for (UINT i = 0; e && i < n; i++) {
        l->elems.push_back(e[i]);
        l->names.push_back(e[i].SemanticName ? e[i].SemanticName : "");
    }
    for (UINT i = 0; i < l->elems.size(); i++) l->elems[i].SemanticName = l->names[i].c_str();
    if (code && code_len >= 32 && readable(code, code_len)) {   // the signature it was made with (the vertex shader it was built for)
        const uint8_t *sd; uint32_t ss;
        std::vector<SigElem> sig;
        int k = 0;
        if (dxbc_find((const uint8_t *)code, code_len, "ISGN", &sd, &ss) >= 0) k = 0;
        else if (dxbc_find((const uint8_t *)code, code_len, "ISG1", &sd, &ss) >= 0) k = 2;
        else ss = 0;
        if (ss && sig_parse(sd, ss, k, sig))
            for (const SigElem &se : sig) { char b[64]; snprintf(b, sizeof b, "%s%s%u r%u", l->made_sig.empty() ? "" : " ", se.name, se.index, se.reg); l->made_sig += b; }
    }
    l->hash = 1469598103934665603ull;
    for (UINT i = 0; i < l->elems.size(); i++) {
        l->hash = fnv(l->hash, l->names[i].c_str(), l->names[i].size());
        l->hash = fnv(l->hash, &l->elems[i].SemanticIndex, sizeof(D3D11_INPUT_ELEMENT_DESC) - offsetof(D3D11_INPUT_ELEMENT_DESC, SemanticIndex));
    }
    made(l);
    if (out) *out = l; else obj_release(l);
    return S_OK;
}
// the constant buffers a shader declares (dcl_constantbuffer, opcode 0x59: operand {type, cb index, size in vec4})
static void shader_cb_sizes(GxShader *s) {
    const uint8_t *c = s->code;
    if (s->len < 32 || memcmp(c, "DXBC", 4)) return;
    uint32_t n = *(const uint32_t *)(c + 28);
    for (uint32_t i = 0; i < n && 32 + 4 * i + 4 <= s->len; i++) {
        uint32_t off = *(const uint32_t *)(c + 32 + 4 * i);
        if (off + 8 > s->len) continue;
        uint32_t fourcc = *(const uint32_t *)(c + off), size = *(const uint32_t *)(c + off + 4);
        if (fourcc != 0x58454853u && fourcc != 0x52444853u) continue;          // SHEX / SHDR
        const uint32_t *t = (const uint32_t *)(c + off + 8);
        uint32_t ntok = size / 4, total = ntok > 1 ? t[1] : 0;
        if (total > ntok) total = ntok;
        for (uint32_t p = 2; p < total;) {
            uint32_t op = t[p] & 0x7ff, len = (t[p] >> 24) & 0x7f;
            if (op == 0x35) len = t[p + 1];                                     // customdata
            if (!len) break;
            if (op == 0x59 && len >= 4 && p + 3 < total) {
                uint32_t slot = t[p + 2], vec4 = t[p + 3];
                if (slot < 15) { s->cb_vec4[slot] = vec4 ? vec4 : 4096; s->cb_mask |= 1u << slot; }
            }
            if (op == 0x5a && len >= 3 && p + 2 < total && t[p + 2] < 16) s->samp_mask |= 1u << t[p + 2];   // dcl_sampler
            // dcl_resource / dcl_resource_raw / dcl_resource_structured: operand {type t, 1D index} then the slot
            if ((op == 0x58 || op == 0xa1 || op == 0xa2) && len >= 3 && p + 2 < total) {
                uint32_t slot = t[p + 2];
                if (slot < 128 && slot + 1 > s->srv_used) s->srv_used = slot + 1;
                if (slot < 128) s->srv_mask[slot >> 6] |= 1ull << (slot & 63);
            }
            // dcl_uav_typed / dcl_uav_raw / dcl_uav_structured: operand {type u, 1D index} then the slot
            if ((op == 0x9c || op == 0x9d || op == 0x9e) && len >= 3 && p + 2 < total) {
                uint32_t slot = t[p + 2];
                if (slot < 32) s->uav_used |= 1u << slot;
            }
            if ((op == 0xb2 || op == 0xb3) && len >= 4 && p + len <= total) {   // imm_atomic_alloc / consume rD, uN
                uint32_t tok = t[p + len - 2], slot = t[p + len - 1];
                if (((tok >> 12) & 0xff) == 30 && slot < 32) s->counter_uavs |= 1u << slot;
                else {
                    static volatile int32_t n;
                    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 4)
                        hlog("own: shader %016llx: a UAV counter instruction not read (operand %08x %08x)", (unsigned long long)s->hash, tok, slot);
                }
            }
            p += len;
        }
    }
}
// ---- groupshared barriers the console did not need. The Xbox One runs a 64-thread group as one wave in lockstep, so
// Halo's compute shaders skip GroupMemoryBarrierWithGroupSync where only lanes of that wave hand data over (the tail of
// a reduction tree). On 32-wide warps the other warp reads the slot before it is written: the luminance histogram pass
// copied two groupshared slots no thread had written yet (another shader's leftovers: 1.0f as a count) and the
// exposure came out inf / NaN. Here: a sync is put in front of every groupshared read at the shader's top level that
// follows a groupshared write with no sync between (syncs must not be in flow control; deeper reads are counted).
static int tgsm_operands(const uint32_t *t, uint32_t p, uint32_t end, bool *uses_g) {
    // walks one instruction's operands from token p; sets *uses_g when one is groupshared memory (type 31)
    std::function<int(uint32_t &)> operand = [&](uint32_t &q) -> int {
        if (q >= end) return -1;
        uint32_t tok = t[q++];
        uint32_t nc = tok & 3, type = (tok >> 12) & 0xff, dim = (tok >> 20) & 3;
        if (tok >> 31) { while (q < end && (t[q] >> 31)) q++; q++; }     // extended operand tokens
        if (type == 31) *uses_g = true;
        if (type == 4 || type == 5) { q += nc == 2 ? (type == 5 ? 8 : 4) : (type == 5 ? 2 : 1); return 0; }   // immediates
        for (uint32_t d = 0; d < dim; d++) {
            uint32_t rep = (tok >> (22 + 3 * d)) & 7;
            if (rep == 0) q += 1;
            else if (rep == 1) q += 2;
            else if (rep == 2) { if (operand(q) < 0) return -1; }
            else if (rep == 3) { q += 1; if (operand(q) < 0) return -1; }
            else if (rep == 4) { q += 2; if (operand(q) < 0) return -1; }
            else return -1;
        }
        return 0;
    };
    uint32_t q = p + 1;
    if (t[p] >> 31) { while (q < end && (t[q] >> 31)) q++; q++; }        // extended opcode tokens
    while (q < end) if (operand(q) < 0) return -1;
    return 0;
}
static bool shader_fix_tgsm(const uint8_t *code, size_t len, std::vector<uint8_t> &out, uint64_t *inserted, uint64_t *deep) {
    if (len < 32 || memcmp(code, "DXBC", 4)) return false;
    uint32_t nchunks = *(const uint32_t *)(code + 28);
    int shex = -1;
    for (uint32_t i = 0; i < nchunks && 32 + 4 * i + 4 <= len; i++) {
        uint32_t off = *(const uint32_t *)(code + 32 + 4 * i);
        if (off + 8 <= len && (!memcmp(code + off, "SHEX", 4) || !memcmp(code + off, "SHDR", 4))) shex = (int)i;
    }
    if (shex < 0) return false;
    uint32_t soff = *(const uint32_t *)(code + 32 + 4 * shex), ssize = *(const uint32_t *)(code + soff + 4);
    if (soff + 8 + ssize > len || ssize < 8) return false;
    const uint32_t *t = (const uint32_t *)(code + soff + 8);
    uint32_t ntok = ssize / 4, total = t[1] < ntok ? t[1] : ntok;
    if (((t[0] >> 16) & 0xffff) != 5) return false;                  // compute shaders only
    std::vector<uint32_t> nt(t, t + 2);
    int depth = 0;
    bool pending = false;
    *inserted = *deep = 0;
    for (uint32_t p = 2; p < total;) {
        uint32_t op = t[p] & 0x7ff, ln = op == 0x35 ? t[p + 1] : (t[p] >> 24) & 0x7f;
        if (!ln || p + ln > total) return false;
        bool g = false;
        if (op != 0x35 && (op == 165 || op == 166 || op == 167 || op == 168 || (op >= 169 && op <= 189)))
            if (tgsm_operands(t, p, p + ln, &g) < 0) return false;
        bool reads = g && (op == 165 || op == 167), writes = g && (op == 166 || op == 168 || (op >= 169 && op <= 189));
        if (reads && pending) {
            if (depth == 0) { nt.push_back(190u | (3u << 11) | (1u << 24)); (*inserted)++; pending = false; }
            else (*deep)++;
        }
        if (op == 190) pending = false;
        if (writes) pending = true;
        if (op == 31 || op == 48 || op == 76) depth++;                  // if / loop / switch
        if (op == 21 || op == 22 || op == 23) depth--;                  // endif / endloop / endswitch
        nt.insert(nt.end(), t + p, t + p + ln);
        p += ln;
    }
    if (!*inserted) return false;
    nt[1] = (uint32_t)nt.size();
    // the container again, the shader chunk replaced (the size and checksum are set by the caller)
    uint32_t newsize = (uint32_t)nt.size() * 4;
    out.assign(code, code + 32 + 4 * nchunks);
    for (uint32_t i = 0; i < nchunks; i++) {
        uint32_t off = *(const uint32_t *)(code + 32 + 4 * i);
        uint32_t csize = *(const uint32_t *)(code + off + 4);
        *(uint32_t *)(out.data() + 32 + 4 * i) = (uint32_t)out.size();
        if ((int)i == shex) {
            out.insert(out.end(), code + off, code + off + 4);
            out.insert(out.end(), (const uint8_t *)&newsize, (const uint8_t *)&newsize + 4);
            out.insert(out.end(), (const uint8_t *)nt.data(), (const uint8_t *)nt.data() + newsize);
        } else out.insert(out.end(), code + off, code + off + 8 + csize);
    }
    *(uint32_t *)(out.data() + 24) = (uint32_t)out.size();
    return true;
}
typedef int (*shader_filter_t)(uint32_t slot, const void **pcode, size_t *plen);
static shader_filter_t g_filter;
// The DXBC container checksum (D3D checks it):
// MD5 over the container from byte 20 with D3D's own last-block layout.
static void md5_block(uint32_t st[4], const uint32_t x[16]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af,
        0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
        0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97,
        0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const uint8_t R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                  5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15,
                                  21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        uint32_t t = d;
        d = c; c = b;
        uint32_t v = a + f + K[i] + x[g];
        b = b + ((v << R[i]) | (v >> (32 - R[i])));
        a = t;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}
static void dxbc_checksum(const uint8_t *data, size_t size, uint32_t out[4]) {
    uint32_t st[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const uint8_t *p = data + 20;
    uint32_t n = (uint32_t)(size - 20), bits = n * 8, full = n & ~63u, left = n & 63;
    uint32_t x[16];
    for (uint32_t o = 0; o < full; o += 64) { memcpy(x, p + o, 64); md5_block(st, x); }
    p += full;
    if (left < 56) {
        memset(x, 0, sizeof x);
        x[0] = bits;
        memcpy(&x[1], p, left);
        ((uint8_t *)&x[1])[left] = 0x80;
        x[15] = (bits >> 2) | 1;
        md5_block(st, x);
    } else {
        memset(x, 0, sizeof x);
        memcpy(x, p, left);
        ((uint8_t *)x)[left] = 0x80;
        md5_block(st, x);
        memset(x, 0, sizeof x);
        x[0] = bits;
        x[15] = (bits >> 2) | 1;
        md5_block(st, x);
    }
    memcpy(out, st, 16);
}
#include "gx_tgsm.inl"
#include "gx_unorm.inl"
#include "gx_sunedge.inl"
#include "gx_shadowblur.inl"
#include "gx_zeromul.inl"
static volatile int64_t g_sig_ok, g_sig_bad;
extern "C" int gx_shader_rewrite(uint32_t slot, const void **pcode, size_t *plen);   // shader_rewrite.c
extern "C" void gx_shader_ops(int on);
extern "C" void gx_rewrite_log(const char *line) {
    static volatile int32_t n;
    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 400) hlog("own: rewrite: %s", line);
}
// Halo 5 runs some passes on the console's asynchronous compute queue (game + 0x5bde640 + 0x30, set when that object is
// made). Here everything runs on one queue in order, as the game does with the switch off: it is turned off once the
// object exists (its vtable 0x1446063b0 is in place). GUARDIANS_ASYNC_COMPUTE=1 keeps the game's choice (test).
static void game_async_compute_off() {
    static volatile int32_t done;
    if (done) return;
    volatile uint64_t *obj = (volatile uint64_t *)0x145bde640ull;
    if (!readable((const void *)obj, 0x38) || *obj != 0x1446063b0ull) return;   // not made yet
    if (__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) return;
    volatile uint8_t *v = (volatile uint8_t *)0x145bde670ull;
    char e[8] = "";
    if (env_get("GUARDIANS_ASYNC_COMPUTE", e, sizeof e) && e[0] == '1') { hlog("own: async compute: the game's (%u)", *v); return; }
    hlog("own: async compute: off (was %u)", *v);
    *v = 0;
}
static HRESULT make_shader(GxDevice *d, uint32_t stage, const void *code, SIZE_T len, void **out) {
    if (!code || len < 32) return E_INVALIDARG;
    if (!g_filter) {
        // the console's shader ops rewritten into standard SM5 (shader_rewrite.c), min3 / max3 included
        g_filter = (shader_filter_t)gx_shader_rewrite;
        gx_shader_ops(1);
        hlog("own: console shader ops rewritten by the engine (shader_rewrite.c)");
    }
    game_async_compute_off();
    // the game's own signature checks our checksum code (counted; the first mismatches are logged)
    if (readable(code, len) && !memcmp(code, "DXBC", 4)) {
        uint32_t cs[4];
        dxbc_checksum((const uint8_t *)code, len, cs);
        if (!memcmp(cs, (const uint8_t *)code + 4, 16)) __atomic_add_fetch(&g_sig_ok, 1, __ATOMIC_RELAXED);
        else if (__atomic_add_fetch(&g_sig_bad, 1, __ATOMIC_RELAXED) <= 3) hlog("own: a game shader's checksum differs from ours (%zu bytes)", (size_t)len);
    }
    const void *c = code;
    size_t l = len;
    const void *rewritten = NULL;                    // the rewrite's own copy (malloc'd), freed once ours is made
    if (g_filter && g_filter(stage, &c, &l) && c != code) rewritten = c;
    std::vector<uint8_t> fixed;
    uint64_t ins = 0, deep = 0;
    static int tgsm_mode = -1;                       // GUARDIANS_TGSM: 0 off, 1 the first pass only, 2 (default) gx_tgsm.inl first
    if (tgsm_mode < 0) { char v[8]; tgsm_mode = env_get("GUARDIANS_TGSM", v, sizeof v) ? v[0] - '0' : 2; }
    int added2 = 0, unres2 = 0;
    uint32_t threads2 = 0;
    if (stage == 18 && tgsm_mode >= 2 && readable(c, l) && shader_fix_tgsm2((const uint8_t *)c, l, fixed, &added2, &unres2, &threads2)) {
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 40)
            hlog("own: compute shader %016llx (%u threads a group): %d groupshared sync(s) added (lockstep order); %d hand-off(s) inside thread-varying flow left",
                 (unsigned long long)fnv(1469598103934665603ull, c, l), threads2, added2, unres2);
        c = fixed.data();
        l = fixed.size();
    } else if (stage == 18 && tgsm_mode >= 1 && readable(c, l) && shader_fix_tgsm((const uint8_t *)c, l, fixed, &ins, &deep)) {
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 24)
            hlog("own: compute shader %016llx: %llu groupshared barrier(s) added%s", (unsigned long long)fnv(1469598103934665603ull, c, l),
                 (unsigned long long)ins, deep ? " (and reads inside flow control left as they are)" : "");
        c = fixed.data();
        l = fixed.size();
    }
    if (stage == 15 && readable(c, l)) {             // the sun's baked shadow fades into its cut (gx_sunedge.inl)
        static float edge = -2;
        if (edge < -1) { char v[16] = {}; float k = env_get("GUARDIANS_SUN_EDGE", v, sizeof v) ? (float)atof(v) : 4; edge = k < 0 ? -1 : k; }
        const int k = edge != 0 ? shader_fix_sun_edge((const uint8_t *)c, l, fixed, edge) : 0;
        if (k) {
            static volatile int32_t lg;
            if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 40)
                hlog("own: pixel shader %016llx: %d sun branch(es) fade into the baked shadow", (unsigned long long)fnv(1469598103934665603ull, c, l), k);
            c = fixed.data();
            l = fixed.size();
        }
    }
    if (stage == 15 && shadow_scale() > 1 && readable(c, l)) {       // the far live shadow map's blur (gx_shadowblur.inl)
        std::vector<uint8_t> narrow;
        // (up to 14 cm; the near map's: 5. At 4096 it becomes 6, at 2048 10: 2 of its texels, fewer shows them)
        if (shader_fix_shadow_blur((const uint8_t *)c, l, narrow, shadow_scale() >= 4 ? 0.42f : 0.7f)) {
            hlog("own: pixel shader %016llx: the far live shadow map's blur is narrower", (unsigned long long)fnv(1469598103934665603ull, c, l));
            fixed.swap(narrow);
            c = fixed.data();
            l = fixed.size();
        }
    }
    if (stage == 15 && readable(c, l)) {             // zero times infinity is zero on the console (gx_zeromul.inl)
        static int on = -1;
        if (on < 0) {
            char v[8] = {};
            on = !(env_get("GUARDIANS_ZERO_MUL", v, sizeof v) && v[0] == '0');
            hlog("own: zero times infinity in pixel shaders: %s", on ? "zero, as on the console" : "NaN (GUARDIANS_ZERO_MUL=0)");
        }
        std::vector<uint8_t> safe;
        if (on && shader_fix_zero_mul((const uint8_t *)c, l, safe)) {
            fixed.swap(safe);
            c = fixed.data();
            l = fixed.size();
        }
    }
    GxShader *s = new GxShader();
    obj_init(s, d, VT_DEVICECHILD, C_SHADER);
    s->stage = stage;
    s->code = (uint8_t *)malloc(l);
    memcpy(s->code, c, l);
    s->len = l;
    free((void *)rewritten);
    s->orig = (uint8_t *)malloc(len);
    if (s->orig && readable(code, len)) {
        memcpy(s->orig, code, len);
        s->orig_len = (uint32_t)len;
        s->orig_hash = fnv(0x4f52494753484452ull, code, len) | 1;
    } else { free(s->orig); s->orig = NULL; }
    if (stage == 15 && s->code) {                    // whole-number indices from 8-bit textures (gx_unorm.inl)
        static int unorm_fix = -1;
        if (unorm_fix < 0) { char v[8] = {}; unorm_fix = !(env_get("GUARDIANS_UNORM_FIX", v, sizeof v) && v[0] == '0'); }
        uint64_t was = 0;                            // (its hash without the fix: the one earlier logs name)
        if (l >= 32 && !memcmp(s->code, "DXBC", 4)) {
            *(uint32_t *)(s->code + 24) = (uint32_t)l;
            dxbc_checksum(s->code, l, (uint32_t *)(s->code + 4));
            was = fnv(1469598103934665603ull, s->code, l);
        }
        std::vector<uint8_t> before;
        static int unorm_log = -1;                   // GUARDIANS_UNORM_LOG=1: each changed shader as it was (data\logs\dump\unorm-<hash>.dxbc)
        if (unorm_log < 0) { char v[8] = {}; unorm_log = env_get("GUARDIANS_UNORM_LOG", v, sizeof v) && v[0] == '1'; }
        if (unorm_log) before.assign(s->code, s->code + l);
        int k = unorm_fix ? shader_fix_unorm255(s->code, l) : 0;
        if (k && unorm_log) {
            wchar_t path[MAX_PATH + 64];
            CreateDirectoryW(std::wstring(g_dir).append(L"data\\logs\\dump").c_str(), NULL);
            swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\dump\\unorm-%016llx.dxbc", g_dir, (unsigned long long)was);
            if (FILE *f = _wfopen(path, L"wb")) { fwrite(before.data(), 1, before.size(), f); fclose(f); }
        }
        static volatile int32_t lg;
        if (k && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 64)
            hlog("own: pixel shader %016llx: %d whole-number index test(s) from an 8-bit texture made tolerant (x255 -> x254.99)",
                 (unsigned long long)was, k);
    }
    if (l >= 32 && !memcmp(s->code, "DXBC", 4)) {
        *(uint32_t *)(s->code + 24) = (uint32_t)l;   // container size, then the checksum over what D3D12 gets
        dxbc_checksum(s->code, l, (uint32_t *)(s->code + 4));
    }
    s->hash = fnv(1469598103934665603ull, s->code, l);
    shader_cb_sizes(s);
    made(s);
    if (out) *out = s; else obj_release(s);
    return S_OK;
}
// a shader the game makes: the pipeline list's pipelines that use it can be made ahead now (gx_psocache.inl)
static HRESULT game_shader(GxDevice *d, uint32_t stage, const void *c, SIZE_T n, void **out) {
    HRESULT hr = make_shader(d, stage, c, n, out);
    if (SUCCEEDED(hr) && out && *out) pc_seen((GxShader *)*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE dev_create_vs(GxDevice *d, const void *c, SIZE_T n, void *, void **out) { return game_shader(d, 12, c, n, out); }
static HRESULT STDMETHODCALLTYPE dev_create_gs(GxDevice *d, const void *c, SIZE_T n, void *, void **out) { return game_shader(d, 13, c, n, out); }
static HRESULT STDMETHODCALLTYPE dev_create_gs_so(GxDevice *dev, const void *code, SIZE_T len, const void *decl, UINT ndecl, const UINT *strides, UINT nstrides,
                                                 UINT rast, void *, void **out) {
    if (out) *out = NULL;
    {   // GUARDIANS_GS_SO_LOG=1 (diagnostic): each one asked for - its stream-output layout, the caller, the bytecode (data\logs\gsso-N.dxbc)
        static int on = -1;
        if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_GS_SO_LOG", v, sizeof v) && v[0] == '1'; }
        static volatile int32_t n;
        int32_t k = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
        if (on && k <= 64) {
            uint64_t ra = (uint64_t)__builtin_return_address(0);
            char d[600] = "";
            int m = 0;
            const D3D11_SO_DECLARATION_ENTRY *e = (const D3D11_SO_DECLARATION_ENTRY *)decl;
            for (UINT i = 0; e && i < ndecl && i < 16 && m < 560; i++)
                m += snprintf(d + m, sizeof d - m, " [s%u %s%u c%u+%u slot %u]", e[i].Stream, e[i].SemanticName && readable(e[i].SemanticName, 1) ? e[i].SemanticName : "(none)",
                              e[i].SemanticIndex, (unsigned)e[i].StartComponent, (unsigned)e[i].ComponentCount, (unsigned)e[i].OutputSlot);
            hlog("own: gs-so %d: %zu bytes, %u outputs, %u strides (first %u), rasterized stream %u, from game+%llx:%s", (int)k, (size_t)len, ndecl, nstrides,
                 strides && nstrides ? strides[0] : 0u, rast, (unsigned long long)(ra >= 0x140000000ull && ra < 0x146639000ull ? ra - 0x140000000ull : ra), d);
            wchar_t path[MAX_PATH + 64];
            swprintf(path, sizeof path / sizeof *path, L"%lsdata\\logs\\gsso-%d.dxbc", g_dir, (int)k);
            FILE *f = code && len && readable(code, len) ? _wfopen(path, L"wb") : NULL;
            if (f) { fwrite(code, 1, len, f); fclose(f); }
        }
    }
    {   // GUARDIANS_GS_SO_FAKE=1 (test): made as a plain geometry shader, its stream output ignored (does the game then run what needs it?)
        static int fake = -1;
        if (fake < 0) { char v[8] = {}; fake = env_get("GUARDIANS_GS_SO_FAKE", v, sizeof v) && v[0] == '1'; if (fake) hlog("own: GUARDIANS_GS_SO_FAKE=1 (test)"); }
        if (fake && code && len) return make_shader(NULL, 13, code, len, out);
    }
    // Made with its stream-output layout (gx_so.inl draws with it). Halo 5's are pass-throughs for points: a vertex shader
    // skins each vertex and this writes it into the buffers SOSetTargets binds (mission 1's ending cutscene).
    // GUARDIANS_GS_SO=0: refused as before (E_NOTIMPL).
    static int so_on = -1;
    if (so_on < 0) { char v[8] = {}; so_on = !(env_get("GUARDIANS_GS_SO", v, sizeof v) && v[0] == '0'); if (!so_on) hlog("own: GUARDIANS_GS_SO=0: geometry shaders with stream output refused"); }
    if (!so_on || !code || !len || (ndecl && (!decl || !readable(decl, ndecl * sizeof(D3D11_SO_DECLARATION_ENTRY))))) return E_NOTIMPL;
    void *made_obj = NULL;
    HRESULT hr = make_shader(dev, 13, code, len, &made_obj);
    if (FAILED(hr) || !made_obj) return FAILED(hr) ? hr : E_FAIL;
    GxShader *s = (GxShader *)made_obj;
    const D3D11_SO_DECLARATION_ENTRY *e = (const D3D11_SO_DECLARATION_ENTRY *)decl;
    s->so_names.reserve(ndecl);                          // (no reallocation: the entries point into these strings)
    for (UINT i = 0; i < ndecl; i++)
        s->so_names.push_back(e[i].SemanticName && readable(e[i].SemanticName, 1) ? std::string(e[i].SemanticName) : std::string());
    uint64_t h = 0x534f4c41594f5554ull;
    for (UINT i = 0; i < ndecl; i++) {
        D3D12_SO_DECLARATION_ENTRY x = {e[i].Stream, s->so_names[i].empty() ? NULL : s->so_names[i].c_str(), e[i].SemanticIndex,
                                        e[i].StartComponent, e[i].ComponentCount, e[i].OutputSlot};
        s->so_decl.push_back(x);
        h = fnv(h, s->so_names[i].c_str(), s->so_names[i].size() + 1);
        uint32_t f[5] = {x.Stream, x.SemanticIndex, x.StartComponent, x.ComponentCount, x.OutputSlot};
        h = fnv(h, f, sizeof f);
    }
    s->so_nstrides = nstrides > 4 ? 4 : nstrides;
    for (UINT i = 0; i < s->so_nstrides && strides && readable(strides, s->so_nstrides * 4); i++) s->so_strides[i] = strides[i];
    s->so_rast = rast;
    h = fnv(h, s->so_strides, sizeof s->so_strides);
    h = fnv(h, &s->so_nstrides, 4);
    h = fnv(h, &s->so_rast, 4);
    s->so_hash = h | 1;
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 16)
        hlog("own: geometry shader %016llx made with stream output: %u entries (first %s%u, slot %u), strides %u %u %u %u, rasterized stream %d",
             (unsigned long long)s->hash, ndecl, ndecl && !s->so_names[0].empty() ? s->so_names[0].c_str() : "-", ndecl ? e[0].SemanticIndex : 0u,
             ndecl ? (unsigned)e[0].OutputSlot : 0u, s->so_strides[0], s->so_strides[1], s->so_strides[2], s->so_strides[3], (int)rast);
    if (dev) pc_seen(s);                                 // (not the pipeline cache's own)
    if (out) *out = s; else obj_release(s);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_ps(GxDevice *d, const void *c, SIZE_T n, void *, void **out) { return game_shader(d, 15, c, n, out); }
static HRESULT STDMETHODCALLTYPE dev_create_hs(GxDevice *d, const void *c, SIZE_T n, void *, void **out) { return game_shader(d, 16, c, n, out); }
static HRESULT STDMETHODCALLTYPE dev_create_ds(GxDevice *d, const void *c, SIZE_T n, void *, void **out) { return game_shader(d, 17, c, n, out); }
static HRESULT STDMETHODCALLTYPE dev_create_cs(GxDevice *d, const void *c, SIZE_T n, void *, void **out) { return game_shader(d, 18, c, n, out); }
static HRESULT STDMETHODCALLTYPE dev_create_linkage(GxDevice *d, void **out) {
    GxObj *o = new GxObj();
    obj_init(o, d, VT_DEVICECHILD, C_LINKAGE);
    made(o);
    if (out) *out = o; else obj_release(o);
    return S_OK;
}
static HRESULT make_state(GxDevice *d, uint32_t slot, const void *desc, size_t size, const uint32_t *gcn, void **out) {
    if (!desc) return E_INVALIDARG;
    GxState *s = new GxState();
    obj_init(s, d, VT_STATE, C_STATE);
    s->slot = slot;
    if (readable(desc, size)) memcpy(s->desc, desc, size);
    if (gcn) memcpy(s->gcn, gcn, 16);
    s->hash = fnv(fnv(1469598103934665603ull, &slot, 4), s->desc, size);
    made(s);
    if (out) *out = s; else obj_release(s);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_blend(GxDevice *d, const void *desc, void **out) { return make_state(d, 20, desc, sizeof(D3D11_BLEND_DESC), NULL, out); }
static HRESULT STDMETHODCALLTYPE dev_create_depth(GxDevice *d, const void *desc, void **out) { return make_state(d, 21, desc, sizeof(D3D11_DEPTH_STENCIL_DESC), NULL, out); }
static HRESULT STDMETHODCALLTYPE dev_create_raster(GxDevice *d, const void *desc, void **out) { return make_state(d, 22, desc, sizeof(D3D11_RASTERIZER_DESC), NULL, out); }
static HRESULT STDMETHODCALLTYPE dev_create_sampler(GxDevice *d, const void *desc, void **out) { return make_state(d, 23, desc, sizeof(D3D11_SAMPLER_DESC), NULL, out); }
// X forms: sampler = {4 GCN sampler-descriptor words, D3D11_SAMPLER_DESC}; depth-stencil = the D3D11 description
// followed by more fields (kept, not used yet)
static HRESULT STDMETHODCALLTYPE dev_create_sampler_x(GxDevice *d, const uint32_t *descx, void **out) {
    if (!descx) return E_INVALIDARG;
    return make_state(d, 67, descx + 4, sizeof(D3D11_SAMPLER_DESC), descx, out);
}
static HRESULT STDMETHODCALLTYPE dev_create_depth_x(GxDevice *d, const void *descx, void **out) {
    static int dump = -1;                         // GUARDIANS_DSX_LOG=1 (diagnostic): each X description's words, the extra fields too
    if (dump < 0) { char v[8]; dump = env_get("GUARDIANS_DSX_LOG", v, sizeof v) && v[0] == '1' ? 1 : 0; }
    if (dump && descx && readable(descx, 96)) {
        const uint32_t *w = (const uint32_t *)descx;
        char line[400];
        int m = 0;
        for (int i = 0; i < 24; i++) m += snprintf(line + m, sizeof line - m, "%s%08x", i == 13 ? " | " : " ", w[i]);
        hlog("own: depth-stencil X from %p:%s", __builtin_return_address(0), line);
    }
    return make_state(d, 70, descx, sizeof(D3D11_DEPTH_STENCIL_DESC), NULL, out);
}
static HRESULT make_query(GxDevice *d, const D3D11_QUERY_DESC *desc, bool pred, void **out, uint64_t from) {
    GxQuery *q = new GxQuery();
    obj_init(q, d, VT_QUERY, C_QUERY);
    if (desc && readable(desc, sizeof *desc)) q->desc = *desc;
    q->predicate = pred;
    q->oq_slot = -1;
    q->made_from = from;
    q->home = (uint64_t)out;
    made(q);
    qs_note(0, q, from);
    if (out) *out = q; else obj_release(q);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_query(GxDevice *d, const D3D11_QUERY_DESC *desc, void **out) {
    return make_query(d, desc, false, out, (uint64_t)__builtin_return_address(0));
}
static HRESULT STDMETHODCALLTYPE dev_create_predicate(GxDevice *d, const D3D11_QUERY_DESC *desc, void **out) {
    return make_query(d, desc, true, out, (uint64_t)__builtin_return_address(0));
}
static GxContext *new_context(GxDevice *d, bool deferred, uint32_t flags);
static HRESULT STDMETHODCALLTYPE dev_create_deferred(GxDevice *d, UINT flags, void **out) {
    if (!out) return E_INVALIDARG;
    *out = new_context(d, true, flags);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_check_format(GxDevice *, UINT fmt, UINT *support) {
    if (!support) return E_INVALIDARG;
    // everything the D3D11 caps of a feature level 11.1 GPU offer for ordinary formats (refined with D3D12's later)
    *support = fmt ? 0x7fffffff & ~0x00000800u : 0;
    return S_OK;
}
static UINT STDMETHODCALLTYPE dev_get_feature_level(GxDevice *) { return 0xb100; }   // D3D_FEATURE_LEVEL_11_1
static void STDMETHODCALLTYPE dev_get_immediate(GxDevice *d, void **out) {
    if (!out) return;
    obj_addref(d->immediate);
    *out = d->immediate;
}
static HRESULT STDMETHODCALLTYPE dev_set_driver_hint(GxDevice *, UINT, UINT) { return S_OK; }
static void STDMETHODCALLTYPE dev_set_hang_callbacks(GxDevice *, void *, void *, void *) {}
static HRESULT STDMETHODCALLTYPE dev_create_dma(GxDevice *d, const void *, void **out) {
    if (!out) return E_INVALIDARG;
    GxDma *m = new GxDma();
    obj_init(m, d, VT_DMA, C_DMA);
    *out = made(m);
    hlog("own: DMA engine context %p", (void *)m);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dev_create_compute(GxDevice *d, const void *, void **out) {
    if (!out) return E_INVALIDARG;
    GxCompute *c = new GxCompute();
    obj_init(c, d, VT_COMPUTE, C_COMPUTE);
    *out = made(c);
    hlog("own: compute context %p", (void *)c);
    return S_OK;
}
static volatile int64_t g_fence_ins_imm, g_fence_ins_def, g_fence_ins_dma, g_fence_ask_imm, g_fence_ask_imm_pending, g_fence_ask_other;
static uint64_t new_fence(GxDevice *d, unsigned engine) {
    int64_t n = __atomic_add_fetch(&d->fence_next, 1, __ATOMIC_RELAXED);
    return (1ull << 48) | ((uint64_t)engine << 32) | (uint64_t)(uint32_t)n;
}
// fences: (1 << 48) | engine << 32 | value; engine 0 = the immediate context's D3D12 submissions, 2 = DMA (done at once)
static BOOL STDMETHODCALLTYPE dev_is_fence_pending(GxDevice *, UINT64 f) {
    if (((f >> 32) & 0xffff) != 0) { __atomic_add_fetch(&g_fence_ask_other, 1, __ATOMIC_RELAXED); return FALSE; }
    __atomic_add_fetch(&g_fence_ask_imm, 1, __ATOMIC_RELAXED);
    bool p = rd_fence_pending(f & 0xffffffffull);
    static volatile int64_t since;                 // how long the game polls for the GPU (roughly: one wait at a time)
    if (p) {
        __atomic_add_fetch(&g_fence_ask_imm_pending, 1, __ATOMIC_RELAXED);
        if (!since) since = sl_now();
    } else if (since) {
        int64_t t = __atomic_exchange_n(&since, 0, __ATOMIC_RELAXED);
        if (t) __atomic_add_fetch(&g_sl_us[SL_GAME], sl_now() - t, __ATOMIC_RELAXED);
    }
    return p ? TRUE : FALSE;
}

// ---------------------------------------------------------------------------------------------------------------
// Children: resources, views, states, queries, command lists
static HRESULT STDMETHODCALLTYPE res_query_interface(GxResource *r, const GUID *riid, void **out) {
    if (!out) return E_POINTER;
    bool ok = iid_eq(riid, IID_Unknown_) || iid_eq(riid, IID_Resource_) || iid_eq(riid, IID_DeviceChild_) ||
              (r->dim == 1 && iid_eq(riid, IID_Buffer_)) || (r->dim == 2 && iid_eq(riid, IID_Texture1D_)) ||
              (r->dim == 3 && iid_eq(riid, IID_Texture2D_)) || (r->dim == 4 && iid_eq(riid, IID_Texture3D_));
    if (!ok) {
        if (!iid_eq(riid, IID_Texture3D_) && !iid_eq(riid, IID_Texture2D_) && !iid_eq(riid, IID_Buffer_) && !iid_eq(riid, IID_Texture1D_))
            log_iid("ID3D11Resource", riid);
        *out = NULL;
        return E_NOINTERFACE;
    }
    obj_addref(r);
    *out = r;
    return S_OK;
}
static UINT STDMETHODCALLTYPE res_get_type(GxResource *r, UINT *t) { if (t) *t = r->dim; return r->dim; }
static void STDMETHODCALLTYPE res_get_desc(GxResource *r, void *out) {
    if (!out) return;
    if (r->dim == 1) memcpy(out, &r->bd, sizeof r->bd);
    else if (r->dim == 2) memcpy(out, &r->t1, sizeof r->t1);
    else if (r->dim == 3) memcpy(out, &r->t2, sizeof r->t2);
    else memcpy(out, &r->t3, sizeof r->t3);
}
static HRESULT STDMETHODCALLTYPE child_query_interface(GxObj *o, const GUID *riid, void **out) {
    if (!out) return E_POINTER;
    if (iid_eq(riid, IID_Unknown_) || iid_eq(riid, IID_DeviceChild_)) { obj_addref(o); *out = o; return S_OK; }
    log_iid(vt_iface[o->type], riid);
    *out = NULL;
    return E_NOINTERFACE;
}
static void STDMETHODCALLTYPE view_get_resource(GxView *v, void **out) {
    if (!out) return;
    obj_addref(v->res);
    *out = v->res;
}
static void STDMETHODCALLTYPE view_get_desc(GxView *v, void *out) {
    if (out) memcpy(out, v->desc, v->kind == 0 || v->kind == 3 ? 24 : 20);
}
static void STDMETHODCALLTYPE state_get_desc(GxState *s, void *out) {
    if (!out) return;
    size_t n = s->slot == 20 ? sizeof(D3D11_BLEND_DESC) : (s->slot == 21 || s->slot == 70) ? sizeof(D3D11_DEPTH_STENCIL_DESC)
             : s->slot == 22 ? sizeof(D3D11_RASTERIZER_DESC) : sizeof(D3D11_SAMPLER_DESC);
    memcpy(out, s->desc, n);
}
static void STDMETHODCALLTYPE state_get_desc_x(GxState *s, void *out) {
    if (!out) return;
    if (s->slot == 23 || s->slot == 67) {        // {GCN words, D3D11_SAMPLER_DESC}
        memcpy(out, s->gcn, 16);
        memcpy((uint8_t *)out + 16, s->desc, sizeof(D3D11_SAMPLER_DESC));
        return;
    }
    state_get_desc(s, out);
}
static UINT STDMETHODCALLTYPE query_get_data_size(GxQuery *q) {
    switch (q->desc.Query) {
    case D3D11_QUERY_EVENT: case D3D11_QUERY_OCCLUSION_PREDICATE: case D3D11_QUERY_SO_OVERFLOW_PREDICATE: return 4;
    case D3D11_QUERY_TIMESTAMP_DISJOINT: return 16;
    case D3D11_QUERY_PIPELINE_STATISTICS: return 88;
    case D3D11_QUERY_SO_STATISTICS: return 16;
    default: return 8;
    }
}
static void STDMETHODCALLTYPE query_get_desc(GxQuery *q, D3D11_QUERY_DESC *out) { if (out) *out = q->desc; }
static UINT STDMETHODCALLTYPE cmdlist_get_flags(GxCmdList *c) { return c->flags; }

// ---------------------------------------------------------------------------------------------------------------
// ID3D11DeviceContextX (skeleton: answers, records nothing)
static HRESULT STDMETHODCALLTYPE ctx_query_interface(GxContext *c, const GUID *riid, void **out) {
    if (!out) return E_POINTER;
    if (iid_eq(riid, IID_Unknown_) || iid_any(riid, IID_Context_, 2)) { obj_addref(c); *out = c; return S_OK; }
    log_iid("ID3D11DeviceContextX", riid);
    *out = NULL;
    return E_NOINTERFACE;
}
static HRESULT STDMETHODCALLTYPE ctx_map(GxContext *, GxResource *r, UINT sub, UINT type, UINT flags, D3D11_MAPPED_SUBRESOURCE *m) {
    par_settle();
    (void)type; (void)flags;
    if (!r || !m) return E_INVALIDARG;
    size_t off; UINT rp, dp;
    res_sub_layout(r, sub, &off, &rp, &dp);
    m->pData = res_cpu(r) + off;
    if (dump_capturing()) hlog("own: dump ev map %p (type %u, %u B) on the immediate context", (void *)r, type, r->dim == 1 ? r->bd.ByteWidth : 0u);
    if (late_on() && r->dim == 1) {
        std::lock_guard<std::mutex> lk(G.lock);
        auto it = g_late_up.find(r);
        if (it != g_late_up.end()) {
            const uint8_t *up = G.ring_cpu + it->second.off, *now = res_cpu(r);
            uint64_t n = it->second.len, first = n;
            for (uint64_t k = 0; k < n; k++) if (up[k] != now[k]) { first = k; break; }
            static volatile int32_t ok, bad;
            if (first < n) {
                uint64_t last = first;
                for (uint64_t k = n; k-- > first;) if (up[k] != now[k]) { last = k; break; }
                int32_t k = __atomic_add_fetch(&bad, 1, __ATOMIC_RELAXED);
                if (k <= 40 || (k & (k - 1)) == 0)
                    hlog("own: late: buffer %p (%u B) went up (frame %llu) with bytes %llu..%llu other than the CPU's at its next Map (frame %llu, type %u, thread %lu): %d times (%d same)",
                         (void *)r, r->bd.ByteWidth, (unsigned long long)it->second.frame, (unsigned long long)first, (unsigned long long)last,
                         (unsigned long long)G.frames, type, (unsigned long)GetCurrentThreadId(), (int)k, (int)ok);
            } else if (__atomic_add_fetch(&ok, 1, __ATOMIC_RELAXED) <= 3)
                hlog("own: late: buffer %p (%u B) went up with the bytes it has at its next Map (thread %lu)", (void *)r, r->bd.ByteWidth, (unsigned long)GetCurrentThreadId());
            g_late_up.erase(it);
        }
    }
    if (late_on() && r->dim == 1 && r->g && r->g->late_hash) {
        std::lock_guard<std::mutex> lk(G.lock);
        uint64_t h = bytes_hash(res_cpu(r), r->bd.ByteWidth) | 1;
        static volatile int32_t same, diff;
        if (h != r->g->late_hash) {
            int32_t k = __atomic_add_fetch(&diff, 1, __ATOMIC_RELAXED);
            if (k <= 30 || (k & (k - 1)) == 0)
                hlog("own: late: buffer %p (%u B) changed between the dispatch that took it and its next Map (type %u): %d times (%d unchanged)", (void *)r,
                     r->bd.ByteWidth, type, (int)k, (int)same);
        } else if (__atomic_add_fetch(&same, 1, __ATOMIC_RELAXED) <= 4)
            hlog("own: late: buffer %p (%u B) unchanged between the dispatch that took it and its next Map (type %u)", (void *)r, r->bd.ByteWidth, type);
        r->g->late_hash = 0;
    }
    if (type == D3D11_MAP_READ || type == D3D11_MAP_READ_WRITE) {
        HRESULT hr = rd_readback(r, (flags & D3D11_MAP_FLAG_DO_NOT_WAIT) != 0);
        if (hr != S_OK) { m->pData = NULL; return hr; }   // DXGI_ERROR_WAS_STILL_DRAWING: the title tries an older copy
    }
    if (type == D3D11_MAP_READ || type == D3D11_MAP_READ_WRITE) {
        static volatile int32_t w;
        char from[64];
        where((uint64_t)__builtin_return_address(0), from, sizeof from);
        if (__atomic_add_fetch(&w, 1, __ATOMIC_RELAXED) <= 24)
            hlog("own: Map for reading (type %u): dim %u, %u B, usage %u cpu %x, gpu-written %d, from %s", type, r->dim,
                 r->dim == 1 ? r->bd.ByteWidth : 0u, r->dim == 1 ? r->bd.Usage : r->dim == 3 ? r->t2.Usage : 0u,
                 r->dim == 1 ? r->bd.CPUAccessFlags : r->dim == 3 ? r->t2.CPUAccessFlags : 0u, r->g ? (int)r->g->gpu_written : -1,
                 from);
    }
    if (type == D3D11_MAP_WRITE_DISCARD) cb_late_take(r);   // (the draws before it keep what it had: gx_render.inl)
    res_mark_dirty(r);
    m->RowPitch = r->addr && r->pitch ? r->pitch : rp;
    m->DepthPitch = dp;
    return S_OK;
}
static void STDMETHODCALLTYPE ctx_unmap(GxContext *, GxResource *, UINT) {}
// SetResourceMinLOD (context slot 56) / SetShaderResourceViewMinLOD (slot 226): the finest mip a texture's views may
// sample - the game's streaming keeps it below the mips it has in memory. Without it the GPU sampled mips not streamed
// in yet (zeros: black or dark until they came).
static volatile int64_t g_mlod_finer, g_mlod_coarser, g_mlod_views;
static bool min_lod_on() {                  // GUARDIANS_MIN_LOD=0 (test): the clamps ignored
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = !(env_get("GUARDIANS_MIN_LOD", v, sizeof v) && v[0] == '0'); if (!on) hlog("own: GUARDIANS_MIN_LOD=0: min LOD clamps ignored"); }
    return on > 0;
}
static void min_lod_finer(GxResource *r, float from, float to) {
    GpuRes *g = r->g;
    if (!g || g->buffer || !g->r || !r->addr || !r->tile || r->tile == 8 || g->gpu_written) return;   // tiled placement textures
    UINT mips = res_mips(r) ? res_mips(r) : 1;
    UINT m0 = (UINT)to, m1 = (UINT)ceilf(from);
    if (m1 > mips) m1 = mips;
    if (m0 >= m1) return;
    if (g->sub_up.size() != g->subs || g->sub_up_version != r->version) { g->dirty = true; g->retry_at = 0; return; }   // all again
    for (UINT s = 0; s < g->subs; s++) { UINT m = s % mips; if (m >= m0 && m < m1) g->sub_up[s] = 0; }
    g->dirty = true;
    g->retry_at = 0;
}
static void STDMETHODCALLTYPE ctx_set_resource_min_lod(GxContext *, GxResource *r, FLOAT lod) {
    if (!r || !(lod >= 0.0f) || lod > 16.0f) return;
    if (r->min_lod != lod) par_settle();
    if (lod < r->min_lod) min_lod_finer(r, r->min_lod, lod);
    if (lod < r->min_lod) __atomic_add_fetch(&g_mlod_finer, 1, __ATOMIC_RELAXED);
    else if (lod > r->min_lod) __atomic_add_fetch(&g_mlod_coarser, 1, __ATOMIC_RELAXED);
    if (!min_lod_on()) return;
    static volatile int32_t lg;
    if (r->min_lod != lod && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 12)
        hlog("own: resource %p (dim %u, %ux%u, %u mips) min LOD %.2f -> %.2f", (void *)r, r->dim, r->dim == 3 ? r->t2.Width : 0u, r->dim == 3 ? r->t2.Height : 0u,
             r->dim == 3 ? r->t2.MipLevels : 0u, r->min_lod, lod);
    if (r->min_lod != lod) tab_moved();
    r->min_lod = lod;
}
static void STDMETHODCALLTYPE ctx_set_srv_min_lod(GxContext *, GxView *v, FLOAT lod) {
    if (!v || !(lod >= 0.0f) || lod > 16.0f) return;
    if (v->min_lod != lod) par_settle();
    if (lod != v->min_lod) __atomic_add_fetch(&g_mlod_views, 1, __ATOMIC_RELAXED);
    if (!min_lod_on()) return;
    static volatile int32_t lg;
    if (v->min_lod != lod && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 12)
        hlog("own: view %p (kind %u) min LOD %.2f -> %.2f", (void *)v, v->kind, v->min_lod, lod);
    if (v->min_lod != lod) tab_moved();
    v->min_lod = lod;
}
// A box of a texture written (UpdateSubresource with a box): only its texels, clipped to the subresource, whole 4x4
// blocks for block-compressed formats. The game's title font is filled this way, one glyph at a time (game+5f6d88):
// while these were dropped, the mission and chapter titles between the letterbox bars were drawn from an empty texture.
static void tex_write_box(GxResource *r, uint8_t *dst, UINT rp, UINT dp, size_t sz, UINT sub, const D3D11_BOX *box, const uint8_t *src,
                          UINT rowpitch, UINT depthpitch) {
    UINT fmt = r->dim == 2 ? r->t1.Format : r->dim == 3 ? r->t2.Format : r->t3.Format, bpe, block;
    fmt_info(fmt, &bpe, &block);
    static volatile int32_t lg;
    const int32_t k = __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED);
    const bool placed = r->tile || r->pitch;       // title memory in the console's own layout: not written (none seen)
    if (k <= 4 || (placed && k <= 200))
        hlog("own: UpdateSubresource of a box: texture %p (dim %u, %ux%u, format %u, tile %u) sub %u, %u..%u x %u..%u%s", (void *)r, r->dim,
             r->dim == 3 ? r->t2.Width : 0u, r->dim == 3 ? r->t2.Height : 0u, fmt, r->tile, sub, box->left, box->right, box->top, box->bottom,
             placed ? ": NOT written (tiled title memory)" : "");
    if (placed || !rp || !dp) return;
    const UINT x0 = box->left / block * bpe, y0 = box->top / block, z0 = box->front;
    UINT x1 = (box->right + block - 1) / block * bpe, y1 = (box->bottom + block - 1) / block, z1 = box->back;
    if (x1 > rp) x1 = rp;
    if (y1 > dp / rp) y1 = dp / rp;
    if (z1 > sz / dp) z1 = (UINT)(sz / dp);
    if (x0 >= x1) return;
    for (UINT z = z0; z < z1; z++)
        for (UINT y = y0; y < y1; y++)
            memcpy(dst + (size_t)z * dp + (size_t)y * rp + x0, src + (size_t)(z - z0) * depthpitch + (size_t)(y - y0) * rowpitch, x1 - x0);
}
static void STDMETHODCALLTYPE ctx_update_subresource(GxContext *, GxResource *r, UINT sub, const D3D11_BOX *box, const void *src, UINT rowpitch, UINT depthpitch) {
    par_settle();
    if (!r || !src) return;
    if (dump_capturing()) hlog("own: dump ev update %p (dim %u, %u B) box %d", (void *)r, r->dim, r->dim == 1 ? r->bd.ByteWidth : 0u, box ? 1 : 0);
    size_t off; UINT rp, dp;
    size_t sz = res_sub_layout(r, sub, &off, &rp, &dp);
    uint8_t *dst = res_cpu(r) + off;
    cb_late_take(r);                    // (draws before this read what was there before it: gx_render.inl)
    res_mark_dirty(r);
    if (r->dim == 1) {
        UINT x0 = box ? box->left : 0, x1 = box ? box->right : r->bd.ByteWidth;
        if (x1 > r->bd.ByteWidth) x1 = r->bd.ByteWidth;
        if (x1 > x0) memcpy(dst + x0, src, x1 - x0);
        return;
    }
    if (box) {
        tex_write_box(r, dst, rp, dp, sz, sub, box, (const uint8_t *)src, rowpitch, depthpitch);
        return;
    }
    UINT rows = rp ? dp / rp : 0, slices = dp ? (UINT)(sz / dp) : 0;
    for (UINT z = 0; z < slices; z++)
        for (UINT y = 0; y < rows; y++)
            memcpy(dst + (size_t)z * dp + (size_t)y * rp, (const uint8_t *)src + (size_t)z * depthpitch + (size_t)y * rowpitch, rp);
}
static void STDMETHODCALLTYPE ctx_update_subresource1(GxContext *c, GxResource *r, UINT sub, const D3D11_BOX *box, const void *src, UINT rp, UINT dp, UINT) {
    ctx_update_subresource(c, r, sub, box, src, rp, dp);
}
static void STDMETHODCALLTYPE ctx_begin_query(GxContext *c, GxQuery *q) {
    qs_note(1, q, (uint64_t)__builtin_return_address(0));
    if (oq_on()) rd_query_begin(c, q);
}
static void STDMETHODCALLTYPE ctx_end_query(GxContext *c, GxQuery *q) {
    qs_note(2, q, (uint64_t)__builtin_return_address(0));
    if (oq_on()) rd_query_end(c, q);
}
// SetPredication(predicate, value): the game's following draws are skipped on the GPU when the predicate's result
// equals value (gx_query.inl); NULL: none
static void STDMETHODCALLTYPE ctx_set_predication(GxContext *c, GxQuery *p, BOOL value) {
    if (p) qs_note(value ? 5 : 4, p, (uint64_t)__builtin_return_address(0));
    RState *rs = ctx_rs(c);
    qt("P %d value %d ctx %p", p ? p->oq_slot : -1, (int)value, (void *)c);
    rs->pred = p && oq_on() && (p->desc.Query == D3D11_QUERY_OCCLUSION_PREDICATE || p->desc.Query == D3D11_QUERY_OCCLUSION) ? p : NULL;
    rs->pred_value = value;
}
static HRESULT STDMETHODCALLTYPE ctx_get_data(GxContext *, GxQuery *q, void *data, UINT size, UINT flags) {
    if (!q) return E_INVALIDARG;
    qs_note(3, q, (uint64_t)__builtin_return_address(0));
    if (!data || !size) return S_OK;
    memset(data, 0, size);
    if ((q->desc.Query == D3D11_QUERY_OCCLUSION || q->desc.Query == D3D11_QUERY_OCCLUSION_PREDICATE) && oq_on())
        return rd_query_get(q, data, size, flags);    // the GPU's answer (gx_query.inl)
    switch (q->desc.Query) {
    case D3D11_QUERY_EVENT: case D3D11_QUERY_OCCLUSION_PREDICATE: if (size >= 4) *(BOOL *)data = TRUE; break;
    case D3D11_QUERY_OCCLUSION: if (size >= 8) *(UINT64 *)data = 1; break;          // visible (GUARDIANS_QUERIES=0; mode 3 answers in rd_query_get)
    case D3D11_QUERY_TIMESTAMP: if (size >= 8) { LARGE_INTEGER t; QueryPerformanceCounter(&t); *(UINT64 *)data = (UINT64)t.QuadPart; } break;
    case D3D11_QUERY_TIMESTAMP_DISJOINT: if (size >= 16) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); *(UINT64 *)data = (UINT64)f.QuadPart; } break;
    default: break;
    }
    return S_OK;
}
static UINT64 STDMETHODCALLTYPE ctx_insert_fence(GxContext *c, UINT) {
    if (c->deferred || !G.ready) {
        int64_t n = __atomic_add_fetch(&g_fence_ins_def, 1, __ATOMIC_RELAXED);
        if (n <= 4) {
            char at[64];
            where((uint64_t)__builtin_return_address(0), at, sizeof at);
            hlog("own: InsertFence on a deferred context %p (from %s): answered as done at once", (void *)c, at);
        }
        return new_fence(c->dev, 2);
    }
    __atomic_add_fetch(&g_fence_ins_imm, 1, __ATOMIC_RELAXED);
    return (1ull << 48) | (rd_pending_value() & 0xffffffffull);
}
static HRESULT STDMETHODCALLTYPE ctx_finish_command_list(GxContext *c, BOOL, void **out) {
    if (!out) return E_INVALIDARG;
    GxCmdList *l = new GxCmdList();
    obj_init(l, c->dev, VT_COMMANDLIST, C_CMDLIST);
    l->flags = c->flags;
    *out = made(l);
    return S_OK;
}
// ---- binding (D3D11 semantics; the bound objects are kept alive while bound)
template <int ST> static void STDMETHODCALLTYPE ctx_set_cbs(GxContext *c, UINT start, UINT n, GxResource *const *pp) {
    RState *rs = ctx_rs(c);
    for (UINT i = 0; i < n && start + i < N_CBV; i++) {
        bind_cb(rs, ST, start + i, pp ? pp[i] : (GxResource *)NULL, 0, 0);
        if (dump_capturing()) hlog("own: dump ev method: stage %d cb%u = %p", ST, start + i, pp ? (void *)pp[i] : NULL);
    }
}
static void bind_srv(RState *rs, int st, UINT slot, GxView *v) {
    if (slot >= N_SRV) return;
    if (rs->st[st].srv[slot] != v) rs->st[st].srv_rev++;
    set_ref(rs->st[st].srv[slot], v);
    if (v && slot + 1 > rs->st[st].srv_count) rs->st[st].srv_count = slot + 1;
}
// Packed: (views, -, packed): low 16 bits the CE RAM offset of the first slot (stage base + 0x140 + slot * 32), the count
// - 1 from bit 19
static const UINT SRV_CE_BASE[6] = {0x1d80, 0x30f0, 0x4460, 0x57d0, 0x6b40, 0x140};
template <int ST> static void STDMETHODCALLTYPE ctx_set_srvs_packed(GxContext *c, GxView *const *pp, UINT64, UINT packed) {
    RState *rs = ctx_rs(c);
    UINT start = ((packed & 0xffff) - SRV_CE_BASE[ST]) >> 5, n = (packed >> 19) + 1;
    for (UINT i = 0; i < n; i++) bind_srv(rs, ST, start + i, pp ? pp[i] : NULL);
}
template <int ST> static void STDMETHODCALLTYPE ctx_set_samplers(GxContext *c, UINT start, UINT n, GxState *const *pp) {
    RState *rs = ctx_rs(c);
    for (UINT i = 0; i < n && start + i < N_SAMP; i++) set_ref(rs->st[ST].samp[start + i], pp ? pp[i] : (GxState *)NULL);
}
static int g_list_depth_now();
static thread_local uint64_t g_replay_ra_now;     // (gx_defer.inl: where a replayed call was recorded)
static thread_local uint64_t g_draw_ra_now;       // (diagnostic) where the game called a draw on the immediate context
static uint64_t draw_site_now() {
    uint64_t ra = g_list_depth_now() ? g_replay_ra_now : g_draw_ra_now;
    return ra >= 0x140000000ull && ra < 0x146639000ull ? ra - 0x140000000ull : ra;
}
template <int ST> static void STDMETHODCALLTYPE ctx_set_shader(GxContext *c, GxShader *s, void *, UINT) {
    if (ST == ST_VS && !c->deferred && !g_bind_free)
        bind_note(0, s, g_list_depth_now() ? g_replay_ra_now : (uint64_t)__builtin_return_address(0), s ? s->hash : 0, (uint32_t)g_list_depth_now());
    set_ref(ctx_rs(c)->st[ST].shader, s);
}
static int g_list_depth_now();
static void bind_note(uint32_t kind, const void *obj, uint64_t ra, uint64_t extra, uint32_t depth) {
    BindEv &e = g_bind_ring[g_bind_n++ & 63];
    e = {G.frames, kind, depth, obj, ra, extra};
}
// the immediate context's memory the game writes itself (+0x50..+0x3d0): which of its words hold our objects (a copy of
// the current bindings the game's inline code keeps?)
static void bind_scan_ctx() {
    GxContext *c = g_dev ? g_dev->immediate : NULL;
    if (!c) return;
    RState *rs = ctx_rs(c);
    std::string t;
    for (size_t o = 0x50; o + 8 <= 0x3d0; o += 8) {
        uint64_t v = *(const uint64_t *)((const uint8_t *)c + o);
        if (!v) continue;
        const GxObj *x = (const GxObj *)v;
        char b[96] = "";
        if (v > 0x10000 && readable(x, sizeof(GxObj)) && is_ours((GxObj *)x)) {
            if (x->cls == C_SHADER) snprintf(b, sizeof b, " +%zx=shader %016llx%s", o, (unsigned long long)((const GxShader *)x)->hash,
                                             x == rs->st[ST_VS].shader ? "(bound VS)" : x == rs->st[ST_PS].shader ? "(bound PS)" : "");
            else if (x->cls == C_LAYOUT) snprintf(b, sizeof b, " +%zx=layout %p%s", o, (const void *)x, x == rs->layout ? "(bound)" : "");
            else snprintf(b, sizeof b, " +%zx=obj cls %u", o, x->cls);
        }
        t += b;
    }
    hlog("own:   immediate context words holding our objects:%s", t.c_str());
}
static void bind_dump() {
    static const char *kn[] = {"VS", "layout", "execute list", "list done", "draw"};
    uint32_t n = g_bind_n < 64 ? g_bind_n : 64;
    for (uint32_t i = g_bind_n - n; i != g_bind_n; i++) {
        const BindEv &e = g_bind_ring[i & 63];
        uint64_t ra = e.ra >= 0x140000000ull && e.ra < 0x146639000ull ? e.ra - 0x140000000ull : e.ra;
        hlog("own:     [%llu] %s %p%s depth %u from game+0x%llx (%llx)", (unsigned long long)e.frame, kn[e.kind < 5 ? e.kind : 4], e.obj,
             e.kind == 0 && e.obj ? "" : "", e.depth, (unsigned long long)ra, (unsigned long long)e.extra);
    }
}
static void STDMETHODCALLTYPE ctx_set_layout(GxContext *c, GxLayout *l) {
    if (!c->deferred && !g_bind_free) bind_note(1, l, g_list_depth_now() ? g_replay_ra_now : (uint64_t)__builtin_return_address(0), 0, (uint32_t)g_list_depth_now());
    set_ref(ctx_rs(c)->layout, l);
}
static void STDMETHODCALLTYPE ctx_set_vbs(GxContext *c, UINT start, UINT n, GxResource *const *pp, const UINT *strides, const UINT *offs) {
    RState *rs = ctx_rs(c);
    if (dump_capturing())
        hlog("own: dump ev vbs on %p: start %u n %u: %p stride %u off %u (list depth %d)", (void *)c, start, n, pp && n ? (void *)pp[0] : NULL,
             strides && n ? strides[0] : 0u, offs && n ? offs[0] : 0u, g_list_depth_now());
    if (dump_capturing()) {
        uint64_t ra = (uint64_t)__builtin_return_address(0);
        hlog("own: dump ev vbs called from %s%llx", ra >= 0x140000000ull && ra < 0x146639000ull ? "game+" : "",
             (unsigned long long)(ra >= 0x140000000ull && ra < 0x146639000ull ? ra - 0x140000000ull : ra));
    }
    for (UINT i = 0; i < n && start + i < 16; i++) {
        set_ref(rs->vb[start + i], pp ? pp[i] : (GxResource *)NULL);
        rs->vb_stride[start + i] = strides ? strides[i] : 0;
        rs->vb_off[start + i] = offs ? offs[i] : 0;
    }
}
// Halo 5's IASetIndexBuffer: (hardware index format 0 = 16-bit / 1 = 32-bit, buffer, offset)
static void STDMETHODCALLTYPE ctx_set_ib(GxContext *c, UINT fmt, GxResource *b, UINT off) {
    RState *rs = ctx_rs(c);
    set_ref(rs->ib, b);
    rs->ib_fmt = fmt;
    rs->ib_off = off;
}
static void STDMETHODCALLTYPE ctx_set_targets(GxContext *c, UINT n, GxView *const *pp, GxView *dsv) {
    RState *rs = ctx_rs(c);
    for (UINT i = 0; i < 8; i++) set_ref(rs->rtv[i], i < n && pp ? pp[i] : (GxView *)NULL);
    rs->nrtv = n > 8 ? 8 : n;
    set_ref(rs->dsv, dsv);
    if (g_bind_free) return;
    if (rs->rtv[0] && rs->rtv[0]->res && rs->rtv[0]->res->dim == 3) dump_size_seen(rs->rtv[0]->res->t2.Width, rs->rtv[0]->res->t2.Height);
    tex_log("drawn into through", rs->rtv[0], 0);
    if (dump_capturing()) {                       // the frame dump: every render-target binding and where it came from
        char line[512], from[64];
        int m = snprintf(line, sizeof line, "own: dump ev targets on %p (list depth %d): %u:", (void *)c, g_list_depth_now(), n);
        for (UINT i = 0; i < rs->nrtv && m < 400; i++)
            m += snprintf(line + m, sizeof line - m, " rt%u@%llx/%u", i, rs->rtv[i] && rs->rtv[i]->res ? (unsigned long long)rs->rtv[i]->res->addr : 0ull,
                          rs->rtv[i] && rs->rtv[i]->res ? res_format(rs->rtv[i]->res) : 0u);
        where((uint64_t)__builtin_return_address(0), from, sizeof from);
        snprintf(line + m, sizeof line - m, " dsv@%llx from %s", dsv && dsv->res ? (unsigned long long)dsv->res->addr : 0ull, from);
        hlog("%s", line);
    }
}
static void STDMETHODCALLTYPE ctx_set_fast_ib(GxContext *c, UINT fmt, GxResource *b) { ctx_set_ib(c, fmt, b, 0); }
// SOSetTargets(n, buffers, offsets) (slot 38): the stream-output buffers for the draws that follow (gx_so.inl)
static void STDMETHODCALLTYPE ctx_so_targets(GxContext *c, UINT n, GxResource *const *pp, const UINT *offs) {
    RState *rs = ctx_rs(c);
    rs->so_new = 0;
    for (UINT i = 0; i < 4; i++) {
        GxResource *r = i < n && pp ? pp[i] : NULL;
        if (r && !is_ours(r)) r = NULL;
        set_ref(rs->so[i], r);
        rs->so_off[i] = i < n && offs ? offs[i] : 0;
        if (r && rs->so_off[i] != 0xffffffffu) rs->so_new |= 1u << i;
    }
    static volatile int32_t lg;
    if (n && pp && pp[0] && __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8) {
        uint64_t ra = (uint64_t)__builtin_return_address(0);
        GxResource *r = rs->so[0];
        hlog("own: SOSetTargets(%u): %p (%u B, bind %#x, at %llx) offset %d%s, from %s%llx", n, (void *)r, r ? r->bd.ByteWidth : 0u, r ? r->bd.BindFlags : 0u,
             r ? (unsigned long long)r->addr : 0ull, (int)rs->so_off[0], n > 1 && pp[1] ? " and more" : "",
             ra >= 0x140000000ull && ra < 0x146639000ull ? "game+" : "", (unsigned long long)(ra >= 0x140000000ull && ra < 0x146639000ull ? ra - 0x140000000ull : ra));
    }
}
// OMSetRenderTargetsAndUnorderedAccessViews(n, rtvs, dsv, uav start, uav count, uavs, counts) (slot 35, D3D11's
// arguments): 0xffffffff counts keep what is bound. The UAVs are the graphics stages' u0-7.
static void STDMETHODCALLTYPE ctx_om_targets_uavs(GxContext *c, UINT n, GxView *const *pp, GxView *dsv, UINT ustart, UINT nu, GxView *const *ppu, const UINT *) {
    RState *rs = ctx_rs(c);
    if (n != 0xffffffffu) ctx_set_targets(c, n, pp, dsv);
    if (nu != 0xffffffffu) {
        for (UINT i = 0; i < N_UAV; i++) {
            GxView *v = i >= ustart && i - ustart < nu && ppu ? ppu[i - ustart] : NULL;
            set_ref(rs->gfx_uav[i], v);
        }
    }
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 6)
        hlog("own: OMSetRenderTargetsAndUnorderedAccessViews(%u, -, -, %u, %u, %p)", n, ustart, nu, ppu && nu && nu != 0xffffffffu ? (void *)ppu[0] : NULL);
}
static void STDMETHODCALLTYPE ctx_set_blend(GxContext *c, GxState *b, const float *factor, UINT mask) {
    RState *rs = ctx_rs(c);
    set_ref(rs->blend, b);
    for (int i = 0; i < 4; i++) rs->blend_factor[i] = factor ? factor[i] : 1.0f;
    rs->sample_mask = mask;
}
static void STDMETHODCALLTYPE ctx_set_depth(GxContext *c, GxState *d, UINT ref) {
    RState *rs = ctx_rs(c);
    set_ref(rs->depth, d);
    rs->stencil_ref = ref;
}
static void STDMETHODCALLTYPE ctx_set_raster(GxContext *c, GxState *r) { set_ref(ctx_rs(c)->raster, r); }
static void STDMETHODCALLTYPE ctx_set_viewports(GxContext *c, UINT n, const D3D11_VIEWPORT *v) {
    RState *rs = ctx_rs(c);
    rs->nvp = n > 16 ? 16 : n;
    for (UINT i = 0; i < rs->nvp && v; i++) rs->vp[i] = {v[i].TopLeftX, v[i].TopLeftY, v[i].Width, v[i].Height, v[i].MinDepth, v[i].MaxDepth};
}
static void STDMETHODCALLTYPE ctx_set_scissors(GxContext *c, UINT n, const D3D11_RECT *r) {
    RState *rs = ctx_rs(c);
    rs->nsc = n > 16 ? 16 : n;
    for (UINT i = 0; i < rs->nsc && r; i++) rs->sc[i] = {r[i].left, r[i].top, r[i].right, r[i].bottom};
}
// The 0-12 bytes between the 16-byte aligned start of the view at compute slot 0 and the byte offset the game bound it at:
// user data 15, which the rewritten culling shaders add to every address in u0 (shader_rewrite.c). Set at every binding of the
// slot, 0 included. It used to be set only for offsets other than 0: an object whose draw records start their buffer (the
// first one in each new buffer, so one for every area loaded) got the rest of the object before it, and its instance
// counts were written 4-12 bytes on, over the start index, base vertex and start instance of its draws: black
// triangles across the whole room, or the light gone (after mission 1's security switch; 2026-12-12).
// GUARDIANS_UAV_REST=0 (test): as it was.
static void uav_rest(RState *rs, uint32_t rest, bool at_start, const GxView *v) {
    static int always = -1;
    if (always < 0) { char v[8]; always = !(env_get("GUARDIANS_UAV_REST", v, sizeof v) && v[0] == '0'); }
    if (at_start && rs->ud[15] && v && v->res && v->res->dim == 1 && (v->res->bd.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS)) {
        static volatile int32_t n;
        int32_t k = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
        if (k <= 8 || (k & (k - 1)) == 0)
            hlog("own: draw records at the start of their buffer bound after some %u bytes past a 16-byte boundary: %s; %d so far", rs->ud[15],
                 always ? "theirs is 0" : "the rest is KEPT (GUARDIANS_UAV_REST=0)", (int)k);
    }
    if (!at_start || always) rs->ud[15] = rest;
}
static void STDMETHODCALLTYPE ctx_set_uavs(GxContext *c, UINT start, UINT n, GxView *const *pp, const UINT *) {
    RState *rs = ctx_rs(c);
    if (start == 0 && n) uav_rest(rs, 0, true, pp ? pp[0] : NULL);
    for (UINT i = 0; i < n && start + i < N_UAV; i++) { set_ref(rs->uav[start + i], pp ? pp[i] : (GxView *)NULL); rs->uav_off[start + i] = 0; }
}
// CSSetShaderUserData(start, count, values) (slot 253): 16 values per context, read by the
// compute shaders as cb13 (shader_rewrite.c rewrites the console's user-data reads). Halo's GPU culling takes its terrain
// mask this way; the culling bound at an offset gets the 0-12 byte rest as value 15.
static void STDMETHODCALLTYPE ctx_cs_user_data(GxContext *c, UINT start, UINT n, const UINT *vals) {
    if (!vals || start >= 16 || !n) return;
    RState *rs = ctx_rs(c);
    if (n > 16 - start) n = 16 - start;
    memcpy(rs->ud + start, vals, n * 4);
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
        hlog("own: CSSetShaderUserData %u..%u = %08x%s on %p", start, start + n - 1, vals[0], n > 1 ? " ..." : "", (void *)c);
}
// ---- draws, dispatches, clears, copies
// The fast-semantics draws pass their arguments packed two to a register. DrawIndexed: rdx = start index (low 32 bits)
// | index count (high 32 bits), r8 = base vertex; r9 is not an argument.
// Read as D3D11's (count, start, base), the title drew its meshes with count = start, so most draws had no
// indices at all and the rest drew the wrong ranges, and the base vertex came from leftover r9 contents.
// DrawInstanced: rdx = vertex count, r8 = start vertex (low) | start instance (high), r9 = instance count. The high half
// was taken for the start vertex at first, by analogy. It is the start instance: the GPU particles are drawn as 4-vertex
// quads with it, and in 1.2 million such draws it was always inside the batch (first particle, count) that the particles'
// update shader had been given for that emitter. Read the other way round every emitter drew the particles from 0 on -
// other effects' - at its own place: red and orange sheets over the whole screen from the gun's small vents.
// GUARDIANS_INST_HIGH=0 (test): as it was.
// DrawIndexedInstanced: rdx = start index | index count, r8 = start instance | base vertex, r9 = instance count. Which half
// of r8 is which is NOT proven: both were 0 in all of 131,000 calls of a replay. Calls that use one are logged.
static void STDMETHODCALLTYPE ctx_draw(GxContext *c, UINT n, UINT start) {
    if (dump_capturing()) {
        uint64_t ra = (uint64_t)__builtin_return_address(0);
        hlog("own: dump ev Draw(%u, %u) called from %s%llx", n, start, ra >= 0x140000000ull && ra < 0x146639000ull ? "game+" : "",
             (unsigned long long)(ra >= 0x140000000ull && ra < 0x146639000ull ? ra - 0x140000000ull : ra));
    }
    rd_draw(c, DK_DRAW, n, start, 0, 0, 0);
}
// (g_ind_call_ra: gx_render.inl, where the game drew it directly - diagnostic)
static void STDMETHODCALLTYPE ctx_draw_indexed_indirect(GxContext *c, GxResource *args, UINT off) {
    g_ind_call_ra = (uint64_t)__builtin_return_address(0); rd_draw_indirect(c, true, args, off); }
static void STDMETHODCALLTYPE ctx_draw_instanced_indirect(GxContext *c, GxResource *args, UINT off) {
    g_ind_call_ra = (uint64_t)__builtin_return_address(0); rd_draw_indirect(c, false, args, off); }
static void STDMETHODCALLTYPE ctx_draw_indexed(GxContext *c, uint64_t packed, uint64_t base) {
    g_draw_ra_now = (uint64_t)__builtin_return_address(0);
    rd_draw(c, DK_INDEXED, (UINT)(packed >> 32), (UINT)packed, 0, (INT)(uint32_t)base, 0);
}
static void log_draw_registers(GxContext *c, const char *what, uint64_t rdx, uint64_t r8, uint64_t r9) {
    static volatile int32_t n;
    if (r8 && __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 12)
        hlog("own: %s registers: rdx %016llx r8 %016llx r9 %016llx%s", what, (unsigned long long)rdx, (unsigned long long)r8,
             (unsigned long long)r9, c->deferred ? " (deferred)" : "");
}
static void STDMETHODCALLTYPE ctx_draw_instanced(GxContext *c, uint64_t rdx, uint64_t r8, uint64_t r9) {
    g_draw_ra_now = (uint64_t)__builtin_return_address(0);
    static int high_is_instance = -1;
    if (high_is_instance < 0) { char v[8]; high_is_instance = env_get("GUARDIANS_INST_HIGH", v, sizeof v) && v[0] == '0' ? 0 : 1; }
    UINT hi = (UINT)(r8 >> 32), lo = (UINT)r8;
    rd_draw(c, DK_INSTANCED, (UINT)rdx, (UINT)r9, high_is_instance ? lo : hi, (INT)(high_is_instance ? hi : lo), 0);
}
static void STDMETHODCALLTYPE ctx_draw_indexed_instanced(GxContext *c, uint64_t rdx, uint64_t r8, uint64_t r9) {
    log_draw_registers(c, "DrawIndexedInstanced", rdx, r8, r9);
    g_draw_ra_now = (uint64_t)__builtin_return_address(0);
    rd_draw(c, DK_INDEXED_INSTANCED, (UINT)(rdx >> 32), (UINT)r9, (UINT)rdx, (INT)(uint32_t)(r8 >> 32), (UINT)r8);
}
static void STDMETHODCALLTYPE ctx_dispatch(GxContext *c, UINT x, UINT y, UINT z) { g_draw_ra_now = (uint64_t)__builtin_return_address(0); rd_dispatch(c, x, y, z); }
// DispatchIndirect(buffer, byte offset): not packed
static void STDMETHODCALLTYPE ctx_dispatch_indirect(GxContext *c, GxResource *args, UINT off) {
    if (args && is_ours(args) && args->cls == C_RESOURCE) rd_dispatch(c, 0, 0, 0, args, off);
}
static void STDMETHODCALLTYPE ctx_clear_rtv(GxContext *c, GxView *v, const float *color) { rd_clear_rtv(c, v, color); }
static void STDMETHODCALLTYPE ctx_clear_dsv(GxContext *c, GxView *v, UINT flags, FLOAT depth, UINT8 stencil) { rd_clear_dsv(c, v, flags, depth, stencil); }
static void STDMETHODCALLTYPE ctx_clear_uav_uint(GxContext *c, GxView *v, const UINT *values) { rd_clear_uav_uint(c, v, values); }
// WriteGDS(pipe, dword, n, values, flags): the game resets its GDS counters with it each frame (gx_render.inl: rd_write_gds)
static void rd_write_gds(GxContext *c, UINT dword, UINT n, const UINT *vals);
static void STDMETHODCALLTYPE ctx_write_gds(GxContext *c, uint64_t pipe, uint64_t dword, uint64_t n, const UINT *vals, uint64_t flags) {
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 6)
        hlog("own: WriteGDS(%llu, %llu, %llu, %p {%u %u}, %llu)", (unsigned long long)pipe, (unsigned long long)dword, (unsigned long long)n,
             (const void *)vals, vals && n > 0 ? vals[0] : 0u, vals && n > 1 ? vals[1] : 0u, (unsigned long long)flags);
    if (n <= 64) rd_write_gds(c, (UINT)dword, (UINT)n, vals);
}
// FillMemoryWithValue(dst, bytes, value) / CopyMemoryToMemory(dst, src, bytes) (slots 219 / 218):
// title memory, which our buffers either are (placed over it) or copy from (synced by page). Done on
// the CPU when called: the title clears its exposure history this way at start-up (left as it was, the measurement
// pass blended old garbage into the exposure: thousands and inf in its readback, a NaN result, a darker picture).
static void STDMETHODCALLTYPE ctx_fill_memory(GxContext *c, uint8_t *dst, SIZE_T bytes, UINT value) {
    par_settle();
    static volatile int32_t lg;
    bool ok = dst && bytes >= 4 && readable(dst, 1) && readable(dst + bytes - 1, 1);
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 16)
        hlog("own: FillMemoryWithValue %p + %zu = %#x%s", (void *)dst, (size_t)bytes, value, ok ? "" : " (not readable: left)");
    if (!ok) return;
    for (SIZE_T i = 0; i + 4 <= bytes; i += 4) *(UINT *)(dst + i) = value;
    addr_written((uint64_t)dst, bytes);
}
static void STDMETHODCALLTYPE ctx_copy_memory(GxContext *c, uint8_t *dst, const uint8_t *src, SIZE_T bytes) {
    par_settle();
    static volatile int32_t lg;
    bool ok = dst && src && bytes && readable(dst, 1) && readable(dst + bytes - 1, 1) && readable(src, 1) && readable(src + bytes - 1, 1);
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 16)
        hlog("own: CopyMemoryToMemory %p <- %p + %zu%s", (void *)dst, (const void *)src, (size_t)bytes, ok ? "" : " (not readable: left)");
    if (ok) { memmove(dst, src, bytes); addr_written((uint64_t)dst, bytes); }
}
static void STDMETHODCALLTYPE ctx_set_gds_range(GxContext *c, uint64_t a, uint64_t b, uint64_t d) {
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 6)
        hlog("own: SetGDSRange(%llu, %llu, %llu) on the graphics context", (unsigned long long)a, (unsigned long long)b, (unsigned long long)d);
}
static void STDMETHODCALLTYPE ctx_copy_resource(GxContext *c, GxResource *d, GxResource *s) { rd_copy_resource(c, d, s); }
static void STDMETHODCALLTYPE ctx_copy_region(GxContext *c, GxResource *d, UINT dsub, UINT x, UINT y, UINT z, GxResource *s, UINT ssub,
                                              const D3D11_BOX *box) { rd_copy_region(c, d, dsub, x, y, z, s, ssub, box); }
static void STDMETHODCALLTYPE ctx_copy_region1(GxContext *c, GxResource *d, UINT dsub, UINT x, UINT y, UINT z, GxResource *s, UINT ssub,
                                               const D3D11_BOX *box, UINT) { rd_copy_region(c, d, dsub, x, y, z, s, ssub, box); }
static void STDMETHODCALLTYPE ctx_flush(GxContext *c) { if (!c->deferred) rd_flush(); }
static void STDMETHODCALLTYPE ctx_no_op(GxContext *) {}

// ---- fast resources: {u32 header, n x {object, u64 byte offset}} packets (header: count bits 0-7, slot 8-15, stage
// 16-19 (VS HS DS GS PS CS), flags 20-27, kind 28-30; 0x80000000 = NOP). What an entry binds follows from the object:
// a view (SRV / UAV), a sampler, or a buffer (constants, at the offset).
struct PacketKind { uint32_t pattern; uint32_t cls; uint64_t n; };
static PacketKind g_pk[64];
static std::mutex g_pk_lock;
static void packet_census(uint32_t h, uint32_t cls) {
    uint32_t pat = h & 0xfff00000u;
    static uint32_t seen[1024];                   // (a lock per binding was most of this function's time)
    uint32_t &s = seen[((pat >> 20) ^ cls * 73) & 1023], key = pat | cls;
    if (__atomic_load_n(&s, __ATOMIC_RELAXED) == key) return;
    __atomic_store_n(&s, key, __ATOMIC_RELAXED);
    std::lock_guard<std::mutex> l(g_pk_lock);
    for (auto &k : g_pk) {
        if (k.n && k.pattern == pat && k.cls == cls) { k.n++; return; }
        if (!k.n) {
            k = {pat, cls, 1};
            hlog("own: fast-resource packet kind 0x%08x binds %s (first header 0x%08x)", pat,
                 cls == 1 ? "SRVs" : cls == 2 ? "UAVs" : cls == 3 ? "samplers" : cls == 4 ? "constant buffers" : cls == 5 ? "other views" :
                 cls == 7 ? "vertex buffers" : "unknown objects", h);
            return;
        }
    }
}
static void fast_entries(GxContext *c, const uint8_t *p, const uint8_t *end) {
    RState *rs = ctx_rs(c);
    while (p + 4 <= end) {
        uint32_t h = *(const uint32_t *)p;
        uint32_t n = h & 0xff, slot = (h >> 8) & 0xff, st = (h >> 16) & 0xf;
        const uint8_t *e = p + 4;
        if (!(h & 0x80000000u) || e + 16ull * n > end) break;
        if (st == 6) {
            // stage 6: vertex buffers. The game's quad helper (game+0x765050; on the fast path a CE write at 0x7d70)
            // sends {buffer, stride << 48 + (pointer into it - buffer[+0x30])} = stride << 48 + byte offset; the
            // full-screen passes (the bloom's bright pass) bind their quad only this way - left out, no vertices
            for (uint32_t i = 0; i < n && slot + i < 16; i++) {
                GxObj *o = *(GxObj *const *)(e + 16 * i);
                uint64_t v = *(const uint64_t *)(e + 16 * i + 8);
                GxResource *r = o && o->vtbl == g_vt[VT_RESOURCE] ? (GxResource *)o : NULL;
                set_ref(rs->vb[slot + i], r);
                rs->vb_stride[slot + i] = r ? (UINT)(v >> 48) : 0;
                rs->vb_off[slot + i] = r ? (UINT)(v & 0xffffffffffffull) : 0;
                if (dump_capturing()) hlog("own: dump ev packet 0x%08x: VB%u = %p stride %u offset %u", h, slot + i, (void *)r, rs->vb_stride[slot + i], rs->vb_off[slot + i]);
                packet_census(h, 7);
            }
            p = e + 16ull * n;
            continue;
        }
        if (st > 5) { p = e + 16ull * n; continue; }
        for (uint32_t i = 0; i < n; i++) {
            GxObj *o = *(GxObj *const *)(e + 16 * i);
            uint64_t off = *(const uint64_t *)(e + 16 * i + 8);
            uint32_t cls = 6;
            if (!o) cls = 0;
            else if (o->vtbl == g_vt[VT_VIEW]) {
                GxView *v = (GxView *)o;
                if (v->kind == 0) { cls = 1; bind_srv(rs, st, slot + i, v); }
                else if (v->kind == 1) {
                    cls = 2;
                    if (slot + i < N_UAV) {
                        set_ref(rs->uav[slot + i], v);
                        uint32_t uo = (h >> 20 & 0x80) && st == 5 ? (uint32_t)off : 0;
                        const D3D11_UNORDERED_ACCESS_VIEW_DESC *ud = (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)v->desc;
                        if (st == 5 && slot + i == 0) {
                            // the culling's draw records: the view at the 16-byte aligned offset, the rest as user data 15
                            uint32_t m = 0;
                            if (uo && ud->ViewDimension == 1 && (ud->Buffer.Flags & 1)) m = (uint32_t)((ud->Buffer.FirstElement * 4ull + uo) & 15);
                            if (m > uo) m = 0;
                            uav_rest(rs, m, !uo, v);
                            uo -= m;
                        }
                        rs->uav_off[slot + i] = uo;
                    }
                }
                else cls = 5;
            } else if (o->vtbl == g_vt[VT_STATE]) {
                cls = 3;
                if (slot + i < N_SAMP) set_ref(rs->st[st].samp[slot + i], (GxState *)o);
            } else if (o->vtbl == g_vt[VT_RESOURCE]) {
                cls = 4;
                if (slot + i < N_CBV) {
                    bind_cb(rs, (int)st, slot + i, (GxResource *)o, (UINT)off, 4096);
                    if (dump_capturing()) hlog("own: dump ev packet 0x%08x: stage %u cb%u = %p at byte %llu", h, st, slot + i, (void *)o, (unsigned long long)off);
                }
            }
            if (cls) packet_census(h, cls);
        }
        p = e + 16ull * n;
    }
}
static void STDMETHODCALLTYPE ctx_set_fast_resources(GxContext *c, const uint8_t *start, const uint8_t *end) {
    if (start && end > start) fast_entries(c, start, end);
}
// SetFastResourcesFromBatch_Debug(batch, bytes): CE RAM writes {u32 header (low 16 bits: CE offset; bits 16-19: dwords
// - 1), the dwords} - the 16 or 32 bytes copied from an object's +0x20 (ours: +8 is the object); 0x80000000 = NOP.
// Stage blocks start at CS 0x0000, VS 0x1c40, HS 0x2fb0, DS 0x4320, GS 0x5690, PS 0x6a00 (0x1370 bytes each):
// constant buffers at + slot * 16, SRVs at + 0x140 + slot * 32 (samplers / UAVs: learnt from the census below).
static const UINT CE_BASE[6] = {0x1c40, 0x2fb0, 0x4320, 0x5690, 0x6a00, 0x0000};   // VS HS DS GS PS CS
struct CeKind { uint32_t stage, rel, cls; uint64_t n; };
static CeKind g_ce[128];
static std::mutex g_ce_lock;
static void ce_census(uint32_t stage, uint32_t rel, uint32_t cls) {
    uint32_t key_rel = cls == 1 ? 0x140 : cls == 4 ? 0 : rel;          // SRVs / constants: one line per area
    static uint32_t seen[1024];
    uint32_t key = 0x80000000u | stage << 24 | key_rel << 4 | cls;
    uint32_t &s = seen[(key ^ key >> 9) & 1023];
    if (__atomic_load_n(&s, __ATOMIC_RELAXED) == key) return;
    __atomic_store_n(&s, key, __ATOMIC_RELAXED);
    std::lock_guard<std::mutex> l(g_ce_lock);
    for (auto &k : g_ce) {
        if (k.n && k.stage == stage && k.rel == key_rel && k.cls == cls) { k.n++; return; }
        if (!k.n) {
            k = {stage, key_rel, cls, 1};
            hlog("own: batch record: stage %u CE +0x%x holds %s", stage, rel,
                 cls == 1 ? "an SRV" : cls == 2 ? "a UAV" : cls == 3 ? "a sampler" : cls == 4 ? "a buffer (constants)" : cls == 5 ? "another view" : "something not ours");
            return;
        }
    }
}
static void STDMETHODCALLTYPE ctx_set_fast_from_batch(GxContext *c, const uint8_t *batch, UINT bytes) {
    if (!batch || !bytes) return;
    {   // the 64 KiB blocks found readable (the game's command memory: one mapped view each), per thread, looked at again
        // every 120 frames - a VirtualQuery per batch was 7% of the render thread
        static thread_local uint64_t blk[1024];
        static thread_local uint64_t blk_epoch = ~0ull;
        uint64_t epoch = G.frames / 120;
        if (blk_epoch != epoch) { memset(blk, 0, sizeof blk); blk_epoch = epoch; }
        uint64_t b0 = (uint64_t)batch >> 16, b1 = ((uint64_t)batch + bytes - 1) >> 16;
        bool known = b1 - b0 <= 1;
        for (uint64_t k = b0; known && k <= b1; k++) known = blk[(k ^ (k >> 10)) & 1023] == k + 1;
        if (!known) {
            if (!readable(batch, bytes)) return;
            for (uint64_t k = b0; k <= b1 && b1 - b0 <= 1; k++) blk[(k ^ (k >> 10)) & 1023] = k + 1;
        }
    }
    RState *rs = ctx_rs(c);
    const uint8_t *p = batch, *end = batch + bytes;
    while (p + 4 <= end) {
        uint32_t h = *(const uint32_t *)p;
        if (h == 0x80000000u) { p += 4; continue; }
        uint32_t nd = ((h >> 16) & 0xf) + 1, off = h & 0xffff;
        const uint8_t *pay = p + 4;
        p += 4 + 4 * nd;
        if (p > end) break;
        if (off >= 0x7d70 && off < 0x7d70 + 16 * 16 && nd >= 4) {      // vertex buffers (see fast_entries, stage 6)
            uint32_t slot = (off - 0x7d70) / 16;
            uint64_t v = *(const uint64_t *)pay;
            GxObj *o = *(GxObj *const *)(pay + 8);
            GxResource *r = o && is_ours(o) && o->cls == C_RESOURCE ? (GxResource *)o : NULL;
            if (r) v -= r->x20;                       // = stride << 48 + byte offset (game+0x7650b6)
            set_ref(rs->vb[slot], r);
            rs->vb_stride[slot] = r ? (UINT)(v >> 48) : 0;
            rs->vb_off[slot] = r ? (UINT)(v & 0xffffffffffffull) : 0;
            ce_census(6, off - 0x7d70, r ? 4 : 6);
            continue;
        }
        uint32_t st = 5;
        for (uint32_t s = 0; s < 5; s++) if (off >= CE_BASE[s] && off < CE_BASE[s] + 0x1370) st = s;
        uint32_t rel = off - CE_BASE[st];
        GxObj *o = nd >= 4 ? *(GxObj *const *)(pay + 8) : NULL;
        uint32_t cls = 6;
        if (o && is_ours(o) && (o->x28 == (uint64_t)o || o->x38 == (uint64_t)o)) {
            if (o->cls == C_VIEW) {
                GxView *v = (GxView *)o;
                if (v->kind == 0 && rel >= 0x140) { cls = 1; bind_srv(rs, st, (rel - 0x140) / 32, v); }
                else if (v->kind == 1) cls = 2;
                else cls = 5;
            } else if (o->cls == C_STATE) cls = 3;
            else if (o->cls == C_RESOURCE) {
                cls = 4;
                GxResource *r = (GxResource *)o;
                uint32_t slot = rel / 16;
                uint64_t addr = *(const uint64_t *)pay;
                if (rel < 0x140 && slot < N_CBV) {
                    bind_cb(rs, (int)st, slot, r, addr >= r->x20 ? (UINT)(addr - r->x20) : 0, 4096);
                    if (dump_capturing()) hlog("own: dump ev batch 0x%08x: stage %u cb%u = %p at byte %u", h, st, slot, (void *)r, rs->st[st].cb_off[slot]);
                }
            }
        }
        ce_census(st, rel, cls);
        if (cls == 6) {
            static volatile int32_t dumped;
            if (__atomic_add_fetch(&dumped, 1, __ATOMIC_RELAXED) <= 12) {
                const uint32_t *w = (const uint32_t *)pay;
                char line[256];
                int m = snprintf(line, sizeof line, "own: batch record header 0x%08x:", h);
                for (uint32_t i = 0; i < nd && i < 8; i++) m += snprintf(line + m, sizeof line - m, " %08x", w[i]);
                hlog("%s", line);
            }
        }
    }
}

// Resource batches: the game's inline paths write packets at +0x40 up to +0x48 between Begin and End; End reports the
// bytes written (rounded up to 16 with NOP packets 0x80000000) and the packets come back through
// SetFastResourcesFromBatch_Debug.
static void STDMETHODCALLTYPE ctx_begin_batch(GxContext *c, void *buffer, UINT size) {
    c->batch_save_write = c->packet_write;
    c->batch_save_end = c->packet_end;
    c->batch_start = (uint8_t *)buffer;
    c->packet_write = (uint8_t *)buffer;
    c->packet_end = (uint8_t *)buffer + size;
}
static void STDMETHODCALLTYPE ctx_end_batch(GxContext *c, UINT *size_out) {
    uint8_t *cur = c->packet_write, *end = c->packet_end;
    if (cur > end) cur = end;
    UINT used = c->batch_start ? (UINT)(cur - c->batch_start) : 0;
    while ((used & 15) && c->batch_start + used + 4 <= end) { *(uint32_t *)(c->batch_start + used) = 0x80000000u; used += 4; }
    c->packet_write = c->batch_save_write;
    c->packet_end = c->batch_save_end;
    c->batch_start = NULL;
    if (size_out) *size_out = used;
}
static UINT STDMETHODCALLTYPE ctx_get_type(GxContext *c) { return c->deferred ? 1 : 0; }   // D3D11_DEVICE_CONTEXT_IMMEDIATE / DEFERRED
static UINT STDMETHODCALLTYPE ctx_get_flags(GxContext *c) { return c->flags; }

static const size_t CTX_BYTES = 0x4000;
static_assert(sizeof(GxContext) <= 0x1000, "our context fields");
static GxContext *new_context(GxDevice *d, bool deferred, uint32_t flags) {
    // CTX_BYTES, zeroed: the game writes some context fields inline (the XDK's public part of the object) - room
    // for all of them, and ctx_scan reports which ones it wrote
    GxContext *c = (GxContext *)_aligned_malloc(CTX_BYTES, 64);
    memset((void *)c, 0, CTX_BYTES);
    obj_init(c, d, VT_CONTEXT, C_CONTEXT);
    memcpy(c->fast, g_vt[VT_CONTEXT], sizeof c->fast);
    if (deferred) {                              // they record; ExecuteCommandList replays on the immediate context
        c->vtbl = g_vt_def;
        memcpy(c->fast, g_vt_def, sizeof c->fast);
    }
    // +0x390 bit 0: the game's inline fast paths then build {header, object} packets and call SetFastResources_Debug
    // (slot 212) instead of writing GCN descriptors through +0x50 / +0x58 (the header is all zero)
    *(uint32_t *)((uint8_t *)c + 0x390) = 3;   // bit 1: shaders bound through VSSetShader / PSSetShader calls
    c->deferred = deferred;
    c->flags = flags;
    made(c);
    hlog("own: %s context %p", deferred ? "deferred" : "immediate", (void *)c);
    return c;
}

#include "gx_defer.inl"

// ---------------------------------------------------------------------------------------------------------------
// ID3D11DmaEngineContextX: on the CPU, in call order (title memory is CPU memory)
static thread_local std::vector<uint8_t> t_lz;
static HRESULT STDMETHODCALLTYPE dma_lz_decompress(GxDma *m, void *dst, const void *src, UINT size, UINT flags) {
    __atomic_add_fetch(&m->lz, 1, __ATOMIC_RELAXED);
    if (!dst || !src || !size || flags) return E_INVALIDARG;
    if (t_lz.size() < (4u << 20)) t_lz.resize(4u << 20);
    z_stream z;
    memset(&z, 0, sizeof z);
    z.next_in = (Bytef *)src;
    z.avail_in = size;
    int r = inflateInit(&z);
    size_t got = 0;
    while (r == Z_OK) {
        if (got == t_lz.size()) t_lz.resize(t_lz.size() * 2);
        z.next_out = t_lz.data() + got;
        z.avail_out = (uInt)(t_lz.size() - got);
        r = inflate(&z, Z_NO_FLUSH);
        got = t_lz.size() - z.avail_out;
        if (r == Z_BUF_ERROR && z.avail_in == 0) break;
    }
    inflateEnd(&z);
    if (r != Z_STREAM_END) {
        int64_t n = __atomic_add_fetch(&m->lz_fail, 1, __ATOMIC_RELAXED);
        if (n <= 8) hlog("own: LZDecompressMemory %p <- %p+%x failed (zlib %d)", dst, src, size, r);
        return S_OK;                    // as on the console: the status goes to the context, the destination stays
    }
    par_settle();
    memcpy(dst, t_lz.data(), got);
    addr_written((uint64_t)dst, got);
    return S_OK;
}
static volatile int64_t g_dma_tex_copies;          // DMA CopyResource of textures done (dma_copy_resource)
static void STDMETHODCALLTYPE dma_copy_resource(GxDma *m, GxResource *dst, GxResource *src) {
    par_settle();
    __atomic_add_fetch(&m->copies, 1, __ATOMIC_RELAXED);
    if (dump_capturing()) hlog("own: dump ev DMA copy %p <- %p", (void *)dst, (void *)src);
    if (!dst || !src) return;
    size_t n = dst->dim == 1 && src->dim == 1 ? (dst->bd.ByteWidth < src->bd.ByteWidth ? dst->bd.ByteWidth : src->bd.ByteWidth) : 0;
    if (!n) {
        // Textures (2026-12-16): the game's texture streaming moves and fills textures with these copies (mission 1's
        // ending cutscene: Halsey's face textures). Not done before, the destination kept what its memory held - an icy
        // rock on parts of her face for the whole close-up. Two textures of the same description and tiling have the
        // same layout, so the console's DMA engine copies the bytes as they are: so here, then the destination goes up again.
        bool same = dst->dim == src->dim && dst->dim >= 2 && dst->addr && src->addr && dst->tile == src->tile && dst->pitch == src->pitch &&
                    (dst->dim == 3 ? dst->t2.Width == src->t2.Width && dst->t2.Height == src->t2.Height && dst->t2.MipLevels == src->t2.MipLevels &&
                                     dst->t2.ArraySize == src->t2.ArraySize
                     : dst->dim == 4 ? dst->t3.Width == src->t3.Width && dst->t3.Height == src->t3.Height && dst->t3.Depth == src->t3.Depth &&
                                       dst->t3.MipLevels == src->t3.MipLevels
                     : dst->t1.Width == src->t1.Width && dst->t1.MipLevels == src->t1.MipLevels && dst->t1.ArraySize == src->t1.ArraySize);
        uint64_t sd = 0, ss = 0;
        if (same) {
            typedef uint64_t (*size_fn)(void *);
            void *xd = xg_computer(dst), *xs = xg_computer(src);
            if (xd) sd = ((size_fn)(*(void ***)xd)[3])(xd);
            if (xs) ss = ((size_fn)(*(void ***)xs)[3])(xs);
            if (xd) xg_release(xd);
            if (xs) xg_release(xs);
        }
        static volatile int32_t lg;
        if (same && sd && sd == ss) {
            if (src->g && src->g->gpu_written) {         // the GPU drew the source: title memory does not have that
                if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 16)
                    hlog("own: DMA CopyResource of a texture the GPU drew (%llu B at %llx -> %llx): its memory copied as it is", (unsigned long long)sd,
                         (unsigned long long)src->addr, (unsigned long long)dst->addr);
            }
            if (!safe_copy(res_cpu(dst), res_cpu(src), sd)) {
                if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 16)
                    hlog("own: DMA CopyResource of a texture: %llu B at %llx not readable, not copied", (unsigned long long)sd, (unsigned long long)src->addr);
                return;
            }
            addr_written(dst->addr, sd);
            int64_t k = __atomic_add_fetch(&g_dma_tex_copies, 1, __ATOMIC_RELAXED);
            if (k <= 8 || (k & (k - 1)) == 0)
                hlog("own: DMA CopyResource of a texture (%ux%u, %u mips, format %u, tile %u): %llu B %llx -> %llx; %lld so far", dst->dim == 3 ? dst->t2.Width : 0u,
                     dst->dim == 3 ? dst->t2.Height : 0u, dst->dim == 3 ? dst->t2.MipLevels : 0u, dst->dim == 3 ? (unsigned)dst->t2.Format : 0u, dst->tile,
                     (unsigned long long)sd, (unsigned long long)src->addr, (unsigned long long)dst->addr, (long long)k);
            return;
        }
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 16)
            hlog("own: DMA CopyResource not done: dim %u <- %u, %ux%u <- %ux%u, tile %u <- %u, layout %llu <- %llu B", dst->dim, src->dim,
                 dst->dim == 3 ? dst->t2.Width : 0u, dst->dim == 3 ? dst->t2.Height : 0u, src->dim == 3 ? src->t2.Width : 0u, src->dim == 3 ? src->t2.Height : 0u,
                 dst->tile, src->tile, (unsigned long long)sd, (unsigned long long)ss);
        return;
    }
    if (src->g && src->g->gpu_written) {          // the GPU wrote the source: title memory does not have it (yet)
        static volatile int32_t w;
        if (__atomic_add_fetch(&w, 1, __ATOMIC_RELAXED) <= 16)
            hlog("own: DMA copy from a buffer the GPU wrote (%u B at %llx -> %llx, dst usage %u cpu %x)", (unsigned)n,
                 (unsigned long long)src->addr, (unsigned long long)dst->addr, dst->bd.Usage, dst->bd.CPUAccessFlags);
    }
    cb_late_take(dst);
    memcpy(res_cpu(dst), res_cpu(src), n);
    res_mark_dirty(dst);
    if (dst->addr) addr_written(dst->addr, n);
}
static UINT64 STDMETHODCALLTYPE dma_insert_fence(GxDma *m, UINT) { __atomic_add_fetch(&g_fence_ins_dma, 1, __ATOMIC_RELAXED); return new_fence(m->dev, 2); }
static void STDMETHODCALLTYPE dma_submit(GxDma *) {}

// ---------------------------------------------------------------------------------------------------------------
// DXGI: device, adapter, output, factory, swap chain
static HRESULT STDMETHODCALLTYPE dxgidev_query_interface(GxDxgiDevice *o, const GUID *riid, void **out) {
    if (!out) return E_POINTER;
    if (iid_eq(riid, IID_Unknown_) || iid_any(riid, IID_DXGIDevice_, 4)) { obj_addref(o); *out = o; return S_OK; }
    if (iid_any(riid, IID_D3DDevice_, 2)) { obj_addref(o->dev); *out = o->dev; return S_OK; }
    log_iid("IDXGIDevice", riid);
    *out = NULL;
    return E_NOINTERFACE;
}
static HRESULT STDMETHODCALLTYPE dxgidev_get_adapter(GxDxgiDevice *o, void **out) {
    if (!out) return E_INVALIDARG;
    obj_addref(o->dev->adapter);
    *out = o->dev->adapter;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dxgi_get_parent_factory(GxObj *o, const GUID *riid, void **out) {
    if (!out) return E_INVALIDARG;
    if (iid_any(riid, IID_DXGIFactory_, 3)) { obj_addref(o->dev->factory); *out = o->dev->factory; return S_OK; }
    if (iid_any(riid, IID_DXGIAdapter_, 2)) { obj_addref(o->dev->adapter); *out = o->dev->adapter; return S_OK; }
    log_iid("DXGI GetParent", riid);
    *out = NULL;
    return E_NOINTERFACE;
}
static HRESULT STDMETHODCALLTYPE adapter_query_interface(GxAdapter *o, const GUID *riid, void **out) {
    if (!out) return E_POINTER;
    if (iid_eq(riid, IID_Unknown_) || iid_any(riid, IID_DXGIAdapter_, 2)) { obj_addref(o); *out = o; return S_OK; }
    log_iid("IDXGIAdapter", riid);
    *out = NULL;
    return E_NOINTERFACE;
}
static HRESULT STDMETHODCALLTYPE adapter_enum_outputs(GxAdapter *o, UINT i, void **out) {
    if (!out) return E_INVALIDARG;
    if (i) { *out = NULL; return DXGI_ERROR_NOT_FOUND; }
    obj_addref(o->dev->output);
    *out = o->dev->output;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE adapter_get_desc(GxAdapter *, DXGI_ADAPTER_DESC *d) {
    if (!d) return E_INVALIDARG;
    memset(d, 0, sizeof *d);
    wcscpy(d->Description, L"Guardians");
    d->DedicatedVideoMemory = 5ull << 30;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE output_get_desc(GxOutput *, DXGI_OUTPUT_DESC *d) {
    if (!d) return E_INVALIDARG;
    memset(d, 0, sizeof *d);
    wcscpy(d->DeviceName, L"\\\\.\\DISPLAY1");
    d->DesktopCoordinates.right = 1920;
    d->DesktopCoordinates.bottom = 1080;
    d->AttachedToDesktop = TRUE;
    d->Rotation = DXGI_MODE_ROTATION_IDENTITY;
    return S_OK;
}
// GetGammaControlCapabilities: 1025 control points at i / 1024. Halo 5 keeps the positions it is given and builds its
// gamma table on them; when this failed (E_NOTIMPL) it read them from an uninitialized buffer on its stack.
static HRESULT STDMETHODCALLTYPE output_gamma_caps(GxOutput *, DXGI_GAMMA_CONTROL_CAPABILITIES *c) {
    if (!c) return E_INVALIDARG;
    memset(c, 0, sizeof *c);
    c->ScaleAndOffsetSupported = TRUE;
    c->MaxConvertedValue = 1.0f;
    c->MinConvertedValue = 0.0f;
    c->NumGammaControlPoints = 1025;
    for (UINT i = 0; i < 1025; i++) c->ControlPointPositions[i] = (float)i / 1024.0f;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE output_set_gamma(GxOutput *o, const DXGI_GAMMA_CONTROL *g) {
    if (g && readable(g, sizeof *g)) {
        o->gamma = *g;
        const DXGI_RGB *c = g->GammaCurve;
        hlog("own: SetGammaControl: scale %g %g %g, offset %g %g %g; curve 0 %g %g %g, 128 %g, 256 %g, 512 %g, 768 %g, 1024 %g %g %g",
             g->Scale.Red, g->Scale.Green, g->Scale.Blue, g->Offset.Red, g->Offset.Green, g->Offset.Blue, c[0].Red, c[0].Green, c[0].Blue,
             c[128].Red, c[256].Red, c[512].Red, c[768].Red, c[1024].Red, c[1024].Green, c[1024].Blue);
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE output_get_gamma(GxOutput *o, DXGI_GAMMA_CONTROL *g) {
    if (g) *g = o->gamma;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE factory_query_interface(GxFactory *o, const GUID *riid, void **out) {
    if (!out) return E_POINTER;
    if (iid_eq(riid, IID_Unknown_) || iid_any(riid, IID_DXGIFactory_, 3)) { obj_addref(o); *out = o; return S_OK; }
    log_iid("IDXGIFactory", riid);
    *out = NULL;
    return E_NOINTERFACE;
}
static void present_init(GxDevice *d, const DXGI_SWAP_CHAIN_DESC1 *desc);
static HRESULT STDMETHODCALLTYPE factory_create_swapchain_core(GxFactory *f, void *, void *, const DXGI_SWAP_CHAIN_DESC1 *desc, void *, void **out) {
    if (!desc || !out) return E_INVALIDARG;
    GxDevice *d = f->dev;
    GxSwapChain *s = new GxSwapChain();
    obj_init(s, d, VT_SWAPCHAIN, C_SWAPCHAIN);
    s->desc = *desc;
    s->count = desc->BufferCount > 3 ? 3 : desc->BufferCount;
    for (uint32_t i = 0; i < s->count; i++) {
        GxResource *r = new_resource(d, 3);
        r->t2.Width = desc->Width; r->t2.Height = desc->Height; r->t2.MipLevels = 1; r->t2.ArraySize = 1;
        r->t2.Format = desc->Format; r->t2.SampleDesc.Count = 1; r->t2.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        snprintf(r->name, sizeof r->name, "swap chain buffer %u", i);
        r->is_swapchain = true;
        res_publish(r);
        s->buffers[i] = r;
    }
    d->swapchain = s;
    hlog("own: swap chain %ux%u format %u, %u buffers, flags 0x%x", desc->Width, desc->Height, desc->Format, desc->BufferCount, desc->Flags);
    present_init(d, desc);
    *out = made(s);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_get_buffer(GxSwapChain *s, UINT i, const GUID *, void **out) {
    if (!out) return E_INVALIDARG;
    if (i >= s->count) { *out = NULL; return DXGI_ERROR_INVALID_CALL; }
    obj_addref(s->buffers[i]);
    *out = s->buffers[i];
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_get_desc1(GxSwapChain *s, DXGI_SWAP_CHAIN_DESC1 *d) { if (d) *d = s->desc; return S_OK; }

// ---------------------------------------------------------------------------------------------------------------
// D3D12 and the window: a cleared frame per DXGIXPresentArray (skeleton)
struct Presenter {
    HWND hwnd;
    IDXGISwapChain3 *sc;
    ID3D12Resource *bb[3];
    ID3D12DescriptorHeap *rtv;
    UINT rtv_size;
    ID3D12CommandAllocator *alloc[3];
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    UINT64 fv[3], next;
    HANDLE ev;
    bool ok;
    uint64_t frames;
    UINT w, h;                                   // the swap chain's size (the window's client area)
    LONG_PTR style;
    RECT wr;
    bool headless;                               // no window to show frames in: our own back buffers (below)
    UINT hb_i;                                   // headless: the back buffer the next frame goes into
    double hz;                                   // headless: the refresh the frames are paced to
};
static Presenter g_pr;
static volatile uint64_t g_vsync_count, g_vsync_qpc;
static HANDLE g_hl_vs_ev;                        // headless: set at each refresh of the headless clock
void rd_gpu_idle();                              // gx_render.inl: all GPU work done
static std::mutex g_pr_lock;
static BOOL CALLBACK find_game_window(HWND h, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    wchar_t cls[64];
    if (pid == GetCurrentProcessId() && GetClassNameW(h, cls, 64) && !wcscmp(cls, L"Guardians") && IsWindowVisible(h)) {
        *(HWND *)lp = h;
        return FALSE;
    }
    return TRUE;
}
static bool d3d12_init(GxDevice *d) {
    HMODULE m = LoadLibraryExW(L"d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE x = LoadLibraryExW(L"dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    typedef HRESULT (WINAPI *create_t)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    typedef HRESULT (WINAPI *factory_t)(UINT, REFIID, void **);
    create_t create = m ? (create_t)(void *)GetProcAddress(m, "D3D12CreateDevice") : NULL;
    factory_t fac = x ? (factory_t)(void *)GetProcAddress(x, "CreateDXGIFactory2") : NULL;
    if (!create || !fac) { hlog("own: d3d12.dll / dxgi.dll missing"); return false; }
    HRESULT hr = fac(0, __uuidof(IDXGIFactory4), (void **)&d->dxgi_factory);
    if (FAILED(hr)) { hlog("own: CreateDXGIFactory2 hr=0x%08lx", (unsigned long)hr); return false; }
    // GUARDIANS_D3D_DEBUG=1: the D3D12 debug layer (needs the Graphics Tools feature); 2: also GPU-based validation.
    // Its messages go to the log (capped).
    char dbg[8] = {};
    int debug = env_get("GUARDIANS_D3D_DEBUG", dbg, sizeof dbg) ? dbg[0] - '0' : 0;
    if (debug > 0) {
        typedef HRESULT (WINAPI *getdbg_t)(REFIID, void **);
        getdbg_t getdbg = (getdbg_t)(void *)GetProcAddress(m, "D3D12GetDebugInterface");
        ID3D12Debug1 *dl = NULL;
        if (getdbg && SUCCEEDED(getdbg(__uuidof(ID3D12Debug1), (void **)&dl)) && dl) {
            dl->EnableDebugLayer();
            if (debug >= 2) dl->SetEnableGPUBasedValidation(TRUE);
            dl->Release();
            hlog("own: D3D12 debug layer on%s", debug >= 2 ? ", GPU-based validation on" : "");
        } else hlog("own: D3D12 debug layer not available (Graphics Tools feature missing?)");
    }
    {   // DRED: breadcrumbs and page faults, read when the device is lost (device_lost_report). GUARDIANS_DRED=0: off;
        // GUARDIANS_DRED_MARKS=1: a marker before every draw / dispatch (its number and shaders)
        char dv[8] = {};
        bool on = !(env_get("GUARDIANS_DRED", dv, sizeof dv) && dv[0] == '0');
        char mv[8] = {};
        g_dred_marks = env_get("GUARDIANS_DRED_MARKS", mv, sizeof mv) && mv[0] == '1';
        typedef HRESULT (WINAPI *getdbg_t)(REFIID, void **);
        getdbg_t getdbg = (getdbg_t)(void *)GetProcAddress(m, "D3D12GetDebugInterface");
        ID3D12DeviceRemovedExtendedDataSettings1 *ds = NULL;
        if (on && getdbg && SUCCEEDED(getdbg(__uuidof(ID3D12DeviceRemovedExtendedDataSettings1), (void **)&ds)) && ds) {
            ds->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            ds->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            if (g_dred_marks) ds->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            ds->Release();
            hlog("own: DRED on (breadcrumbs, page faults%s)", g_dred_marks ? ", a marker per draw" : "");
        } else if (on) hlog("own: DRED not available");
    }
    // The adapter (2026-11-27): the fastest GPU, not Windows' default one. The default is the adapter of the main
    // display, which on a PC with an integrated GPU (this one's Ryzen Radeon; hybrid laptops) can be the slow one -
    // and a test run started outside the desktop (SSH, session 0) got the Radeon: 60 ms of GPU per title frame.
    // GUARDIANS_ADAPTER=<n> picks the n-th adapter of the high-performance order, or one whose name contains the text.
    {
        IDXGIFactory6 *f6 = NULL;
        d->dxgi_factory->QueryInterface(__uuidof(IDXGIFactory6), (void **)&f6);
        char want[64] = {};
        bool have_want = env_get("GUARDIANS_ADAPTER", want, sizeof want) && want[0];
        bool want_index = have_want && want[0] >= '0' && want[0] <= '9';
        IDXGIAdapter1 *pick = NULL;
        for (UINT i = 0; ; i++) {
            IDXGIAdapter1 *a = NULL;
            HRESULT he = f6 ? f6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1), (void **)&a)
                            : d->dxgi_factory->EnumAdapters1(i, &a);
            if (FAILED(he) || !a) break;
            DXGI_ADAPTER_DESC1 ad = {};
            a->GetDesc1(&ad);
            char name[128] = {};
            WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof name - 1, NULL, NULL);
            LARGE_INTEGER drv = {};
            a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv);   // the user-mode driver version
            bool soft = (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            bool take = false;
            if (!pick && !soft) {
                if (!have_want) take = true;
                else if (want_index) take = (UINT)atoi(want) == i;
                else { std::string n = name, w = want; for (auto &c : n) c = (char)tolower((unsigned char)c); for (auto &c : w) c = (char)tolower((unsigned char)c);
                       take = n.find(w) != std::string::npos; }
            }
            hlog("[gpu] adapter %u: %s, vendor %04x device %04x, %llu MiB own memory, %llu MiB shared, driver %u.%u.%u.%u%s%s", i, name,
                 ad.VendorId, ad.DeviceId, (unsigned long long)(ad.DedicatedVideoMemory >> 20), (unsigned long long)(ad.SharedSystemMemory >> 20),
                 (unsigned)HIWORD(drv.HighPart), (unsigned)LOWORD(drv.HighPart), (unsigned)HIWORD(drv.LowPart), (unsigned)LOWORD(drv.LowPart),
                 soft ? " (software)" : "", take ? " <- used" : "");
            if (take) pick = a; else a->Release();
        }
        if (f6) f6->Release();
        if (have_want && !pick) hlog("[gpu] GUARDIANS_ADAPTER=%s matches no adapter: Windows' default one", want);
        hr = create(pick, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&d->d3d);
        if (FAILED(hr) && pick) {
            hlog("[gpu] D3D12CreateDevice on the chosen adapter hr=0x%08lx: Windows' default adapter instead", (unsigned long)hr);
            hr = create(NULL, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&d->d3d);
        }
        if (pick) pick->Release();
    }
    if (FAILED(hr)) { hlog("own: D3D12CreateDevice hr=0x%08lx", (unsigned long)hr); return false; }
    if (debug > 0) {
        ID3D12InfoQueue1 *iq = NULL;
        if (SUCCEEDED(d->d3d->QueryInterface(__uuidof(ID3D12InfoQueue1), (void **)&iq)) && iq) {
            struct Cb {
                static void __stdcall f(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, const char *text, void *) {
                    static volatile int32_t ne, nw;
                    if (sev > D3D12_MESSAGE_SEVERITY_WARNING) return;
                    bool err = sev <= D3D12_MESSAGE_SEVERITY_ERROR;
                    // errors and warnings counted apart: the title's warnings (clear values, short VBs) filled the log
                    int32_t k = __atomic_add_fetch(err ? &ne : &nw, 1, __ATOMIC_RELAXED), cap = err ? 400 : 40;
                    if (k <= cap) hlog("own: [d3d12 %s %d] %s", err ? "error" : "warning", (int)id, text);
                    else if (k == cap + 1) hlog("own: [d3d12] further %s not logged", err ? "errors" : "warnings");
                }
            };
            DWORD cookie = 0;
            iq->RegisterMessageCallback(Cb::f, D3D12_MESSAGE_CALLBACK_FLAG_NONE, NULL, &cookie);
            iq->Release();
        } else hlog("own: D3D12 info queue 1 not available: debug messages not logged");
    }
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = d->d3d->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&d->queue);
    if (FAILED(hr)) { hlog("own: CreateCommandQueue hr=0x%08lx", (unsigned long)hr); return false; }
    LUID l = d->d3d->GetAdapterLuid();
    hlog("own: D3D12 device %p (adapter LUID %08lx:%08lx), direct queue %p", (void *)d->d3d, (unsigned long)l.HighPart,
         (unsigned long)l.LowPart, (void *)d->queue);
    return true;
}
// The player's HDR settings: data\guardians.ini (UTF-16), [title-0d174c79] hdr=on, and
// [launcher] hdr_paper_white / hdr_peak / hdr_black (nits). GUARDIANS_HDR=0 / 1 overrides hdr=.
static int g_hdr = -1;
static float g_hdr_paper = 200, g_hdr_peak = 1000, g_hdr_black = 0;
bool gx_output_hdr_settings(float *paper, float *peak, float *black) {
    if (g_hdr < 0) {
        g_hdr = 0;
        wchar_t path[MAX_PATH + 64];
        swprintf(path, sizeof path / sizeof *path, L"%lsdata\\guardians.ini", g_dir);
        FILE *f = _wfopen(path, L"rb");
        std::string text;
        if (f) {
            std::vector<wchar_t> w;
            wchar_t ch;
            while (fread(&ch, 2, 1, f) == 1) w.push_back(ch);
            fclose(f);
            for (wchar_t c : w) if (c != 0xfeff && c < 128) text += (char)c;
        }
        std::string section;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t e = text.find('\n', pos);
            std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
            pos = e == std::string::npos ? text.size() : e + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty() && line[0] == '[') { section = line; continue; }
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (section == "[title-0d174c79]" && k == "hdr") g_hdr = v == "on" ? 1 : 0;
            if (section == "[launcher]" && k == "hdr_paper_white") g_hdr_paper = (float)atof(v.c_str());
            if (section == "[launcher]" && k == "hdr_peak") g_hdr_peak = (float)atof(v.c_str());
            if (section == "[launcher]" && k == "hdr_black") g_hdr_black = (float)atof(v.c_str());
        }
        char ev[8] = {};
        if (env_get("GUARDIANS_HDR", ev, sizeof ev) && ev[0]) g_hdr = ev[0] == '1';
        if (g_hdr_paper < 10) g_hdr_paper = 10;
        hlog("own: settings: hdr %s, paper white %g, peak %g, black %g (%ls)", g_hdr ? "on" : "off", g_hdr_paper, g_hdr_peak, g_hdr_black,
             f ? L"guardians.ini" : L"no guardians.ini");
    }
    if (paper) *paper = g_hdr_paper;
    if (peak) *peak = g_hdr_peak;
    if (black) *black = g_hdr_black;
    return g_hdr == 1;
}
// HDR10 on the swap chain with hdr=on (windowed too); set again after a resize
static void present_color_space() {
    if (!g_pr.sc || !gx_output_hdr_settings(NULL, NULL, NULL)) return;
    UINT sup = 0;
    g_pr.sc->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &sup);
    HRESULT hc = g_pr.sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    IDXGISwapChain4 *sc4 = NULL;
    HRESULT hm = E_NOINTERFACE;
    if (SUCCEEDED(g_pr.sc->QueryInterface(__uuidof(IDXGISwapChain4), (void **)&sc4)) && sc4) {
        DXGI_HDR_METADATA_HDR10 md = {};
        md.RedPrimary[0] = 34000; md.RedPrimary[1] = 16000; md.GreenPrimary[0] = 13250; md.GreenPrimary[1] = 34500;   // BT.709 in BT.2020
        md.BluePrimary[0] = 7500; md.BluePrimary[1] = 3000; md.WhitePoint[0] = 15635; md.WhitePoint[1] = 16450;
        md.MaxMasteringLuminance = (UINT)g_hdr_peak;
        md.MinMasteringLuminance = (UINT)(g_hdr_black * 10000.0f);
        md.MaxContentLightLevel = (UINT16)(g_hdr_peak < 65535 ? g_hdr_peak : 65535);
        md.MaxFrameAverageLightLevel = (UINT16)g_hdr_paper;
        hm = sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof md, &md);
        sc4->Release();
    }
    static volatile int32_t lg;
    if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 4)
        hlog("own: swap chain colour space HDR10 (ST 2084, BT.2020): support %#x, set hr=0x%08lx, metadata hr=0x%08lx", sup, (unsigned long)hc,
             (unsigned long)hm);
}
// The window changed size (fullscreen, a resize): the swap chain follows (all GPU work done first)
static void present_follow_window() {
    if (g_pr.headless) return;
    RECT cr = {};
    if (!GetClientRect(g_pr.hwnd, &cr)) return;
    UINT w = (UINT)(cr.right - cr.left), h = (UINT)(cr.bottom - cr.top);
    LONG_PTR st = GetWindowLongPtrW(g_pr.hwnd, GWL_STYLE);
    RECT wr = {};
    GetWindowRect(g_pr.hwnd, &wr);
    if (st != g_pr.style || memcmp(&wr, &g_pr.wr, sizeof wr)) {
        g_pr.style = st; g_pr.wr = wr;
        static volatile int32_t lg;
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 20)
            hlog("own: game window now %ldx%ld at %ld,%ld, style %llx; client %ux%u", wr.right - wr.left, wr.bottom - wr.top, wr.left, wr.top,
                 (unsigned long long)st, w, h);
    }
    if (!w || !h || (w == g_pr.w && h == g_pr.h)) return;
    dw_drain();                                   // the worker done with the back buffers
    rd_gpu_idle();
    for (UINT i = 0; i < 3; i++) {
        if (g_pr.fence->GetCompletedValue() < g_pr.fv[i]) { g_pr.fence->SetEventOnCompletion(g_pr.fv[i], g_pr.ev); WaitForSingleObject(g_pr.ev, 2000); }
        if (g_pr.bb[i]) { g_pr.bb[i]->Release(); g_pr.bb[i] = NULL; }
    }
    HRESULT hr = g_pr.sc->ResizeBuffers(3, w, h, DXGI_FORMAT_R10G10B10A2_UNORM, 0);
    for (UINT i = 0; i < 3; i++) {
        g_pr.sc->GetBuffer(i, __uuidof(ID3D12Resource), (void **)&g_pr.bb[i]);
        D3D12_CPU_DESCRIPTOR_HANDLE hnd = g_pr.rtv->GetCPUDescriptorHandleForHeapStart();
        hnd.ptr += i * g_pr.rtv_size;
        if (g_pr.bb[i]) g_dev->d3d->CreateRenderTargetView(g_pr.bb[i], NULL, hnd);
    }
    present_color_space();
    hlog("own: swap chain resized %ux%u -> %ux%u: hr=0x%08lx", g_pr.w, g_pr.h, w, h, (unsigned long)hr);
    g_pr.w = w; g_pr.h = h;
}
// Headless (2026-11-27): a run with no window on a desktop - a test started over SSH runs in session 0, where the
// host's window is never visible and DWM does not run, so no swap chain can show anything. Without frames the game's
// thread waited forever on fences behind a present that never happened. Here the frames go into three back buffers of
// our own, are "presented" by advancing to the next one, and are paced to GUARDIANS_HEADLESS_HZ (default 120) by the
// vblank thread's timer. Everything else (the output pass, screenshots, marks, frame dumps, the input replay's phase
// changes) works as with a window.
static void present_init_headless(GxDevice *d, const DXGI_SWAP_CHAIN_DESC1 *desc, const char *why) {
    char v[16] = {};
    g_pr.hz = env_get("GUARDIANS_HEADLESS_HZ", v, sizeof v) ? atof(v) : 120.0;
    if (g_pr.hz < 10 || g_pr.hz > 1000) g_pr.hz = 120.0;
    g_pr.w = desc->Width ? desc->Width : 1920;
    g_pr.h = desc->Height ? desc->Height : 1080;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    d->d3d->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&g_pr.rtv);
    g_pr.rtv_size = d->d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = g_pr.w; rd.Height = g_pr.h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (UINT i = 0; i < 3; i++) {
        // D3D12_RESOURCE_STATE_COMMON is D3D12_RESOURCE_STATE_PRESENT: the barriers are the swap chain's
        HRESULT hr = d->d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource),
                                                     (void **)&g_pr.bb[i]);
        if (FAILED(hr)) { hlog("own: headless back buffer %u: hr=0x%08lx - frames are not shown", i, (unsigned long)hr); return; }
        D3D12_CPU_DESCRIPTOR_HANDLE hnd = g_pr.rtv->GetCPUDescriptorHandleForHeapStart();
        hnd.ptr += i * g_pr.rtv_size;
        d->d3d->CreateRenderTargetView(g_pr.bb[i], NULL, hnd);
        d->d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&g_pr.alloc[i]);
    }
    d->d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pr.alloc[0], NULL, __uuidof(ID3D12GraphicsCommandList), (void **)&g_pr.list);
    g_pr.list->Close();
    d->d3d->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&g_pr.fence);
    g_pr.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_hl_vs_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_pr.headless = true;
    g_pr.ok = true;
    hlog("own: headless (%s): frames go into %ux%u back buffers of our own, paced to %.0f Hz; nothing is shown", why, g_pr.w, g_pr.h, g_pr.hz);
}
static void present_init(GxDevice *d, const DXGI_SWAP_CHAIN_DESC1 *desc) {
    std::lock_guard<std::mutex> g(g_pr_lock);
    if (g_pr.ok || !d->d3d) return;
    HWND h = NULL;
    char hv[16] = {};
    bool want_headless = env_get("GUARDIANS_HEADLESS", hv, sizeof hv) && hv[0] == '1';
    for (int i = 0; i < 50 && !h && !want_headless; i++) { EnumWindows(find_game_window, (LPARAM)&h); if (!h) Sleep(20); }
    if (!h) { present_init_headless(d, desc, want_headless ? "GUARDIANS_HEADLESS=1" : "no visible game window (class Guardians)"); return; }
    g_pr.hwnd = h;
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    RECT cr = {};
    GetClientRect(h, &cr);
    // the window's client area (fullscreen: the whole monitor); the output pass fits the title's 1920x1080 into it
    sd.Width = cr.right > cr.left ? (UINT)(cr.right - cr.left) : desc->Width;
    sd.Height = cr.bottom > cr.top ? (UINT)(cr.bottom - cr.top) : desc->Height;
    g_pr.w = sd.Width; g_pr.h = sd.Height;
    g_pr.style = GetWindowLongPtrW(h, GWL_STYLE);
    GetWindowRect(h, &g_pr.wr);
    hlog("own: game window %p: %ldx%ld at %ld,%ld, style %llx; client %ux%u", (void *)h, g_pr.wr.right - g_pr.wr.left, g_pr.wr.bottom - g_pr.wr.top,
         g_pr.wr.left, g_pr.wr.top, (unsigned long long)g_pr.style, sd.Width, sd.Height);
    sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1 *sc1 = NULL;
    HRESULT hr = d->dxgi_factory->CreateSwapChainForHwnd(d->queue, h, &sd, NULL, NULL, &sc1);
    if (FAILED(hr)) { hlog("own: CreateSwapChainForHwnd(%p) hr=0x%08lx - frames are not shown", (void *)h, (unsigned long)hr); return; }
    sc1->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&g_pr.sc);
    present_color_space();
    // the window is the host's: DXGI must not resize it, switch modes on Alt+Enter or touch its activation
    d->dxgi_factory->MakeWindowAssociation(h, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_PRINT_SCREEN);
    sc1->Release();
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    d->d3d->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&g_pr.rtv);
    g_pr.rtv_size = d->d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; i < 3; i++) {
        g_pr.sc->GetBuffer(i, __uuidof(ID3D12Resource), (void **)&g_pr.bb[i]);
        D3D12_CPU_DESCRIPTOR_HANDLE hnd = g_pr.rtv->GetCPUDescriptorHandleForHeapStart();
        hnd.ptr += i * g_pr.rtv_size;
        d->d3d->CreateRenderTargetView(g_pr.bb[i], NULL, hnd);
        d->d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&g_pr.alloc[i]);
    }
    d->d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pr.alloc[0], NULL, __uuidof(ID3D12GraphicsCommandList), (void **)&g_pr.list);
    g_pr.list->Close();
    d->d3d->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&g_pr.fence);
    g_pr.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_pr.ok = true;
    hlog("own: presenting on window %p (%ux%u)", (void *)h, sd.Width, sd.Height);
}
// The worker's side of presenting (gx_dlist_worker.inl plays these): the back buffer is the swap chain's current one
// when the frame's list is played; it is presented behind that list.
static uint64_t g_vb_presents, g_vb_missed, g_vb_nostats;   // the display: frames shown, refreshes that repeated one
static HANDLE g_pw_ev;
static UINT g_pw_i;
static void pw_wait_bb(UINT i) {
    if (g_pr.fence->GetCompletedValue() >= g_pr.fv[i]) return;
    if (!g_pw_ev) g_pw_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_pr.fence->SetEventOnCompletion(g_pr.fv[i], g_pw_ev);
    WaitForSingleObject(g_pw_ev, 1000);
}
// GUARDIANS_LUMA=1 (diagnostic): how bright every shown frame is, from a 16 x 9 grid of its pixels copied into a
// readback buffer with the frame and read when that back buffer comes round again (its fence passed). A frame much
// brighter than the running average is logged ("[luma]"), and once a second the average, the brightest frame and how
// many frames stood out - short full-screen flashes show up here without screenshots.
static const int LUMA_GX = 16, LUMA_GY = 9, LUMA_N = LUMA_GX * LUMA_GY;
static struct { int on = -1; ID3D12Resource *rb; const uint8_t *map; bool pending[3]; double t[3]; uint64_t frame[3]; } g_luma;
static void luma_read(UINT i) {
    if (g_luma.on < 1 || !g_luma.pending[i]) return;
    g_luma.pending[i] = false;
    const uint8_t *p = g_luma.map + (size_t)i * LUMA_N * 512;
    double sum = 0, wsum = 0;
    for (int k = 0; k < LUMA_N; k++) {
        uint32_t v;
        memcpy(&v, p + (size_t)k * 512, 4);
        sum += (double)((v & 1023) + ((v >> 10) & 1023) + ((v >> 20) & 1023)) / (3.0 * 1023.0);
        wsum += ((double)(v & 1023) - (double)((v >> 20) & 1023)) / 1023.0;   // warmth: red minus blue
    }
    double m = sum / LUMA_N, warm = wsum / LUMA_N, t = g_luma.t[i];
    // GUARDIANS_LUMA_WARM=1: a frame stands out by a jump in warmth (red minus blue: an orange or yellow wash) instead
    static int warm_mode = -1;
    if (warm_mode < 0) { char v[8]; warm_mode = env_get("GUARDIANS_LUMA_WARM", v, sizeof v) && v[0] == '1' ? 1 : 0; }
    static double whist[60];
    static int whn;
    double wmed = warm;
    if (whn >= 60) { double s[60]; memcpy(s, whist, sizeof s); std::nth_element(s, s + 30, s + 60); wmed = s[30]; }
    whist[whn++ % 60] = warm;
    // a frame stands out when it is much brighter than the median of the 60 frames before it
    static double hist[60], sec_t, sec_sum, sec_max;
    static int hn, sec_n, sec_bright, lines;
    static std::string vals;
    double med = m;
    if (hn >= 60) {
        double s[60];
        memcpy(s, hist, sizeof s);
        std::nth_element(s, s + 30, s + 60);
        med = s[30];
    }
    hist[hn++ % 60] = m;
    static bool was_bright;
    static double shot_t = -10;
    static int shots;
    bool is_bright = hn > 60 && m > med + 0.12 && m > med * 1.3, is_warm = whn > 60 && warm > wmed + 0.05 && warm > 0.03;
    bool bright = warm_mode ? is_warm : g_luma.on == 1 ? is_bright || is_warm : is_bright;
    if (bright) {
        sec_bright++;
        if (lines++ < 3000) hlog("own: [luma] %.3f s: frame brightness %.3f (the last half second's median %.3f), warmth %.3f (median %.3f)", t, m, med, warm, wmed);
        // the start of a bright run: a screenshot of the next presented frame (a few frames on: still inside most flashes)
        static double dump_after = -2;
        static int run_len;
        run_len = was_bright ? run_len + 1 : 1;
        if (dump_after < -1) { char v[16]; dump_after = env_get("GUARDIANS_LUMA_DUMP", v, sizeof v) ? atof(v) : -1; }
        if (run_len == 4 && dump_after >= 0 && t >= dump_after) {   // (a run 4 frames long: likely still on when the dump comes)
            dump_after = -1;                      // once
            InterlockedExchange(&g_luma_dump_req, 1);
            hlog("own: [luma] %.3f s: a frame dump of the next frame asked for (this is frame %llu, the game is at %llu)", t,
                 (unsigned long long)g_luma.frame[i], (unsigned long long)G.frames);
        } else if (g_luma.on == 2 && !was_bright && t - shot_t >= 3 && shots < 12) {
            shot_t = t;
            shots++;
            std::wstring dir = std::wstring(g_dir) + L"data\\logs\\luma";
            CreateDirectoryW(dir.c_str(), NULL);
            char nm[48];
            snprintf(nm, sizeof nm, "flash-%.1fs", t);
            gx_shot_request(dir.c_str(), nm);
        }
    }
    // a bright run that just ended: what was drawn in it (fsl_report, gx_render.inl)
    static uint64_t run0, run1;
    static int reports;
    if (bright && !was_bright) run0 = g_luma.frame[i];
    if (bright) run1 = g_luma.frame[i];
    if (g_luma.on == 2 && !bright && was_bright && reports < 20) { reports++; fsl_report(run0, run1); }
    was_bright = bright;
    sec_sum += m; sec_n++;
    if (m > sec_max) sec_max = m;
    char v[8];
    snprintf(v, sizeof v, " %d", (int)(m * 100 + 0.5));
    vals += v;
    if (t - sec_t >= 1.0) {
        if (g_luma.on == 2) hlog("own: luma: %d frames, average %.3f, brightest %.3f, %d standing out; frames (x100):%s", sec_n, sec_n ? sec_sum / sec_n : 0.0,
             sec_max, sec_bright, vals.c_str());
        sec_t = t; sec_sum = 0; sec_max = 0; sec_n = 0; sec_bright = 0;
        vals.clear();
    }
}
static void luma_copy(ID3D12GraphicsCommandList *l, ID3D12Resource *src, UINT i) {
    if (g_luma.on < 0) {
        char v[8];
        g_luma.on = env_get("GUARDIANS_LUMA", v, sizeof v) ? atoi(v) : 0;   // 1: flash frames logged; 2: also every frame's value, the
        if (g_luma.on < 0 || g_luma.on > 2) g_luma.on = 0;                    // shaders of each flash and screenshots (tests)
        if (g_luma.on) {
            D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
            D3D12_RESOURCE_DESC bd = {};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 3ull * LUMA_N * 512; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            void *m = NULL;
            if (FAILED(g_dev->d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource),
                                                           (void **)&g_luma.rb)) || FAILED(g_luma.rb->Map(0, NULL, &m)) || !m) g_luma.on = 0;
            else { g_luma.map = (const uint8_t *)m; hlog("own: luma: every shown frame's brightness measured (GUARDIANS_LUMA)"); }
        }
    }
    if (g_luma.on < 1) return;
    D3D12_RESOURCE_DESC sd = src->GetDesc();
    if (sd.Format != DXGI_FORMAT_R10G10B10A2_UNORM || sd.Width < LUMA_GX * 2 || sd.Height < LUMA_GY * 2) return;
    D3D12_TEXTURE_COPY_LOCATION s = {}, d = {};
    s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
    d.pResource = g_luma.rb; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Footprint = {DXGI_FORMAT_R10G10B10A2_UNORM, 1, 1, 1, 256};
    for (int k = 0; k < LUMA_N; k++) {
        UINT x = (UINT)((k % LUMA_GX) * 2 + 1) * (UINT)sd.Width / (LUMA_GX * 2), y = (UINT)((k / LUMA_GX) * 2 + 1) * sd.Height / (LUMA_GY * 2);
        D3D12_BOX b = {x, y, 0, x + 1, y + 1, 1};
        d.PlacedFootprint.Offset = ((uint64_t)i * LUMA_N + k) * 512;
        l->CopyTextureRegion(&d, 0, 0, 0, &s, &b);
    }
    g_luma.pending[i] = true;
    g_luma.t[i] = now_s();
    g_luma.frame[i] = g_bb_frame;
}
static void pw_backbuffer_copy(ID3D12GraphicsCommandList *l, ID3D12Resource *src) {
    UINT i = g_pr.headless ? g_pr.hb_i : g_pr.sc->GetCurrentBackBufferIndex();
    g_pw_i = i;
    pw_wait_bb(i);
    luma_read(i);                                 // (GUARDIANS_LUMA: the last frame through this back buffer)
    ID3D12Resource *bb = g_pr.bb[i];
    if (!bb || !src) return;
    D3D12_RESOURCE_DESC sd = src->GetDesc(), bd = bb->GetDesc();
    if (sd.Width != bd.Width || sd.Height != bd.Height || sd.Format != bd.Format) {   // (a size in between: this frame not shown)
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 4)
            hlog("own: frame %llux%u fmt %u not copied to the %llux%u fmt %u back buffer", (unsigned long long)sd.Width, sd.Height, (unsigned)sd.Format,
                 (unsigned long long)bd.Width, bd.Height, (unsigned)bd.Format);
        return;
    }
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    l->ResourceBarrier(1, &b);
    l->CopyResource(bb, src);
    luma_copy(l, src, i);                         // (GUARDIANS_LUMA)
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    l->ResourceBarrier(1, &b);
}
static void pw_backbuffer_clear(ID3D12GraphicsCommandList *l, const FLOAT c[4]) {
    UINT i = g_pr.headless ? g_pr.hb_i : g_pr.sc->GetCurrentBackBufferIndex();
    g_pw_i = i;
    pw_wait_bb(i);
    if (!g_pr.bb[i]) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_pr.bb[i]; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    l->ResourceBarrier(1, &b);
    D3D12_CPU_DESCRIPTOR_HANDLE hnd = g_pr.rtv->GetCPUDescriptorHandleForHeapStart();
    hnd.ptr += i * g_pr.rtv_size;
    l->ClearRenderTargetView(hnd, c, 0, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    l->ResourceBarrier(1, &b);
}
static void pw_present_headless(UINT sync) {
    g_pr.fv[g_pw_i] = ++g_pr.next;
    g_dev->queue->Signal(g_pr.fence, g_pr.fv[g_pw_i]);
    g_pr.hb_i = (g_pw_i + 1) % 3;
    g_vb_presents++;
    // a synced present waits for the next refresh of the headless clock (vblank_thread), as a full swap chain does
    if (sync) {
        uint64_t c = g_vsync_count;
        for (int i = 0; i < 20 && g_vsync_count == c; i++) {
            if (g_hl_vs_ev) WaitForSingleObject(g_hl_vs_ev, 10); else Sleep(1);
        }
    }
}
static void pw_present(UINT sync) {
    if (!g_pr.ok) return;
    if (g_pr.headless) { pw_present_headless(sync); return; }
    HRESULT hr = g_pr.sc->Present(sync ? 1 : 0, 0);
    if (FAILED(hr)) {
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 4) hlog("own: Present hr=0x%08lx", (unsigned long)hr);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) device_lost_report("Present");
    }
    g_pr.fv[g_pw_i] = ++g_pr.next;
    g_dev->queue->Signal(g_pr.fence, g_pr.fv[g_pw_i]);
    // refreshes the display showed no new frame for (a frame shown twice): from the swap chain's own statistics
    DXGI_FRAME_STATISTICS st = {};
    static UINT lp, lr;
    if (SUCCEEDED(g_pr.sc->GetFrameStatistics(&st))) {
        if (lp && st.PresentCount > lp && st.PresentRefreshCount >= lr) {
            UINT dp = st.PresentCount - lp, dr = st.PresentRefreshCount - lr;
            g_vb_presents += dp;
            if (dr > dp) g_vb_missed += dr - dp;
        }
        lp = st.PresentCount; lr = st.PresentRefreshCount;
    } else g_vb_nostats++;
}
// Frame times (between presents, on the game's thread): counted against the refresh, and every frame over 12 ms logged
// with what happened in it (pipelines made, uploads, untiled textures, D3D12 resources made) - "[slow]" frames.
static uint64_t g_ft_last, g_ft_n, g_ft_over, g_ft_over12, g_ft_over20, g_ft_max_us;
static uint64_t g_ft_pso, g_ft_up, g_ft_unt, g_ft_draws, g_ft_res;
static void frame_ab(uint64_t us) {
    static int every = -1;
    static uint64_t least = 10000;                // <frames>:<draws>: the smallest frames that count
    if (every < 0) { char v[24]; every = env_get("GUARDIANS_FRAME_AB", v, sizeof v) ? atoi(v) : 0; if (const char *c = every ? strchr(v, ':') : NULL) least = strtoull(c + 1, NULL, 10); }
    if (every <= 0) return;
    static uint64_t n, draws, ticks, sum[2], cnt[2], gpu[2];
    const uint64_t d = G.draws - draws, t = GT.ticks - ticks;
    draws = G.draws; ticks = GT.ticks;
    const int at = (int)(n++ % every);
    if (at >= 8 && us < 30000 && d >= least) { const int s = g_ab != 0; sum[s] += us; gpu[s] += t; cnt[s]++; }   // (the first frames of a turn have work of the other's in flight)
    if (at == every - 1) {
        g_ab = !g_ab;
        if (g_ab && cnt[0] && cnt[1] && GT.freq)
            hlog("own: A/B: off %.3f ms (the GPU %.3f), on %.3f ms (the GPU %.3f), %llu and %llu frames", sum[0] / 1e3 / cnt[0], gpu[0] * 1e3 / GT.freq / cnt[0],
                 sum[1] / 1e3 / cnt[1], gpu[1] * 1e3 / GT.freq / cnt[1], (unsigned long long)cnt[0], (unsigned long long)cnt[1]);
    }
}
static void frame_time_note() {
    static int64_t sl_was[SL_N];
    double sl[SL_N];
    for (int k = 0; k < SL_N; k++) { int64_t v = g_sl_us[k]; sl[k] = (double)(v - sl_was[k]) / 1000.0; sl_was[k] = v; }
    LARGE_INTEGER q, f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    uint64_t now = (uint64_t)q.QuadPart;
    if (g_ft_last) {
        uint64_t us = (now - g_ft_last) * 1000000ull / (uint64_t)f.QuadPart;
        frame_ab(us);
        static int every = -1;                    // GUARDIANS_FPS_LOG=<ms>: the frame rate and the draws a frame, that often
        if (every < 0) { char v[16]; every = env_get("GUARDIANS_FPS_LOG", v, sizeof v) ? atoi(v) : 0; }
        if (every > 0) {
            static uint64_t t0, f0, d0, worst;
            if (us > worst) worst = us;
            const uint64_t ms = now * 1000 / (uint64_t)f.QuadPart;
            if (!t0) { t0 = ms; f0 = G.frames; d0 = G.draws; }
            if (ms - t0 >= (uint64_t)every && G.frames > f0) {
                static int32_t mode = -1;
                hlog("own: fps: %.1f (%.2f ms, worst %.1f), %.0f draws, threads %d%s", (G.frames - f0) * 1000.0 / (ms - t0), (double)(ms - t0) / (G.frames - f0), worst / 1000.0,
                     (double)(G.draws - d0) / (G.frames - f0), (int)g_par_active, mode != g_par_active ? " (changed)" : "");
                mode = g_par_active;
                t0 = ms; f0 = G.frames; d0 = G.draws; worst = 0;
            }
        }
        g_ft_n++;
        if (us > 8400) g_ft_over++;
        if (us > 12000) g_ft_over12++;
        if (us > 20000) g_ft_over20++;
        if (us > g_ft_max_us) g_ft_max_us = us;
        if (us > 12000 && G.frames > 60) {
            static uint64_t win = ~0ull; static int inwin;          // at most 20 lines per 600 frames
            if (win != G.frames / 600) { win = G.frames / 600; inwin = 0; }
            if (++inwin <= 20)
                hlog("own: [slow] frame %llu took %.1f ms: pipelines made %llu, uploads %llu, subresources untiled %llu, D3D12 resources made %llu, draws %llu; "
                     "ms in it: pipelines %.1f, D3D12 resources %.1f, textures finished for a draw %.1f, waits for the GPU %.1f (ours) %.1f (the game's)",
                     (unsigned long long)G.frames, us / 1000.0, (unsigned long long)(G.pso_made - g_ft_pso), (unsigned long long)(G.uploads - g_ft_up),
                     (unsigned long long)(G.untiled - g_ft_unt), (unsigned long long)(G.res_made - g_ft_res), (unsigned long long)(G.draws - g_ft_draws),
                     sl[SL_PSO], sl[SL_RES], sl[SL_UNTILE], sl[SL_WAIT], sl[SL_GAME]);
        }
    }
    g_ft_last = now;
    g_ft_pso = G.pso_made; g_ft_up = G.uploads; g_ft_unt = G.untiled; g_ft_draws = G.draws; g_ft_res = G.res_made;
}
static void present_frame(UINT sync) {
    std::lock_guard<std::mutex> g(g_pr_lock);
    PROF(PB_PRESENT);
    frame_time_note();
    if (!g_pr.ok) { Sleep(16); return; }
    present_follow_window();                      // (a resize waits for the worker to be idle first)
    if (!rd_present_copy(g_pr.bb[0])) {
        // a slowly pulsing dark blue: our frames, nothing of the game's yet
        float k = 0.5f + 0.5f * (float)((g_pr.frames % 120) < 60 ? (g_pr.frames % 60) / 60.0 : 1.0 - (g_pr.frames % 60) / 60.0);
        const float color[4] = {0.02f, 0.03f, 0.08f + 0.06f * k, 1.0f};
        if (!rd_present_clear(color)) { Sleep(16); return; }
    }
    dw_present(sync);
    lc_frame();
    g_pr.frames++;
}

// ---------------------------------------------------------------------------------------------------------------
// Status line every 10 s
// Which context fields did the game write? Everything of the object outside our own fields (header, packet pointers,
// method table, our struct) that is no longer what we put there.
static void ctx_scan(GxContext *c, const char *what) {
    const uint8_t *b = (const uint8_t *)c;
    char line[1600];
    int n = 0, found = 0;
    for (size_t o = 0x50; o + 4 <= CTX_BYTES; o += 4) {
        if (o >= 0x3d0 && o < sizeof(GxContext)) { o = (sizeof(GxContext) + 3) & ~(size_t)3; o -= 4; continue; }
        uint32_t v = *(const uint32_t *)(b + o);
        uint32_t want = o == 0x390 ? 3 : 0;
        if (v == want) continue;
        found++;
        if (n < (int)sizeof line - 40) n += snprintf(line + n, sizeof line - n, " +0x%zx=%08x", o, v);
    }
    hlog("own: %s context %p: %d words written by the game:%s", what, (void *)c, found, found ? line : " none");
}
// how busy the PC's processors were since the last line, and with this game: a slow stretch while other programs work is
// not the engine's
static void cpu_status(uint64_t frames) {
    static uint64_t li, lt, lp;
    FILETIME fi, fk, fu, c, e, pk, pu;
    auto n = [](const FILETIME &f) { return (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime; };
    if (!GetSystemTimes(&fi, &fk, &fu) || !GetProcessTimes(GetCurrentProcess(), &c, &e, &pk, &pu)) return;
    uint64_t idle = n(fi), all = n(fk) + n(fu), mine = n(pk) + n(pu);   // (the kernel's time contains the idle time)
    if (lt && all > lt) {
        double t = (double)(all - lt);
        // the graphics card as a whole (NVIDIA's own library, where there is one): another program on it shows as a card
        // busier than our own time on it accounts for
        struct Util { unsigned gpu, mem; };
        static void *dev;
        static int (*rates)(void *, Util *), (*clock)(void *, int, unsigned *);
        static bool tried;
        if (!tried) {
            tried = true;
            if (HMODULE m = LoadLibraryExW(L"nvml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                auto init = (int (*)())(void *)GetProcAddress(m, "nvmlInit_v2");
                auto count = (int (*)(unsigned *))(void *)GetProcAddress(m, "nvmlDeviceGetCount_v2");
                auto get = (int (*)(unsigned, void **))(void *)GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
                rates = (int (*)(void *, Util *))(void *)GetProcAddress(m, "nvmlDeviceGetUtilizationRates");
                clock = (int (*)(void *, int, unsigned *))(void *)GetProcAddress(m, "nvmlDeviceGetClockInfo");
                unsigned k = 0;
                if (!init || !count || !get || !rates || !clock || init() || count(&k) || k != 1 || get(0, &dev)) dev = NULL;
            }
        }
        char card[64] = "";
        Util u = {};
        unsigned mhz = 0;
        if (dev && !rates(dev, &u) && !clock(dev, 0, &mhz)) snprintf(card, sizeof card, "; the card %u%% busy at %u MHz", u.gpu, mhz);
        LARGE_INTEGER q, f;
        QueryPerformanceCounter(&q);
        QueryPerformanceFrequency(&f);
        static uint64_t lq, lg, lru, ldu;
        static int64_t lw, lrw, ldw;
        const double s = lq ? (double)(q.QuadPart - lq) / (double)f.QuadPart : 10.0, n1 = frames ? (double)frames : 1.0;
        hlog("own: [perf] %.1f fps; the GPU worked %.2f ms a frame for the game (%.0f%% of the time)%s; the game waited for it %.2f ms a frame; "
             "processors %.0f%% busy, %.0f%% with the game", frames / s, GT.freq ? (double)(GT.ticks - lg) * 1e3 / GT.freq / n1 : 0.0,
             GT.freq ? (double)(GT.ticks - lg) * 100.0 / GT.freq / s : 0.0, card, (double)(g_sl_us[SL_GAME] - lw) / 1e3 / n1,
             100.0 * (1.0 - (double)(idle - li) / t), 100.0 * (double)(mine - lp) / t);
        static int64_t lpd, lac;
        const int64_t pd = g_pairs_dropped;
        hlog("own: [perf] a frame: %.1f MiB of the upload ring, %.0f descriptors; waited for room in them %.2f and %.2f ms; stencil switches saved %.0f; draw arguments copied %.1f times",
             (double)(g_ring_used - lru) / 1048576.0 / n1, (double)(g_desc_used - ldu) / n1, (double)(g_sl_us[SL_RING] - lrw) / 1e3 / n1, (double)(g_sl_us[SL_DESC] - ldw) / 1e3 / n1, (double)(pd - lpd) / n1, (double)(g_args_copies - lac) / n1);
        lac = g_args_copies;
        lpd = pd;
        if (g_opc_on > 0) dl_census_log(n1);
        lru = g_ring_used; ldu = g_desc_used; lrw = g_sl_us[SL_RING]; ldw = g_sl_us[SL_DESC];
        lq = q.QuadPart; lg = GT.ticks; lw = g_sl_us[SL_GAME];
    }
    li = idle; lt = all; lp = mine;
}
static DWORD WINAPI status_thread(LPVOID) {
    uint64_t prof_frames = 0;
    for (int i = 1;; i++) {
        Sleep(10000);
        pc_flush();                               // new pipelines to the cache file
        cpu_status(G.frames - prof_frames);
        qs_dump();
        oq_status();
        prof_log(G.frames - prof_frames);
        par_status(G.frames - prof_frames);
        if (prof_on()) {
            static uint64_t ln, lo, l12, l20;
            hlog("own: prof frame times: %llu frames, %llu over 8.4 ms, %llu over 12 ms, %llu over 20 ms; longest %.1f ms",
                 (unsigned long long)(g_ft_n - ln), (unsigned long long)(g_ft_over - lo), (unsigned long long)(g_ft_over12 - l12),
                 (unsigned long long)(g_ft_over20 - l20), g_ft_max_us / 1000.0);
            ln = g_ft_n; lo = g_ft_over; l12 = g_ft_over12; l20 = g_ft_over20; g_ft_max_us = 0;
            static uint64_t lvp, lvm, lvn;
            hlog("own: prof display: %llu frames shown, %llu refreshes repeated a frame%s", (unsigned long long)(g_vb_presents - lvp),
                 (unsigned long long)(g_vb_missed - lvm), g_vb_nostats != lvn ? " (no statistics for some presents: composed window?)" : "");
            lvp = g_vb_presents; lvm = g_vb_missed; lvn = g_vb_nostats;
        }
        if (prof_on() && g_dev && g_dev->dxgi_factory && g_dev->d3d) {   // video memory: the OS budget and our use
            static IDXGIAdapter3 *ad;
            if (!ad) {
                LUID luid = g_dev->d3d->GetAdapterLuid();
                if (FAILED(g_dev->dxgi_factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter3), (void **)&ad))) ad = NULL;
            }
            DXGI_QUERY_VIDEO_MEMORY_INFO lo = {}, nl = {};
            if (ad && SUCCEEDED(ad->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &lo)) &&
                SUCCEEDED(ad->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nl)))
                hlog("own: prof video memory: %llu of %llu MiB budget in use (%llu MiB reserved); system memory for the GPU: %llu of %llu MiB",
                     (unsigned long long)(lo.CurrentUsage >> 20), (unsigned long long)(lo.Budget >> 20), (unsigned long long)(lo.CurrentReservation >> 20),
                     (unsigned long long)(nl.CurrentUsage >> 20), (unsigned long long)(nl.Budget >> 20));
        }
        if (prof_on() && G.frames > prof_frames) {
            static uint64_t lt, ll, lr;
            uint64_t f = G.frames - prof_frames;
            hlog("own: prof GPU busy %.2f ms per frame (%.1f command lists), upload ring %.1f MB per frame",
                 GT.freq ? (double)(GT.ticks - lt) * 1000.0 / (double)GT.freq / f : 0.0, (double)(GT.lists - ll) / f,
                 (double)(g_ring_bytes - lr) / f / 1048576.0);
            lt = GT.ticks; ll = GT.lists; lr = g_ring_bytes;
        }
        prof_frames = G.frames;
        if (i == 1 || i == 3) ctx_scan(g_dev->immediate, "immediate");
        if (i == 1 || i == 3) hlog("own: game shader checksums: %lld as ours, %lld not", (long long)g_sig_ok, (long long)g_sig_bad);
        hlog("own: frames %llu (%llu of the game's); draws %llu, dispatches %llu, pipelines %llu (%llu failed), uploads %llu, "
             "snapshots %llu (%llu KiB), readbacks %llu (%llu answered \"still drawing\"), buffers rewritten by the CPU %llu, depth copies %llu, subresources untiled %llu (%llu deferred to a later frame); command lists replayed %lld (%lld calls); live resources %lld (made %lld), views %lld, shaders %lld, states %lld",
             (unsigned long long)g_pr.frames, (unsigned long long)G.frames, (unsigned long long)G.draws, (unsigned long long)G.dispatches,
             (unsigned long long)G.pso_made, (unsigned long long)G.pso_failed, (unsigned long long)G.uploads,
             (unsigned long long)G.snapshots, (unsigned long long)(G.snap_bytes >> 10), (unsigned long long)G.readbacks, (unsigned long long)G.readbacks_busy, (unsigned long long)G.cpu_rewrites, (unsigned long long)G.depth_copies, (unsigned long long)G.untiled, (unsigned long long)G.untile_deferred, (long long)g_replays, (long long)g_replayed_cmds,
             (long long)g_live[C_RESOURCE],
             (long long)g_made[C_RESOURCE], (long long)g_live[C_VIEW], (long long)g_live[C_SHADER], (long long)g_live[C_STATE]);
        drop_status();
        if (g_uav_lost) { hlog("own: compute outputs left out for want of a view: %llu in the last 10 s", (unsigned long long)g_uav_lost); g_uav_lost = 0; }
        {
            static int64_t last;
            int64_t now = g_probe_faults;
            if (now != last) { hlog("own: memory checks: %lld pages could not be read in the last 10 s", (long long)(now - last)); last = now; }
        }
        if (g_graves || g_late_uses)
            hlog("own: released objects: %lld waiting to be freed; bound again after their release %lld times (%lld kept longer for it)", (long long)g_graves,
                 (long long)g_late_uses, (long long)g_grave_kept);
        hlog("own: streaming: resource min LOD made finer %lld times, coarser %lld; view min LOD changed %lld; textures waiting for mips %llu; "
             "draws skipped for a failed pipeline %lld; indirect draws: arguments read by the CPU %lld (shared memory %lld; read 0 and dropped %lld), "
             "on the GPU %lld; dropped ones with arguments by the present %lld of %lld; fences inserted: immediate %lld, deferred %lld, DMA %lld; "
             "asked: immediate %lld (pending %lld), others %lld; texture watch: passes %lld (%lld ms in all), %lld MB hashed, textures changed in memory %lld",
             (long long)g_mlod_finer, (long long)g_mlod_coarser, (long long)g_mlod_views, (unsigned long long)G.mips_waiting, (long long)g_draws_no_pso,
             (long long)g_ind_cpu, (long long)g_ind_shared, (long long)g_ind_cpu_empty, (long long)g_ind_gpu, (long long)g_ind_late_filled,
             (long long)g_ind_late_checked, (long long)g_fence_ins_imm, (long long)g_fence_ins_def, (long long)g_fence_ins_dma,
             (long long)g_fence_ask_imm, (long long)g_fence_ask_imm_pending, (long long)g_fence_ask_other, (long long)g_tw_passes, (long long)g_tw_ms, (long long)g_tw_mb, (long long)g_tw_found);
        hlog("own: streaming: textures finished for a draw that samples them: %llu untiled here, %llu waited for (%.0f ms in all); "
             "sampled before their first untiling finished anyway (over the frame's budget, or still running): %llu",
             (unsigned long long)g_untile_now_jobs, (unsigned long long)g_untile_now_waits, g_untile_now_ms_all, (unsigned long long)g_tex_unready_binds);
        hlog("own: streaming: textures drawn with their small mips first: %llu (%.1f ms in all); of %llu mips compared with the whole texture's, %llu differ; %llu whole after %.1f frames on average, %llu at most",
             (unsigned long long)g_soft_n, g_soft_ms, (unsigned long long)g_soft_checked, (unsigned long long)g_soft_differ,
             (unsigned long long)g_soft_whole, g_soft_whole ? (double)g_soft_frames / g_soft_whole : 0.0, (unsigned long long)g_soft_most);
        hlog("own: streaming: textures made over another one's memory with the same size and format, sent up again: %llu", (unsigned long long)g_share_reuploads);
        hlog("own: constants: %llu windows copied when their list closed, %llu copied early for a write", (unsigned long long)g_cb_late_n,
             (unsigned long long)g_cb_late_taken);
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
static void vt_init() {
    g_stub_code = (uint8_t *)VirtualAlloc(NULL, 32 * VT_TYPES * VT_SLOTS, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    for (unsigned t = 0; t < VT_TYPES; t++)
        for (unsigned s = 0; s < vt_count[t]; s++) g_vt[t][s] = make_stub(t, s);
    FlushInstructionCache(GetCurrentProcess(), g_stub_code, 32 * VT_TYPES * VT_SLOTS);
    // every D3D11 child: IUnknown, GetDevice, private data, SetName at 8
    unsigned children[] = {VT_RESOURCE, VT_VIEW, VT_DEVICECHILD, VT_QUERY, VT_STATE, VT_COMMANDLIST,
                           VT_DMA, VT_COMPUTE, VT_CONTEXT};
    for (unsigned t : children) {
        SET(t, 0, child_query_interface); SET(t, 1, obj_addref); SET(t, 2, obj_release); SET(t, 3, child_get_device);
        SET(t, 4, obj_get_private); SET(t, 5, obj_set_private); SET(t, 6, obj_set_private_iface); SET(t, 7, obj_set_private_iface);
        SET(t, 8, child_set_name);
    }
    // DXGI objects: IUnknown, private data (3-5), GetParent 6
    unsigned dxgi[] = {VT_DXGIDEVICE, VT_ADAPTER, VT_OUTPUT, VT_FACTORY, VT_SWAPCHAIN};
    for (unsigned t : dxgi) {
        SET(t, 1, obj_addref); SET(t, 2, obj_release_keep);
        SET(t, 3, obj_set_private); SET(t, 4, obj_set_private_iface); SET(t, 5, obj_get_private); SET(t, 6, dxgi_get_parent_factory);
    }
    // device
    SET(0, 0, dev_query_interface); SET(0, 1, obj_addref); SET(0, 2, obj_release_keep);
    SET(0, 3, dev_create_buffer); SET(0, 4, dev_create_tex1d); SET(0, 5, dev_create_tex2d); SET(0, 6, dev_create_tex3d);
    SET(0, 7, dev_create_srv); SET(0, 8, dev_create_uav); SET(0, 9, dev_create_rtv); SET(0, 10, dev_create_dsv);
    SET(0, 11, dev_create_layout); SET(0, 12, dev_create_vs); SET(0, 13, dev_create_gs); SET(0, 14, dev_create_gs_so);
    SET(0, 15, dev_create_ps); SET(0, 16, dev_create_hs); SET(0, 17, dev_create_ds); SET(0, 18, dev_create_cs);
    SET(0, 19, dev_create_linkage); SET(0, 20, dev_create_blend); SET(0, 21, dev_create_depth); SET(0, 22, dev_create_raster);
    SET(0, 23, dev_create_sampler); SET(0, 24, dev_create_query); SET(0, 25, dev_create_predicate);
    SET(0, 27, dev_create_deferred); SET(0, 29, dev_check_format); SET(0, 34, obj_get_private); SET(0, 35, obj_set_private);
    SET(0, 36, obj_set_private_iface); SET(0, 37, obj_set_private_iface); SET(0, 38, dev_get_feature_level);
    SET(0, 41, dev_get_immediate); SET(0, 44, dev_get_immediate); SET(0, 51, dev_get_immediate); SET(0, 55, dev_get_immediate);
    SET(0, 58, dev_set_driver_hint); SET(0, 59, dev_create_dma); SET(0, 60, dev_is_fence_pending);
    SET(0, 62, dev_create_placement_buffer); SET(0, 64, dev_create_placement_tex2d); SET(0, 65, dev_create_placement_tex3d);
    SET(0, 67, dev_create_sampler_x); SET(0, 70, dev_create_depth_x); SET(0, 71, dev_create_placement_renderable);
    SET(0, 73, dev_create_compute); SET(0, 82, dev_set_hang_callbacks);
    // resources, views, states, queries, command lists
    SET(VT_RESOURCE, 0, res_query_interface); SET(VT_RESOURCE, 8, res_set_name); SET(VT_RESOURCE, 9, res_get_type);
    SET(VT_RESOURCE, 13, res_get_desc);
    SET(VT_VIEW, 9, view_get_resource); SET(VT_VIEW, 10, view_get_desc);
    SET(VT_STATE, 9, state_get_desc); SET(VT_STATE, 10, state_get_desc_x);
    SET(VT_QUERY, 9, query_get_data_size); SET(VT_QUERY, 10, query_get_desc);
    SET(VT_COMMANDLIST, 9, cmdlist_get_flags);
    // context
    SET(1, 0, ctx_query_interface); SET(1, 2, obj_release_keep); SET(1, 16, ctx_map); SET(1, 17, ctx_unmap);
    SET(1, 30, ctx_get_data); SET(1, 28, ctx_begin_query); SET(1, 29, ctx_end_query); SET(1, 31, ctx_set_predication); SET(1, 49, ctx_update_subresource); SET(1, 113, ctx_get_type); SET(1, 114, ctx_get_flags);
    SET(1, 115, ctx_finish_command_list); SET(1, 117, ctx_update_subresource1); SET(1, 157, ctx_insert_fence);
    SET(1, 213, ctx_begin_batch); SET(1, 214, ctx_end_batch);
    SET(1, 9, ctx_set_cbs<ST_VS>); SET(1, 63, ctx_set_cbs<ST_HS>); SET(1, 67, ctx_set_cbs<ST_DS>); SET(1, 24, ctx_set_cbs<ST_GS>);
    SET(1, 18, ctx_set_cbs<ST_PS>); SET(1, 72, ctx_set_cbs<ST_CS>);
    SET(1, 26, ctx_set_srvs_packed<ST_VS>); SET(1, 60, ctx_set_srvs_packed<ST_HS>); SET(1, 64, ctx_set_srvs_packed<ST_DS>);
    SET(1, 32, ctx_set_srvs_packed<ST_GS>); SET(1, 10, ctx_set_srvs_packed<ST_PS>); SET(1, 68, ctx_set_srvs_packed<ST_CS>);
    SET(1, 27, ctx_set_samplers<ST_VS>); SET(1, 62, ctx_set_samplers<ST_HS>); SET(1, 66, ctx_set_samplers<ST_DS>);
    SET(1, 33, ctx_set_samplers<ST_GS>); SET(1, 12, ctx_set_samplers<ST_PS>); SET(1, 71, ctx_set_samplers<ST_CS>);
    SET(1, 13, ctx_set_shader<ST_VS>); SET(1, 61, ctx_set_shader<ST_HS>); SET(1, 65, ctx_set_shader<ST_DS>);
    SET(1, 25, ctx_set_shader<ST_GS>); SET(1, 11, ctx_set_shader<ST_PS>); SET(1, 70, ctx_set_shader<ST_CS>);
    SET(1, 19, ctx_set_layout); SET(1, 20, ctx_set_vbs); SET(1, 21, ctx_set_ib);
    SET(1, 34, ctx_set_targets); SET(1, 38, ctx_so_targets); SET(1, 36, ctx_set_blend); SET(1, 37, ctx_set_depth); SET(1, 44, ctx_set_raster);
    SET(1, 45, ctx_set_viewports); SET(1, 46, ctx_set_scissors); SET(1, 69, ctx_set_uavs);
    SET(1, 15, ctx_draw); SET(1, 14, ctx_draw_indexed); SET(1, 23, ctx_draw_instanced); SET(1, 22, ctx_draw_indexed_instanced);
    SET(1, 42, ctx_dispatch); SET(1, 43, ctx_dispatch_indirect); SET(1, 51, ctx_clear_rtv); SET(1, 54, ctx_clear_dsv); SET(1, 52, ctx_clear_uav_uint);
    SET(1, 246, ctx_write_gds); SET(1, 245, ctx_set_gds_range);
    SET(1, 40, ctx_draw_indexed_indirect); SET(1, 41, ctx_draw_instanced_indirect);
    SET(1, 219, ctx_fill_memory); SET(1, 218, ctx_copy_memory); SET(1, 253, ctx_cs_user_data); SET(1, 35, ctx_om_targets_uavs);
    SET(1, 48, ctx_copy_resource); SET(1, 47, ctx_copy_region); SET(1, 116, ctx_copy_region1); SET(1, 112, ctx_flush); SET(1, 156, ctx_flush);
    SET(1, 155, ctx_no_op); SET(1, 199, ctx_no_op); SET(1, 200, ctx_no_op); SET(1, 143, ctx_no_op); SET(1, 205, ctx_no_op);
    SET(1, 212, ctx_set_fast_resources); SET(1, 215, ctx_set_fast_from_batch); SET(1, 182, ctx_set_fast_ib);
    SET(1, 59, ctx_execute_command_list);
    SET(1, 56, ctx_set_resource_min_lod); SET(1, 226, ctx_set_srv_min_lod); SET(1, 203, ctx_no_op); SET(1, 204, ctx_no_op);
    // DMA
    SET(VT_DMA, 2, obj_release_keep); SET(VT_DMA, 10, dma_copy_resource); SET(VT_DMA, 17, dma_insert_fence);
    SET(VT_DMA, 19, dma_submit); SET(VT_DMA, 25, dma_lz_decompress);
    SET(VT_COMPUTE, 2, obj_release_keep);
    // DXGI
    SET(VT_DXGIDEVICE, 0, dxgidev_query_interface); SET(VT_DXGIDEVICE, 7, dxgidev_get_adapter);
    SET(VT_ADAPTER, 0, adapter_query_interface); SET(VT_ADAPTER, 7, adapter_enum_outputs); SET(VT_ADAPTER, 8, adapter_get_desc);
    SET(VT_OUTPUT, 0, child_query_interface); SET(VT_OUTPUT, 7, output_get_desc); SET(VT_OUTPUT, 13, output_gamma_caps);
    SET(VT_OUTPUT, 14, output_set_gamma); SET(VT_OUTPUT, 15, output_get_gamma);
    SET(VT_FACTORY, 0, factory_query_interface); SET(VT_FACTORY, 16, factory_create_swapchain_core);
    SET(VT_SWAPCHAIN, 0, child_query_interface); SET(VT_SWAPCHAIN, 9, sc_get_buffer); SET(VT_SWAPCHAIN, 18, sc_get_desc1);
    def_vt_init();
}

HRESULT gx_create_device(const void *params, void **device, void **context) {
    if (!device || !context) return E_INVALIDARG;
    if (g_dev) {
        obj_addref(g_dev); obj_addref(g_dev->immediate);
        *device = g_dev; *context = g_dev->immediate;
        return S_OK;
    }
    vt_init();
    GxDevice *d = new GxDevice();
    obj_init(d, d, VT_DEVICE, C_DEVICE);
    g_dev = d;
    d->dxgi = new GxDxgiDevice(); obj_init(d->dxgi, d, VT_DXGIDEVICE, C_DXGIDEV);
    d->adapter = new GxAdapter(); obj_init(d->adapter, d, VT_ADAPTER, C_ADAPTER);
    d->output = new GxOutput(); obj_init(d->output, d, VT_OUTPUT, C_OUTPUT);
    d->factory = new GxFactory(); obj_init(d->factory, d, VT_FACTORY, C_FACTORY);
    d->immediate = new_context(d, false, 0);
    if (!d3d12_init(d)) hlog("own: no D3D12 - frames are not shown");
    else if (!gfx_init(d)) hlog("own: renderer not ready - nothing is drawn");
    hlog("own: device %p (parameters %08x), immediate context %p", (void *)d, params && readable(params, 4) ? *(const uint32_t *)params : 0,
         (void *)d->immediate);
    HANDLE th = CreateThread(NULL, 0, status_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
    *device = d;
    *context = d->immediate;
    obj_addref(d->immediate);
    return S_OK;
}
// DXGIXGetFrameStatistics: per presented frame (newest first) 15 qwords:
// 0 CPU time present called, 1 CPU time added to queue, 2 queue length, 3 CPU time frame complete, 4 GPU time frame
// complete, 5 / 6 GPU busy (title / system), 7 CPU time vsync, 8 GPU time
// vsync, 9 CPU time flip, 10 GPU time flip, 11 vsync count, 12 percent scanned, 13 CPU time the frame began, 14 0.
// CPU times are QPC ticks; the GPU times here are QPC ticks too. The title used to get
// zeros from us: GPU busy stays 0 (the dynamic resolution at its top level), the rest is real.
struct FrameStat { uint64_t q[15]; };
static FrameStat g_fs[8];
static uint64_t g_fs_n, g_fs_prev_present;
static std::mutex g_fs_lock;
static uint64_t qpc_now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (uint64_t)t.QuadPart; }
#include "gx_hudvideo.inl"
uint64_t gx_present_array(uint64_t sync, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8) {

    static volatile int32_t lg;
    int32_t k = __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED);
    if (k <= 3 || k == 2000) {                   // the planes and their parameters as the title passes them
        hlog("own: PresentArray(%llx, %llx, %llx, %llx, %llx, %llx, %llx, %llx)", (unsigned long long)sync, (unsigned long long)a2,
             (unsigned long long)a3, (unsigned long long)a4, (unsigned long long)a5, (unsigned long long)a6, (unsigned long long)a7,
             (unsigned long long)a8);
        uint64_t args[7] = {a2, a3, a4, a5, a6, a7, a8};
        for (int i = 0; i < 7; i++) {
            if (args[i] < 0x10000 || !readable((const void *)args[i], 64)) continue;
            const uint32_t *w = (const uint32_t *)args[i];
            hlog("own:   arg %d -> %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", i + 2, w[0], w[1], w[2], w[3],
                 w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
        }
    }
    {   // the plane's source rectangle and scale (the console's display-plane scaler: dynamic resolution) - logged on change
        static uint32_t last[6];
        static int changes;
        if (a6 >= 0x10000 && readable((const void *)a6, 40)) {
            const uint32_t *w = (const uint32_t *)a6;
            uint32_t now6[6] = {w[2], w[3], w[4], w[5], w[8], w[9]};
            if (memcmp(now6, last, sizeof last) && changes++ < 2000) {
                float sx, sy;
                memcpy(&sx, &w[8], 4); memcpy(&sy, &w[9], 4);
                hlog("own: present plane: source %u,%u..%u,%u, scale %.4f x %.4f", w[2], w[3], w[4], w[5], sx, sy);
            }
            memcpy(last, now6, sizeof last);
        }
    }
    hud_video_slot();
    uint64_t t0 = qpc_now();
    present_frame((UINT)sync);
    uint64_t t1 = qpc_now();
    std::lock_guard<std::mutex> g(g_fs_lock);
    FrameStat &f = g_fs[g_fs_n % 8];
    memset(&f, 0, sizeof f);
    uint64_t vs = g_vsync_qpc, vc = g_vsync_count;
    f.q[0] = t0; f.q[1] = t1; f.q[3] = t1; f.q[4] = t1;
    f.q[7] = vs > t1 ? vs : t1; f.q[8] = f.q[7]; f.q[9] = f.q[7]; f.q[10] = f.q[7];
    f.q[11] = vc;
    f.q[13] = g_fs_prev_present ? g_fs_prev_present : t0;
    g_fs_prev_present = t1;
    g_fs_n++;
    return S_OK;
}
uint64_t gx_frame_statistics(uint64_t count, uint64_t stats) {
    if (!stats || !count || count >= 64) return S_OK;
    memset((void *)stats, 0, (size_t)count * 0x78);
    std::lock_guard<std::mutex> g(g_fs_lock);
    for (uint64_t i = 0; i < count && i + 1 < g_fs_n && i < 7; i++)     // the newest frame first; the one just presented
        memcpy((uint8_t *)stats + 0x78 * i, &g_fs[(g_fs_n - 2 - i) % 8], 0x78);   // is not complete yet
    return S_OK;
}
// DXGIXSetVLineNotification(counter 0..1, line, event): the game paces its frames on that event (signalled
// at the line; never signalled, each frame waited out a ~100 ms timeout: 10 fps in own3). We signal it at every vblank
// of the output our swap chain is on.
static HANDLE g_vline_event[2];
static std::mutex g_vline_lock;
static DWORD WINAPI vblank_thread(LPVOID) {
    IDXGIOutput *out = NULL;
    for (;;) {
        if (!out && g_pr.ok && g_pr.sc) {
            if (FAILED(g_pr.sc->GetContainingOutput(&out))) out = NULL;
            hlog("own: vblank from %s", out ? "the swap chain's output" : "a 60 Hz timer (no output)");
        }
        static HANDLE ht;
        if (g_pr.ok && g_pr.headless) {
            if (!ht) {
                ht = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
                if (ht) {
                    LARGE_INTEGER due; due.QuadPart = -1;
                    LONG ms = (LONG)(1000.0 / g_pr.hz);   // the period in whole ms; the waits below make the rest exact
                    SetWaitableTimer(ht, &due, ms > 0 ? ms : 1, NULL, NULL, FALSE);
                }
                hlog("own: vblank from a %.0f Hz clock (headless)", g_pr.hz);
            }
            // exact pacing: wait for the timer (~1 ms grain), then to the next multiple of the period
            static uint64_t next_q;
            static double qf;
            if (!qf) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); qf = (double)f.QuadPart; }
            uint64_t period = (uint64_t)(qf / g_pr.hz);
            uint64_t now = qpc_now();
            if (!next_q || now > next_q + period * 4) next_q = now + period;
            while (qpc_now() + (uint64_t)(qf * 0.0015) < next_q) {
                if (ht) WaitForSingleObject(ht, 2); else Sleep(1);
            }
            while (qpc_now() < next_q) YieldProcessor();
            next_q += period;
        } else if (!out || FAILED(out->WaitForVBlank())) Sleep(16);
        g_vsync_qpc = qpc_now();
        g_vsync_count = g_vsync_count + 1;
        if (g_hl_vs_ev) SetEvent(g_hl_vs_ev);
        std::lock_guard<std::mutex> g(g_vline_lock);
        for (HANDLE h : g_vline_event) if (h) SetEvent(h);
    }
    return 0;
}
uint64_t gx_set_vline(uint64_t counter, uint64_t line, uint64_t event) {
    if (counter > 1) return E_INVALIDARG;
    static volatile int32_t started;
    std::lock_guard<std::mutex> g(g_vline_lock);
    if (g_vline_event[counter]) { CloseHandle(g_vline_event[counter]); g_vline_event[counter] = NULL; }
    if (event) {
        HANDLE dup = NULL;
        if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)event, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return HRESULT_FROM_WIN32(GetLastError());
        g_vline_event[counter] = dup;
        if (!__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) {
            HANDLE th = CreateThread(NULL, 0, vblank_thread, NULL, 0, NULL);
            if (th) { SetThreadPriority(th, THREAD_PRIORITY_HIGHEST); CloseHandle(th); }
        }
    }
    hlog("own: vline notification %llu at line %llu: event %llx", (unsigned long long)counter, (unsigned long long)line,
         (unsigned long long)event);
    return S_OK;
}
