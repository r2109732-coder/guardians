// gx_prof.inl - where the render thread's time goes. GUARDIANS_PROF=1: every section below is timed with the CPU's
// time-stamp counter and the status thread logs, every 10 s, the milliseconds per frame each one took (and how often
// it ran), so a change can be measured section by section. Off: one predictable branch per section.
// GUARDIANS_PROF=2: also the censuses (buffer pages, constants by size and repeat), which cost time themselves.
// Included by gx_render.inl at its top.
#include <intrin.h>
struct DList;                                     // gx_dlist.inl (the capture passes it on)
enum ProfBucket {
    PB_DRAW, PB_DISPATCH, PB_RESERVE, PB_WAIT, PB_PSO, PB_CBV, PB_SRV, PB_SAMP, PB_GUAV, PB_VBIB, PB_EMIT, PB_UPLOAD_TEX,
    PB_SYNC, PB_SNAP, PB_READBACK, PB_PRESENT, PB_UNTILE_PUT, PB_TARGETS, PB_UPLOAD_BUF, PB_UPLOAD_LIN, PB_W_PLAY, PB_W_EXEC, PB_W_PRESENT, PB_RES_CREATE, PB_N
};
static const char *const PROF_NAMES[PB_N] = {
    "draw", "dispatch", "reserve", "gpu-wait", "pipeline", "cbv", "srv", "sampler", "gfx-uav", "vb-ib", "emit", "tex-upload",
    "buffer-sync", "snapshot", "readback", "present", "untile-put", "targets", "buffer-upload", "linear-tex-upload", "worker-play", "worker-execute", "worker-present", "resource-create",
};
static int g_prof_on = -1;
static uint64_t g_up_bytes[2];                    // whole buffers / linear textures uploaded (bytes)
static uint64_t g_nbar_tr, g_nbar_uav, g_ncopies;   // barriers recorded (transitions, UAV) and copies, for the GPU line
static uint64_t g_ncp[6];                          // copies by origin: page sync, twin, constants at odd offsets, uploads, depth shadow, other
// GPU pass capture (gx_gpuprof.inl): copies / barriers recorded since the last pass mark
static uint32_t g_gp_copies, g_gp_barriers, g_gp_depth;
static uint64_t g_gp_bytes;
static inline void gp_copy(uint64_t bytes) { g_gp_copies++; g_gp_bytes += bytes; }
// the barriers themselves (capture frame, per draw): resource size / format and the states
struct GpBar { uint32_t w, h, fmt, before, after; uint16_t dim, flags; uint32_t q; };
static void gp_bar_stamp(DList *l, GpBar &b);   // gx_gpuprof.inl: drained, then a timestamp
static GpBar g_gp_bar[8];
static uint32_t g_gp_nbar;
static bool g_gp_capturing;
static void gp_watch(ID3D12Resource *r, const D3D12_RESOURCE_DESC &d, uint32_t before, uint32_t after);   // gx_gpuprof.inl
static inline void gp_bar(DList *l, ID3D12Resource *r, uint32_t before, uint32_t after) {
    if (!g_gp_capturing || !r) return;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    gp_watch(r, d, before, after);
    if (g_gp_nbar >= 8) return;
    g_gp_bar[g_gp_nbar] = GpBar{(uint32_t)d.Width, d.Height, (uint32_t)d.Format, before, after, (uint16_t)d.Dimension, (uint16_t)d.Flags, 0};
    gp_bar_stamp(l, g_gp_bar[g_gp_nbar]);
    g_gp_nbar++;
}
// buffer-sync census (GUARDIANS_PROF): pages hashed [gpu-written][small window], calls, pages that changed
static uint64_t g_sync_pages[2][2], g_sync_calls[2][2], g_sync_changed[2];
static uint64_t g_prof_t[PB_N], g_prof_n[PB_N];
static inline bool prof_on() {
    if (__builtin_expect(g_prof_on < 0, 0)) { char v[8]; g_prof_on = env_get("GUARDIANS_PROF", v, sizeof v) && v[0] >= '1' && v[0] <= '9' ? v[0] - '0' : 0; }
    return g_prof_on > 0;
}
struct ProfScope {
    int b; uint64_t t;
    explicit ProfScope(int b_) : b(b_), t(prof_on() ? __rdtsc() : 0) {}
    ~ProfScope() { if (t) { g_prof_t[b] += __rdtsc() - t; g_prof_n[b]++; } }
};
#define PROF_CAT2(a, b) a##b
#define PROF_CAT(a, b) PROF_CAT2(a, b)
#define PROF(b) ProfScope PROF_CAT(prof_scope_, __LINE__)(b)
static void prof_cb_log(uint64_t frames);
// the status thread's line (frames: the frames presented since the last line)
static void prof_log(uint64_t frames) {
    if (!prof_on()) return;
    static uint64_t last_tsc, last_qpc, last_t[PB_N], last_n[PB_N];
    LARGE_INTEGER q, f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    uint64_t tsc = __rdtsc();
    if (last_tsc && frames) {
        double secs = (double)(q.QuadPart - last_qpc) / (double)f.QuadPart;
        double ms_per_tick = secs * 1000.0 / (double)(tsc - last_tsc);
        char line[1400];
        int n = snprintf(line, sizeof line, "own: prof %llu frames (%.1f fps), ms per frame:", (unsigned long long)frames, frames / secs);
        for (int b = 0; b < PB_N && n < (int)sizeof line - 48; b++) {
            uint64_t dt = g_prof_t[b] - last_t[b], dn = g_prof_n[b] - last_n[b];
            if (!dn) continue;
            n += snprintf(line + n, sizeof line - n, " %s %.2f (%.0f)", PROF_NAMES[b], dt * ms_per_tick / frames, (double)dn / frames);
        }
        hlog("%s", line);
        static uint64_t lu[2];
        hlog("own: prof uploads per frame: whole buffers %.2f MB, linear textures %.2f MB", (g_up_bytes[0] - lu[0]) / (double)frames / 1048576.0,
             (g_up_bytes[1] - lu[1]) / (double)frames / 1048576.0);
        lu[0] = g_up_bytes[0]; lu[1] = g_up_bytes[1];
        static uint64_t lt, lv, lc;
        hlog("own: prof GPU work recorded per frame: %.0f transition barriers, %.0f UAV barriers, %.0f copies", (g_nbar_tr - lt) / (double)frames,
             (g_nbar_uav - lv) / (double)frames, (g_ncopies - lc) / (double)frames);
        lt = g_nbar_tr; lv = g_nbar_uav; lc = g_ncopies;
        static uint64_t lcp[6];
        hlog("own: prof copies per frame by origin: page sync %.0f, twins %.0f, constants at odd offsets %.0f, uploads %.0f, depth shadows %.0f",
             (g_ncp[0] - lcp[0]) / (double)frames, (g_ncp[1] - lcp[1]) / (double)frames, (g_ncp[2] - lcp[2]) / (double)frames,
             (g_ncp[3] - lcp[3]) / (double)frames, (g_ncp[4] - lcp[4]) / (double)frames);
        memcpy(lcp, g_ncp, sizeof lcp);
        if (g_prof_on < 2) goto done;
        {
        static uint64_t lp[2][2], lc[2][2], lch[2];
        hlog("own: prof buffer-sync per frame: cpu-written: %.0f calls small %.0f pages / %.0f calls big %.0f pages; gpu-written: %.0f calls small %.0f pages / %.0f calls big %.0f pages; changed pages %.1f (cpu) %.1f (gpu)",
             (double)(g_sync_calls[0][1] - lc[0][1]) / frames, (double)(g_sync_pages[0][1] - lp[0][1]) / frames,
             (double)(g_sync_calls[0][0] - lc[0][0]) / frames, (double)(g_sync_pages[0][0] - lp[0][0]) / frames,
             (double)(g_sync_calls[1][1] - lc[1][1]) / frames, (double)(g_sync_pages[1][1] - lp[1][1]) / frames,
             (double)(g_sync_calls[1][0] - lc[1][0]) / frames, (double)(g_sync_pages[1][0] - lp[1][0]) / frames,
             (double)(g_sync_changed[0] - lch[0]) / frames, (double)(g_sync_changed[1] - lch[1]) / frames);
        memcpy(lp, g_sync_pages, sizeof lp); memcpy(lc, g_sync_calls, sizeof lc); memcpy(lch, g_sync_changed, sizeof lch);
        prof_cb_log(frames);
        }
    }
done:
    for (int b = 0; b < PB_N; b++) { last_t[b] = g_prof_t[b]; last_n[b] = g_prof_n[b]; }
    last_tsc = tsc; last_qpc = q.QuadPart;
}
