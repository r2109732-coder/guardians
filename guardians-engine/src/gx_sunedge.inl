// gx_sunedge.inl - the sun's baked shadow no longer cuts the live one off along its texels (included by gx.cpp, before
// make_shader).
//
// Level geometry has two sun shadows: one baked into a coarse mask (the texture array at t22, laid out like the
// lightmap) and one drawn live around the player. The lit pixel shaders fade from one to the other on the sides of a
// box around the player (cb8[31..35], about 46 m): outside it the light is the baked mask squared, inside it the live
// shadow alone. But every one of them first tests the baked mask and leaves the sun out where it is exactly 0, inside
// the box too. The filtered mask is exactly 0 only where all four texels are, so that cut runs along the texel grid: a
// hard staircase, plain to see at middle distance wherever the live shadow does not cover it (the gates at Meridian
// Station, 2026-12-22), while the baked shadow alone, farther out, is smooth.
//
// The fix keeps the cut (it is what stops the live shadow's gaps from lighting closed rooms) but fades into it: inside
// the box the light is also multiplied by min(1, k * mask squared), k = 4: full from half the mask up, 0 where it was cut.
// Outside the box nothing changes. In the shader, "fade" being how far outside the pixel is and B the mask squared:
//      max  fade, ..                       max  fade, ..
//                                          mul_sat T, B, k         (new)
//                                          max  T, T, fade         (new)
//      mad  x, B, fade, y          ->      mad  x, B, fade, y
//      ..                                  ..
//      max  light, .., x                   max  light, .., x
//                                          mul  light, light, T    (new)
// Only where the whole shape is there (every sun branch looked at has it); anything else is left alone.
// GUARDIANS_SUN_EDGE=0 turns it off, another number is k, -1 takes the cut out altogether (a test: light can leak in).

static int shader_fix_sun_edge(const uint8_t *code, size_t len, std::vector<uint8_t> &out, float k) {
    const uint8_t *sd;
    uint32_t ssize;
    int ch = dxbc_find(code, len, "SHEX", &sd, &ssize);
    if (ch < 0) ch = dxbc_find(code, len, "SHDR", &sd, &ssize);
    if (ch < 0 || ssize < 8) return 0;
    std::vector<uint32_t> t((const uint32_t *)sd, (const uint32_t *)sd + ssize / 4);
    const uint32_t n = t[1] < t.size() ? t[1] : (uint32_t)t.size();
    if (((t[0] >> 16) & 0xffff) != 0) return 0;                       // pixel shaders only
    enum { OP_ELSE = 18, OP_ENDIF = 21, OP_IF = 31, OP_IEQ = 32, OP_LT = 49, OP_MAD = 50, OP_MAX = 52, OP_CUSTOMDATA = 53, OP_MUL = 56,
           OP_SAMPLE_L = 72, OP_DCL_TEMPS = 104, T_TEMP = 0, T_IMM32 = 4, T_RESOURCE = 7, T_CB = 8, MASK_SLOT = 22 };
    struct Ins { uint32_t at, n, op; };
    std::vector<Ins> ins;
    uint32_t temps_at = 0;
    for (uint32_t p = 2; p < n;) {
        uint32_t op = t[p] & 0x7ff, m = (t[p] >> 24) & 0x7f;
        if (op == OP_CUSTOMDATA) m = p + 1 < n ? t[p + 1] : 0;
        if (!m || p + m > n) return 0;
        if (op == OP_DCL_TEMPS && m == 2) temps_at = p + 1;
        ins.push_back({p, m, op});
        p += m;
    }
    if (!temps_at) return 0;
    struct Opnd { UnOperand o; uint32_t at; };
    auto operands = [&](size_t i, std::vector<Opnd> &v) {
        v.clear();
        uint32_t p = ins[i].at + 1, end = ins[i].at + ins[i].n;
        if (t[ins[i].at] >> 31) for (bool e = true; e;) { if (p >= end) return false; e = (t[p++] >> 31) != 0; }
        while (p < end) {
            Opnd x;
            x.at = p;
            p = un_operand(t.data(), p, end, x.o);
            if (!p) return false;
            v.push_back(x);
        }
        return true;
    };
    // one component of a temp register, without a modifier
    auto one = [&](const Opnd &x) {
        return x.o.type == T_TEMP && x.o.reg_known && x.o.mask && !(x.o.mask & (x.o.mask - 1)) && !(t[x.at] >> 31);
    };
    auto same = [&](const Opnd &a, const Opnd &b) { return one(a) && one(b) && a.o.reg == b.o.reg && a.o.mask == b.o.mask; };
    auto comp = [](const Opnd &x) { return (uint32_t)__builtin_ctz(x.o.mask); };
    const uint32_t tmp = t[temps_at];                                 // the new register's number
    std::vector<std::pair<size_t, std::vector<uint32_t>>> add;        // after instruction .first: these tokens
    int done = 0;
    std::vector<Opnd> a, b, c, d;
    for (size_t i = 0; i + 4 < ins.size(); i++) {
        // sample_l B, uv, t22, s; mul B, B, B; lt C, 0, B; if C
        if (ins[i].op != OP_SAMPLE_L || ins[i + 1].op != OP_MUL || ins[i + 2].op != OP_LT || ins[i + 3].op != OP_IF) continue;
        if (!operands(i, a) || a.size() < 4 || a[2].o.type != T_RESOURCE || !a[2].o.reg_known || a[2].o.reg != MASK_SLOT || !one(a[0])) continue;
        if (!operands(i + 1, b) || b.size() != 3 || !same(b[0], b[1]) || !same(b[0], b[2]) || !same(a[0], b[0])) continue;
        if (!operands(i + 2, c) || c.size() != 3 || c[1].o.type != T_IMM32 || (t[c[1].at] & 3) != 1 || t[c[1].at + 1] || !same(c[2], a[0])) continue;
        const Opnd B = a[0];
        if (k < 0) { t[c[1].at + 1] = 0xbf800000u; done++; continue; }   // 0 < B becomes -1 < B
        // the branch of a light with a live shadow drawn over the screen: ieq x, cb7[..], 2; if x; .. else
        size_t s = 0;
        for (size_t j = i + 4; j + 1 < ins.size() && j < i + 24 && !s; j++) {
            if (ins[j].op == OP_IF || ins[j].op == OP_ELSE || ins[j].op == OP_ENDIF) break;
            if (ins[j].op != OP_IEQ || ins[j + 1].op != OP_IF || !operands(j, b) || b.size() != 3) continue;
            if (b[1].o.type == T_CB && b[2].o.type == T_IMM32 && (t[b[2].at] & 3) == 1 && t[b[2].at + 1] == 2) s = j + 2;
        }
        if (!s) continue;
        size_t mad = 0, fade_at = 0, light_at = 0;
        Opnd fade = {}, x = {}, light = {};
        for (size_t j = s; j < ins.size() && ins[j].op != OP_ELSE && ins[j].op != OP_ENDIF && ins[j].op != OP_IF; j++) {
            if (!operands(j, d)) break;
            if (!mad && ins[j].op == OP_MAD && d.size() == 4 && one(d[0]) && (same(d[1], B) || same(d[2], B))) {
                fade = same(d[1], B) ? d[2] : d[1];
                x = d[0];
                if (!one(fade)) break;
                mad = j;
                for (size_t q = s; q < j; q++) {                      // where fade was last written: a max
                    if (!operands(q, c) || c.empty() || c[0].o.type != T_TEMP || !c[0].o.reg_known || c[0].o.reg != fade.o.reg) continue;
                    if (c[0].o.mask & fade.o.mask) fade_at = ins[q].op == OP_MAX && same(c[0], fade) ? q : 0;
                }
                if (!fade_at) break;
            } else if (mad && ins[j].op == OP_MAX && d.size() == 3 && one(d[0]) && (same(d[1], x) || same(d[2], x))) {
                light = d[0];
                light_at = j;
                break;
            }
        }
        if (!light_at) continue;
        const uint32_t DST = 0x00100002u, SRC = 0x0010000au;          // a temp register: a destination mask, one component read
        const uint32_t T_D = DST | (1u << 4);
        union { float f; uint32_t u; } kk = {k};
        add.push_back({fade_at, {OP_MUL | (1u << 13) | (7u << 24), T_D, tmp, SRC | (comp(B) << 4), B.o.reg, 0x00004001u, kk.u,
                                 OP_MAX | (7u << 24), T_D, tmp, SRC, tmp, SRC | (comp(fade) << 4), fade.o.reg}});
        add.push_back({light_at, {OP_MUL | (7u << 24), DST | (light.o.mask << 4), light.o.reg, SRC | (comp(light) << 4), light.o.reg, SRC, tmp}});
        done++;
    }
    if (!done) return 0;
    std::vector<uint32_t> nt;
    nt.reserve(n + 21 * done);
    if (!add.empty()) t[temps_at] = tmp + 1;
    nt.insert(nt.end(), t.begin(), t.begin() + 2);
    for (size_t i = 0; i < ins.size(); i++) {
        nt.insert(nt.end(), t.begin() + ins[i].at, t.begin() + ins[i].at + ins[i].n);
        for (auto &e : add) if (e.first == i) nt.insert(nt.end(), e.second.begin(), e.second.end());
    }
    nt[1] = (uint32_t)nt.size();
    return dxbc_with_shex(code, len, nt, out) ? done : 0;
}
