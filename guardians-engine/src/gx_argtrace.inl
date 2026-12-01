// gx_argtrace.inl - (diagnostic) the draw-argument buffers' story: GUARDIANS_ARGS_TRACE=1
// The user's missing rocks (2026-11-25): indirect draws whose argument buffer the GPU had not written yet were read
// on the CPU (zeros) and dropped - ~20000 in one second for one new buffer, then it drew. This logs, per buffer
// (D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS): when it was made, every frame it lost draws (how many, its age), the
// dispatches that bind it as a UAV (first ones per buffer, the compute shader, skipped or run) and its end.
// Lines start "own: args:". Only the render thread touches the table except at_made / at_freed (locked).
struct ArgsTrace {
    uint64_t made_frame = 0, first_drop = 0, last_drop_frame = 0, drops = 0, frame_drops = 0, written_frame = 0;
    uint32_t dispatch_lines = 0;
    uint64_t vs_first = 0;
    uint64_t made_ra = 0;
};
static std::mutex g_at_lock;
static std::unordered_map<GxResource *, ArgsTrace> g_at;
static std::vector<GxResource *> g_at_frame;      // buffers with drops this frame
static int64_t g_at_lines;
static bool at_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_ARGS_TRACE", v, sizeof v) && v[0] == '1'; if (on) hlog("own: GUARDIANS_ARGS_TRACE=1"); }
    return on > 0;
}
static bool at_is_args(const GxResource *r) { return r && r->dim == 1 && (r->bd.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS); }
static bool at_line() { return g_at_lines++ < 3000; }
static void at_made(GxResource *r) {
    if (!at_on() || !at_is_args(r)) return;
    std::lock_guard<std::mutex> g(g_at_lock);
    ArgsTrace &t = g_at[r];
    t = ArgsTrace();
    t.made_frame = G.frames;
    t.made_ra = r->made_ra;
    char made[64];
    where(r->made_ra, made, sizeof made);
    if (at_line()) hlog("own: args: buffer %p made at frame %llu (%u B, bind %#x, misc %#x, at %s)", (void *)r, (unsigned long long)G.frames,
                        r->bd.ByteWidth, r->bd.BindFlags, r->bd.MiscFlags, made);
}
static void at_freed(GxResource *r) {
    if (!at_on() || !at_is_args(r)) return;
    std::lock_guard<std::mutex> g(g_at_lock);
    auto it = g_at.find(r);
    if (it == g_at.end()) return;
    if (at_line()) hlog("own: args: buffer %p freed at frame %llu (made at frame %llu; %llu draws dropped; first GPU write at frame %llu)", (void *)r,
                        (unsigned long long)G.frames, (unsigned long long)it->second.made_frame, (unsigned long long)it->second.drops,
                        (unsigned long long)it->second.written_frame);
    g_at.erase(it);
}
static ArgsTrace *at_get(GxResource *r) {
    std::lock_guard<std::mutex> g(g_at_lock);
    auto it = g_at.find(r);
    if (it == g_at.end()) { ArgsTrace &t = g_at[r]; t.made_frame = ~0ull; return &t; }   // made before the trace knew it
    return &it->second;
}
static void at_drop(GxResource *r, uint64_t vs) {
    if (!at_on()) return;
    ArgsTrace *t = at_get(r);
    if (!t->drops) { t->first_drop = G.frames; t->vs_first = vs; }
    t->drops++;
    if (t->last_drop_frame != G.frames + 1) { t->last_drop_frame = G.frames + 1; t->frame_drops = 0; g_at_frame.push_back(r); }
    t->frame_drops++;
}
// a dispatch (run or skipped) with argument buffers among its UAVs
static void at_dispatch(RState *rs, const char *what) {
    if (!at_on()) return;
    {   // every dispatch of the argument-filling compute shader (first 400): its UAVs, whatever they are
        static int64_t n_fill;
        if (rs->st[ST_CS].shader && rs->st[ST_CS].shader->hash == 0xb7acbd0cde66b897ull && n_fill++ < 400) {
            std::string u;
            for (UINT i = 0; i < N_UAV; i++) {
                GxView *v = rs->uav[i];
                if (!v || !v->res) continue;
                char b[96];
                snprintf(b, sizeof b, " u%u=%p(%u B misc %#x)", i, (void *)v->res, v->res->dim == 1 ? v->res->bd.ByteWidth : 0u,
                         v->res->dim == 1 ? v->res->bd.MiscFlags : 0u);
                u += b;
            }
            hlog("own: args: frame %llu: fill CS %s at game+%#llx%s:%s", (unsigned long long)G.frames, what, (unsigned long long)draw_site_now(),
                 g_list_depth_now() ? " (list)" : "", u.c_str());
        }
    }
    for (UINT i = 0; i < N_UAV; i++) {
        GxView *v = rs->uav[i];
        if (!v || !at_is_args(v->res)) continue;
        ArgsTrace *t = at_get(v->res);
        bool first_write = !t->written_frame && what[0] == 'r';
        if (first_write) t->written_frame = G.frames;
        if ((t->dispatch_lines < 3 || first_write) && at_line()) {
            t->dispatch_lines++;
            hlog("own: args: frame %llu: dispatch %s, CS %016llx, u%u = buffer %p (made at frame %llu, %llu draws dropped so far)%s", (unsigned long long)G.frames,
                 what, rs->st[ST_CS].shader ? (unsigned long long)rs->st[ST_CS].shader->hash : 0ull, i, (void *)v->res,
                 (unsigned long long)t->made_frame, (unsigned long long)t->drops, g_list_depth_now() ? " (from a command list)" : "");
        }
    }
}
static void at_frame_end() {
    if (!at_on() || g_at_frame.empty()) return;
    for (GxResource *r : g_at_frame) {
        ArgsTrace *t = at_get(r);
        if (!at_line()) break;
        hlog("own: args: frame %llu: buffer %p %s %llu draws (made at frame %llu, first drop at frame %llu, %llu in all; GPU writes it: %s; first VS %016llx)",
             (unsigned long long)G.frames, (void *)r, r->own_shared ? "(shared) has instance count 0 in memory at record for" : "lost",
             (unsigned long long)t->frame_drops, (unsigned long long)t->made_frame,
             (unsigned long long)t->first_drop, (unsigned long long)t->drops, r->g && r->g->gpu_written ? "yes" : "no", (unsigned long long)t->vs_first);
    }
    g_at_frame.clear();
}
