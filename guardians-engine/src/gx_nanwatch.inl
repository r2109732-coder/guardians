// gx_nanwatch.inl - GUARDIANS_NAN_WATCH=<s> (test): from that time on, every frame, the inf / NaN pixels of the lit color
// target (R11G11B10, at least 1600 wide) counted on the GPU after every GUARDIANS_NAN_WATCH_RUNS runs (default 32) of draws
// with one pixel shader. Where the count grows, the pixels' places and the shaders of those runs are logged. The groups begin
// at another run each frame, so the shader is the one all the logged groups share; =1 names it at once, at 10 frames per
// second. For faults that last a single frame, which GUARDIANS_NAN_RUNS (a dump of the frame after a hole was seen) misses.
// GUARDIANS_NAN_WATCH_PS=<hash prefix>,<hash prefix>..: looks only just before and just after the runs of those pixel shaders,
// and at the float textures they read; their constants (vertex and pixel shader) go to data\logs\nan\ for the bad frames and
// the good ones just before them, with the shaders themselves. A compute shader's prefix: what its dispatches write, looked at
// right after them, and their constants.
// GUARDIANS_NAN_WATCH_FRAMES=<n>: frames with bad pixels to log (default 40; the count goes on). Included by gx_render.inl.
static const char NANW_HLSL[] =
    "Texture2D<float4> t : register(t0);\n"
    "RWByteAddressBuffer o : register(u0);\n"
    "cbuffer C : register(b0) { uint slot, w, h, pad; };\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "  if (id.x >= w || id.y >= h) return;\n"
    "  uint3 v = asuint(t.Load(int3(id.xy, 0)).rgb);\n"
    "  if (all((v & 0x7f800000u) != 0x7f800000u)) return;\n"
    "  uint n; o.InterlockedAdd(slot * 128, 1, n);\n"
    "  if (n < 7) o.Store4(slot * 128 + 16 + n * 16, uint4(id.x | (id.y << 16), v));\n"
    "}\n";
struct NanRun { uint64_t vs, ps; uint32_t draw0, draws; bool blend; };
struct NanLook { size_t end; std::string in; };       // the runs of the frame up to here, or an input texture's name
struct NanConst { std::string name; std::vector<uint8_t> b; };
static struct {
    int on = -1, left = 40;
    double at;
    ID3D12RootSignature *rs;
    ID3D12PipelineState *pso;
    ID3D12Resource *buf, *rb;
    GxResource *t;
    NanRun cur;
    std::vector<NanRun> runs;
    std::vector<NanLook> looks;
    uint32_t every = 32, since;
    std::vector<NanConst> cb, cb_before;             // the wanted draws' constants, this frame and the one before
    uint32_t draw;
    uint64_t frames, bad;
} NW;
static const uint32_t NANW_SLOTS = 2048, NANW_BYTES = NANW_SLOTS * 128;
static bool nan_watch_on() {
    if (NW.on < 0) {
        char v[16] = {};
        NW.on = env_get("GUARDIANS_NAN_WATCH", v, sizeof v) && atof(v) > 0;
        NW.at = NW.on ? atof(v) : 0;
        if (env_get("GUARDIANS_NAN_WATCH_FRAMES", v, sizeof v)) NW.left = atoi(v);
        if (env_get("GUARDIANS_NAN_WATCH_RUNS", v, sizeof v) && atoi(v) > 0) NW.every = (uint32_t)atoi(v);
        if (NW.on) hlog("own: [nan] every frame from %.0f s on looked at (GUARDIANS_NAN_WATCH)", NW.at);
    }
    return NW.on > 0;
}
static bool nan_wanted(uint64_t ps) {                  // (GUARDIANS_NAN_WATCH_PS; none given: every group)
    static char want[256] = {1};
    if (want[0] == 1) { want[0] = 0; env_get("GUARDIANS_NAN_WATCH_PS", want, sizeof want); if (want[0]) NW.every = 1u << 30; }
    if (!want[0]) return false;
    char hx[24];
    snprintf(hx, sizeof hx, "%016llx", (unsigned long long)ps);
    for (const char *q = want; q && *q; q = strchr(q, ','), q = q ? q + 1 : NULL) {
        size_t n = strcspn(q, ",");
        if (n && !strncmp(q, hx, n)) return true;
    }
    return false;
}
static bool nan_ready() {
    if (NW.pso) return true;
    static bool failed;
    if (failed) return false;
    failed = true;
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    typedef HRESULT (WINAPI *compile_t)(const void *, SIZE_T, const char *, const void *, void *, const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
    compile_t compile = m ? (compile_t)(void *)GetProcAddress(m, "D3DCompile") : NULL;
    ID3DBlob *code = NULL, *err = NULL, *sig = NULL;
    if (!compile || FAILED(compile(NANW_HLSL, sizeof NANW_HLSL - 1, "nanwatch", NULL, NULL, "main", "cs_5_0", 1 << 13, 0, &code, &err))) {
        hlog("own: [nan] shader not compiled: %s", err ? (const char *)err->GetBufferPointer() : "no compiler");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE rg[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rg;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.Num32BitValues = 4;
    D3D12_ROOT_SIGNATURE_DESC rd = {2, rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    typedef HRESULT (WINAPI *ser_t)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    ser_t ser = (ser_t)(void *)GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature");
    if (!ser || FAILED(ser(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(G.d3d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&NW.rs))) return false;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT}, hr = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = NANW_BYTES; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(G.d3d->CreateCommittedResource(&hr, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&NW.rb))) return false;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(G.d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, __uuidof(ID3D12Resource), (void **)&NW.buf))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = NW.rs;
    pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
    if (FAILED(G.d3d->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&NW.pso))) return false;
    failed = false;
    return true;
}
static void nan_count(DList *l, GxResource *t, DXGI_FORMAT f, bool back) {   // its bad pixels into the next slot
    const D3D12_RESOURCE_STATES was = t->g->state;
    res_barrier(l, t->g, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const uint32_t base = gv_alloc(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = f;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    G.d3d->CreateShaderResourceView(t->g->r, &sv, heap_cpu(G.gpu_view, G.inc_view, base));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
    uv.Format = DXGI_FORMAT_R32_TYPELESS;
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uv.Buffer.NumElements = NANW_BYTES / 4;
    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    G.d3d->CreateUnorderedAccessView(NW.buf, NULL, &uv, heap_cpu(G.gpu_view, G.inc_view, base + 1));
    l->SetComputeRootSignature(NW.rs);
    l->SetComputeRootDescriptorTable(0, heap_gpu(G.gpu_view, G.inc_view, base));
    const UINT k[4] = {(UINT)NW.looks.size(), t->t2.Width, t->t2.Height, 0};
    l->SetComputeRoot32BitConstants(1, 4, k, 0);
    l->SetPipelineState(NW.pso);
    EC.pso = NULL;
    l->Dispatch((t->t2.Width + 7) / 8, (t->t2.Height + 7) / 8, 1);
    if (back) res_barrier(l, t->g, was);
}
static void nan_look(DList *l, bool now) {             // the run that just ended, on the target it drew into
    GxResource *t = NW.t;
    if (!t || !NW.cur.draws || !t->g || !t->g->r || NW.looks.size() >= NANW_SLOTS) return;
    if (res_format(t) != DXGI_FORMAT_R11G11B10_FLOAT || t->dim != 3 || t->t2.Width < 1600 || t->t2.SampleDesc.Count > 1) return;
    if (!nan_ready()) return;
    NW.runs.push_back(NW.cur);
    NW.cur.draws = 0;
    if (++NW.since < NW.every && !now) return;
    NW.since = 0;
    nan_count(l, t, DXGI_FORMAT_R11G11B10_FLOAT, true);
    NW.looks.push_back({NW.runs.size(), std::string()});
}
static void nan_file(const char *name, const void *p, size_t n) {
    std::wstring dir = std::wstring(g_dir) + L"data\\logs\\nan\\";
    CreateDirectoryW(dir.c_str(), NULL);
    FILE *f = _wfopen((dir + std::wstring(name, name + strlen(name))).c_str(), L"wb");
    if (f) { fwrite(p, 1, n, f); fclose(f); }
}
static bool nan_float(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R16_FLOAT ||
           f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R32_FLOAT;
}
static void nan_consts(RState *rs, int st, const char *sn) {   // a stage's constants kept, its shader saved
    static std::set<uint64_t> saved;
    GxShader *sh = rs->st[st].shader;
    char w[96], hx[20];
    snprintf(hx, sizeof hx, "%016llx", (unsigned long long)sh->hash);
    if (saved.insert(sh->hash).second) {
        snprintf(w, sizeof w, "%s-%s.dxbc", sn, hx);
        nan_file(w, sh->code, sh->len);
    }
    for (UINT i = 0; i < N_CBV; i++) {
        GxResource *cb = rs->st[st].cb[i];
        if (!sh->cb_vec4[i] || !cb || NW.cb.size() > 400) continue;
        const uint64_t o = rs->st[st].cb_off[i], tot = cb->bd.ByteWidth;
        uint64_t n = sh->cb_vec4[i] * 16ull;
        if (n > 4096) n = 4096;
        if (o >= tot) continue;
        if (o + n > tot) n = tot - o;
        const uint8_t *p = (const uint8_t *)res_cpu(cb) + o;
        if (!readable(p, n)) continue;
        snprintf(w, sizeof w, "d%u-%s-%.8s-cb%u", NW.draw, sn, hx, i);
        NW.cb.push_back({w, std::vector<uint8_t>(p, p + n)});
    }
}
static void nan_inputs(DList *l, RState *rs) {         // a wanted draw: what it reads
    char w[96];
    for (int st : {(int)ST_VS, (int)ST_PS}) {
        GxShader *sh = rs->st[st].shader;
        if (!sh) continue;
        const char *sn = st == ST_VS ? "vs" : "ps";
        nan_consts(rs, st, sn);
        for (UINT i = 0; i < N_SRV; i++) {
            GxView *v = rs->st[st].srv[i];
            if (!(sh->srv_mask[i / 64] >> (i % 64) & 1) || !v || !v->res || v->res->dim != 3 || !v->res->g || !v->res->g->r || NW.looks.size() >= NANW_SLOTS) continue;
            GxResource *t = v->res;
            const D3D11_SHADER_RESOURCE_VIEW_DESC *sd = (const D3D11_SHADER_RESOURCE_VIEW_DESC *)v->desc;
            const DXGI_FORMAT f = sd->Format ? sd->Format : (DXGI_FORMAT)res_format(t);
            if (t->t2.SampleDesc.Count > 1 || (rs->dsv && rs->dsv->res == t) || !nan_float(f)) continue;
            if (!nan_ready()) return;
            nan_count(l, t, f, false);
            snprintf(w, sizeof w, "%s t%u of draw %u PS %016llx: %ux%u format %u at %llx", sn, i, NW.draw, rs->st[ST_PS].shader ? (unsigned long long)rs->st[ST_PS].shader->hash : 0ull,
                     t->t2.Width, t->t2.Height, (unsigned)f, (unsigned long long)t->addr);
            NW.looks.push_back({NW.runs.size(), w});
        }
    }
}
static void nan_dispatch(DList *l, RState *rs) {       // after a dispatch
    if (now_s() < NW.at || !rs->st[ST_CS].shader || !nan_wanted(rs->st[ST_CS].shader->hash)) return;
    nan_consts(rs, ST_CS, "cs");
    char w[96];
    for (UINT i = 0; i < N_UAV; i++) {
        GxView *v = rs->uav[i];
        if (!v || !v->res || v->res->dim != 3 || !v->res->g || !v->res->g->r || NW.looks.size() >= NANW_SLOTS) continue;
        const D3D11_UNORDERED_ACCESS_VIEW_DESC *ud = (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)v->desc;
        const DXGI_FORMAT f = ud->Format ? ud->Format : (DXGI_FORMAT)res_format(v->res);
        if (!nan_float(f) || !nan_ready()) continue;
        nan_count(l, v->res, f, true);
        snprintf(w, sizeof w, "written by CS %016llx u%u: %ux%u format %u at %llx", (unsigned long long)rs->st[ST_CS].shader->hash, i, v->res->t2.Width, v->res->t2.Height,
                 (unsigned)f, (unsigned long long)v->res->addr);
        NW.looks.push_back({NW.runs.size(), w});
    }
}
static void nan_run(DList *l, RState *rs) {            // before a draw
    if (!nan_watch_on() || now_s() < NW.at) return;
    GxResource *t = rs->nrtv && rs->rtv[0] ? rs->rtv[0]->res : NULL;
    const uint64_t ps = rs->st[ST_PS].shader ? rs->st[ST_PS].shader->hash : 0, vs = rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0;
    if (t != NW.t || ps != NW.cur.ps) {
        nan_look(l, t != NW.t || nan_wanted(ps) || nan_wanted(NW.cur.ps));
        NW.t = t;
        const D3D11_BLEND_DESC *bd = rs->blend ? (const D3D11_BLEND_DESC *)rs->blend->desc : NULL;
        NW.cur = {vs, ps, NW.draw, 0, bd && bd->RenderTarget[0].BlendEnable};
    }
    if (!NW.cur.draws && nan_wanted(ps)) nan_inputs(l, rs);
    NW.cur.draws++;
    NW.draw++;
}
static void nan_present() {                            // at present (G.lock held)
    if (!nan_watch_on() || now_s() < NW.at) return;
    nan_look(gfx_list(), true);
    NW.t = NULL;
    NW.cur = {};
    NW.draw = 0;
    if (NW.looks.empty()) return;
    NW.since = (uint32_t)(NW.frames * 7 % NW.every);
    DList *l = gfx_list();
    const uint32_t used = (uint32_t)NW.looks.size() * 128;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = NW.buf; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    l->ResourceBarrier(1, &b);
    l->CopyBufferRegion(NW.rb, 0, NW.buf, 0, used);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    l->ResourceBarrier(1, &b);
    const uint64_t z = ring_alloc(used, 256);
    memset(G.ring_cpu + z, 0, used);
    l->CopyBufferRegion(NW.buf, 0, G.ring, z, used);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    l->ResourceBarrier(1, &b);
    gfx_submit();
    gfx_wait(G.submitted);
    const uint32_t *p = NULL;
    D3D12_RANGE rr = {0, used}, none = {0, 0};
    NW.frames++;
    if (SUCCEEDED(NW.rb->Map(0, &rr, (void **)&p)) && p) {
        bool any = false;
        uint32_t before = 0;
        for (size_t i = 0; i < NW.looks.size(); i++) {
            const uint32_t *s = p + i * 32, n = s[0];
            if (!NW.looks[i].in.empty()) {                              // an input
                if (n && NW.left > 0) {
                    hlog("own: [nan] %.2f s frame %llu: %s: %u inf / NaN pixels", now_s(), (unsigned long long)G.frames, NW.looks[i].in.c_str(), n);
                    for (uint32_t k = 0; k < n && k < 7; k++)
                        hlog("own: [nan]   at (%u,%u): %08x %08x %08x", s[4 + k * 4] & 0xffff, s[4 + k * 4] >> 16, s[5 + k * 4], s[6 + k * 4], s[7 + k * 4]);
                }
                continue;
            }
            if (n > before) {
                if (!any) NW.bad++;
                any = true;
                if (NW.left > 0) {
                    const size_t from = i ? NW.looks[i - 1].end : 0;
                    hlog("own: [nan] %.2f s frame %llu: %u inf / NaN pixels (%u before) after runs %zu-%zu of %zu", now_s(),
                         (unsigned long long)G.frames, n, before, from, NW.looks[i].end - 1, NW.runs.size());
                    for (uint32_t k = 0; k < n && k < 7; k++)
                        hlog("own: [nan]   at (%u,%u): %08x %08x %08x", s[4 + k * 4] & 0xffff, s[4 + k * 4] >> 16, s[5 + k * 4], s[6 + k * 4], s[7 + k * 4]);
                    for (size_t k = from; k < NW.looks[i].end; k++) {
                        const NanRun &r = NW.runs[k];
                        hlog("own: [nan]   run %zu: draws %u-%u VS %016llx PS %016llx%s", k, r.draw0, r.draw0 + r.draws - 1, (unsigned long long)r.vs,
                             (unsigned long long)r.ps, r.blend ? " blended" : "");
                    }
                }
            }
            before = n;
        }
        if (any && NW.left > 0) {
            NW.left--;
            char w[160];
            for (int good = 0; good < 2; good++)
                for (const NanConst &c : good ? NW.cb_before : NW.cb) {
                    snprintf(w, sizeof w, "f%llu-%s-%s.bin", (unsigned long long)G.frames, good ? "before" : "bad", c.name.c_str());
                    nan_file(w, c.b.data(), c.b.size());
                }
        }
        if (!any) NW.cb_before.swap(NW.cb);
        NW.cb.clear();
        NW.rb->Unmap(0, &none);
    }
    if (NW.frames % 200 == 0) hlog("own: [nan] %.1f s: %llu of %llu frames had inf / NaN pixels in the lit target (%zu runs, %zu looks in this one)", now_s(),
                                   (unsigned long long)NW.bad, (unsigned long long)NW.frames, NW.runs.size(), NW.looks.size());
    NW.runs.clear();
    NW.looks.clear();
}
