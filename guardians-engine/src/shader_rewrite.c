// shader_rewrite.c - Halo 5's shaders use the Xbox One's own shader ops (console extensions of SM5); D3D12 does not
// know them. Each shader is rewritten here into standard SM5 before it is made: the console ops become standard
// instruction sequences, the user-data reads become reads of cb13, loads with console formats become standard loads.
// (gx.cpp calls gx_shader_rewrite.)
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

void gx_rewrite_log(const char *line);            // gx.cpp: into the engine's log
static void hlog(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t l = strlen(buf);
    while (l && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = 0;
    gx_rewrite_log(buf);
}

// SM5 operand length in tokens.
static uint32_t operand_len(const uint32_t *t, const uint32_t *end) {
    if (t >= end) return 1;
    uint32_t tok = t[0], n = 1;
    if (tok >> 31) n++;
    uint32_t type = (tok >> 12) & 0xff, nc = tok & 3;
    if (type == 4) return n + (nc == 2 ? 4 : 1);
    if (type == 5) return n + (nc == 2 ? 8 : 2);
    uint32_t dim = (tok >> 20) & 3;
    for (uint32_t d = 0; d < dim; d++) {
        uint32_t rep = (tok >> (22 + 3 * d)) & 7;
        switch (rep) {
        case 0: n += 1; break;
        case 1: n += 2; break;
        case 2: n += operand_len(t + n, end); break;
        case 3: n += 1; n += operand_len(t + n, end); break;
        case 4: n += 2; n += operand_len(t + n, end); break;
        default: n += 1; break;
        }
    }
    return n;
}

static uint32_t instr_len(const uint32_t *t) {
    uint32_t op = t[0] & 0x7ff;
    uint32_t len = op == 0x35 ? t[1] : (t[0] >> 24) & 0x7f;
    return len ? len : 1;
}

typedef struct { uint32_t *p; size_t n, cap; } vec;
static void push(vec *v, uint32_t x) {
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 1024; v->p = realloc(v->p, v->cap * 4); }
    v->p[v->n++] = x;
}

#define OP_UMUL 0x51
#define OP_UMAD 0x52
#define OP_IMAD 0x23
#define OP_BFI 0x8c
#define OP_NOP 0x3a
#define OP_MOV 0x36
#define UD_CB 13       // constant buffer slot that carries shader user data (no Halo 5 compute shader declares 13)
#define OP_MUL 0x38
#define OP_MAX 0x34
#define OP_MIN 0x33
#define OP_ITOF 0x2b
#define OP_UTOF 0x56
#define OP_UBFE 0x8a
#define OP_IBFE 0x8b
#define OP_F16TOF32 0x83
#define OP_LD_RAW 0xa5
#define OP_DCL_TEMPS 0x68
#define NULL_OPERAND 0x0000d000u
#define SWZ(x, y, z, w) ((x) | ((y) << 2) | ((z) << 4) | ((w) << 6))

static int is_declaration(uint32_t op) {
    return op == 0x35 || (op >= 88 && op <= 106) || (op >= 143 && op <= 162) || op == 206;
}

static uint32_t f32bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

// Emit helpers: temp register operands (r[index]) and immediates.
static void tdst(vec *o, uint32_t mask, uint32_t reg) { push(o, 0x00100002u | (mask << 4)); push(o, reg); }
static void tsrc(vec *o, uint32_t swz, uint32_t reg) { push(o, 0x00100006u | (swz << 4)); push(o, reg); }
static void imm4(vec *o, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    push(o, 0x00004002u); push(o, a); push(o, b); push(o, c); push(o, d);
}
// op dst.mask, src(scratch.xyzw) [, imm4]: returns nothing; lengths are fixed per form.
static void op_unary(vec *o, uint32_t op, uint32_t mask, uint32_t reg) {
    push(o, (5u << 24) | op); tdst(o, mask, reg); tsrc(o, SWZ(0, 1, 2, 3), reg);
}
static void op_imm(vec *o, uint32_t op, uint32_t mask, uint32_t reg, const uint32_t v[4]) {
    push(o, (10u << 24) | op); tdst(o, mask, reg); tsrc(o, SWZ(0, 1, 2, 3), reg); imm4(o, v[0], v[1], v[2], v[3]);
}

// Console op 0x163: formatted raw-buffer load (GCN buffer_load_format style).
// Operands after the extended opcode tokens: dst, byte offset, raw resource, imm(fmt): fmt & 15 = GCN
// BUF_DATA_FORMAT, (fmt >> 4) & 7 = BUF_NUM_FORMAT (0 UNORM, observed). As SM5: ld_raw into a scratch temp,
// ubfe/ibfe the fields, convert the number format, then mov to dst.
static int translate_load_format(const uint32_t *t, uint32_t len, vec *out, uint32_t s, const char *hash, uint32_t idx) {
    const uint32_t *end = t + len, *q = t + 1;
    uint32_t e = t[0];
    while ((e >> 31) && q < end) e = *q++;
    const uint32_t *dst = q; uint32_t ldst = operand_len(dst, end);
    const uint32_t *off = dst + ldst; uint32_t loff = operand_len(off, end);
    const uint32_t *res = off + loff; uint32_t lres = operand_len(res, end);
    const uint32_t *imm = res + lres;
    if (imm + 2 > end || ((imm[0] >> 12) & 0xff) != 4) { hlog("%s instr %u: 0x163 without format immediate\n", hash, idx); return 0; }
    uint32_t fmt = imm[1], dfmt = fmt & 15, nfmt = (fmt >> 4) & 7;
    if (fmt >> 7) hlog("%s instr %u: 0x163 format 0x%x has bits above num format\n", hash, idx, fmt);
    static const uint8_t ndw[16] = {0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 3, 4, 0};
    static const uint8_t ncomp[16] = {0, 1, 1, 2, 1, 2, 3, 3, 4, 4, 4, 2, 4, 3, 4, 0};
    uint32_t widths[4] = {32, 32, 32, 32}, offs[4] = {0, 0, 0, 0}, srcswz = SWZ(0, 1, 2, 3), extract = 1;
    switch (dfmt) {
    case 1: widths[0] = 8; break;
    case 2: widths[0] = 16; break;
    case 3: widths[0] = widths[1] = 8; offs[1] = 8; srcswz = SWZ(0, 0, 0, 0); break;
    case 5: widths[0] = widths[1] = 16; offs[1] = 16; srcswz = SWZ(0, 0, 0, 0); break;
    case 8: widths[0] = 2; widths[1] = widths[2] = widths[3] = 10; offs[1] = 2; offs[2] = 12; offs[3] = 22; srcswz = 0; break;
    case 9: widths[0] = widths[1] = widths[2] = 10; widths[3] = 2; offs[1] = 10; offs[2] = 20; offs[3] = 30; srcswz = 0; break;
    case 10: for (int i = 0; i < 4; i++) { widths[i] = 8; offs[i] = 8 * i; } srcswz = 0; break;
    case 12: for (int i = 0; i < 4; i++) { widths[i] = 16; offs[i] = 16 * (i & 1); } srcswz = SWZ(0, 0, 1, 1); break;
    case 4: case 11: case 13: case 14: extract = 0; break;
    default:
        hlog("%s instr %u: 0x163 data format %u not translated\n", hash, idx, dfmt);
        return 0;
    }
    uint32_t nc = ncomp[dfmt], cmask = (1u << nc) - 1, dmask = (dst[0] >> 4) & 15;
    int is_signed = nfmt == 1 || nfmt == 3 || nfmt == 5;
    // ld_raw s.(dwords), offset, resource.xyzw
    push(out, ((3 + loff + lres) << 24) | OP_LD_RAW);
    tdst(out, (1u << ndw[dfmt]) - 1, s);
    for (uint32_t k = 0; k < loff; k++) push(out, off[k]);
    push(out, (res[0] & ~0xff0u) | (SWZ(0, 1, 2, 3) << 4));
    for (uint32_t k = 1; k < lres; k++) push(out, res[k]);
    if (extract) {
        push(out, (15u << 24) | (is_signed ? OP_IBFE : OP_UBFE));
        tdst(out, cmask, s);
        imm4(out, widths[0], widths[1], widths[2], widths[3]);
        imm4(out, offs[0], offs[1], offs[2], offs[3]);
        tsrc(out, srcswz, s);
    }
    int floatish = nfmt != 4 && nfmt != 5;
    if (extract && floatish) {
        if (nfmt == 7) {
            if (widths[0] == 16) op_unary(out, OP_F16TOF32, cmask, s);
            else { hlog("%s instr %u: 0x163 float format %u not translated\n", hash, idx, dfmt); return 0; }
        } else {
            op_unary(out, is_signed ? OP_ITOF : OP_UTOF, cmask, s);
            if (nfmt == 0 || nfmt == 1 || nfmt == 6) {
                uint32_t scale[4];
                for (int i = 0; i < 4; i++) {
                    double mx = is_signed ? (double)((1u << (widths[i] - 1)) - 1) : (double)((1ull << widths[i]) - 1);
                    scale[i] = f32bits((float)(1.0 / mx));
                }
                op_imm(out, OP_MUL, cmask, s, scale);
                if (is_signed) { uint32_t m1[4] = {0xbf800000u, 0xbf800000u, 0xbf800000u, 0xbf800000u}; op_imm(out, OP_MAX, cmask, s, m1); }
            }
        }
    } else if (!extract && nfmt != 4 && nfmt != 5 && nfmt != 7) {
        hlog("%s instr %u: 0x163 32-bit format %u with num format %u kept as bits\n", hash, idx, dfmt, nfmt);
    }
    uint32_t missing = dmask & ~cmask & 15;
    if (missing) {   // components the format lacks read as (0, 0, 0, 1)
        uint32_t one = floatish ? 0x3f800000u : 1u;
        push(out, (8u << 24) | OP_MOV); tdst(out, missing, s); imm4(out, 0, 0, 0, one);
    }
    // mov dst, s.(resource swizzle)
    push(out, ((1 + ldst + 2) << 24) | OP_MOV);
    for (uint32_t k = 0; k < ldst; k++) push(out, dst[k]);
    tsrc(out, (res[0] >> 4) & 0xff, s);
    return 1;
}

// Halo 5's GPU culling shaders (id 0x5e: e0b8d285 mask, 178dc332 / 03b7481d spheres) address draw record i of u0 at
// 20 * i. Their u0 is bound at a byte offset (draw index x 20); D3D12 raw views must start 16-byte aligned, so the engine
// binds them at the aligned offset below and passes the rest (0, 4, 8 or 12 bytes) as user data 15 (cb13[3].w),
// which these shaders add to every u0 address (instead of copying the buffer through a scratch one - stale
// arguments, popping objects, 2026-11-08). H5_UAV_SCRATCH=1: the old scratch copies.
#define UD_REM_SLOT 15
static int cull_rem_shader(const char *hash) {
    return hash && (!strncmp(hash, "03b7481d", 8) || !strncmp(hash, "178dc332", 8) || !strncmp(hash, "e0b8d285", 8));
}
static int cull_rem_on(void) {
    static int on = -1;
    if (on < 0) on = GetEnvironmentVariableW(L"H5_UAV_SCRATCH", NULL, 0) == 0 && GetEnvironmentVariableW(L"H5_UAV_OFFSETS_IGNORE", NULL, 0) == 0;
    return on;
}
// F7 (diagnostic, 2026-11-11, missing ground at the halo6 spot): toggles the GPU culling's writes off - compute UAVs
// bound at an offset get no view, so every draw keeps the instance count the CPU wrote (no GPU culling). Pressed
// again: back on. Logged as "CULLING OFF/ON t=".
static volatile LONG g_cull_off, g_cull_dropped;
// Draw-argument monitor (diagnostic, H5_ARGS_MON=1): the culling binds' buffers (title memory, CPU-visible) are
// sampled every 25 ms; per 2 s the log gets how many draw records changed instance count, and how many changed
// back and forth 4+ times (flicker). With the camera still, a stable culling gives ~0.
static struct { uint64_t addr; uint32_t size; uint8_t *prev; uint8_t *flips; } g_amon[64];
static volatile LONG g_namon, g_amon_binds;
static SRWLOCK g_amon_lock = SRWLOCK_INIT;
static int amon_on(void) { static int on = -1; if (on < 0) on = GetEnvironmentVariableW(L"H5_ARGS_MON", NULL, 0) != 0; return on; }
static DWORD WINAPI amon_thread(LPVOID p) {
    (void)p;
    DWORD last = GetTickCount();
    uint64_t changes = 0, samples = 0;
    for (;;) {
        Sleep(25);
        samples++;
        AcquireSRWLockShared(&g_amon_lock);
        int n = g_namon;
        for (int b = 0; b < n; b++) {
            MEMORY_BASIC_INFORMATION mi;
            uint8_t *a = (uint8_t *)g_amon[b].addr;
            if (!VirtualQuery(a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                (uint8_t *)mi.BaseAddress + mi.RegionSize < a + g_amon[b].size) continue;
            uint32_t nrec = g_amon[b].size / 20;
            for (uint32_t i = 0; i < nrec; i++) {
                uint8_t v = *(volatile uint32_t *)(a + 20ull * i + 4) != 0;
                if (v != g_amon[b].prev[i]) { g_amon[b].prev[i] = v; if (g_amon[b].flips[i] < 255) g_amon[b].flips[i]++; changes++; }
            }
        }
        DWORD now = GetTickCount();
        if (now - last >= 2000) {
            uint64_t on = 0, recs = 0, flicker = 0, moved = 0;
            int worst = -1; uint32_t worst_n = 0;
            for (int b = 0; b < n; b++) {
                uint32_t nrec = g_amon[b].size / 20, bf = 0;
                for (uint32_t i = 0; i < nrec; i++) {
                    recs++; on += g_amon[b].prev[i];
                    if (g_amon[b].flips[i] >= 4) { flicker++; bf++; }
                    else if (g_amon[b].flips[i]) moved++;
                    g_amon[b].flips[i] = 0;
                }
                if (bf > worst_n) { worst_n = bf; worst = b; }
            }
            LONG binds = InterlockedExchange(&g_amon_binds, 0);
            /* (log ready) */
            hlog("args monitor: %d buffers, %llu of %llu records drawn; last %.1f s: %llu changes, %llu records flickering (4+), "
                 "%llu changed 1-3 times; %ld culling binds; worst buffer %llx (%u flickering)\n", n, (unsigned long long)on,
                 (unsigned long long)recs, (now - last) / 1000.0, (unsigned long long)changes, (unsigned long long)flicker,
                 (unsigned long long)moved, binds, worst >= 0 ? (unsigned long long)g_amon[worst].addr : 0ull, worst_n);
            changes = 0; last = now;
        }
        ReleaseSRWLockShared(&g_amon_lock);
    }
    return 0;
}
static void amon_note(uint64_t addr, uint32_t size) {
    InterlockedIncrement(&g_amon_binds);
    if (!addr || !size || size > (1u << 20)) return;
    for (int b = 0; b < g_namon; b++) if (g_amon[b].addr == addr) return;
    AcquireSRWLockExclusive(&g_amon_lock);
    int dup = 0;
    for (int b = 0; b < g_namon; b++) if (g_amon[b].addr == addr) dup = 1;
    if (!dup && g_namon < 64) {
        uint32_t nrec = size / 20;
        g_amon[g_namon].addr = addr; g_amon[g_namon].size = size;
        g_amon[g_namon].prev = calloc(nrec, 1); g_amon[g_namon].flips = calloc(nrec, 1);
        if (g_amon[g_namon].prev && g_amon[g_namon].flips) g_namon++;
        if (g_namon == 1) { HANDLE t = CreateThread(NULL, 0, amon_thread, NULL, 0, NULL); if (t) CloseHandle(t); }
    }
    ReleaseSRWLockExclusive(&g_amon_lock);
}

// The Guardians engine (runtime\guardians-engine, GUARDIANS_ENGINE=own) creates shaders itself: the console ops
// 0x119 min3 and 0x11a max3 are then rewritten here too. Off unless the engine asks.
static int g_engine_ops;
void gx_shader_ops(int on) { g_engine_ops = on; }
// Rewrite one SHEX/SHDR token stream. Returns 1 when anything changed.
static int rewrite_tokens(const uint32_t *in, uint32_t ntok, vec *out, const char *hash, uint32_t slot) {
    int changed = 0;
    // Pass 1: temp count and whether a scratch temp is needed.
    uint32_t ntemps = 0, need_scratch = 0, has_dcl_temps = 0, need_ud = 0;
    int rem = cull_rem_on() && cull_rem_shader(hash), nrem = 0;
    for (uint32_t p = 2; p < ntok;) {
        uint32_t op = in[p] & 0x7ff, len = instr_len(in + p);
        if (op == OP_DCL_TEMPS) { ntemps = in[p + 1]; has_dcl_temps = 1; }
        if (op == 0x163 && need_scratch < 1) need_scratch = 1;
        if (op == 0x11b) need_scratch = 2;
        if (g_engine_ops && (op == 0x119 || op == 0x11a) && need_scratch < 1) need_scratch = 1;
        if (op == 0x153 && !(in[p] >> 31)) need_ud = 1;   // user data: read from constant buffer UD_CB (declared below)
        p += len;
    }
    if (rem) { need_ud = 1; if (need_scratch < 1) need_scratch = 1; }
    uint32_t scratch = ntemps;
    push(out, in[0]);
    push(out, 0);                      // length, fixed below
    uint32_t idx = 0;
    for (uint32_t p = 2; p < ntok; idx++) {
        const uint32_t *t = in + p;
        uint32_t len = instr_len(t), op = t[0] & 0x7ff;
        if (p + len > ntok) len = ntok - p;
        if (op == OP_DCL_TEMPS && need_scratch) {
            push(out, t[0]); push(out, ntemps + need_scratch);
            changed = 1; p += len; continue;
        }
        if (need_ud == 1 && (op == 0x6a || !is_declaration(op))) {
            // dcl_constantbuffer cb[UD_CB][4], immediateIndexed: the 16 user-data values (CSSetShaderUserData sets them)
            if (op == 0x6a) { for (uint32_t k = 0; k < len; k++) push(out, t[k]); p += len; }
            push(out, (4u << 24) | 0x59); push(out, 0x00208e46u); push(out, UD_CB); push(out, 4);
            need_ud = 2; changed = 1;
            if (op == 0x6a) continue;
        }
        if (need_scratch && !has_dcl_temps && !is_declaration(op)) {
            push(out, (2u << 24) | OP_DCL_TEMPS); push(out, need_scratch);
            has_dcl_temps = 1; changed = 1;
        }
        if (rem && (op == 0xa5 || op == 0xa6)) {
            // ld_raw dst, addr, u0 / store_raw u0, addr, value: addr + cb13[3].w (the binding's 16-byte remainder)
            const uint32_t *end = t + len, *q = t + 1;
            if (t[0] >> 31) { while (q < end && (*q >> 31)) q++; q++; }      // extended opcode tokens
            uint32_t ld = operand_len(q, end), la = q + ld < end ? operand_len(q + ld, end) : 0;
            const uint32_t *dst = q, *addr = q + ld;
            const uint32_t *uav = op == 0xa5 ? addr + la : dst;
            if (la && uav + 1 < end && ((uav[0] >> 12) & 0xff) == 0x1e && ((uav[0] >> 20) & 3) == 1 && uav[1] == 0) {
                push(out, ((1u + 2 + la + 3) << 24) | 0x1e);               // iadd scratch.x, addr, cb13[3].w
                tdst(out, 1, scratch);
                for (uint32_t k = 0; k < la; k++) push(out, addr[k]);
                push(out, 0x0020800au | ((UD_REM_SLOT & 3u) << 4)); push(out, UD_CB); push(out, UD_REM_SLOT >> 2);
                uint32_t nl = len - la + 2;
                push(out, (t[0] & ~(0x7fu << 24)) | (nl << 24));
                for (const uint32_t *k = t + 1; k < q; k++) push(out, *k);
                for (uint32_t k = 0; k < ld; k++) push(out, dst[k]);
                push(out, 0x0010000au); push(out, scratch);                  // scratch.x
                for (const uint32_t *k = addr + la; k < end; k++) push(out, *k);
                nrem++; changed = 1; p += len; continue;
            }
        }
        if ((op == 0xf5 || op == 0xf7) && !(t[0] >> 31)) {
            // 24-bit integer multiply (GCN v_mul_*32_*24): dst = a * b. As SM5: umul null, dst, a, b.
            const uint32_t *end = t + len, *q = t + 1;
            uint32_t ld = operand_len(q, end), la = operand_len(q + ld, end), lb = operand_len(q + ld + la, end);
            uint32_t body = ld + la + lb;
            if (1 + body <= len) {
                push(out, ((2 + body) << 24) | OP_UMUL);
                push(out, NULL_OPERAND);
                for (uint32_t k = 0; k < body; k++) push(out, q[k]);
                changed = 1;
                p += len;
                continue;
            }
        }
        if ((op == 0xf9 || op == 0xfa) && !(t[0] >> 31)) {
            // 24-bit integer multiply-add (GCN v_mad_i32_i24 0xf9 / v_mad_u32_u24 0xfa): dst = a * b + c.
            // As SM5: imad / umad dst, a, b, c (same low 32 bits for 24-bit inputs).
            push(out, (t[0] & ~0x7ffu) | (op == 0xf9 ? OP_IMAD : OP_UMAD));
            for (uint32_t k = 1; k < len; k++) push(out, t[k]);
            changed = 1; p += len; continue;
        }
        if (op == 0x153 && !(t[0] >> 31)) {
            // Shader user-data read (operand: the user-data slot, set by CSSetShaderUserData). Was read as 0 (taken for
            // a hardware register): Halo 5's culling shader e0b8d285 then wrote instance count 0 for every terrain
            // section (its mask is user data 4). Now mov dst, cb[UD_CB][slot / 4].(slot % 4) - CSSetShaderUserData sets it.
            const uint32_t *end = t + len, *q = t + 1;
            uint32_t ld = operand_len(q, end);
            const uint32_t *r = q + ld;
            uint32_t reg = r + 1 < end ? r[1] : 0xffffffffu;
            if (reg < 16) {
                uint32_t c = reg & 3, sw = c | c << 2 | c << 4 | c << 6;
                hlog("%s slot %u instr %u: 0x153 user data %u read from cb%u[%u]\n", hash, slot, idx, reg, UD_CB, reg >> 2);
                push(out, ((1 + ld + 3) << 24) | OP_MOV);
                for (uint32_t k = 0; k < ld; k++) push(out, q[k]);
                push(out, 0x00208006u | (sw << 4)); push(out, UD_CB); push(out, reg >> 2);
            } else {
                hlog("%s slot %u instr %u: 0x153 register %u read as 0\n", hash, slot, idx, reg);
                push(out, ((1 + ld + 5) << 24) | OP_MOV);
                for (uint32_t k = 0; k < ld; k++) push(out, q[k]);
                imm4(out, 0, 0, 0, 0);
            }
            changed = 1; p += len; continue;
        }
        if (op == 0x151 && !(t[0] >> 31)) {
            // Bitfield mask (GCN v_bfm_b32): dst = ((1 << width) - 1) << offset. As SM5:
            // bfi dst, width, offset, l(0xffffffff), l(0).
            const uint32_t *end = t + len, *q = t + 1;
            uint32_t ld = operand_len(q, end), lw = operand_len(q + ld, end), lo = operand_len(q + ld + lw, end);
            push(out, ((1 + ld + lw + lo + 4) << 24) | OP_BFI);
            for (uint32_t k = 0; k < ld + lw + lo; k++) push(out, q[k]);
            push(out, 0x00004001u); push(out, 0xffffffffu);
            push(out, 0x00004001u); push(out, 0);
            changed = 1; p += len; continue;
        }
        if (op == 0x11b && !(t[0] >> 31)) {
            // med3 (GCN v_med3): dst = max(min(a, b), min(max(a, b), c)) with scratch temps s, s+1.
            const uint32_t *end = t + len, *q = t + 1;
            uint32_t ld = operand_len(q, end), la = operand_len(q + ld, end), lb = operand_len(q + ld + la, end);
            const uint32_t *d = q, *a = q + ld, *b = a + la, *c = b + lb;
            uint32_t lc = operand_len(c, end), m = (d[0] >> 4) & 15, s0 = scratch, s1 = scratch + 1;
            push(out, ((3 + la + lb) << 24) | OP_MIN); tdst(out, m, s0);
            for (uint32_t k = 0; k < la; k++) push(out, a[k]);
            for (uint32_t k = 0; k < lb; k++) push(out, b[k]);
            push(out, ((3 + la + lb) << 24) | OP_MAX); tdst(out, m, s1);
            for (uint32_t k = 0; k < la; k++) push(out, a[k]);
            for (uint32_t k = 0; k < lb; k++) push(out, b[k]);
            push(out, ((5 + lc) << 24) | OP_MIN); tdst(out, m, s1); tsrc(out, SWZ(0, 1, 2, 3), s1);
            for (uint32_t k = 0; k < lc; k++) push(out, c[k]);
            push(out, ((5 + ld) << 24) | OP_MAX);
            for (uint32_t k = 0; k < ld; k++) push(out, d[k]);
            tsrc(out, SWZ(0, 1, 2, 3), s0); tsrc(out, SWZ(0, 1, 2, 3), s1);
            changed = 1; p += len; continue;
        }
        if (g_engine_ops && (op == 0x119 || op == 0x11a) && !(t[0] >> 31)) {
            // min3 / max3 (GCN v_min3 / v_max3): dst = min(min(a, b), c) / max(max(a, b), c) with scratch temp s.
            const uint32_t *end = t + len, *q = t + 1;
            uint32_t ld = operand_len(q, end), la = operand_len(q + ld, end), lb = operand_len(q + ld + la, end);
            const uint32_t *d = q, *a = q + ld, *b = a + la, *c = b + lb;
            uint32_t lc = operand_len(c, end), m = (d[0] >> 4) & 15, s0 = scratch, o = op == 0x119 ? OP_MIN : OP_MAX;
            push(out, ((3 + la + lb) << 24) | o); tdst(out, m, s0);
            for (uint32_t k = 0; k < la; k++) push(out, a[k]);
            for (uint32_t k = 0; k < lb; k++) push(out, b[k]);
            push(out, ((3 + ld + lc) << 24) | o);
            for (uint32_t k = 0; k < ld; k++) push(out, d[k]);
            tsrc(out, SWZ(0, 1, 2, 3), s0);
            for (uint32_t k = 0; k < lc; k++) push(out, c[k]);
            changed = 1; p += len; continue;
        }
        if (op == 0x163 && translate_load_format(t, len, out, scratch, hash, idx)) {
            changed = 1; p += len; continue;
        }
        if (op >= 0xec && op != 0x119 && op != 0x11a && op != 0x15c) {
            char line[512]; int m = snprintf(line, sizeof line, "%s slot %u instr %u: console op %u (0x%x) len %u:", hash, slot,
                                             idx, op, op, len);
            for (uint32_t k = 0; k < len && m < 480; k++) m += snprintf(line + m, sizeof line - m, " %08x", t[k]);
            hlog("%s\n", line);
        }
        for (uint32_t k = 0; k < len; k++) push(out, t[k]);
        p += len;
    }
    if (rem) hlog("%s slot %u: culling shader, %d u0 accesses offset by user data %u (cb%u[%u].%c)\n", hash, slot, nrem,
                  UD_REM_SLOT, UD_CB, UD_REM_SLOT >> 2, "xyzw"[UD_REM_SLOT & 3]);
    out->p[1] = (uint32_t)out->n;
    return changed;
}

// H5_SHADER_REV: BUMP IT whenever the output of gx_shader_rewrite / rewrite_dxbc (or the constant-buffer layout the
// rewritten shaders read, UD_CB) changes - the engine's pipeline library is kept across engine builds by this number
// (pipeline_cache_check), and pipelines from older rewrites rendered the title black.
#define H5_SHADER_REV 1
// Rebuild the DXBC container with the rewritten shader chunk. Checksum kept (The engine uses it as the id).
static uint8_t *rewrite_dxbc(const uint8_t *in, size_t len, size_t *outlen, const char *hash, uint32_t slot) {
    if (len < 32 || memcmp(in, "DXBC", 4)) return NULL;
    uint32_t nchunks = *(const uint32_t *)(in + 28);
    if (32 + 4 * (size_t)nchunks > len) return NULL;
    const uint32_t *offs = (const uint32_t *)(in + 32);
    int changed = 0;
    vec chunks[64]; uint32_t fourcc[64];
    if (nchunks > 64) return NULL;
    for (uint32_t c = 0; c < nchunks; c++) {
        const uint8_t *ch = in + offs[c];
        uint32_t cc = *(const uint32_t *)ch, size = *(const uint32_t *)(ch + 4);
        fourcc[c] = cc;
        chunks[c] = (vec){0};
        if (cc == 0x58454853u || cc == 0x52444853u) {   // SHEX / SHDR
            const uint32_t *tok = (const uint32_t *)(ch + 8);
            uint32_t ntok = tok[1];
            if (rewrite_tokens(tok, ntok, &chunks[c], hash, slot)) { changed = 1; continue; }
            free(chunks[c].p); chunks[c] = (vec){0};
        }
        // copy verbatim (as tokens)
        for (uint32_t k = 0; k < (size + 3) / 4; k++) push(&chunks[c], ((const uint32_t *)(ch + 8))[k]);
    }
    if (!changed) { for (uint32_t c = 0; c < nchunks; c++) free(chunks[c].p); return NULL; }
    size_t total = 32 + 4 * nchunks;
    for (uint32_t c = 0; c < nchunks; c++) total += 8 + chunks[c].n * 4;
    uint8_t *o = malloc(total);
    memcpy(o, in, 32);
    *(uint32_t *)(o + 24) = (uint32_t)total;
    size_t pos = 32 + 4 * nchunks;
    for (uint32_t c = 0; c < nchunks; c++) {
        ((uint32_t *)(o + 32))[c] = (uint32_t)pos;
        *(uint32_t *)(o + pos) = fourcc[c];
        *(uint32_t *)(o + pos + 4) = (uint32_t)(chunks[c].n * 4);
        memcpy(o + pos + 8, chunks[c].p, chunks[c].n * 4);
        pos += 8 + chunks[c].n * 4;
        free(chunks[c].p);
    }
    *outlen = total;
    return o;
}


// the engine's entry: 1 and the rewritten shader in *pcode / *plen (kept for the process's life) when it changed
static SRWLOCK g_rw_lock = SRWLOCK_INIT;
int gx_shader_rewrite(uint32_t slot, const void **pcode, size_t *plen) {
    const uint8_t *code = (const uint8_t *)*pcode; size_t len = *plen;
    if (!code || len < 32 || memcmp(code, "DXBC", 4)) return 0;
    char hash[33];
    for (int i = 0; i < 16; i++) sprintf(hash + 2 * i, "%02x", code[4 + i]);
    size_t nlen = 0;
    AcquireSRWLockExclusive(&g_rw_lock);
    uint8_t *n = rewrite_dxbc(code, len, &nlen, hash, slot);
    ReleaseSRWLockExclusive(&g_rw_lock);
    if (!n) return 0;
    *pcode = n; *plen = nlen;
    return 1;
}
