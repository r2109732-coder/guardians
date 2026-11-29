// gx_psocache.inl - pipelines made ahead of time.
// data\cache\pipelines2.bin keeps a recipe for every pipeline the game has needed: what the game gave to make it (its
// shaders' original bytecode, the input layout, the blend / depth / rasterizer descriptions as given, the formats). At
// every start, threads rebuild each recipe through this engine's own code (the shader rewrite, gfx_desc) and make its
// D3D12 pipeline while the title and the loading screens run, so play does not stop to compile one. A recipe holds
// nothing of the engine's, so an updated engine keeps the cache: it makes the same recipes again with its own changes.
// The first format (pipelines.bin: finished D3D12 descriptions, one engine build's) is still read: each of its pipelines
// is used when its description is still this engine's, and becomes a recipe then; the file is deleted once all of its
// pipelines have recipes. GUARDIANS_PSO_CACHE=0: off; GUARDIANS_PSO_THREADS=<n> threads at start (default 6).
// Included by gx_render.inl before gfx_pso.
static const char PC_MAGIC2[32] = "guardians pipelines 2";       // (zeros after it)
static const char PC_MAGIC1[] = "guardians pipelines 1 ";          // + the writing build's __DATE__ " " __TIME__
static const size_t PC_MAGIC1_LEN = sizeof PC_MAGIC1 - 1 + 11 + 1 + 8 + 1;
enum : uint32_t {
    PC_SHDR = 0x52444853, PC_PSOG = 0x474f5350, PC_PSOC = 0x434f5350,   // format 1
    PC_GSH2 = 0x32485347, PC_GLY2 = 0x32594c47, PC_GST2 = 0x32545347,   // format 2: the game's shader / layout / state
    PC_GPS2 = 0x32535047, PC_GCS2 = 0x32534347,                         // ... a graphics / compute recipe
};
#pragma pack(push, 1)
struct PcGfx { uint64_t sh[5], layout, state[3]; uint32_t sample_mask, ptype, nrt, rtf[8], dsf, samples; };
#pragma pack(pop)
struct GfxDescMem { std::vector<uint8_t> ps_linked; std::vector<D3D12_INPUT_ELEMENT_DESC> ie; std::vector<std::string> names; };
static uint64_t gfx_key(const RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, const DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf, UINT samples,
                        bool so, bool depth_always);
static void gfx_desc(const RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, const DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf, UINT samples,
                     bool depth_always, D3D12_GRAPHICS_PIPELINE_STATE_DESC &d, GfxDescMem &m, int logs);
enum { PCE_QUEUED, PCE_MAKING, PCE_MADE, PCE_CLAIMED, PCE_FAILED };
struct PcEntry { int state; ID3D12PipelineState *p; bool null_slot; uint64_t check; bool old; };   // check: a format-1 description's hash
static struct PsoCache {
    int on = -1;
    std::mutex lock;
    std::condition_variable cv;
    std::unordered_map<uint64_t, PcEntry> ent;   // made ahead (by key), taken by gfx_pso / cs_pso
    std::unordered_set<uint64_t> keys;           // this run's keys that have a recipe (in the file or about to be)
    std::unordered_set<uint64_t> rids;           // the recipes in the file (by their bytes)
    std::unordered_set<uint64_t> shaders, layouts, states;   // the objects in the file
    std::vector<uint8_t> pending;                // records to append (written by the status thread)
    volatile int loaded = 0;
    uint64_t used = 0, used_old = 0, stale = 0, waited = 0, noted = 0;   // (the status line)
    std::vector<uint8_t> file;                   // pipelines2.bin as read at start
    size_t file_good = 0;                        // the end of its last whole record
} PC;
static std::wstring pc_path2() { return std::wstring(g_dir) + L"data\\cache\\pipelines2.bin"; }
static std::wstring pc_path1() { return std::wstring(g_dir) + L"data\\cache\\pipelines.bin"; }
static bool pc_on() {
    if (PC.on < 0) { char v[8]; PC.on = env_get("GUARDIANS_PSO_CACHE", v, sizeof v) && v[0] == '0' ? 0 : 1; }
    return PC.on > 0;
}
static void pc_put(std::vector<uint8_t> &b, const void *p, size_t n) { b.insert(b.end(), (const uint8_t *)p, (const uint8_t *)p + n); }
template <class T> static void pc_put(std::vector<uint8_t> &b, const T &v) { pc_put(b, &v, sizeof v); }
static uint32_t pc_state_size(uint32_t slot) {
    return slot == 20 ? sizeof(D3D11_BLEND_DESC) : slot == 21 || slot == 70 ? sizeof(D3D11_DEPTH_STENCIL_DESC) : slot == 22 ? sizeof(D3D11_RASTERIZER_DESC) : 0;
}
static bool pc_read(const std::wstring &path, std::vector<uint8_t> &f) {
    f.clear();
    FILE *fp = _wfopen(path.c_str(), L"rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (n > 0) { f.resize((size_t)n); if (fread(f.data(), 1, f.size(), fp) != f.size()) f.clear(); }
    fclose(fp);
    return !f.empty();
}
// a format-1 description's hash, field by field (no padding): the same description made now gives the same number
static uint64_t pc_bc_hash(const D3D12_SHADER_BYTECODE &s) {
    return s.pShaderBytecode && s.BytecodeLength ? fnv(0x5348445253484452ull, s.pShaderBytecode, s.BytecodeLength) | 1 : 0;
}
static uint64_t pc_desc_hash(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &d) {
    uint64_t h = 0x4445534331303031ull;
    auto u = [&](uint32_t v) { h = fnv(h, &v, 4); };
    const D3D12_SHADER_BYTECODE *b[5] = {&d.VS, &d.PS, &d.DS, &d.HS, &d.GS};
    for (auto *x : b) { uint64_t k = pc_bc_hash(*x); h = fnv(h, &k, 8); }
    u(d.BlendState.AlphaToCoverageEnable); u(d.BlendState.IndependentBlendEnable);
    for (int i = 0; i < 8; i++) {
        const D3D12_RENDER_TARGET_BLEND_DESC &t = d.BlendState.RenderTarget[i];
        u(t.BlendEnable); u(t.LogicOpEnable); u(t.SrcBlend); u(t.DestBlend); u(t.BlendOp); u(t.SrcBlendAlpha); u(t.DestBlendAlpha);
        u(t.BlendOpAlpha); u(t.LogicOp); u(t.RenderTargetWriteMask);
    }
    u(d.SampleMask);
    const D3D12_RASTERIZER_DESC &r = d.RasterizerState;
    u(r.FillMode); u(r.CullMode); u(r.FrontCounterClockwise); u((uint32_t)r.DepthBias); h = fnv(h, &r.DepthBiasClamp, 4);
    h = fnv(h, &r.SlopeScaledDepthBias, 4); u(r.DepthClipEnable); u(r.MultisampleEnable); u(r.AntialiasedLineEnable);
    u(r.ForcedSampleCount); u(r.ConservativeRaster);
    const D3D12_DEPTH_STENCIL_DESC &z = d.DepthStencilState;
    u(z.DepthEnable); u(z.DepthWriteMask); u(z.DepthFunc); u(z.StencilEnable); u(z.StencilReadMask); u(z.StencilWriteMask);
    const D3D12_DEPTH_STENCILOP_DESC *faces[2] = {&z.FrontFace, &z.BackFace};
    for (auto *f : faces) { u(f->StencilFailOp); u(f->StencilDepthFailOp); u(f->StencilPassOp); u(f->StencilFunc); }
    u(d.IBStripCutValue); u(d.PrimitiveTopologyType); u(d.NumRenderTargets);
    for (UINT i = 0; i < 8; i++) u(i < d.NumRenderTargets ? (uint32_t)d.RTVFormats[i] : 0u);
    u(d.DSVFormat); u(d.SampleDesc.Count); u(d.SampleDesc.Quality);
    u(d.InputLayout.NumElements);
    for (UINT i = 0; i < d.InputLayout.NumElements; i++) {
        const D3D12_INPUT_ELEMENT_DESC &e = d.InputLayout.pInputElementDescs[i];
        if (e.SemanticName) h = fnv(h, e.SemanticName, strlen(e.SemanticName));
        u(e.SemanticIndex); u(e.Format); u(e.InputSlot); u(e.AlignedByteOffset); u(e.InputSlotClass); u(e.InstanceDataStepRate);
    }
    return h;
}

// ---- recipes written (under PC.lock; the objects once per file)
static void pc_put_shader(std::vector<uint8_t> &b, const GxShader *s) {
    if (!PC.shaders.insert(s->orig_hash).second) return;
    pc_put(b, (uint32_t)PC_GSH2); pc_put(b, s->orig_hash); pc_put(b, s->stage); pc_put(b, s->orig_len); pc_put(b, s->orig, s->orig_len);
}
static void pc_put_layout(std::vector<uint8_t> &b, const GxLayout *l) {
    if (!PC.layouts.insert(l->hash).second) return;
    pc_put(b, (uint32_t)PC_GLY2); pc_put(b, l->hash); pc_put(b, (uint32_t)l->elems.size());
    for (size_t i = 0; i < l->elems.size(); i++) {
        uint16_t n = (uint16_t)l->names[i].size();
        pc_put(b, n); pc_put(b, l->names[i].data(), n);
        pc_put(b, &l->elems[i].SemanticIndex, sizeof(D3D11_INPUT_ELEMENT_DESC) - offsetof(D3D11_INPUT_ELEMENT_DESC, SemanticIndex));
    }
}
static void pc_put_state(std::vector<uint8_t> &b, const GxState *s) {
    if (!PC.states.insert(s->hash).second) return;
    uint32_t n = pc_state_size(s->slot);
    pc_put(b, (uint32_t)PC_GST2); pc_put(b, s->hash); pc_put(b, s->slot); pc_put(b, n); pc_put(b, s->desc, n);
}
// a pipeline the game has needed (made now, or made ahead from the first format): its recipe, for the next start
static void pc_note_gfx(uint64_t key, const RState *rs, D3D12_PRIMITIVE_TOPOLOGY_TYPE ptype, const DXGI_FORMAT *rtf, UINT nrt, DXGI_FORMAT dsf,
                        UINT samples) {
    if (!pc_on()) return;
    std::lock_guard<std::mutex> g(PC.lock);
    if (!PC.keys.insert(key).second) return;
    PcGfx r;
    memset(&r, 0, sizeof r);
    for (int s = 0; s < 5; s++) {
        const GxShader *x = rs->st[s].shader;
        if (x && !x->orig) return;               // (its original bytes were not readable: no recipe)
        r.sh[s] = x ? x->orig_hash : 0;
    }
    const GxState *st[3] = {rs->blend, rs->depth, rs->raster};
    for (int k = 0; k < 3; k++) {
        if (st[k] && !pc_state_size(st[k]->slot)) return;
        r.state[k] = st[k] ? st[k]->hash : 0;
    }
    r.layout = rs->layout ? rs->layout->hash : 0;
    r.sample_mask = rs->sample_mask; r.ptype = ptype; r.nrt = nrt;
    for (UINT i = 0; i < nrt && i < 8; i++) r.rtf[i] = rtf[i];
    r.dsf = dsf; r.samples = samples;
    if (!PC.rids.insert(fnv(0x4750533252454350ull, &r, sizeof r)).second) return;
    std::vector<uint8_t> &b = PC.pending;
    for (int s = 0; s < 5; s++) if (rs->st[s].shader) pc_put_shader(b, rs->st[s].shader);
    if (rs->layout) pc_put_layout(b, rs->layout);
    for (int k = 0; k < 3; k++) if (st[k]) pc_put_state(b, st[k]);
    pc_put(b, (uint32_t)PC_GPS2); pc_put(b, r);
    PC.noted++;
}
static void pc_note_cs(uint64_t key, const GxShader *cs) {
    if (!pc_on()) return;
    std::lock_guard<std::mutex> g(PC.lock);
    if (!PC.keys.insert(key).second || !cs->orig) return;
    if (!PC.rids.insert(fnv(0x4353325245435000ull, &cs->orig_hash, 8)).second) return;
    pc_put_shader(PC.pending, cs);
    pc_put(PC.pending, (uint32_t)PC_GCS2); pc_put(PC.pending, cs->orig_hash);
    PC.noted++;
}
static void pc_stale() { std::lock_guard<std::mutex> g(PC.lock); PC.stale++; }
// the new records to the file (the status thread, every 10 s), and what the cache did since the last line
static void pc_flush() {
    if (!pc_on() || !PC.loaded) return;
    std::vector<uint8_t> b;
    uint64_t used, used_old, stale, waited, noted;
    { std::lock_guard<std::mutex> g(PC.lock); b.swap(PC.pending); used = PC.used; used_old = PC.used_old; stale = PC.stale; waited = PC.waited; noted = PC.noted; }
    static uint64_t last[5];
    uint64_t now[5] = {used, used_old, stale, waited, noted};
    if (memcmp(now, last, sizeof now)) {
        hlog("own: pipeline cache: %llu made ahead used (%llu waited for, %llu from the first format; %llu of those out of date), %llu new recipes",
             (unsigned long long)(used + used_old), (unsigned long long)waited, (unsigned long long)used_old, (unsigned long long)stale, (unsigned long long)noted);
        memcpy(last, now, sizeof now);
    }
    if (b.empty()) return;
    FILE *f = _wfopen(pc_path2().c_str(), L"ab");
    if (!f) return;
    fwrite(b.data(), 1, b.size(), f);
    fclose(f);
}
// a pipeline made ahead (key): taken, or false - the caller makes it (one still being made is waited for)
static bool pc_take(uint64_t key, ID3D12PipelineState **p, bool *null_slot, uint64_t *check) {
    if (!pc_on()) return false;
    std::unique_lock<std::mutex> g(PC.lock);
    auto it = PC.ent.find(key);
    if (it == PC.ent.end()) return false;
    if (it->second.state == PCE_QUEUED) { it->second.state = PCE_CLAIMED; return false; }   // not started: made here
    if (it->second.state == PCE_MAKING) {
        PC.waited++;
        PC.cv.wait(g, [&] { auto i = PC.ent.find(key); return i == PC.ent.end() || i->second.state != PCE_MAKING; });
        it = PC.ent.find(key);
        if (it == PC.ent.end()) return false;
    }
    if (it->second.state != PCE_MADE) return false;
    *p = it->second.p;
    *null_slot = it->second.null_slot;
    *check = it->second.check;
    if (it->second.old) PC.used_old++; else PC.used++;
    PC.ent.erase(it);
    return true;
}

// ---- at start
struct PcLoad {
    struct Sh { uint32_t stage, len; const uint8_t *p; GxShader *obj; };
    struct Ly { std::vector<D3D11_INPUT_ELEMENT_DESC> e; std::vector<std::string> names; GxLayout *obj; };
    struct St { uint32_t slot, size; const uint8_t *p; GxState *obj; };
    std::unordered_map<uint64_t, Sh> sh;
    std::unordered_map<uint64_t, Ly> ly;
    std::unordered_map<uint64_t, St> st;
    std::vector<PcGfx> gfx;
    std::vector<uint64_t> cs;
    // the first format's pipelines (descriptions with pointers into old)
    std::vector<uint8_t> old;
    struct Old { uint64_t key; bool null_slot, compute; D3D12_GRAPHICS_PIPELINE_STATE_DESC d; std::vector<D3D12_INPUT_ELEMENT_DESC> ie;
                 std::vector<std::string> names; D3D12_SHADER_BYTECODE cs; };
    std::vector<Old *> olds;
    struct Job { uint64_t key; int kind; size_t i; };   // kind 0 graphics recipe, 1 compute recipe, 2 first format
    std::vector<Job> jobs;
};
static PcLoad *g_pcl;
// pipelines2.bin read (on the device's thread: the objects' hashes are known before the game's first pipeline)
static void pc_parse2(PcLoad &L) {
    std::vector<uint8_t> &f = PC.file;
    size_t p = sizeof PC_MAGIC2, good = p;
    auto get = [&](void *dst, size_t n) { if (p + n > f.size()) { p = f.size() + 1; return false; } memcpy(dst, f.data() + p, n); p += n; return true; };
    while (p + 4 <= f.size()) {
        uint32_t tag = 0;
        get(&tag, 4);
        if (tag == PC_GSH2) {
            uint64_t h = 0; uint32_t stage = 0, n = 0;
            if (!get(&h, 8) || !get(&stage, 4) || !get(&n, 4) || p + n > f.size()) break;
            L.sh[h] = {stage, n, f.data() + p, NULL};
            p += n;
            PC.shaders.insert(h);
        } else if (tag == PC_GLY2) {
            uint64_t h = 0; uint32_t ne = 0;
            if (!get(&h, 8) || !get(&ne, 4) || ne > 64) break;
            PcLoad::Ly y;
            y.obj = NULL;
            y.e.resize(ne);
            y.names.resize(ne);
            bool ok = true;
            const size_t tail = sizeof(D3D11_INPUT_ELEMENT_DESC) - offsetof(D3D11_INPUT_ELEMENT_DESC, SemanticIndex);
            for (uint32_t i = 0; i < ne && ok; i++) {
                uint16_t n = 0;
                ok = get(&n, 2) && p + n <= f.size();
                if (!ok) break;
                y.names[i].assign((const char *)f.data() + p, n);
                p += n;
                memset(&y.e[i], 0, sizeof y.e[i]);
                ok = get(&y.e[i].SemanticIndex, tail);
            }
            if (!ok) break;
            L.ly[h] = std::move(y);
            PC.layouts.insert(h);
        } else if (tag == PC_GST2) {
            uint64_t h = 0; uint32_t slot = 0, n = 0;
            if (!get(&h, 8) || !get(&slot, 4) || !get(&n, 4) || n > 264 || p + n > f.size()) break;
            L.st[h] = {slot, n, f.data() + p, NULL};
            p += n;
            PC.states.insert(h);
        } else if (tag == PC_GPS2) {
            PcGfx r;
            if (!get(&r, sizeof r)) break;
            if (PC.rids.insert(fnv(0x4750533252454350ull, &r, sizeof r)).second) L.gfx.push_back(r);
        } else if (tag == PC_GCS2) {
            uint64_t h = 0;
            if (!get(&h, 8)) break;
            if (PC.rids.insert(fnv(0x4353325245435000ull, &h, 8)).second) L.cs.push_back(h);
        } else break;
        good = p;
    }
    PC.file_good = good;
}
static void pc_parse1(PcLoad &L) {                // the first format (any build's), for the description check
    std::vector<uint8_t> &f = L.old;
    std::unordered_map<uint64_t, std::pair<const uint8_t *, uint32_t>> sh;
    size_t p = PC_MAGIC1_LEN;
    auto get = [&](void *dst, size_t n) { if (p + n > f.size()) { p = f.size() + 1; return false; } memcpy(dst, f.data() + p, n); p += n; return true; };
    while (p + 4 <= f.size()) {
        uint32_t tag = 0;
        get(&tag, 4);
        if (tag == PC_SHDR) {
            uint64_t h = 0; uint32_t n = 0;
            if (!get(&h, 8) || !get(&n, 4) || p + n > f.size()) break;
            sh[h] = {f.data() + p, n};
            p += n;
        } else if (tag == PC_PSOG) {
            uint64_t key = 0, s[5] = {}; uint32_t ns = 0, ne = 0;
            PcLoad::Old *o = new PcLoad::Old();
            o->compute = false;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC &d = o->d;
            memset(&d, 0, sizeof d);
            if (!get(&key, 8) || !get(&ns, 4) || !get(s, sizeof s)) { delete o; break; }
            get(&d.BlendState, sizeof d.BlendState); get(&d.SampleMask, 4); get(&d.RasterizerState, sizeof d.RasterizerState);
            get(&d.DepthStencilState, sizeof d.DepthStencilState); get(&d.IBStripCutValue, sizeof d.IBStripCutValue);
            get(&d.PrimitiveTopologyType, sizeof d.PrimitiveTopologyType); get(&d.NumRenderTargets, 4); get(d.RTVFormats, sizeof d.RTVFormats);
            get(&d.DSVFormat, sizeof d.DSVFormat); get(&d.SampleDesc, sizeof d.SampleDesc);
            if (!get(&ne, 4) || ne > 64) { delete o; break; }
            o->ie.resize(ne);
            o->names.resize(ne);
            bool ok = true;
            for (uint32_t i = 0; i < ne && ok; i++) {
                uint16_t n = 0;
                ok = get(&n, 2) && p + n <= f.size();
                if (!ok) break;
                o->names[i].assign((const char *)f.data() + p, n); p += n;
                D3D12_INPUT_ELEMENT_DESC &e = o->ie[i];
                get(&e.SemanticIndex, 4); get(&e.Format, sizeof e.Format); get(&e.InputSlot, 4); get(&e.AlignedByteOffset, 4);
                get(&e.InputSlotClass, sizeof e.InputSlotClass); ok = get(&e.InstanceDataStepRate, 4);
            }
            if (!ok) { delete o; break; }
            for (uint32_t i = 0; i < ne; i++) o->ie[i].SemanticName = o->names[i].c_str();
            d.InputLayout = {ne ? o->ie.data() : NULL, ne};
            D3D12_SHADER_BYTECODE *bcs[5] = {&d.VS, &d.PS, &d.DS, &d.HS, &d.GS};
            for (int k = 0; k < 5; k++)
                if (s[k]) { auto it = sh.find(s[k]); if (it == sh.end()) ok = false; else *bcs[k] = {it->second.first, it->second.second}; }
            o->key = key;
            o->null_slot = ns != 0;
            if (ok) L.olds.push_back(o); else delete o;
        } else if (tag == PC_PSOC) {
            uint64_t key = 0, s = 0;
            if (!get(&key, 8) || !get(&s, 8)) break;
            auto it = sh.find(s);
            if (it == sh.end()) continue;
            PcLoad::Old *o = new PcLoad::Old();
            o->compute = true;
            o->key = key;
            o->null_slot = false;
            o->cs = {it->second.first, it->second.second};
            L.olds.push_back(o);
        } else break;
    }
}
static DWORD WINAPI pc_pool_thread(void *q);
struct PcPool { volatile LONG64 next; size_t n; std::function<void(size_t)> fn; };
static DWORD WINAPI pc_pool_thread(void *v) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    PcPool *q = (PcPool *)v;
    for (;;) {
        size_t i = (size_t)(InterlockedIncrement64(&q->next) - 1);
        if (i >= q->n) break;
        q->fn(i);
    }
    return 0;
}
static int pc_threads() {
    char v[16];
    int n = env_get("GUARDIANS_PSO_THREADS", v, sizeof v) ? atoi(v) : 6;
    return n < 1 ? 1 : n > 32 ? 32 : n;
}
static void pc_pool_run(size_t n, std::function<void(size_t)> fn) {   // fn(0..n-1) on the threads, this one among them
    PcPool q;
    q.next = 0; q.n = n; q.fn = fn;
    std::vector<HANDLE> hs;
    for (int t = 1; t < pc_threads() && (size_t)t < n; t++) { HANDLE h = CreateThread(NULL, 0, pc_pool_thread, &q, 0, NULL); if (h) hs.push_back(h); }
    pc_pool_thread(&q);
    if (!hs.empty()) WaitForMultipleObjects((DWORD)hs.size(), hs.data(), TRUE, INFINITE);
    for (HANDLE h : hs) CloseHandle(h);
}
static double pc_now() { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (double)t.QuadPart / f.QuadPart; }
static DWORD WINAPI pc_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    PcLoad &L = *g_pcl;
    double t0 = pc_now();
    // 1. the game's objects, rebuilt by this engine (the shader rewrite runs on the threads)
    std::vector<uint64_t> shs;
    for (auto &kv : L.sh) shs.push_back(kv.first);
    size_t sh_failed = 0;
    if (!shs.empty()) {                            // (the first alone: the rewrite's one-time set-up)
        auto one = [&](size_t i) {
            PcLoad::Sh &s = L.sh.find(shs[i])->second;
            void *o = NULL;
            if (SUCCEEDED(make_shader(NULL, s.stage, s.p, s.len, &o))) s.obj = (GxShader *)o;
        };
        one(0);
        pc_pool_run(shs.size() - 1, [&](size_t i) { one(i + 1); });
        for (auto &kv : L.sh) if (!kv.second.obj) sh_failed++;
    }
    double t1 = pc_now();
    for (auto &kv : L.ly) {
        PcLoad::Ly &y = kv.second;
        for (size_t i = 0; i < y.e.size(); i++) y.e[i].SemanticName = y.names[i].c_str();
        void *o = NULL;
        if (SUCCEEDED(dev_create_layout(NULL, y.e.empty() ? NULL : y.e.data(), (UINT)y.e.size(), NULL, 0, &o))) y.obj = (GxLayout *)o;
    }
    for (auto &kv : L.st) {
        void *o = NULL;
        if (SUCCEEDED(make_state(NULL, kv.second.slot, kv.second.p, kv.second.size, NULL, &o))) kv.second.obj = (GxState *)o;
    }
    // 2. each recipe's key, as the game's draws will make it
    RState *rs = new RState();
    auto fill = [&](RState *x, const PcGfx &r) {
        memset((void *)x, 0, sizeof *x);
        for (int s = 0; s < 5; s++) {
            if (!r.sh[s]) continue;
            auto it = L.sh.find(r.sh[s]);
            if (it == L.sh.end() || !it->second.obj) return false;
            x->st[s].shader = it->second.obj;
        }
        if (r.layout) { auto it = L.ly.find(r.layout); if (it == L.ly.end() || !it->second.obj) return false; x->layout = it->second.obj; }
        GxState **sp[3] = {&x->blend, &x->depth, &x->raster};
        for (int k = 0; k < 3; k++) {
            if (!r.state[k]) continue;
            auto it = L.st.find(r.state[k]);
            if (it == L.st.end() || !it->second.obj) return false;
            *sp[k] = it->second.obj;
        }
        x->sample_mask = r.sample_mask;
        return r.nrt <= 8 && x->st[ST_VS].shader != NULL;
    };
    size_t unusable = 0, dup = 0;
    {
        std::lock_guard<std::mutex> g(PC.lock);
        for (size_t i = 0; i < L.gfx.size(); i++) {
            const PcGfx &r = L.gfx[i];
            if (!fill(rs, r)) { unusable++; continue; }
            uint64_t key = gfx_key(rs, (D3D12_PRIMITIVE_TOPOLOGY_TYPE)r.ptype, (const DXGI_FORMAT *)r.rtf, r.nrt, (DXGI_FORMAT)r.dsf, r.samples, false, false);
            if (!PC.keys.insert(key).second) { dup++; continue; }   // (the game has made it already, or another recipe)
            PC.ent[key] = {PCE_QUEUED, NULL, false, 0};
            L.jobs.push_back({key, 0, i});
        }
        for (size_t i = 0; i < L.cs.size(); i++) {
            auto it = L.sh.find(L.cs[i]);
            if (it == L.sh.end() || !it->second.obj) { unusable++; continue; }
            uint64_t key = fnv(0xc0ffee, &it->second.obj->hash, 8);
            if (!PC.keys.insert(key).second) { dup++; continue; }
            PC.ent[key] = {PCE_QUEUED, NULL, false, 0};
            L.jobs.push_back({key, 1, i});
        }
    }
    size_t recipe_jobs = L.jobs.size();
    // 3. the first format's pipelines that no recipe covers (checked against this engine's description when taken)
    size_t old_n = 0, old_left = 0;
    bool old_file = pc_read(pc_path1(), L.old) && L.old.size() >= PC_MAGIC1_LEN && !memcmp(L.old.data(), PC_MAGIC1, sizeof PC_MAGIC1 - 1);
    if (old_file) {
        pc_parse1(L);
        std::lock_guard<std::mutex> g(PC.lock);
        for (size_t i = 0; i < L.olds.size(); i++) {
            PcLoad::Old *o = L.olds[i];
            old_n++;
            if (PC.keys.count(o->key) || PC.ent.count(o->key)) continue;   // a recipe has it
            old_left++;
            o->d.pRootSignature = G.rs_gfx;
            PC.ent[o->key] = {PCE_QUEUED, NULL, o->null_slot, o->compute ? 0 : pc_desc_hash(o->d), true};
            L.jobs.push_back({o->key, 2, i});
        }
    }
    PC.loaded = 1;                                 // (new recipes may be written from here on)
    double t2 = pc_now();
    // 4. the pipelines, on the threads (the game takes one that is ready, waits for one being made, makes one not started)
    volatile LONG64 made = 0, failed = 0;
    pc_pool_run(L.jobs.size(), [&](size_t j) {
        const PcLoad::Job &job = L.jobs[j];
        {
            std::lock_guard<std::mutex> g(PC.lock);
            auto it = PC.ent.find(job.key);
            if (it == PC.ent.end() || it->second.state != PCE_QUEUED) return;
            it->second.state = PCE_MAKING;
        }
        ID3D12PipelineState *ps = NULL;
        bool ns = false;
        HRESULT hr = E_FAIL;
        if (job.kind == 0) {
            RState *x = new RState();
            const PcGfx &r = L.gfx[job.i];
            if (fill(x, r)) {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
                GfxDescMem m;
                gfx_desc(x, (D3D12_PRIMITIVE_TOPOLOGY_TYPE)r.ptype, (const DXGI_FORMAT *)r.rtf, r.nrt, (DXGI_FORMAT)r.dsf, r.samples, false, d, m, 1);
                ns = !m.ie.empty();
                hr = G.d3d->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), (void **)&ps);
            }
            delete x;
        } else if (job.kind == 1) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = G.rs_cs;
            d.CS = bc(L.sh.find(L.cs[job.i])->second.obj);
            hr = G.d3d->CreateComputePipelineState(&d, __uuidof(ID3D12PipelineState), (void **)&ps);
        } else {
            PcLoad::Old *o = L.olds[job.i];
            ns = o->null_slot;
            if (o->compute) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
                d.pRootSignature = G.rs_cs;
                d.CS = o->cs;
                hr = G.d3d->CreateComputePipelineState(&d, __uuidof(ID3D12PipelineState), (void **)&ps);
            } else hr = G.d3d->CreateGraphicsPipelineState(&o->d, __uuidof(ID3D12PipelineState), (void **)&ps);
        }
        if (FAILED(hr)) { ps = NULL; InterlockedIncrement64(&failed); } else InterlockedIncrement64(&made);
        {
            std::lock_guard<std::mutex> g(PC.lock);
            PcEntry &e = PC.ent[job.key];
            e.state = ps ? PCE_MADE : PCE_FAILED;
            e.p = ps;
            e.null_slot = ns;
        }
        PC.cv.notify_all();
    });
    double t3 = pc_now();
    // 5. the rebuilt objects go (the pipelines keep what they need); a first-format file whose pipelines all have recipes goes
    for (auto &kv : L.sh) if (kv.second.obj) obj_release(kv.second.obj);
    for (auto &kv : L.ly) if (kv.second.obj) obj_release(kv.second.obj);
    for (auto &kv : L.st) if (kv.second.obj) obj_release(kv.second.obj);
    delete rs;
    hlog("own: pipeline cache: %lld pipelines made ahead in %.2f s on %d threads (%lld failed; %.2f s for the pipelines themselves): %zu from recipes "
         "(%zu shaders rebuilt in %.2f s, %zu failed; %zu recipes not usable, %zu already made or the same as another), %zu from the first format",
         (long long)made, t3 - t0, pc_threads(), (long long)failed, t3 - t2, recipe_jobs, L.sh.size(), t1 - t0, sh_failed, unusable, dup,
         L.jobs.size() - recipe_jobs);
    if (old_file) {
        if (!old_left) {
            DeleteFileW(pc_path1().c_str());
            hlog("own: pipeline cache: the first-format file's %zu pipelines all have recipes now: it is deleted", old_n);
        } else hlog("own: pipeline cache: the first-format file has %zu pipelines without a recipe yet (of %zu): each becomes one when the game uses it",
                    old_left, old_n);
    }
    for (PcLoad::Old *o : L.olds) delete o;
    L.olds.clear();
    std::vector<uint8_t>().swap(L.old);
    std::vector<uint8_t>().swap(PC.file);         // (the shader bytes were only needed for the rebuild)
    L.sh.clear(); L.ly.clear(); L.st.clear(); L.gfx.clear(); L.cs.clear(); L.jobs.clear();
    return 0;
}
static void pc_start() {
    if (!pc_on()) return;
    std::wstring path = pc_path2();
    CreateDirectoryW((std::wstring(g_dir) + L"data\\cache").c_str(), NULL);
    g_pcl = new PcLoad();
    bool have = pc_read(path, PC.file) && PC.file.size() >= sizeof PC_MAGIC2 && !memcmp(PC.file.data(), PC_MAGIC2, sizeof PC_MAGIC2);
    if (have) {
        pc_parse2(*g_pcl);
        if (PC.file_good < PC.file.size()) {      // a damaged tail (a run that ended mid-write): cut, so new records follow whole ones
            hlog("own: pipeline cache: %zu damaged bytes at the end of the file cut off", PC.file.size() - PC.file_good);
            if (FILE *fp = _wfopen(path.c_str(), L"wb")) { fwrite(PC.file.data(), 1, PC.file_good, fp); fclose(fp); }
        }
        hlog("own: pipeline cache: %zu graphics and %zu compute recipes, %zu shaders (%zu bytes)", g_pcl->gfx.size(), g_pcl->cs.size(), g_pcl->sh.size(),
             PC.file.size());
    } else {
        bool written = false;                     // (a process just ended may hold it a moment longer)
        for (int tries = 0; tries < 20 && !written; tries++) {
            if (FILE *fp = _wfopen(path.c_str(), L"wb")) { written = fwrite(PC_MAGIC2, 1, sizeof PC_MAGIC2, fp) == sizeof PC_MAGIC2; fclose(fp); }
            if (!written) Sleep(250);
        }
        if (!written) { hlog("own: pipeline cache: %ls cannot be written (error %lu): off for this run", path.c_str(), GetLastError()); PC.on = 0; return; }
        PC.file.clear();
        hlog("own: pipeline cache: no recipes yet (each pipeline the game needs is kept for the next start)");
    }
    HANDLE t = CreateThread(NULL, 0, pc_thread, NULL, 0, NULL);
    if (t) CloseHandle(t); else { PC.loaded = 1; }
}
