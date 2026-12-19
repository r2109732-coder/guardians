// apu.cpp - acphal.dll, the console's audio processor: its memory (the APU heap: blocks with a CPU address and a 32-bit
// APU address, which audio commands use) and the audio control processor (AcpHal): its commands, SHAPE contexts and
// flowgraphs, run here on the CPU (XMA decoding through xma.cpp, sample-rate conversion, DMA into the game's rings).
#include "host.h"
#include "xma.h"
#include <array>
#include <deque>
#include <map>
#include <mutex>
#include <vector>
#include <mmsystem.h>

static std::mutex g_lock;
static uint8_t *g_base;
static uint64_t g_size;
static std::map<uint64_t, uint64_t> g_blocks;          // offset -> size (live)
static const uint32_t APU_BASE = 0x10000000;            // APU address of the heap's first byte
static uint64_t g_cached, g_noncached;

static HRESULT WINAPI apu_create_heap(UINT32 cached, UINT32 noncached) {
    std::lock_guard<std::mutex> g(g_lock);
    if (g_base) return S_OK;
    g_size = ((uint64_t)cached + noncached + 0xffff) & ~0xffffull;
    if (!g_size) g_size = 0x100000;
    g_base = (uint8_t *)VirtualAlloc(NULL, g_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    g_cached = cached; g_noncached = noncached;
    hlog("apu: heap of %u + %u bytes (cached + non-cached) at %p", cached, noncached, (void *)g_base);
    return g_base ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI apu_alloc(void **va, UINT32 *apu, UINT32 size, UINT32 align, UINT32 flags) {
    if (!va) return E_POINTER;
    *va = NULL;
    if (apu) *apu = 0;
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_base) return E_FAIL;
    if (align < 16) align = 16;
    uint64_t need = size ? size : 1, at = 0;
    for (auto &b : g_blocks) {                          // first fit between live blocks
        uint64_t s = (at + align - 1) & ~(uint64_t)(align - 1);
        if (s + need <= b.first) break;
        at = b.first + b.second;
    }
    at = (at + align - 1) & ~(uint64_t)(align - 1);
    if (at + need > g_size) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 10) hlog("apu: ApuAlloc(%u bytes, align %u, flags %#x) FAILED: the heap is full", size, align, flags);
        return E_OUTOFMEMORY;
    }
    g_blocks[at] = need;
    memset(g_base + at, 0, need);
    *va = g_base + at;
    if (apu) *apu = APU_BASE + (uint32_t)at;
    return S_OK;
}
static HRESULT WINAPI apu_free(void *va) {
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_base || (uint8_t *)va < g_base) return E_INVALIDARG;
    auto it = g_blocks.find((uint64_t)((uint8_t *)va - g_base));
    if (it == g_blocks.end()) return E_INVALIDARG;
    g_blocks.erase(it);
    return S_OK;
}
static UINT32 WINAPI apu_map_va(const void *va) {
    if (!g_base || (const uint8_t *)va < g_base || (const uint8_t *)va >= g_base + g_size) return 0;
    return APU_BASE + (uint32_t)((const uint8_t *)va - g_base);
}
static void *WINAPI apu_map_apu(UINT32 apu) {
    if (!g_base || apu < APU_BASE || apu - APU_BASE >= g_size) return NULL;
    return g_base + (apu - APU_BASE);
}
static BOOL WINAPI apu_va_valid(const void *va, UINT32) { return g_base && (const uint8_t *)va >= g_base && (const uint8_t *)va < g_base + g_size; }

// ---- the audio control processor (AcpHal)
// SHAPE contexts (AcpHalAllocateShapeContexts): 6 counts (+0x00), 6 CPU pointers (+0x18), 6 APU addresses (+0x48); the
// game asks for 512 XMA contexts (type 0, 32 bytes each), 1024 of type 3 (16 bytes), 512 of type 4 (64 bytes)
static const uint32_t CTX_SIZE[6] = {0x20, 0x40, 0x40, 0x10, 0x40, 0x20};
struct ShapeContexts { uint32_t count[6]; void *ptr[6]; uint32_t apu[6]; };
static ShapeContexts g_ctx;
static HRESULT WINAPI acp_alloc_contexts(ShapeContexts *c) {
    if (!c) return E_INVALIDARG;
    for (int i = 0; i < 6; i++) {
        c->ptr[i] = NULL;
        c->apu[i] = 0;
        if (!c->count[i]) continue;
        HRESULT hr = apu_alloc(&c->ptr[i], &c->apu[i], c->count[i] * CTX_SIZE[i], 0x100, 1);
        if (FAILED(hr)) { hlog("apu: SHAPE contexts of type %d (%u) could not be allocated", i, c->count[i]); return hr; }
    }
    g_ctx = *c;
    hlog("apu: SHAPE contexts: %u %u %u %u %u %u", c->count[0], c->count[1], c->count[2], c->count[3], c->count[4], c->count[5]);
    return S_OK;
}
static HRESULT WINAPI acp_release_contexts(void) {
    for (int i = 0; i < 6; i++) if (g_ctx.ptr[i]) apu_free(g_ctx.ptr[i]);
    memset(&g_ctx, 0, sizeof g_ctx);
    return S_OK;
}

// ---- SHAPE: the audio processor's work, done here on the CPU
// The game (its sound engine) uses the processor to decode XMA, convert each voice to 48 kHz and hand the result back
// in rings it reads; it mixes and plays through WASAPI itself. A flowgraph (command 1) lists 64-bit entries, one per
// operation, run in order once per audio frame (128 samples at 48 kHz):
//   bits 0-4 the operation: clear a mix buffer, SRC (sample-rate conversion of an XMA context's output into one or two
//   mix buffers), DMA (a mix buffer into a ring in APU memory, planar float). The numbering has two variants (A:
//   0 1 4, B: 1 2 16); the first graph shows which one the game uses.
//   clear: bits 33-45 the mix buffer.  SRC: bits 13-24 the context (SRC and XMA context of the same index), bits 25-37
//   the mix buffer for channel 0, 38-50 for channel 1.  DMA: bit 13 the direction (0: to memory), bits 14-26 the mix
//   buffer, bits 27-38 the DMA context.
// Contexts (AcpHalAllocateShapeContexts): type 0 SRC (32 bytes), type 3 DMA (16 bytes), type 4 XMA (64 bytes, the
// Xbox 360's XMA context layout). A mix buffer is 128 floats.
struct XmaVoice {
    XmaDecoder *dec = nullptr;
    bool dec_tried = false, src_started = false, loop_logged = false;
    int channels = 0, rate = 0;
    std::vector<int16_t> pcm;            // decoded, not in the output ring yet (interleaved)
    size_t pcm_pos = 0;
    float hist[2] = {0, 0};             // the SRC's last input frame before its position
    uint64_t packets = 0, frames_out = 0, starved = 0;
    uint64_t due = 0, decoded = 0;       // sample frames since the decoder (re)started: what the packets hold, what came out
    bool ended = false;                  // the input ran out and the decoder's last samples were taken
};
static XmaVoice g_voice[512];
static uint8_t g_enabled[512];
static uint32_t g_clock;                 // audio frames rendered
static uint32_t g_msg_mask;              // message types the game registered for (commands 2 / 3)
static int g_ops = -1;                   // the operation numbering: 0 = A (0 1 4), 1 = B (1 2 16), -1 not known yet
static const uint32_t OPS[2][3] = {{0, 1, 4}, {1, 2, 16}};
enum { OP_CLEAR, OP_SRC, OP_DMA };

static uint32_t *xma_ctx(uint32_t i) { return g_ctx.ptr[4] && i < g_ctx.count[4] ? (uint32_t *)g_ctx.ptr[4] + i * 16 : NULL; }
static uint32_t *src_ctx(uint32_t i) { return g_ctx.ptr[0] && i < g_ctx.count[0] ? (uint32_t *)g_ctx.ptr[0] + i * 8 : NULL; }
static uint32_t *dma_ctx(uint32_t i) { return g_ctx.ptr[3] && i < g_ctx.count[3] ? (uint32_t *)g_ctx.ptr[3] + i * 4 : NULL; }

// XMA context: dw0 input buffer 0 packets (0-11), loop count (12-19), input buffer 0 / 1 valid (20, 21), output blocks
// (22-26), output write offset (27-31); dw1 input buffer 1 packets (0-11), sample rate (27-28), stereo (29), output
// valid (31); dw2 input read offset in bits (0-25); dw4 current input buffer (31); dw5 / dw6 input buffers; dw7 the
// output ring (blocks of 256 bytes, 16-bit samples, interleaved); dw9 output read offset (0-4).
static uint32_t xma_blocks(const uint32_t *x) { return (x[0] >> 22) & 31; }
static uint32_t xma_filled(const uint32_t *x) {         // decoded blocks the reader has not taken
    uint32_t b = xma_blocks(x);
    if (!b) return 0;
    uint32_t w = (x[0] >> 27) & 31, r = x[9] & 31;
    if (w != r) return (w + b - r) % b;
    return (x[1] & 0x80000000u) ? 0 : b;               // equal: empty while the output is valid, else full
}
static int xma_channels(const uint32_t *x) { return (x[1] >> 29) & 1 ? 2 : 1; }
static int xma_rate(const uint32_t *x) { static const int r[4] = {24000, 32000, 44100, 48000}; return r[(x[1] >> 27) & 3]; }
static LONG apu_log_cap() {                             // GUARDIANS_APU_LOG=<n> (test): more than the first 40 voices logged
    static LONG cap = -1;
    if (cap < 0) { char v[16]; cap = GetEnvironmentVariableA("GUARDIANS_APU_LOG", v, sizeof v) ? atoi(v) : 40; }
    return cap;
}
static void voice_reset(uint32_t i) {
    if (i >= 512) return;
    XmaVoice &v = g_voice[i];
    static volatile LONG n;
    if (v.dec_tried && InterlockedIncrement(&n) <= apu_log_cap())   // what each voice did (the first 40), for the starvation count
        hlog("apu: XMA voice %u ended: %d ch %d Hz, %llu packets, %llu frames decoded, %llu SRC frames starved", i, v.channels, v.rate,
             (unsigned long long)v.packets, (unsigned long long)v.frames_out, (unsigned long long)v.starved);
    xma_close(v.dec);
    v = XmaVoice();
}
// the next input packet into the decoder; false when the context has no valid input left
static bool xma_feed(uint32_t i, uint32_t *x, XmaVoice &v) {
    for (int tries = 0; tries < 3; tries++) {
        uint32_t cur = x[4] >> 31;
        if (!(x[0] & (1u << (20 + cur)))) {               // the current buffer is not valid: the other one may be
            uint32_t other = cur ^ 1;
            if (!(x[0] & (1u << (20 + other)))) return false;
            x[4] = (x[4] & 0x7fffffffu) | (other << 31);
            x[2] = (x[2] & ~0x3ffffffu) | 32;
            continue;
        }
        uint32_t count = cur ? (x[1] & 0xfff) : (x[0] & 0xfff);
        uint32_t packet = (x[2] & 0x3ffffff) / (2048 * 8);
        if (packet >= count) {                          // this buffer is done: give it back, go on with the other
            x[0] &= ~(1u << (20 + cur));
            x[4] ^= 0x80000000u;
            x[2] = (x[2] & ~0x3ffffffu) | 32;
            continue;
        }
        const uint8_t *p = (const uint8_t *)apu_map_apu(x[5 + cur]);
        if (!p) return false;
        p += (size_t)packet * 2048;
        if (((x[0] >> 12) & 0xff) && !v.loop_logged) {
            v.loop_logged = true;
            hlog("apu: XMA context %u loops (count %u, start %u, end %u bits): not handled yet", i, (x[0] >> 12) & 0xff, x[3] & 0x3ffffff,
                 x[4] & 0x3ffffff);
        }
        if (v.ended) { v.ended = false; v.due = v.decoded = 0; }   // more input after all
        uint32_t frames = (p[0] >> 2) & 63;             // the XMA frames (512 samples each) that start in this packet
        v.due += (uint64_t)frames * 512;
        int n = v.dec ? xma_decode_packet(v.dec, p, v.pcm) : -1;
        if (n < 0) {                                    // no decoder (or it refused the packet): its frames as silence
            v.pcm.resize(v.pcm.size() + (size_t)frames * 512 * v.channels, 0);
            n = (int)frames * 512;
        }
        v.decoded += n;
        v.packets++;
        packet++;
        x[2] = (x[2] & ~0x3ffffffu) | (packet * 2048 * 8 + 32);
        if (packet >= count) {
            x[0] &= ~(1u << (20 + cur));
            x[4] ^= 0x80000000u;
            x[2] = (x[2] & ~0x3ffffffu) | 32;
        }
        return true;
    }
    return false;
}
// decode into the context's output ring until it is full or the input runs out
static void xma_fill(uint32_t i) {
    uint32_t *x = xma_ctx(i);
    if (!x || i >= 512) return;
    uint32_t b = xma_blocks(x);
    int16_t *ring = (int16_t *)apu_map_apu(x[7]);
    if (!b || !ring) return;
    XmaVoice &v = g_voice[i];
    if (!v.dec_tried) {
        v.dec_tried = true;
        v.channels = xma_channels(x);
        v.rate = xma_rate(x);
        v.dec = xma_open(v.channels, v.rate);
    }
    while (xma_filled(x) < b) {
        while (v.pcm.size() - v.pcm_pos < 128)
            if (!xma_feed(i, x, v)) break;
        if (v.pcm.size() - v.pcm_pos < 128) break;
        uint32_t w = (x[0] >> 27) & 31;
        memcpy(ring + (size_t)w * 128, v.pcm.data() + v.pcm_pos, 256);
        v.pcm_pos += 128;
        w = (w + 1) % b;
        x[0] = (x[0] & 0x07ffffffu) | (w << 27);
        if (w == (x[9] & 31)) x[1] &= 0x7fffffffu;      // full until the reader takes some
        v.frames_out += 128 / v.channels;
    }
    if (v.pcm_pos > 65536) { v.pcm.erase(v.pcm.begin(), v.pcm.begin() + v.pcm_pos); v.pcm_pos = 0; }
}

// The SRC wants more than the ring holds and no input is left: the sound is at its end. The decoder still holds its last
// samples (xma_decode_end); silence makes up the rest of the length the packets say. The game ends a voice when its SRC
// has gone through the sound's whole length: without the tail the last ~85 ms of every XMA sound were missing (all of a
// short one) and its voice stayed, starving, until another sound took its place.
static bool xma_end(uint32_t i) {
    const uint32_t *x = xma_ctx(i);
    if (!x || i >= 512) return false;
    XmaVoice &v = g_voice[i];
    if (v.ended || !v.packets || (x[0] & (3u << 20))) return false;
    v.ended = true;
    v.decoded += xma_decode_end(v.dec, v.pcm);
    uint64_t want = v.due + 256;                        // (the interpolation looks past the last sample)
    if (v.decoded < want) v.pcm.resize(v.pcm.size() + (size_t)(want - v.decoded) * v.channels, 0);
    xma_fill(i);
    return true;
}

// mix buffers of the graph being run
static std::vector<std::array<float, 128>> g_mix(8192);

struct Acp;
static void post_msg(Acp *a, uint32_t type, uint32_t value, uint64_t cookie);

// SRC: 128 output frames from the XMA context's output ring at the context's rate (18-bit fixed point, 0x40000 = 1),
// cubic interpolation; the frames used are taken from the ring (the XMA context's read offset moves)
static bool run_src(Acp *a, uint32_t i, uint32_t mix0, uint32_t mix1) {
    uint32_t *x = xma_ctx(i), *s = src_ctx(i);
    if (!x || !s || i >= 512) return false;
    XmaVoice &v = g_voice[i];
    int ch = xma_channels(x);
    uint32_t b = xma_blocks(x);
    const int16_t *ring = (const int16_t *)apu_map_apu(x[7]);
    if (!b || !ring) return false;
    uint32_t fpb = 128 / ch;                            // frames per output block
    uint32_t rate = s[1] & 0x1fffff, frac = s[3] & 0x3ffff, bpos = (s[3] >> 18) & 0x7f;
    uint32_t skip = v.src_started ? 0 : ((s[0] >> 21) & 3) * 128;
    uint64_t adv = (uint64_t)rate * 128 + frac;
    uint32_t used = (uint32_t)(adv >> 18);              // input frames this frame takes
    uint32_t need = skip + used + 2;                   // and two more to interpolate towards
    if (xma_filled(x) * fpb < bpos + need) xma_fill(i);
    if (xma_filled(x) * fpb < bpos + need) xma_end(i);
    if (xma_filled(x) * fpb < bpos + need) {
        v.starved++;
        static int told;
        if (v.starved == 375 && (told++ < 12 || apu_log_cap() > 40)) {   // a second without output: what the game left in its contexts
            std::string t;
            char w[16];
            for (int k = 0; k < 16; k++) { snprintf(w, sizeof w, " %08x", x[k]); t += w; }
            t += " |";
            for (int k = 0; k < 8; k++) { snprintf(w, sizeof w, " %08x", s[k]); t += w; }
            hlog("apu: voice %u starved for a second: %llu packets, %llu frames decoded, %zu samples held, filled %u of %u, needs %u frames; XMA | SRC:%s", i,
                 (unsigned long long)v.packets, (unsigned long long)v.frames_out, v.pcm.size() - v.pcm_pos, xma_filled(x), b, bpos + need, t.c_str());
        }
        post_msg(a, 4, i, 0);
        return false;
    }
    uint32_t rd = x[9] & 31;
    auto in = [&](uint32_t k, int c) -> float {        // input frame k (from the position), channel c
        uint32_t f = bpos + k;
        uint32_t blk = (rd + f / fpb) % b, at = f % fpb;
        return ring[(size_t)blk * 128 + at * ch + c] * (1.0f / 32768.0f);
    };
    float *out[2] = {mix0 < 8192 ? g_mix[mix0].data() : NULL, mix1 < 8192 ? g_mix[mix1].data() : NULL};
    for (int c = 0; c < ch && c < 2; c++) {
        float *o = out[c];
        if (!o) continue;
        float prev = v.src_started ? v.hist[c] : 0.0f;
        for (uint32_t j = 0; j < 128; j++) {
            uint64_t pos = (uint64_t)frac + (uint64_t)j * rate;
            uint32_t k = (uint32_t)(pos >> 18);
            float t = (float)(pos & 0x3ffff) * (1.0f / 262144.0f);
            float y0 = k ? in(skip + k - 1, c) : prev, y1 = in(skip + k, c), y2 = in(skip + k + 1, c), y3 = in(skip + k + 2, c);
            // Catmull-Rom between y1 and y2
            float a0 = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3, a1 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3, a2 = -0.5f * y0 + 0.5f * y2;
            o[j] += ((a0 * t + a1) * t + a2) * t + y1;
        }
        if (used) v.hist[c] = in(skip + used - 1, c);
    }
    if (ch == 1 && out[0] && out[1] && mix1 != mix0)   // a mono voice with two outputs: the same into both
        for (int j = 0; j < 128; j++) out[1][j] = out[0][j];
    v.src_started = true;
    uint32_t np = bpos + skip + used, blocks_used = np / fpb;
    np %= fpb;
    if (blocks_used) {
        x[9] = (x[9] & ~31u) | ((rd + blocks_used) % b);
        x[1] |= 0x80000000u;
    }
    s[0] = (s[0] & ~0x1fffffu) | (g_clock & 0x1fffff);
    s[2] += skip + used;
    s[3] = (uint32_t)(adv & 0x3ffff) | (np << 18) | (s[3] & 0xfe000000u);
    return true;
}
// DMA context: dw0 frame stamp (0-20); dw1 read index (0-4), write index (8-12), full (16); dw2 the ring (APU
// address); dw3 0x100 | blocks - 1 (blocks of 128 floats)
static uint32_t dma_blocks(const uint32_t *d) { return (d[3] & 31) + 1; }
static void run_dma(uint32_t mix, uint32_t i) {
    uint32_t *d = dma_ctx(i);
    if (!d || mix >= 8192) return;
    if ((d[3] & ~31u) != 0x100) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 5) hlog("apu: DMA context %u has format %#x (not planar float): skipped", i, d[3]);
        return;
    }
    float *ring = (float *)apu_map_apu(d[2]);
    if (!ring) return;
    uint32_t b = dma_blocks(d), w = (d[1] >> 8) & 31, r = d[1] & 31;
    if (d[1] & 0x10000) return;                         // full (the graph waits for room before it runs)
    memcpy(ring + (size_t)(w % b) * 128, g_mix[mix].data(), 512);
    w = (w + 1) % b;
    d[1] = (d[1] & ~0x11f00u) | (w << 8) | (w == r ? 0x10000u : 0);
    d[0] = (d[0] & ~0x1fffffu) | (g_clock & 0x1fffff);
}

struct Graph { uint32_t apu, notify; std::vector<uint64_t> e; };
static int graph_op(uint64_t e) {
    uint32_t op = (uint32_t)(e & 31);
    for (int k = 0; k < 3; k++) if (OPS[g_ops < 0 ? 0 : g_ops][k] == op) return k;
    return -1;
}
static void graph_learn(const Graph &g) {               // which numbering: B uses 16 for DMA (and nothing uses 0)
    if (g_ops >= 0) return;
    bool b = false, a = false;
    for (uint64_t e : g.e) { uint32_t op = e & 31; if (op == 16 || op == 2) b = true; if (op == 0 || op == 4) a = true; }
    if (a == b) return;                                 // not decided by this graph
    g_ops = b ? 1 : 0;
    hlog("apu: flowgraph operations numbered %s", b ? "1 2 16 (clear, SRC, DMA)" : "0 1 4 (clear, SRC, DMA)");
}
static bool graph_ready(const Graph &g) {
    for (uint64_t e : g.e)
        if (graph_op(e) == OP_DMA) {
            uint32_t *d = dma_ctx((uint32_t)(e >> 27) & 0xfff);
            if (d && (d[1] & 0x10000)) return false;
        }
    return true;
}
static void graph_log(const Graph &g, const char *why) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) > 6) return;
    std::string t;
    char b[40];
    for (size_t k = 0; k < g.e.size() && k < 24; k++) { snprintf(b, sizeof b, " %016llx", (unsigned long long)g.e[k]); t += b; }
    hlog("apu: flowgraph at %#x (%s), %zu entries:%s", g.apu, why, g.e.size(), t.c_str());
}
static void ctx_log(const char *what, uint32_t i, const uint32_t *c, int dwords) {
    static volatile LONG n;
    if (!c || InterlockedIncrement(&n) > 24) return;
    std::string t;
    char b[16];
    for (int k = 0; k < dwords; k++) { snprintf(b, sizeof b, " %08x", c[k]); t += b; }
    hlog("apu: %s context %u:%s", what, i, t.c_str());
}
static void graph_run(Acp *a, const Graph &g) {
    static int logged;
    bool log = logged < 3;
    for (uint64_t e : g.e) {
        switch (graph_op(e)) {
        case OP_CLEAR: g_mix[(uint32_t)(e >> 33) & 0x1fff].fill(0.0f); break;
        case OP_SRC: {
            uint32_t i = (uint32_t)(e >> 13) & 0xfff;
            if (log) { ctx_log("SRC", i, src_ctx(i), 8); ctx_log("XMA", i, xma_ctx(i), 16); }
            run_src(a, i, (uint32_t)(e >> 25) & 0x1fff, (uint32_t)(e >> 38) & 0x1fff);
            break;
        }
        case OP_DMA:
            if (log) ctx_log("DMA", (uint32_t)(e >> 27) & 0xfff, dma_ctx((uint32_t)(e >> 27) & 0xfff), 4);
            if (!(e & (1ull << 13))) run_dma((uint32_t)(e >> 14) & 0x1fff, (uint32_t)(e >> 27) & 0xfff);
            else {
                static volatile LONG n;
                if (InterlockedIncrement(&n) <= 3) hlog("apu: a DMA from memory into a mix buffer (not handled yet): %016llx", (unsigned long long)e);
            }
            break;
        default: {
            static volatile LONG n;
            if (InterlockedIncrement(&n) <= 10) hlog("apu: flowgraph operation %u not handled: %016llx", (unsigned)(e & 31), (unsigned long long)e);
        }
        }
    }
    if (log) logged++;
    if (g.notify && !(g.notify & 3)) { uint32_t *w = (uint32_t *)apu_map_apu(g.notify); if (w) *w = 1; }
}

// The processor object the game drives (a C++ object, not COM): 0 Connect(command queue, message queue),
// 2 SubmitCommand(type, cookie, frame, payload, flags), 3 PopMessage(message) -> bool, 5 Disconnect; the others are
// not used by the game (they return E_NOTIMPL). Commands run as they are submitted, except flowgraphs, which wait
// for their audio frame (375 a second) on the processor's thread and for room in their DMA rings.
// Messages (32 bytes; the type first), sent only for the types the game registered (command 2): 0x10 "command done"
// with the command's cookie at +0x10, 2 "flowgraph done" (one per flowgraph), 4 "an SRC ran out of XMA output".
struct AcpMessage { uint32_t type, pad, a, b; uint64_t cookie, c; };
struct Acp {
    void **vtbl;
    bool connected;
    volatile LONG submits;
    std::recursive_mutex lock;
    std::vector<AcpMessage> queue;                     // posted, not popped yet
    size_t head = 0;
    std::deque<Graph> graphs;                          // flowgraphs waiting for their frame
    HANDLE thread = NULL;
    volatile bool stop = false;
    uint64_t run = 0, waited_full = 0;
};
static void post(Acp *a, const AcpMessage &m) {
    std::lock_guard<std::recursive_mutex> g(a->lock);
    if (a->queue.size() - a->head > 16384) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 5) hlog("apu: the message queue is full (type %u dropped)", m.type);
        return;
    }
    a->queue.push_back(m);
}
static void post_msg(Acp *a, uint32_t type, uint32_t value, uint64_t cookie) {
    if (!(g_msg_mask & type)) return;
    post(a, AcpMessage{type, 0, value, g_clock, cookie, 0});
}
static DWORD WINAPI acp_thread(void *p) {
    Acp *a = (Acp *)p;
    timeBeginPeriod(1);
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    uint64_t frames = 0, last_log = 0;
    while (!a->stop) {
        QueryPerformanceCounter(&t);
        uint64_t due = (uint64_t)((t.QuadPart - t0.QuadPart) * 48000.0 / 128.0 / (double)f.QuadPart);
        if (due > frames + 32) frames = due - 32;       // far behind (a stall): do not burst more than 32 frames
        for (; frames < due; frames++) {
            std::lock_guard<std::recursive_mutex> g(a->lock);
            for (uint32_t i = 0; i < 512 && i < g_ctx.count[4]; i++)   // enabled XMA contexts decode ahead
                if (g_enabled[i]) xma_fill(i);
            if (a->graphs.empty()) continue;
            Graph &gr = a->graphs.front();
            if (!graph_ready(gr)) { a->waited_full++; continue; }
            graph_run(a, gr);
            post_msg(a, 2, gr.apu, 0);
            g_clock++;
            a->graphs.pop_front();
            a->run++;
        }
        if (frames - last_log >= 375 * 30) {            // every 30 s: what the processor did
            last_log = frames;
            std::lock_guard<std::recursive_mutex> g(a->lock);
            uint64_t packets = 0, starved = 0;
            int voices = 0;
            for (auto &v : g_voice) { packets += v.packets; starved += v.starved; voices += v.dec_tried; }
            if (a->run)
                hlog("apu: %llu flowgraphs run (%llu frames waited for room), %d XMA voices open, %llu packets decoded, %llu starved SRC frames",
                     (unsigned long long)a->run, (unsigned long long)a->waited_full, voices, (unsigned long long)packets, (unsigned long long)starved);
        }
        Sleep(1);
    }
    timeEndPeriod(1);
    return 0;
}
static HRESULT acp_slot_missing(Acp *, int slot) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 20) hlog("apu: processor method %d is not implemented", slot);
    return E_NOTIMPL;
}
static HRESULT __cdecl acp_connect(Acp *a, UINT32 commands, UINT32 messages) {
    a->connected = true;
    a->stop = false;
    if (!a->thread) a->thread = CreateThread(NULL, 0, acp_thread, a, 0, NULL);
    hlog("apu: processor connected (command queue %u, message queue %u); XMA decoding %s", commands, messages,
         xma_available() ? "with FFmpeg" : "missing (silence)");
    return S_OK;
}
static HRESULT __cdecl acp_m1(Acp *a) { return acp_slot_missing(a, 1); }
// commands and their payload sizes: 1:16 2:4 3:4 4:0 5:4 6:64 7:4 8:64 14:12 (+64) 16:8 18:8 19:24
static void xma_mask_each(const uint32_t *mask, void (*fn)(uint32_t)) {
    for (uint32_t i = 0; i < 512; i++) if (mask[i >> 5] & (1u << (i & 31))) fn(i);
}
static void xma_enable(uint32_t i) { if (i < 512) g_enabled[i] = 1; }
static void xma_disable(uint32_t i) { if (i < 512) { g_enabled[i] = 0; voice_reset(i); } }
static HRESULT __cdecl acp_submit(Acp *a, UINT32 type, UINT32 cookie, UINT32 frame, const uint32_t *payload, UINT32 flags) {
    if (!a->connected) return E_FAIL;
    InterlockedIncrement(&a->submits);
    static uint32_t seen[64];
    static int detail = -1;
    if (detail < 0) { wchar_t v[8]; detail = GetEnvironmentVariableW(L"GUARDIANS_ACP_LOG", v, 8) ? _wtoi(v) : 0; }
    if (type < 64 && (seen[type]++ < (uint32_t)(detail ? detail : 1)))
        hlog("apu: command %u #%u (cookie %#x, frame %#x, flags %#x, payload %08x %08x %08x %08x %08x %08x)", type, seen[type], cookie, frame, flags,
             payload ? payload[0] : 0, payload ? payload[1] : 0, payload ? payload[2] : 0, payload ? payload[3] : 0, payload ? payload[4] : 0,
             payload ? payload[5] : 0);
    if (frame != 0xffffffffu) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 3) hlog("apu: command %u scheduled for audio frame %u (run at once)", type, frame);
    }
    std::lock_guard<std::recursive_mutex> g(a->lock);
    switch (type) {
    case 1: {                                          // flowgraph: {entries, their APU address, 0, 0}
        if (!payload) break;
        const uint64_t *e = (const uint64_t *)apu_map_apu(payload[1]);
        Graph gr{payload[1], flags, {}};
        if (e && payload[0] && payload[0] <= 0x600) gr.e.assign(e, e + payload[0]);
        graph_learn(gr);
        graph_log(gr, "submitted");
        a->graphs.push_back(std::move(gr));
        break;
    }
    case 2: if (payload) g_msg_mask |= payload[0] & 0xff; break;
    case 3: if (payload) g_msg_mask &= ~(payload[0] & 0xff); break;
    case 5: if (payload) xma_enable(payload[0]); break;
    case 6: if (payload) xma_mask_each(payload, xma_enable); break;
    case 7: if (payload) xma_disable(payload[0]); break;
    case 8: if (payload) xma_mask_each(payload, xma_disable); break;
    case 14: {                                         // XMA context load: {index, field mask 0x3ffffff, APU address} (+ 64 bytes)
        if (!payload) break;
        uint32_t *x = xma_ctx(payload[0]);
        const void *src = apu_map_apu(payload[2]);
        if (!x) break;
        voice_reset(payload[0]);
        if (src) memcpy(x, src, 64);
        if (payload[0] < 512) g_enabled[payload[0]] = 1;
        break;
    }
    case 16: {                                         // the game took blocks from a DMA ring: {context, blocks}
        if (!payload) break;
        uint32_t *d = dma_ctx(payload[0]);
        if (!d) break;
        uint32_t b = dma_blocks(d), r = d[1] & 31;
        r = (r + payload[1]) % b;
        d[1] = (d[1] & ~0x1001fu) | r;
        break;
    }
    case 18: {                                         // the game took blocks from an XMA output ring: {context, blocks}
        if (!payload) break;
        uint32_t *x = xma_ctx(payload[0]);
        if (!x || !xma_blocks(x)) break;
        x[9] = (x[9] & ~31u) | (((x[9] & 31) + payload[1]) % xma_blocks(x));
        x[1] |= 0x80000000u;
        break;
    }
    case 19: {                                         // XMA input buffer: {context, buffer, packets, set packets, set address, address}
        if (!payload) break;
        uint32_t *x = xma_ctx(payload[0]);
        uint32_t buf = payload[1] & 1;
        if (!x) break;
        if (payload[3]) x[buf] = (x[buf] & ~0xfffu) | (payload[2] & 0xfff);
        if (payload[4]) x[5 + buf] = payload[5];
        if (x[buf] & 0xfff) x[0] |= 1u << (20 + buf);
        break;
    }
    default: {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 10) hlog("apu: command %u is not handled (cookie %#x)", type, cookie);
    }
    }
    if (type != 1 && flags && !(flags & 3)) { uint32_t *w = (uint32_t *)apu_map_apu(flags); if (w) *w = 1; }
    if (cookie) post_msg(a, 0x10, type, cookie);
    return S_OK;
}
static BOOL __cdecl acp_pop(Acp *a, AcpMessage *m) {
    std::lock_guard<std::recursive_mutex> g(a->lock);
    if (a->head >= a->queue.size()) {
        if (a->head) { a->queue.clear(); a->head = 0; }
        return FALSE;
    }
    if (m) *m = a->queue[a->head];
    a->head++;
    return TRUE;
}
static HRESULT __cdecl acp_m4(Acp *a) { return acp_slot_missing(a, 4); }
static HRESULT __cdecl acp_disconnect(Acp *a) {
    a->connected = false;
    a->stop = true;
    if (a->thread) { WaitForSingleObject(a->thread, 1000); CloseHandle(a->thread); a->thread = NULL; }
    hlog("apu: processor disconnected");
    return S_OK;
}
static HRESULT __cdecl acp_m6(Acp *a) { return acp_slot_missing(a, 6); }
static HRESULT __cdecl acp_m7(Acp *a) { return acp_slot_missing(a, 7); }
static HRESULT __cdecl acp_m8(Acp *a) { return acp_slot_missing(a, 8); }
static HRESULT __cdecl acp_m9(Acp *a) { return acp_slot_missing(a, 9); }
static void *__cdecl acp_destroy(Acp *a, UINT32 flags) { acp_disconnect(a); if (flags & 1) delete a; return a; }
static void *g_acp_vtbl[12] = {(void *)acp_connect, (void *)acp_m1, (void *)acp_submit, (void *)acp_pop, (void *)acp_m4, (void *)acp_disconnect,
                               (void *)acp_m6, (void *)acp_m7, (void *)acp_m8, (void *)acp_m9, (void *)acp_destroy, (void *)acp_destroy};
static HRESULT WINAPI acp_create(Acp **out) {
    if (!out) return E_INVALIDARG;
    Acp *a = new Acp();
    a->vtbl = g_acp_vtbl;
    a->connected = false;
    a->submits = 0;
    *out = a;
    hlog("apu: AcpHalCreate -> %p", (void *)a);
    return S_OK;
}
static HRESULT WINAPI wasapi_affinity(uint64_t) { return S_OK; }

void *apu_override(const std::string &m, const char *name) {
    static const struct { const char *mod, *name; void *fn; } t[] = {
        {"acphal.dll", "ApuCreateHeap", (void *)apu_create_heap},
        {"acphal.dll", "ApuAlloc", (void *)apu_alloc},
        {"acphal.dll", "ApuFree", (void *)apu_free},
        {"acphal.dll", "ApuMapVirtualAddress", (void *)apu_map_va},
        {"acphal.dll", "ApuMapApuAddress", (void *)apu_map_apu},
        {"acphal.dll", "ApuIsVirtualAddressValid", (void *)apu_va_valid},
        {"acphal.dll", "AcpHalCreate", (void *)acp_create},
        {"acphal.dll", "AcpHalAllocateShapeContexts", (void *)acp_alloc_contexts},
        {"acphal.dll", "AcpHalReleaseShapeContexts", (void *)acp_release_contexts},
        {"mmdevapi.dll", "SetWasapiThreadAffinityMask", (void *)wasapi_affinity},
    };
    if (!name) return NULL;
    for (auto &e : t) if (!_stricmp(e.mod, m.c_str()) && !strcmp(e.name, name)) return e.fn;
    return NULL;
}
