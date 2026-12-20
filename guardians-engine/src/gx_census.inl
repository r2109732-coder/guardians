// gx_census.inl - how the game's draws arrive (GUARDIANS_LIST_CENSUS=1, every 300 frames in the log): through which kind of
// command list, how many a list, how long each kind takes, and how many lists change anything the lists after them
// depend on (resource states, uploads: g_tab_epoch). Included by gx_defer.inl.
struct ListKind { uint64_t lists, draws, cmds, ticks, moved, moves, hist[8], hdraws[8], disp; };
static struct { int on = -1; ListKind k[3]; uint64_t frame0, draws0, tsc0; uint64_t same; uint64_t runs; } LC;
static bool lc_on() {
    if (LC.on < 0) { char v[8]; LC.on = env_get("GUARDIANS_LIST_CENSUS", v, sizeof v) && v[0] == '1'; }
    return LC.on > 0;
}
// the calls between two bundles that put them in order (kinds below), and the bundles and draws since the last one
static struct { uint64_t n[12], lists, draws, runs, rlists[8], rdraws[8], q_lists, q_draws, state, work[8]; } LR;
enum { LB_DRAW, LB_DISPATCH, LB_CLEAR, LB_COPY, LB_QBEGIN, LB_QEND, LB_QGET, LB_MAP, LB_FENCE, LB_PRESENT, LB_LIST, LB_OTHER };
static int lc_bin(uint64_t d) { return d == 0 ? 0 : d == 1 ? 1 : d < 5 ? 2 : d < 17 ? 3 : d < 65 ? 4 : d < 257 ? 5 : d < 1025 ? 6 : 7; }
static int g_list_depth_now();
static void lc_break(int kind) {
    if (LC.on <= 0 || g_list_depth_now()) return;
    LR.n[kind]++;
    if (!LR.lists) return;
    LR.runs++;
    LR.rlists[lc_bin(LR.lists)]++; LR.rdraws[lc_bin(LR.lists)] += LR.draws;
    LR.lists = LR.draws = 0;
}
struct ListNote {
    int kind = -1;
    uint64_t d0 = 0, t0 = 0, x0 = 0;
    uint32_t e0 = 0;
    size_t cmds = 0;
    ListNote(const GxCmdList *l, bool restore, int depth, size_t n) {
        if (depth || !lc_on()) return;
        kind = l->flags & 0x20000 ? 0 : restore ? 1 : 2;
        d0 = G.draws; x0 = G.dispatches; e0 = g_tab_own; cmds = n;
        t0 = __rdtsc();
    }
    ~ListNote() {
        if (kind < 0) return;
        uint64_t t = __rdtsc() - t0, d = G.draws - d0;
        if (kind) lc_break(LB_LIST); else { LR.lists++; LR.draws += d; if (oq_counting()) { LR.q_lists++; LR.q_draws += d; } }
        ListKind &k = LC.k[kind];
        k.lists++; k.draws += d; k.cmds += cmds; k.ticks += t; k.disp += G.dispatches - x0;
        if (g_tab_own != e0) { k.moved++; k.moves += g_tab_own - e0; }
        k.hist[lc_bin(d)]++; k.hdraws[lc_bin(d)] += d;
    }
};
static void lc_frame() {                          // (the frame's end)
    if (!lc_on()) return;
    lc_break(LB_PRESENT);
    if (!LC.frame0) { LC.frame0 = G.frames; LC.draws0 = G.draws; LC.tsc0 = __rdtsc(); memset(LC.k, 0, sizeof LC.k); return; }
    uint64_t n = G.frames - LC.frame0;
    if (n < 100) return;
    const uint64_t t = __rdtsc() - LC.tsc0;
    uint64_t in = 0;
    static const char *const name[3] = {"bundles", "lists with restore", "lists without"};
    for (int i = 0; i < 3; i++) {
        const ListKind &k = LC.k[i];
        in += k.draws;
        if (!k.lists) continue;
        char line[512];
        int m = 0;
        static const char *const bin[8] = {"0", "1", "2-4", "5-16", "17-64", "65-256", "257-1024", "more"};
        for (int b = 0; b < 8; b++) if (k.hist[b]) m += snprintf(line + m, sizeof line - m, " %s: %.0f (%.0f)", bin[b], (double)k.hist[b] / n, (double)k.hdraws[b] / n);
        hlog("own: list census: %s a frame: %.0f, %.0f draws, %.1f dispatches, %.0f calls, %.1f%% of the time; %.1f of them moved something (%.1f moves); by draws:%s", name[i],
             (double)k.lists / n, (double)k.draws / n, (double)k.disp / n, (double)k.cmds / n, 100.0 * k.ticks / t, (double)k.moved / n, (double)k.moves / n, line);
    }
    static uint64_t nothing0;
    hlog("own: list census: %llu frames, %.0f draws a frame, %.0f of them in no list; %.0f left out (they change nothing)", (unsigned long long)n, (double)(G.draws - LC.draws0) / n,
         (double)(G.draws - LC.draws0 - in) / n, (double)(g_draws_nothing - nothing0) / n);
    nothing0 = g_draws_nothing;
    static const char *const what[12] = {"draw", "dispatch", "clear", "copy", "query begin", "query end", "query get", "map", "fence", "present", "other list", "other"};
    char line[512];
    int m = 0;
    for (int b = 0; b < 12; b++) if (LR.n[b]) m += snprintf(line + m, sizeof line - m, " %s %.0f", what[b], (double)LR.n[b] / n);
    hlog("own: list census: between bundles, a frame:%s; in a query: %.0f bundles, %.0f draws", line, (double)LR.q_lists / n, (double)LR.q_draws / n);
    m = 0;
    static const char *const bin[8] = {"0", "1", "2-4", "5-16", "17-64", "65-256", "257-1024", "more"};
    for (int b = 0; b < 8; b++) if (LR.rlists[b]) m += snprintf(line + m, sizeof line - m, " %s: %.1f (%.0f draws)", bin[b], (double)LR.rlists[b] / n, (double)LR.rdraws[b] / n);
    hlog("own: list census: runs of bundles a frame: %.1f; by bundles:%s", (double)LR.runs / n, line);
    memset(&LR, 0, sizeof LR);
    LC.frame0 = G.frames; LC.draws0 = G.draws; LC.tsc0 = __rdtsc();
    memset(LC.k, 0, sizeof LC.k);
}
