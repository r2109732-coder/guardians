// gx_fillwatch.inl - (diagnostic) the draw-argument fill and the instance counts the draws read: GUARDIANS_FILL_WATCH=<s>
// From <s> seconds on, into data\logs\fillwatch.txt:
//   - every run of the fill CS (b7acbd0cde66b897: instance count of record i = bit StartInstanceLocation of the mask in
//     user data 4): the buffer, the byte offset of its first record, how many, the mask;
//   - each record's newest run, once the GPU is past it: "LOST" when its count in memory is not the bit that run wrote
//     although the record's other fields are as they were when it was dispatched; "RECOPIED" when the other fields
//     changed (the CPU copied an object's arguments in there again after the run was dispatched);
//   - per frame, once the GPU is done with it: the indirect draws from shared argument buffers that read instance
//     count 0, as the set changes (records newly 0 / no longer 0, with the vertex shader and the record's newest run).
// Only shared argument buffers (own_shared) are looked at: their memory is what the GPU reads.
struct FwRec { uint64_t fence, frame; uint32_t mask, other; bool checked; };
struct FwDraw { GxResource *res; uint32_t off; uint64_t vs; uint32_t vb0; };
struct FwFrame { uint64_t fence, frame; std::vector<FwDraw> draws; };
static std::mutex g_fw_lock;
static FILE *g_fw;
static double g_fw_from = -1;
static std::map<std::pair<GxResource *, uint32_t>, FwRec> g_fw_recs;     // (buffer, record byte offset) -> its newest fill run
static std::vector<FwDraw> g_fw_cur;                                       // this frame's indirect draws (shared buffers)
static std::deque<FwFrame> g_fw_frames;
static std::set<std::pair<GxResource *, uint32_t>> g_fw_zero;              // records read as 0 in the last checked frame
static int64_t g_fw_lines, g_fw_runs, g_fw_checked, g_fw_lost, g_fw_recopied;
static int fw_state = -1;
static bool fw_on() {
    if (fw_state < 0) {
        char v[32] = {};
        fw_state = env_get("GUARDIANS_FILL_WATCH", v, sizeof v) && v[0] ? 1 : 0;
        if (fw_state) {
            g_fw_from = atof(v);
            g_fw = _wfopen((std::wstring(g_dir) + L"data\\logs\\fillwatch.txt").c_str(), L"w");
            hlog("own: GUARDIANS_FILL_WATCH from %.1f s -> data\\logs\\fillwatch.txt%s", g_fw_from, g_fw ? "" : " (could not be opened)");
            if (!g_fw) fw_state = 0;
        }
    }
    return fw_state > 0 && now_s() >= g_fw_from;
}
static void fw_put(const char *fmt, ...) {
    if (!g_fw || g_fw_lines >= 400000) return;
    g_fw_lines++;
    va_list ap;
    va_start(ap, fmt);
    fprintf(g_fw, "%9.3f ", now_s());
    vfprintf(g_fw, fmt, ap);
    va_end(ap);
    fputc('\n', g_fw);
}
static bool fw_read(GxResource *r, uint32_t off, uint32_t w[5]) {
    if (!r || !r->own_shared || (uint64_t)off + 20 > r->bd.ByteWidth) return false;
    return safe_copy((uint8_t *)w, res_cpu(r) + off, 20);
}
static uint32_t fw_other(const uint32_t w[5]) { return (w[0] * 2654435761u) ^ (w[2] * 40503u) ^ (w[3] * 2246822519u) ^ (w[4] * 97u); }
// rd_dispatch, G.lock held, after the dispatch was recorded
static void fw_dispatch(RState *rs, UINT x) {
    if (!fw_on()) return;
    GxShader *cs = rs->st[ST_CS].shader;
    if (!cs || cs->hash != 0xb7acbd0cde66b897ull) return;
    GxView *v = rs->uav[0];
    if (!v || !v->res) return;
    const D3D11_UNORDERED_ACCESS_VIEW_DESC *u = (const D3D11_UNORDERED_ACCESS_VIEW_DESC *)v->desc;
    uint32_t base = (uint32_t)(u->Buffer.FirstElement * 4ull) + rs->uav_off[0] + rs->ud[15];
    std::lock_guard<std::mutex> g(g_fw_lock);
    g_fw_runs++;
    for (uint32_t k = 0; k < x; k++) {
        uint32_t w[5] = {};
        fw_read(v->res, base + 20 * k, w);
        g_fw_recs[{v->res, base + 20 * k}] = {G.submitted + 1, G.frames, rs->ud[4], fw_other(w), false};
    }
    fw_put("fill f%llu buf %p base %u (rec %u) n %u mask %08x (first %u off %u rest %u)%s", (unsigned long long)G.frames, (void *)v->res, base, base / 20, x,
           rs->ud[4], (unsigned)u->Buffer.FirstElement, rs->uav_off[0], rs->ud[15], v->res->own_shared ? "" : " NOT SHARED");
}
// rd_draw_indirect, before rd_draw takes G.lock - only notes the draw
static void fw_draw(RState *rs, GxResource *args, UINT off) {
    if (!fw_on() || !args || !args->own_shared) return;
    std::lock_guard<std::mutex> g(g_fw_lock);
    g_fw_cur.push_back({args, off, rs->st[ST_VS].shader ? rs->st[ST_VS].shader->hash : 0, rs->vb[0] && rs->vb[0]->dim == 1 ? rs->vb[0]->bd.ByteWidth : 0});
}
static void fw_freed(GxResource *r) {
    if (fw_state <= 0) return;
    std::lock_guard<std::mutex> g(g_fw_lock);
    for (auto it = g_fw_recs.lower_bound({r, 0}); it != g_fw_recs.end() && it->first.first == r;) it = g_fw_recs.erase(it);
    for (FwFrame &f : g_fw_frames) for (FwDraw &d : f.draws) if (d.res == r) d.res = NULL;
    for (FwDraw &d : g_fw_cur) if (d.res == r) d.res = NULL;
    for (auto it = g_fw_zero.lower_bound({r, 0}); it != g_fw_zero.end() && it->first == r;) it = g_fw_zero.erase(it);
    fw_put("freed buf %p", (void *)r);
}
static const char *fw_rec_note(const std::pair<GxResource *, uint32_t> &k, uint64_t done, const uint32_t w[5], char *b, size_t n) {
    auto r = g_fw_recs.find(k);
    if (r == g_fw_recs.end()) { snprintf(b, n, "no fill seen"); return b; }
    snprintf(b, n, "newest fill f%llu mask %08x -> bit %u%s%s", (unsigned long long)r->second.frame, r->second.mask, (r->second.mask >> (w[4] & 31)) & 1,
             r->second.fence > done ? " (GPU not past it yet)" : "", fw_other(w) != r->second.other ? ", copied in again since" : "");
    return b;
}
// frame end (before the frame's list is submitted)
static void fw_frame_end() {
    if (fw_state <= 0 || now_s() < g_fw_from) return;
    std::lock_guard<std::mutex> g(g_fw_lock);
    uint64_t done = G.fence->GetCompletedValue();
    // each record's newest run, once the GPU is past it
    uint32_t lost = 0, recopied = 0;
    for (auto &kv : g_fw_recs) {
        FwRec &r = kv.second;
        if (r.checked || r.fence > done) continue;
        r.checked = true;
        uint32_t w[5];
        if (!fw_read(kv.first.first, kv.first.second, w)) continue;
        g_fw_checked++;
        uint32_t e = (r.mask >> (w[4] & 31)) & 1;
        if (w[1] == e) continue;
        bool copied = fw_other(w) != r.other;
        if (copied) { g_fw_recopied++; if (recopied++ < 6) fw_put("RECOPIED buf %p rec %u: count %u, the fill f%llu (mask %08x) wrote %u; now %u %u %u %u %u",
                                                              (void *)kv.first.first, kv.first.second / 20, w[1], (unsigned long long)r.frame, r.mask, e, w[0], w[1], w[2], w[3], w[4]); }
        else { g_fw_lost++; if (lost++ < 12) fw_put("LOST buf %p rec %u: count %u, the fill f%llu (mask %08x) wrote %u, nothing newer; %u %u %u %u %u",
                                                    (void *)kv.first.first, kv.first.second / 20, w[1], (unsigned long long)r.frame, r.mask, e, w[0], w[1], w[2], w[3], w[4]); }
    }
    if (lost > 12 || recopied > 6) fw_put("this frame: %u lost, %u copied in again after their fill", lost, recopied);
    if (G.frames % 120 == 0) fw_put("totals: %lld runs, %lld records checked, %lld lost, %lld copied in again", (long long)g_fw_runs, (long long)g_fw_checked,
                                    (long long)g_fw_lost, (long long)g_fw_recopied);
    // this frame's indirect draws: checked once the GPU is past the frame
    g_fw_frames.push_back({G.submitted + 1, G.frames, std::move(g_fw_cur)});
    g_fw_cur.clear();
    while (!g_fw_frames.empty() && g_fw_frames.front().fence <= done) {
        FwFrame &f = g_fw_frames.front();
        std::set<std::pair<GxResource *, uint32_t>> zero;
        std::map<std::pair<GxResource *, uint32_t>, const FwDraw *> by;
        for (const FwDraw &d : f.draws) {
            uint32_t w[5];
            if (!d.res || !fw_read(d.res, d.off, w)) continue;
            if (!w[0] || !w[1]) { zero.insert({d.res, d.off}); by[{d.res, d.off}] = &d; }
        }
        std::vector<std::pair<GxResource *, uint32_t>> now0, now1;
        for (auto &k : zero) if (!g_fw_zero.count(k)) now0.push_back(k);
        for (auto &k : g_fw_zero) if (!zero.count(k)) now1.push_back(k);
        if (!now0.empty() || !now1.empty()) {
            fw_put("frame %llu: %zu indirect draws, %zu read count 0 (%zu newly, %zu no longer)", (unsigned long long)f.frame, f.draws.size(), zero.size(), now0.size(), now1.size());
            int shown = 0;
            for (auto &k : now0) {
                if (shown++ >= 60) break;
                const FwDraw *d = by[k];
                uint32_t w[5] = {};
                fw_read(k.first, k.second, w);
                char b[160];
                fw_put("  0 buf %p rec %u: VS %016llx vb0 %u; %u %u %u %u %u; %s", (void *)k.first, k.second / 20, (unsigned long long)d->vs, d->vb0,
                       w[0], w[1], w[2], w[3], w[4], fw_rec_note(k, done, w, b, sizeof b));
            }
            shown = 0;
            for (auto &k : now1) {
                if (shown++ >= 20) break;
                fw_put("  1 buf %p rec %u", (void *)k.first, k.second / 20);
            }
        }
        g_fw_zero.swap(zero);
        g_fw_frames.pop_front();
    }
    while (g_fw_frames.size() > 16) g_fw_frames.pop_front();
    if (g_fw) fflush(g_fw);
}
