// gx_shadowblur.inl - the far live shadow map's blur, narrower where that map is drawn larger (gx_shadowres.inl). Included by
// gx.cpp before make_shader.
//
// The shader that draws a live shadow over the screen turns eight offsets (cb2[1..8]) by an angle per pixel and compares the
// map (t1) at each:       sincos s, c, ..  /  mov R.y, s (c is R.x)  /  dp2 .., R.xyxx, cb2[1].xwxx  ..
// Both maps go through it; the far one's offsets are half as long as the near one's (|cb2[1]| 0.00106 against 0.00211). So:
//      dp2 T.x, cb2[1], cb2[1] ;  lt T.x, T.x, 2.2e-6 ;  movc T.x, T.x, k, 1 ;  mul R.xy, R.xyxx, T.xxxx      after the mov
static int shader_fix_shadow_blur(const uint8_t *code, size_t len, std::vector<uint8_t> &out, float k) {
    const uint8_t *sd;
    uint32_t ssize;
    int ch = dxbc_find(code, len, "SHEX", &sd, &ssize);
    if (ch < 0) ch = dxbc_find(code, len, "SHDR", &sd, &ssize);
    if (ch < 0 || ssize < 8) return 0;
    std::vector<uint32_t> t((const uint32_t *)sd, (const uint32_t *)sd + ssize / 4);
    const uint32_t n = t[1] < t.size() ? t[1] : (uint32_t)t.size();
    if (((t[0] >> 16) & 0xffff) != 0) return 0;                       // pixel shaders only
    enum { OP_DP2 = 15, OP_LT = 49, OP_CUSTOMDATA = 53, OP_MOV = 54, OP_MOVC = 55, OP_MUL = 56, OP_SAMPLE_L = 72, OP_SINCOS = 77,
           OP_DCL_TEMPS = 104, T_TEMP = 0, T_RESOURCE = 7, T_CB = 8 };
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
    struct Opnd { UnOperand o; uint32_t at, end; };
    auto operands = [&](size_t i, std::vector<Opnd> &v) {
        v.clear();
        uint32_t p = ins[i].at + 1, end = ins[i].at + ins[i].n;
        if (t[ins[i].at] >> 31) for (bool e = true; e;) { if (p >= end) return false; e = (t[p++] >> 31) != 0; }
        while (p < end) {
            Opnd x;
            x.at = p;
            p = un_operand(t.data(), p, end, x.o);
            if (!p) return false;
            x.end = p;
            v.push_back(x);
        }
        return true;
    };
    std::vector<Opnd> a, b, c;
    for (size_t i = 0; i + 4 < ins.size(); i++) {
        if (ins[i].op != OP_SINCOS || ins[i + 1].op != OP_MOV) continue;
        if (!operands(i, a) || a.size() != 3 || !operands(i + 1, b) || b.size() != 2) continue;
        if (a[0].o.type != T_TEMP || a[1].o.type != T_TEMP || b[0].o.type != T_TEMP || b[1].o.type != T_TEMP) continue;
        if (a[1].o.mask != 1 || b[0].o.mask != 2 || b[0].o.reg != a[1].o.reg || b[1].o.reg != a[0].o.reg) continue;
        const uint32_t R = a[1].o.reg;
        // the first dp2 after it: with cb2[1] (a constant buffer operand: its token, 2, 1)
        size_t d = i + 2;
        while (d < i + 5 && d < ins.size() && ins[d].op != OP_DP2) d++;
        if (d >= ins.size() || ins[d].op != OP_DP2 || !operands(d, c) || c.size() != 3 || c[1].o.type != T_TEMP || c[1].o.reg != R) continue;
        if (c[2].o.type != T_CB || c[2].end - c[2].at != 3 || t[c[2].at + 1] != 2 || t[c[2].at + 2] != 1) continue;
        // and what it leads to is a sample of t1
        size_t q = d;
        while (q < d + 6 && q < ins.size() && ins[q].op != OP_SAMPLE_L) q++;
        if (q >= ins.size() || ins[q].op != OP_SAMPLE_L || !operands(q, a) || a.size() < 4 || a[2].o.type != T_RESOURCE || !a[2].o.reg_known || a[2].o.reg != 1) continue;
        const uint32_t tmp = t[temps_at], TD = 0x00100012u, TS = 0x0010000au;    // T.x written, T.x read
        union { float f; uint32_t u; } kk = {k}, lim = {2.2e-6f}, one = {1.0f};
        const uint32_t *cb = &t[c[2].at];
        const std::vector<uint32_t> add = {
            OP_DP2 | (9u << 24), TD, tmp, cb[0], cb[1], cb[2], cb[0], cb[1], cb[2],
            OP_LT | (7u << 24), TD, tmp, TS, tmp, 0x00004001u, lim.u,
            OP_MOVC | (9u << 24), TD, tmp, TS, tmp, 0x00004001u, kk.u, 0x00004001u, one.u,
            OP_MUL | (7u << 24), 0x00100032u, R, 0x00100046u, R, 0x00100006u, tmp};
        t[temps_at] = tmp + 1;
        const uint32_t cut = ins[i + 1].at + ins[i + 1].n;
        std::vector<uint32_t> nt(t.begin(), t.begin() + cut);
        nt.insert(nt.end(), add.begin(), add.end());
        nt.insert(nt.end(), t.begin() + cut, t.begin() + n);
        nt[1] = (uint32_t)nt.size();
        return dxbc_with_shex(code, len, nt, out) ? 1 : 0;
    }
    return 0;
}
