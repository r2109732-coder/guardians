// gx_defer.inl - deferred contexts and command lists (included by gx.cpp after the context methods and vt_init's
// table). A deferred context records its calls (slot + arguments, with copies of what pointer arguments point to);
// FinishCommandList hands the recording to a command list; ExecuteCommandList replays it on the immediate context
// through the immediate context's own methods. Halo 5 records bundles once and executes them many times (census:
// ~150k ExecuteCommandList against ~5k FinishCommandList at the title).

#include "gx_census.inl"
struct Cmd {
    uint16_t slot;
    uint16_t ptrs;                       // bit i: argument i is an offset into the stream's blob
    uint32_t fbits;                      // a float argument (ClearDepthStencilView's depth)
    uint64_t a[7];
    uint64_t ds;                         // draws: the draw state the game wrote at the deferred context's +0x170
    uint64_t ra;                         // draws: where the game recorded it (diagnostics)
};
// The game writes a draw's state (topology at bits 41-46) into the context's +0x170 before each draw: recorded with
// the draw, put into the immediate context's +0x170 when replayed (the black title: bundles drew as strips).
static bool is_draw_slot(unsigned s) { return s == 14 || s == 15 || s == 22 || s == 23 || s == 39 || s == 40 || s == 41 || (s >= 235 && s <= 238); }
struct CmdStream {
    std::vector<GxObj *> held;           // the objects its calls bind, held from its first run as a bundle (hold_list)
    bool holds = false;
    std::vector<Cmd> cmds;
    std::vector<uint32_t> remaps;        // the inherited slots its remap calls read: kind << 16 | stage << 8 | slot
    bool remaps_listed = false;
    int8_t par = -1;                     // may the drawing threads record it (gx_par.inl): -1 not looked at yet
    uint32_t par_draws = 0;
    std::vector<uint8_t> blob;
    // Map(WRITE_DISCARD / NO_OVERWRITE) on a deferred context: the bytes the list writes, in blocks of their own (the
    // list keeps them; replay copies each into the resource where the list unmapped it). D3D11 renames a discarded
    // buffer per map; writing the shared memory at record time, every replayed draw saw the last map's data (the UI's
    // per-element constants: the logo and menu were drawn off screen with the wrong element's position).
    std::vector<uint8_t *> owned;
    std::unordered_map<const GxResource *, uint8_t *> mapped;     // the block a resource's current map writes
    bool has_remap = false;                                         // Remap*Inheritance recorded (see Inherited)
    ~CmdStream() { for (uint8_t *b : owned) free(b); }
};
enum { SLOT_REC_WRITE = 1000 };
// Remap*Inheritance(stage, slot, inherit stage, inherit slot), recorded in a command list: when it runs, binding
// (stage, slot) becomes the binding (inherit stage, inherit slot) had when the list was executed - the inherited state,
// not the list's own changes since.
// Halo parks per-object textures in slots of stages it does not draw with (HS t2, VS t126, ...) and remaps them into
// the pixel shader's t0 / t1 inside the list: without it the sky and Infinity materials sampled whatever was left.
struct Inherited {
    GxView *srv[6][N_SRV];
    GxResource *cb[6][N_CBV];
    UINT cb_off[6][N_CBV], cb_num[6][N_CBV];
};
static thread_local Inherited *g_inherited;
static thread_local const RState *t_inherit;   // the same for a drawing thread (gx_par.inl)
static thread_local int g_list_depth;          // command lists being replayed on this thread (0: the game's own calls)
static int g_list_depth_now() { return g_list_depth; }               // replay: a[0] resource, a[1] block, a[2] byte offset, a[3] bytes

// (g_vt_def: defined in gx.cpp next to g_vt)
static CmdStream *ctx_stream(GxContext *c) {
    if (!c->stream) c->stream = new CmdStream();
    return (CmdStream *)c->stream;
}
static uint64_t blob_put(CmdStream *s, const void *p, size_t n) {
    size_t o = (s->blob.size() + 15) & ~(size_t)15;
    s->blob.resize(o + (n ? n : 1));
    if (p && n && readable(p, n)) memcpy(s->blob.data() + o, p, n);
    return o;
}
// what pointer arguments of a slot point to (bytes, from the other arguments); 0 = not a pointer argument
static size_t ptr_bytes(unsigned slot, int i, const uint64_t *a) {
    uint32_t n32 = (uint32_t)a[1];
    switch (slot) {
    case 9: case 18: case 24: case 63: case 67: case 72:            // XSSetConstantBuffers(start, n, pp)
    case 12: case 27: case 33: case 62: case 66: case 71:           // XSSetSamplers(start, n, pp)
        return i == 2 ? (size_t)n32 * 8 : 0;
    case 10: case 26: case 32: case 60: case 64: case 68:           // XSSetShaderResourcesPacked(pp, -, packed)
        return i == 0 ? (size_t)((((uint32_t)a[2]) >> 19) + 1) * 8 : 0;
    case 20:                                                         // IASetVertexBuffers(start, n, pp, strides, offsets)
        return i == 2 ? (size_t)n32 * 8 : (i == 3 || i == 4) ? (size_t)n32 * 4 : 0;
    case 34: return i == 1 ? (size_t)(uint32_t)a[0] * 8 : 0;         // OMSetRenderTargets(n, pp, dsv)
    case 38: return i == 1 ? (size_t)(uint32_t)a[0] * 8 : i == 2 ? (size_t)(uint32_t)a[0] * 4 : 0;   // SOSetTargets(n, pp, offsets)
    case 36: return i == 1 ? 16 : 0;                                 // OMSetBlendState(state, factor, mask)
    case 45: return i == 1 ? (size_t)(uint32_t)a[0] * 24 : 0;        // RSSetViewports(n, viewports)
    case 46: return i == 1 ? (size_t)(uint32_t)a[0] * 16 : 0;        // RSSetScissorRects(n, rects)
    case 69: return i == 2 ? (size_t)n32 * 8 : i == 3 ? (size_t)n32 * 4 : 0;   // CSSetUnorderedAccessViews
    case 51: case 52: case 53: return i == 1 ? 16 : 0;               // Clear RTV / UAV (values)
    case 246: return i == 3 ? (size_t)(uint32_t)a[2] * 4 : 0;        // WriteGDS(pipe, dword, n, values, flags)
    case 253: return i == 2 ? (size_t)n32 * 4 : 0;                   // CSSetShaderUserData(start, n, values)
    case 35: {                                                       // OMSetRenderTargetsAndUnorderedAccessViews
        uint32_t nr = (uint32_t)a[0], nu = (uint32_t)a[4];
        if (i == 1) return nr != 0xffffffffu ? (size_t)nr * 8 : 0;
        if (i == 5) return nu != 0xffffffffu ? (size_t)nu * 8 : 0;
        if (i == 6) return nu != 0xffffffffu ? (size_t)nu * 4 : 0;
        return 0;
    }
    default: return 0;
    }
}
template <unsigned S> static uint64_t STDMETHODCALLTYPE rec_call(GxContext *c, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                                                  uint64_t a4, uint64_t a5, uint64_t a6) {
    CmdStream *s = ctx_stream(c);
    Cmd cmd = {};
    cmd.slot = (uint16_t)S;
    uint64_t a[7] = {a0, a1, a2, a3, a4, a5, a6};
    for (int i = 0; i < 7; i++) {
        cmd.a[i] = a[i];
        size_t n = ptr_bytes(S, i, a);
        if (n && a[i]) { cmd.a[i] = blob_put(s, (const void *)a[i], n); cmd.ptrs |= 1u << i; }
    }
    cmd.ra = (uint64_t)__builtin_return_address(0);
    if (is_draw_slot(S)) cmd.ds = *(const uint64_t *)((const uint8_t *)c + 0x170);
    s->cmds.push_back(cmd);
    return 0;
}
// SetFastResources_Debug(start, end): the packets themselves (they are on the game's stack)
static void STDMETHODCALLTYPE rec_fast_resources(GxContext *c, const uint8_t *start, const uint8_t *end) {
    if (!start || end <= start) return;
    CmdStream *s = ctx_stream(c);
    size_t n = (size_t)(end - start);
    Cmd cmd = {};
    cmd.slot = 212;
    cmd.a[0] = blob_put(s, start, n);
    cmd.a[1] = cmd.a[0] + n;
    cmd.ptrs = 3;
    s->cmds.push_back(cmd);
}
static void STDMETHODCALLTYPE rec_fast_from_batch(GxContext *c, const uint8_t *batch, UINT bytes) {
    if (!batch || !bytes) return;
    CmdStream *s = ctx_stream(c);
    Cmd cmd = {};
    cmd.slot = 215;
    cmd.a[0] = blob_put(s, batch, bytes);
    cmd.a[1] = bytes;
    cmd.ptrs = 1;
    s->cmds.push_back(cmd);
}
struct CopyRegionArgs { GxResource *d; UINT dsub, x, y, z; GxResource *s; UINT ssub; D3D11_BOX box; bool has_box; };
static void rec_copy_region_common(GxContext *c, unsigned slot, GxResource *d, UINT dsub, UINT x, UINT y, UINT z, GxResource *s, UINT ssub, const D3D11_BOX *box) {
    CmdStream *st = ctx_stream(c);
    CopyRegionArgs a = {d, dsub, x, y, z, s, ssub, {}, box != NULL};
    if (box && readable(box, sizeof *box)) a.box = *box;
    Cmd cmd = {};
    cmd.slot = (uint16_t)slot;
    cmd.a[0] = blob_put(st, &a, sizeof a);
    cmd.ptrs = 1;
    cmd.fbits = 0xc0;                                    // marks the packed form (replayed by replay_copy_region)
    st->cmds.push_back(cmd);
}
static void STDMETHODCALLTYPE rec_copy_region(GxContext *c, GxResource *d, UINT dsub, UINT x, UINT y, UINT z, GxResource *s, UINT ssub, const D3D11_BOX *box) {
    rec_copy_region_common(c, 47, d, dsub, x, y, z, s, ssub, box);
}
static void STDMETHODCALLTYPE rec_copy_region1(GxContext *c, GxResource *d, UINT dsub, UINT x, UINT y, UINT z, GxResource *s, UINT ssub, const D3D11_BOX *box, UINT) {
    rec_copy_region_common(c, 116, d, dsub, x, y, z, s, ssub, box);
}
static void STDMETHODCALLTYPE rec_clear_dsv(GxContext *c, GxView *v, UINT flags, FLOAT depth, UINT8 stencil) {
    CmdStream *s = ctx_stream(c);
    Cmd cmd = {};
    cmd.slot = 54;
    cmd.a[0] = (uint64_t)v; cmd.a[1] = flags; cmd.a[3] = stencil;
    memcpy(&cmd.fbits, &depth, 4);
    s->cmds.push_back(cmd);
}
// SetResourceMinLOD (56) / SetShaderResourceViewMinLOD (226) on a deferred context: (object, float) - the float in a
// register of its own, kept like ClearDepthStencilView's depth
static void rec_min_lod(GxContext *c, unsigned slot, void *o, FLOAT lod) {
    CmdStream *s = ctx_stream(c);
    Cmd cmd = {};
    cmd.slot = slot;
    cmd.a[0] = (uint64_t)o;
    memcpy(&cmd.fbits, &lod, 4);
    s->cmds.push_back(cmd);
}
static void STDMETHODCALLTYPE rec_res_min_lod(GxContext *c, GxResource *r, FLOAT lod) { rec_min_lod(c, 56, r, lod); }
static void STDMETHODCALLTYPE rec_srv_min_lod(GxContext *c, GxView *v, FLOAT lod) { rec_min_lod(c, 226, v, lod); }
static HRESULT STDMETHODCALLTYPE def_finish_command_list(GxContext *c, BOOL, void **out) {
    if (!out) return E_INVALIDARG;
    GxCmdList *l = new GxCmdList();
    obj_init(l, c->dev, VT_COMMANDLIST, C_CMDLIST);
    l->flags = c->flags;
    l->finished_frame = G.frames;
    l->recorded_on = c;
    l->stream = c->stream ? c->stream : new CmdStream();
    c->stream = NULL;
    *out = made(l);
    return S_OK;
}
typedef uint64_t (STDMETHODCALLTYPE *call8_t)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static volatile int64_t g_replays, g_replayed_cmds;
// Bundles (lists recorded on a deferred context made with flag 0x20000: recorded once, executed every frame) draw into
// the render targets and depth buffer the executing context has bound, as D3D12 bundles do: the OMSetRenderTargets they
// recorded is stale. The game binds the real targets before executing them: the foliage bundles (outside t37 / t39,
// the lighting the stencil-128 combine reads; inside the HDR target the game clears right after) drew their lighting
// nowhere, so the combine lit grass and pebbles with t37's clear colour (1, 1, 1, 1) x 7.97 x exposure: white, and the
// bloom made it a white blob. The shadow-caster bundles drew into another shadow map (106b60000) than the one bound
// (107290000). Lists recorded per frame (flag 0) keep their own bindings (the UI's).
static const uint32_t DEFERRED_BUNDLE = 0x20000;
static inline bool par_dead(const PW &w);         // gx_par.inl
static bool bundle_restore_on();
static void replay(GxContext *imm, const CmdStream *s, int depth, bool bundle = false) {
    for (const Cmd &cmd : s->cmds) {
        if (bundle && cmd.slot == 34) {                  // OMSetRenderTargets: the colour targets inherited, its depth buffer kept
            GxView *dsv = (GxView *)cmd.a[2];
            RState *rs = ctx_rs(imm);
            GxView *cur[8];
            for (UINT i = 0; i < 8; i++) cur[i] = rs->rtv[i];
            // ... unless it is not the size of those color targets while the bound one is (2026-12-16): the game drops
            // its resolution for close-ups (3840x2160 -> 2688x1920, its own targets made again over the same memory)
            // and the characters' bundle, recorded at the full size, kept its 3840x2160 depth buffer under 2688x1920
            // color targets - Halsey's face was depth-tested against another buffer and lost whole triangles to the
            // icy rock behind her (mission 1's ending cutscene). Depth-only bundles (the shadow casters) keep theirs.
            auto size_of = [](const GxView *v, uint32_t *w, uint32_t *h) {
                if (!v || !v->res || v->res->dim != 3) return false;
                *w = v->res->t2.Width; *h = v->res->t2.Height;
                return true;
            };
            uint32_t cw, ch, dw, dh, bw, bh;
            if (dsv && rs->nrtv && size_of(rs->rtv[0], &cw, &ch) && size_of(dsv, &dw, &dh) && (dw != cw || dh != ch) &&
                size_of(rs->dsv, &bw, &bh) && bw == cw && bh == ch) {
                static volatile int32_t lg;
                if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
                    hlog("own: a bundle's depth buffer (%ux%u) is not the size of the color targets it draws into (%ux%u): the bound one used", dw, dh, cw, ch);
                dsv = rs->dsv;
            }
            // ... and a depth buffer the bound one was made over gives way to it, depth-only bundles included (2026-12-16):
            // at each resolution change the game makes its depth buffer again inside the old one's memory (3840x2160 at
            // 102710000 -> 3584x2160 at 102820000) and keeps executing bundles recorded at the old sizes. Their depth went
            // into the dead buffers, and in mission 1's ending cutscene the first shot of Blue Team's corridor after
            // Halsey's close-ups had no corridor and no Spartans for 1.5 s (their color pass found no depth of its own
            // in the bound buffer). Same format, one slice each, other sizes, overlapping memory: the shadow casters'
            // own 2-slice map stays theirs.
            auto older_self = [](const GxView *rec, const GxView *now) {
                if (!rec || !now || !rec->res || !now->res || rec->res == now->res) return false;
                const GxResource *a = rec->res, *b = now->res;
                if (a->dim != 3 || b->dim != 3 || !a->addr || !b->addr || a->t2.Format != b->t2.Format) return false;
                if (a->t2.ArraySize != 1 || b->t2.ArraySize != 1) return false;
                if (a->t2.Width == b->t2.Width && a->t2.Height == b->t2.Height) return false;
                uint64_t ea = (uint64_t)a->t2.Width * a->t2.Height * 4, eb = (uint64_t)b->t2.Width * b->t2.Height * 4;
                return a->addr < b->addr + eb && b->addr < a->addr + ea;   // (depth planes, 4 bytes a pixel at most)
            };
            if (dsv && dsv != rs->dsv && older_self(dsv, rs->dsv)) {
                static volatile int32_t lg;
                int32_t k = __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED);
                if (k <= 8 || (k & (k - 1)) == 0)
                    hlog("own: a bundle's depth buffer %ux%u at %llx was made again as the bound %ux%u at %llx: the bound one used (%d so far)",
                         dsv->res->t2.Width, dsv->res->t2.Height, (unsigned long long)dsv->res->addr, rs->dsv->res->t2.Width,
                         rs->dsv->res->t2.Height, (unsigned long long)rs->dsv->res->addr, (int)k);
                dsv = rs->dsv;
            }
            ((call8_t)imm->fast[34])(imm, rs->nrtv, (uint64_t)cur, (uint64_t)dsv, 0, 0, 0, 0);
            continue;
        }
        if (bundle && cmd.slot == 35) {                  // OMSetRenderTargetsAndUnorderedAccessViews: its UAVs only
            uint64_t a[7];
            for (int i = 0; i < 7; i++) a[i] = (cmd.ptrs >> i & 1) ? (uint64_t)(s->blob.data() + cmd.a[i]) : cmd.a[i];
            ((call8_t)imm->fast[35])(imm, 0xffffffffu, a[1], a[2], a[3], a[4], a[5], a[6]);
            continue;
        }
        if (cmd.slot == SLOT_REC_WRITE) {         // the bytes a recorded Map / UpdateSubresource wrote, at this point
            GxResource *r = (GxResource *)cmd.a[0];
            if (dump_capturing()) hlog("own: dump ev recorded write into %p replayed (%llu B)", (void *)r, (unsigned long long)cmd.a[3]);
            cb_late_take(r);                              // (the draws before this write read what was there before it)
            memcpy(res_cpu(r) + cmd.a[2], (const void *)cmd.a[1], (size_t)cmd.a[3]);
            res_mark_dirty(r);
            continue;
        }
        uint64_t at[7];
        const uint64_t *a = cmd.a;
        if (cmd.ptrs) {
            for (int i = 0; i < 7; i++) at[i] = (cmd.ptrs >> i & 1) ? (uint64_t)(s->blob.data() + cmd.a[i]) : cmd.a[i];
            a = at;
        }
        g_replay_ra_now = cmd.ra;
        if (cmd.slot == 54) {                               // the float goes in a register of its own
            float depth; memcpy(&depth, &cmd.fbits, 4);
            ((void (STDMETHODCALLTYPE *)(GxContext *, GxView *, UINT, FLOAT, UINT8))g_vt[VT_CONTEXT][54])(imm, (GxView *)a[0], (UINT)a[1], depth, (UINT8)a[3]);
            continue;
        }
        if (cmd.slot == 56 || cmd.slot == 226) {          // (object, float)
            float lod; memcpy(&lod, &cmd.fbits, 4);
            ((void (STDMETHODCALLTYPE *)(GxContext *, void *, FLOAT))g_vt[VT_CONTEXT][cmd.slot])(imm, (void *)a[0], lod);
            continue;
        }
        if (cmd.slot == 59 && depth > 8) continue;
        if (cmd.slot == 159 || cmd.slot == 160) {
            UINT st = (UINT)a[0], slot = (UINT)a[1], ist = (UINT)a[2], islot = (UINT)a[3];
            const Inherited *in = g_inherited;
            if (const RState *b = t_inherit) {            // (a drawing thread: the state the bundle started with is still there)
                if (st < 6 && ist < 6) {
                    RState *rs = ctx_rs(imm);
                    if (cmd.slot == 160 && slot < N_SRV && islot < N_SRV) bind_srv(rs, (int)st, slot, b->st[ist].srv[islot]);
                    if (cmd.slot == 159 && slot < N_CBV && islot < N_CBV)
                        bind_cb(rs, (int)st, slot, b->st[ist].cb[islot], b->st[ist].cb_off[islot], b->st[ist].cb_num[islot]);
                }
                continue;
            }
            if (in && st < 6 && ist < 6) {
                RState *rs = ctx_rs(imm);
                if (cmd.slot == 160 && slot < N_SRV && islot < N_SRV) bind_srv(rs, (int)st, slot, in->srv[ist][islot]);
                if (cmd.slot == 159 && slot < N_CBV && islot < N_CBV) {
                    bind_cb(rs, (int)st, slot, in->cb[ist][islot], in->cb_off[ist][islot], in->cb_num[ist][islot]);
                }
            }
            continue;
        }
        if (is_draw_slot(cmd.slot)) {
            if (t_pw && par_dead(*t_pw)) return;          // (what it counted on has changed: this is recorded again)
            *(uint64_t *)((uint8_t *)imm + 0x170) = cmd.ds;
            g_replay_ra = cmd.ra;
        }
        if ((cmd.slot == 47 || cmd.slot == 116) && cmd.fbits == 0xc0) {
            const CopyRegionArgs *r = (const CopyRegionArgs *)a[0];
            rd_copy_region(imm, r->d, r->dsub, r->x, r->y, r->z, r->s, r->ssub, r->has_box ? &r->box : NULL);
            continue;
        }
        ((call8_t)imm->fast[cmd.slot])(imm, a[0], a[1], a[2], a[3], a[4], a[5], a[6]);
    }
    __atomic_add_fetch(&g_replayed_cmds, (int64_t)s->cmds.size(), __ATOMIC_RELAXED);
}
#include "gx_par.inl"
// After a bundle: the executing context's bindings as they were before it. A bundle's own bindings stay inside it on
// the console - the game binds a vertex shader, executes bundles that bind theirs, then binds a new input layout and
// draws without binding its vertex shader again (it is still bound, as far as the game knows). Left as the bundle had
// it, those draws ran a bundle's world shader on the game's 2D quads and instance layouts: the shader's position came
// out 0 (terrain pieces missing in mission 1) or D3D12 refused the pipeline (outputs not linking with the pixel
// shader's inputs). GUARDIANS_BUNDLE_RESTORE=0: left as before.
static bool bundle_restore_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = !(env_get("GUARDIANS_BUNDLE_RESTORE", v, sizeof v) && v[0] == '0'); if (!on) hlog("own: GUARDIANS_BUNDLE_RESTORE=0: bundles' bindings stay after them"); }
    return on > 0;
}
// the bindings' plain values (offsets, strides, counts, viewports...): copied before a bundle, put back after it
struct BindScalars {
    UINT cb_off[6][N_CBV], cb_num[6][N_CBV], srv_count[6];
    uint32_t uav_off[N_UAV], ud[16];
    UINT vb_stride[16], vb_off[16], ib_fmt, ib_off, nrtv;
    float blend_factor[4];
    UINT sample_mask, stencil_ref;
    D3D12_VIEWPORT vp[16]; UINT nvp;
    D3D12_RECT sc[16]; UINT nsc;
};
static void scalars_save(const RState *rs, BindScalars *b) {
    for (int s = 0; s < 6; s++) {
        memcpy(b->cb_off[s], rs->st[s].cb_off, sizeof b->cb_off[s]);
        memcpy(b->cb_num[s], rs->st[s].cb_num, sizeof b->cb_num[s]);
        b->srv_count[s] = rs->st[s].srv_count;
    }
    memcpy(b->uav_off, rs->uav_off, sizeof b->uav_off); memcpy(b->ud, rs->ud, sizeof b->ud);
    memcpy(b->vb_stride, rs->vb_stride, sizeof b->vb_stride); memcpy(b->vb_off, rs->vb_off, sizeof b->vb_off);
    b->ib_fmt = rs->ib_fmt; b->ib_off = rs->ib_off; b->nrtv = rs->nrtv;
    memcpy(b->blend_factor, rs->blend_factor, sizeof b->blend_factor);
    b->sample_mask = rs->sample_mask; b->stencil_ref = rs->stencil_ref;
    b->nvp = rs->nvp; memcpy(b->vp, rs->vp, sizeof(D3D12_VIEWPORT) * (rs->nvp < 16 ? rs->nvp : 16));
    b->nsc = rs->nsc; memcpy(b->sc, rs->sc, sizeof(D3D12_RECT) * (rs->nsc < 16 ? rs->nsc : 16));
}
static void scalars_put(RState *rs, const BindScalars *b) {
    binds_moved(rs);
    for (int s = 0; s < 6; s++) {
        memcpy(rs->st[s].cb_off, b->cb_off[s], sizeof b->cb_off[s]);
        memcpy(rs->st[s].cb_num, b->cb_num[s], sizeof b->cb_num[s]);
        rs->st[s].srv_count = b->srv_count[s];
    }
    memcpy(rs->uav_off, b->uav_off, sizeof b->uav_off); memcpy(rs->ud, b->ud, sizeof b->ud);
    memcpy(rs->vb_stride, b->vb_stride, sizeof b->vb_stride); memcpy(rs->vb_off, b->vb_off, sizeof b->vb_off);
    rs->ib_fmt = b->ib_fmt; rs->ib_off = b->ib_off; rs->nrtv = b->nrtv;
    memcpy(rs->blend_factor, b->blend_factor, sizeof b->blend_factor);
    rs->sample_mask = b->sample_mask; rs->stencil_ref = b->stencil_ref;
    rs->nvp = b->nvp; memcpy(rs->vp, b->vp, sizeof(D3D12_VIEWPORT) * (b->nvp < 16 ? b->nvp : 16));
    rs->nsc = b->nsc; memcpy(rs->sc, b->sc, sizeof(D3D12_RECT) * (b->nsc < 16 ? b->nsc : 16));
}
// the logged bindings back, newest first: each field gets what it held (with the reference the log kept), and the
// object the bundle had put there loses the reference its binding took
static void bundle_undo(std::vector<BindUndo> &log, size_t from) {
    for (size_t i = log.size(); i-- > from;) {
        GxObj *cur = *log[i].field;
        *log[i].field = log[i].was;
        if (cur && log[i].counted) obj_release(cur);
    }
    log.resize(from);
}
// D3D11 command lists hold the objects they use. The recorded calls here only name them; a list that runs once does so
// within a frame or two of its recording (released objects wait longer than that: gx.cpp obj_die), but a bundle runs for
// as long as the game keeps it: on its first run (or any list's second) every object it binds is collected and held
// until the list goes.
static void hold_list(CmdStream *s, std::vector<GxObj *> &seen) {
    std::sort(seen.begin(), seen.end());
    seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
    for (GxObj *o : seen) if (is_ours(o)) { obj_addref(o); s->held.push_back(o); }
    s->held.shrink_to_fit();
    s->holds = true;
}
// ExecuteCommandList(list, restore) on the immediate context: replayed on its state (bundles inherit it); with
// restore set, the bindings it had are put back afterwards (bundles: always, see bundle_undo).
static void STDMETHODCALLTYPE ctx_execute_command_list(GxContext *c, GxCmdList *l, BOOL restore) {
    if (!l || !l->stream) return;
    if (par_list(c, l, restore)) return;          // recorded by the drawing threads (gx_par.inl)
    __atomic_add_fetch(&g_replays, 1, __ATOMIC_RELAXED);
    static thread_local int depth;
    const ListNote note(l, restore, c->deferred ? 99 : depth, ((const CmdStream *)l->stream)->cmds.size());
    RState saved;
    bool keep = restore && c->rs;
    if (keep) {
        saved = *c->rs;
        // hold the saved bindings (they are put back as they were)
        for (auto &st : saved.st) {
            if (st.shader) obj_addref(st.shader);
            for (auto *x : st.cb) if (x) obj_addref(x);
            for (auto *x : st.srv) if (x) obj_addref(x);
            for (auto *x : st.samp) if (x) obj_addref(x);
        }
        for (auto *x : saved.uav) if (x) obj_addref(x);
        for (auto *x : saved.vb) if (x) obj_addref(x);
        for (auto *x : saved.rtv) if (x) obj_addref(x);
        GxObj *more[] = {saved.layout, saved.ib, saved.dsv, saved.blend, saved.depth, saved.raster};
        for (auto *x : more) if (x) obj_addref(x);
    }
    static thread_local std::vector<Inherited *> *spare_in;         // (all zero again when they come back)
    if (!spare_in) spare_in = new std::vector<Inherited *>();
    Inherited *in = NULL, *outer = g_inherited;
    if (((const CmdStream *)l->stream)->has_remap && c->rs) {
        if (!spare_in->empty()) { in = spare_in->back(); spare_in->pop_back(); } else in = new Inherited();
        CmdStream *cs = (CmdStream *)l->stream;
        if (!cs->remaps_listed) {
            for (const Cmd &cmd : cs->cmds) {
                if (cmd.slot != 159 && cmd.slot != 160) continue;
                UINT ist = (UINT)cmd.a[2], islot = (UINT)cmd.a[3];
                if (ist < 6 && islot < (cmd.slot == 160 ? N_SRV : N_CBV)) cs->remaps.push_back((cmd.slot == 160 ? 1u << 16 : 0u) | ist << 8 | islot);
            }
            std::sort(cs->remaps.begin(), cs->remaps.end());
            cs->remaps.erase(std::unique(cs->remaps.begin(), cs->remaps.end()), cs->remaps.end());
            cs->remaps_listed = true;
        }
        for (uint32_t m : cs->remaps) {
            const UINT st = m >> 8 & 0xff, i = m & 0xff;
            const StageState &ss = c->rs->st[st];
            if (m >> 16) { if ((in->srv[st][i] = ss.srv[i])) obj_addref(ss.srv[i]); continue; }
            if ((in->cb[st][i] = ss.cb[i])) obj_addref(ss.cb[i]);
            in->cb_off[st][i] = ss.cb_off[i];
            in->cb_num[st][i] = ss.cb_num[i];
        }
        g_inherited = in;
    }
    l->runs++;
    if (!c->deferred) bind_note(2, l, (uint64_t)__builtin_return_address(0), (uint64_t)l->flags << 8 | (restore ? 1 : 0), (uint32_t)depth);
    if (dump_capturing()) hlog("own: dump ev execute list %p restore %d depth %d (%zu commands; finished %llu frames ago on %p flags %x, run %llu times)", (void *)l,
                               (int)restore, depth, ((const CmdStream *)l->stream)->cmds.size(), (unsigned long long)(G.frames - l->finished_frame),
                               l->recorded_on, l->flags, (unsigned long long)l->runs);
    bool undo = !keep && c->rs && (l->flags & DEFERRED_BUNDLE) && depth < 8 && bundle_restore_on();
    static thread_local BindScalars *sc_at[8];
    static thread_local std::vector<BindUndo> undo_log;            // one log for every depth: each level undoes its part
    std::vector<BindUndo> *outer_undo = g_bind_undo;
    size_t undo_from = 0;
    if (undo) {
        if (!sc_at[depth]) sc_at[depth] = new BindScalars();
        scalars_save(c->rs, sc_at[depth]);
        undo_from = undo_log.size();
        g_bind_undo = &undo_log;
    }
    depth++;
    g_list_depth = depth;
    CmdStream *str = (CmdStream *)l->stream;
    std::vector<GxObj *> *outer_hold = g_hold;
    const GxCmdList *outer_list = g_list_now;
    std::vector<GxObj *> seen;
    bool hold = !c->deferred && !str->holds && ((l->flags & DEFERRED_BUNDLE) || l->runs > 1);
    g_hold = hold ? &seen : NULL;
    g_list_now = l;
    const bool outer_held = g_bind_held;
    g_bind_held = undo && str->holds;
    replay(c, str, depth, (l->flags & DEFERRED_BUNDLE) != 0);
    g_bind_held = outer_held;
    g_hold = outer_hold;
    g_list_now = outer_list;
    if (hold) hold_list(str, seen);
    depth--;
    g_list_depth = depth;
    if (undo) {
        g_bind_undo = outer_undo;
        bundle_undo(undo_log, undo_from);
        scalars_put(c->rs, sc_at[depth]);
    }
    if (dump_capturing()) hlog("own: dump ev execute list %p done", (void *)l);
    if (!c->deferred) bind_note(3, l, 0, ((const CmdStream *)l->stream)->cmds.size(), (uint32_t)depth);
    if (in) {
        g_inherited = outer;
        for (uint32_t m : ((const CmdStream *)l->stream)->remaps) {
            const UINT st = m >> 8 & 0xff, i = m & 0xff;
            if (m >> 16) { if (in->srv[st][i]) obj_release(in->srv[st][i]); in->srv[st][i] = NULL; }
            else { if (in->cb[st][i]) obj_release(in->cb[st][i]); in->cb[st][i] = NULL; }
        }
        spare_in->push_back(in);
    }
    if (keep) {
        RState *rs = c->rs;
        binds_moved(rs);
        for (int s = 0; s < 6; s++) {
            set_ref(rs->st[s].shader, saved.st[s].shader);
            for (UINT i = 0; i < N_CBV; i++) { set_ref(rs->st[s].cb[i], saved.st[s].cb[i]); rs->st[s].cb_off[i] = saved.st[s].cb_off[i]; rs->st[s].cb_num[i] = saved.st[s].cb_num[i]; }
            for (UINT i = 0; i < N_SRV; i++) set_ref(rs->st[s].srv[i], saved.st[s].srv[i]);
            rs->st[s].srv_count = saved.st[s].srv_count;
            for (UINT i = 0; i < N_SAMP; i++) set_ref(rs->st[s].samp[i], saved.st[s].samp[i]);
        }
        for (UINT i = 0; i < N_UAV; i++) set_ref(rs->uav[i], saved.uav[i]);
        for (UINT i = 0; i < 16; i++) { set_ref(rs->vb[i], saved.vb[i]); rs->vb_stride[i] = saved.vb_stride[i]; rs->vb_off[i] = saved.vb_off[i]; }
        for (UINT i = 0; i < 8; i++) set_ref(rs->rtv[i], saved.rtv[i]);
        set_ref(rs->layout, saved.layout); set_ref(rs->ib, saved.ib); set_ref(rs->dsv, saved.dsv);
        set_ref(rs->blend, saved.blend); set_ref(rs->depth, saved.depth); set_ref(rs->raster, saved.raster);
        rs->ib_fmt = saved.ib_fmt; rs->ib_off = saved.ib_off; rs->nrtv = saved.nrtv;
        memcpy(rs->blend_factor, saved.blend_factor, sizeof rs->blend_factor);
        rs->sample_mask = saved.sample_mask; rs->stencil_ref = saved.stencil_ref;
        rs->nvp = saved.nvp; memcpy(rs->vp, saved.vp, sizeof rs->vp);
        rs->nsc = saved.nsc; memcpy(rs->sc, saved.sc, sizeof rs->sc);
        // drop the holds taken above
        for (auto &st : saved.st) {
            if (st.shader) obj_release(st.shader);
            for (auto *x : st.cb) if (x) obj_release(x);
            for (auto *x : st.srv) if (x) obj_release(x);
            for (auto *x : st.samp) if (x) obj_release(x);
        }
        for (auto *x : saved.uav) if (x) obj_release(x);
        for (auto *x : saved.vb) if (x) obj_release(x);
        for (auto *x : saved.rtv) if (x) obj_release(x);
        GxObj *more[] = {saved.layout, saved.ib, saved.dsv, saved.blend, saved.depth, saved.raster};
        for (auto *x : more) if (x) obj_release(x);
    }
}
template <size_t... I> static void def_fill(std::index_sequence<I...>) { ((g_vt_def[I] = (void *)&rec_call<I>), ...); }
// The deferred table: recorders, except what has to happen at once (COM, Map / Unmap, updates of resource contents,
// queries, getters, the batch pointers, fences, FinishCommandList).
// Map on a deferred context: WRITE_DISCARD gives a fresh block (a copy of the resource as it is now, so bytes the game
// does not write keep their values); NO_OVERWRITE goes on writing the block of the list's current map.
static HRESULT STDMETHODCALLTYPE rec_map(GxContext *c, GxResource *r, UINT sub, UINT type, UINT flags, D3D11_MAPPED_SUBRESOURCE *m) {
    if (!r || !m || (type != D3D11_MAP_WRITE_DISCARD && type != D3D11_MAP_WRITE_NO_OVERWRITE))
        return ((HRESULT (STDMETHODCALLTYPE *)(GxContext *, GxResource *, UINT, UINT, UINT, D3D11_MAPPED_SUBRESOURCE *))g_vt[VT_CONTEXT][16])(c, r, sub, type, flags, m);
    CmdStream *s = ctx_stream(c);
    size_t off; UINT rp, dp;
    res_sub_layout(r, 0xffffffff, &off, &rp, &dp);
    size_t whole = r->dim == 1 ? r->bd.ByteWidth : res_sub_layout(r, 0xffffffff, &off, &rp, &dp);
    if (dump_capturing()) hlog("own: dump ev map %p (type %u) recorded on deferred context %p", (void *)r, type, (void *)c);
    uint8_t *&blk = s->mapped[r];
    if (type == D3D11_MAP_WRITE_DISCARD || !blk) {
        blk = (uint8_t *)malloc(whole ? whole : 1);
        memcpy(blk, res_cpu(r), whole);
        s->owned.push_back(blk);
    }
    res_sub_layout(r, sub, &off, &rp, &dp);
    m->pData = blk + off;
    m->RowPitch = r->addr && r->pitch ? r->pitch : rp;
    m->DepthPitch = dp;
    return S_OK;
}
static void STDMETHODCALLTYPE rec_unmap(GxContext *c, GxResource *r, UINT sub) {
    CmdStream *s = ctx_stream(c);
    auto it = s->mapped.find(r);
    if (!r || it == s->mapped.end() || !it->second) return;
    size_t off; UINT rp, dp;
    size_t whole = r->dim == 1 ? r->bd.ByteWidth : res_sub_layout(r, 0xffffffff, &off, &rp, &dp);
    Cmd cmd = {};
    cmd.slot = SLOT_REC_WRITE;
    cmd.a[0] = (uint64_t)r; cmd.a[1] = (uint64_t)it->second; cmd.a[2] = 0; cmd.a[3] = whole;
    obj_addref(r);                                 // held by the list (released with it: see cmdstream_free)
    s->cmds.push_back(cmd);
}
// UpdateSubresource on a deferred context: the source bytes copied now, written into the resource at replay
static void STDMETHODCALLTYPE rec_update(GxContext *c, GxResource *r, UINT sub, const D3D11_BOX *box, const void *src, UINT rowpitch, UINT depthpitch) {
    if (!r || !src) return;
    CmdStream *s = ctx_stream(c);
    if (r->dim == 1) {                             // a buffer: only the bytes it writes (box.left .. box.right)
        UINT x0 = box ? box->left : 0, x1 = box ? box->right : r->bd.ByteWidth;
        if (x1 > r->bd.ByteWidth) x1 = r->bd.ByteWidth;
        if (x1 <= x0) return;
        uint8_t *bb = (uint8_t *)malloc(x1 - x0);
        memcpy(bb, src, x1 - x0);
        s->owned.push_back(bb);
        Cmd cmd = {};
        cmd.slot = SLOT_REC_WRITE;
        cmd.a[0] = (uint64_t)r; cmd.a[1] = (uint64_t)bb; cmd.a[2] = x0; cmd.a[3] = x1 - x0;
        obj_addref(r);
        s->cmds.push_back(cmd);
        return;
    }
    if (box) {                                     // not seen so far (the title font's glyphs go through the immediate context): one
        static volatile int32_t lg;                // of these in a list keeps the texture as it was before the others in that list
        if (__atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: UpdateSubresource of a box on a deferred context: texture %p, sub %u", (void *)r, sub);
    }
    size_t off; UINT rp, dp;
    size_t whole = res_sub_layout(r, 0xffffffff, &off, &rp, &dp);
    uint8_t *blk = (uint8_t *)malloc(whole ? whole : 1);
    memcpy(blk, res_cpu(r), whole);                // the resource's bytes now, with the update applied on top
    s->owned.push_back(blk);
    GxResource tmp = *r;                           // update a stand-in whose memory is the block
    tmp.addr = (uint64_t)blk;
    tmp.g = NULL;
    ((void (STDMETHODCALLTYPE *)(GxContext *, GxResource *, UINT, const D3D11_BOX *, const void *, UINT, UINT))g_vt[VT_CONTEXT][49])(c, &tmp, sub, box, src, rowpitch, depthpitch);
    Cmd cmd = {};
    cmd.slot = SLOT_REC_WRITE;
    cmd.a[0] = (uint64_t)r; cmd.a[1] = (uint64_t)blk; cmd.a[2] = 0; cmd.a[3] = whole;
    obj_addref(r);
    s->cmds.push_back(cmd);
}
// Remap*Inheritance (159 constant buffers, 160 shader resources): arguments logged (signature not known yet), then recorded
template <unsigned S> static uint64_t STDMETHODCALLTYPE rec_remap_log(GxContext *c, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                                                       uint64_t a4, uint64_t a5, uint64_t a6) {
    ctx_stream(c)->has_remap = true;
    static volatile int32_t lg;
    int32_t k = __atomic_add_fetch(&lg, 1, __ATOMIC_RELAXED);
    if (k <= 6) {
        char extra[160] = "";
        if (a1 > 0x10000 && a1 < 0x7fffffffffffull && readable((const void *)a1, 32)) {
            const uint32_t *u = (const uint32_t *)a1;
            snprintf(extra, sizeof extra, " [a1 -> %08x %08x %08x %08x %08x %08x %08x %08x]", u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7]);
        }
        hlog("own: %s on deferred %p: %llx %llx %llx %llx %llx%s", S == 159 ? "RemapConstantBufferInheritance" : "RemapShaderResourceInheritance",
             (void *)c, (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, (unsigned long long)a4, extra);
    }
    return rec_call<S>(c, a0, a1, a2, a3, a4, a5, a6);
}
// UpdateSubresource1 (D3D11.x slot 117, with copy flags): the same; recorded generically it kept only the game's
// source and box pointers, read at replay after the game had reused that memory (the UI's per-element constants: the
// logo drawn with another element's transform, off its target)
static void STDMETHODCALLTYPE rec_update1(GxContext *c, GxResource *r, UINT sub, const D3D11_BOX *box, const void *src, UINT rowpitch, UINT depthpitch, UINT) {
    rec_update(c, r, sub, box, src, rowpitch, depthpitch);
}
static void def_vt_init() {
    def_fill(std::make_index_sequence<273>{});
    static const int now[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 16, 17, 28, 29, 30, 49, 113, 114, 117, 157, 211, 213, 214};
    for (int s : now) g_vt_def[s] = g_vt[VT_CONTEXT][s];
    for (int s = 73; s <= 111; s++) g_vt_def[s] = g_vt[VT_CONTEXT][s];   // getters
    g_vt_def[115] = (void *)def_finish_command_list;
    g_vt_def[212] = (void *)rec_fast_resources;
    g_vt_def[215] = (void *)rec_fast_from_batch;
    g_vt_def[47] = (void *)rec_copy_region;
    g_vt_def[116] = (void *)rec_copy_region1;
    g_vt_def[54] = (void *)rec_clear_dsv;
    g_vt_def[56] = (void *)rec_res_min_lod;
    g_vt_def[226] = (void *)rec_srv_min_lod;
    g_vt_def[16] = (void *)rec_map;
    g_vt_def[17] = (void *)rec_unmap;
    g_vt_def[49] = (void *)rec_update;
    g_vt_def[117] = (void *)rec_update1;
    g_vt_def[159] = (void *)rec_remap_log<159>;
    g_vt_def[160] = (void *)rec_remap_log<160>;
}
static void cmdstream_free(void *p) {
    CmdStream *s = (CmdStream *)p;
    for (const Cmd &c : s->cmds) if (c.slot == SLOT_REC_WRITE) obj_release((GxObj *)c.a[0]);
    for (GxObj *o : s->held) obj_release(o);
    delete s;
}
static void *const *g_vt_def_ptr() { return g_vt_def; }
