// gx_zeromul.inl - zero times infinity is zero on the console (included by gx.cpp, before make_shader).
//
// The console's shader compiler multiplies with v_mul_legacy_f32 / v_mad_legacy_f32, where 0 times anything is 0 (the
// console's own GPU code sits in the shaders' custom data: about 12200 such multiplies against 1100 plain ones in one
// frame's 156 shaders). Direct3D 12 multiplies as IEEE says: 0 * infinity is NaN. The game's shaders
// rely on it: normalize() of a zero vector is 0 * rsq(0), a / b is a * rcp(b), pow(0, 0) is exp(0 * log(0)). One such
// pixel is enough: the bloom spreads it into a black box with a white glow (the cloth awning by Meridian's landing pad,
// 2026-12-23: a texel of exactly black, whose color's length is multiplied by 1 / length).
//
// So in pixel shaders these never make an infinity out of 0:
//      rsq d, x      ->      movc T, x, x, 1.18e-38 ;  rsq d, T          (the smallest normal number: rsq gives 9.2e18)
//      div d, a, b   ->      movc T, b, b, 1.18e-38 ;  div d, a, T       (0 / 0 = 0, 1 / 0 = 8.5e37)
//      rcp d, x      ->      the same
//      log d, x      ->      log T, x ;  max d, T, -3.4e38
// Where x cannot be negative (a dot product of a vector with itself, or the square root of one: most of them), max T, x,
// 1.18e-38 does it, half the work of a movc.
// Every other value, a negative or NaN one included, gives what it gave. A saturated result is left alone (NaN already
// becomes 0 there). Vertex shaders are left alone: their positions must stay equal to the depth pass's to the last bit.
// GUARDIANS_ZERO_MUL=0 turns it off.

static int shader_fix_zero_mul(const uint8_t *code, size_t len, std::vector<uint8_t> &out, int *cheap = NULL) {
    const uint8_t *sd;
    uint32_t ssize;
    int ch = dxbc_find(code, len, "SHEX", &sd, &ssize);
    if (ch < 0) ch = dxbc_find(code, len, "SHDR", &sd, &ssize);
    if (ch < 0 || ssize < 8) return 0;
    const uint32_t *t = (const uint32_t *)sd;
    const uint32_t n = t[1] < ssize / 4 ? t[1] : ssize / 4;
    if (((t[0] >> 16) & 0xffff) != 0) return 0;                       // pixel shaders only
    enum { OP_CALL = 4, OP_CALLC = 5, OP_CASE = 6, OP_DEFAULT = 10, OP_DIV = 14, OP_DP2 = 15, OP_DP3 = 16, OP_DP4 = 17, OP_ELSE = 18,
           OP_ENDIF = 21, OP_ENDLOOP = 22, OP_ENDSWITCH = 23, OP_IMUL = 38, OP_LABEL = 44, OP_LOG = 47, OP_LOOP = 48, OP_MAX = 52,
           OP_CUSTOMDATA = 53, OP_MOVC = 55, OP_RSQ = 68, OP_SQRT = 75, OP_SINCOS = 77, OP_UDIV = 78, OP_UMUL = 81, OP_DCL_TEMPS = 104,
           OP_FCALL = 120, OP_RCP = 129, T_TEMP = 0, T_IMM32 = 4, T_IMM64 = 5 };
    const uint32_t SMALLEST = 0x00800000u, LOWEST = 0xff7fffffu;      // 1.17549435e-38, -3.40282347e+38
    std::vector<uint32_t> nt;
    nt.reserve(n + n / 8 + 64);
    nt.push_back(t[0]);
    nt.push_back(0);
    uint32_t temps = 0, tmp = 0;                                      // where nt has the count of temps; the new register
    int done = 0;
    std::vector<uint8_t> pos;                                         // each register's components known not to be negative here
    // what the instruction at..end writes, noted in pos
    auto note = [&](const uint32_t *at, uint32_t m, uint32_t op) {
        if (op == OP_ELSE || op == OP_ENDIF || op == OP_LOOP || op == OP_ENDLOOP || op == OP_ENDSWITCH || op == OP_LABEL || op == OP_FCALL ||
            (op >= OP_CALL && op <= OP_DEFAULT)) {                    // other ways lead here, or something else ran: nothing is known
            std::fill(pos.begin(), pos.end(), 0);
            return;
        }
        uint32_t q = (uint32_t)(at - t) + 1, end = (uint32_t)(at - t) + m, from[8];
        UnOperand o[8];
        int k = 0;
        if (at[0] >> 31) for (bool e = true; e && q < end;) e = (t[q++] >> 31) != 0;
        while (q && q < end && k < 7) { from[k] = q; q = un_operand(t, q, end, o[k]); if (q) k++; }
        if (!q) { std::fill(pos.begin(), pos.end(), 0); return; }
        auto temp = [&](int i) { return i < k && o[i].type == T_TEMP && o[i].reg_known && o[i].reg < pos.size(); };
        bool yes = false;
        if (op == OP_SQRT || op == OP_RSQ) yes = k == 2 && temp(1) && !(t[from[1]] >> 31) && !(o[1].mask & ~pos[o[1].reg]);
        else if ((op == OP_DP2 || op == OP_DP3 || op == OP_DP4) && k == 3) {   // both sources the same, to the last token
            const uint32_t a = from[1], b = from[2];
            yes = b - a == end - b && !memcmp(t + a, t + b, (b - a) * 4);
        }
        if (temp(0)) pos[o[0].reg] &= (uint8_t)~o[0].mask;
        if (temp(1) && (op == OP_SINCOS || op == OP_IMUL || op == OP_UDIV || op >= OP_UMUL)) pos[o[1].reg] &= (uint8_t)~o[1].mask;   // (two results)
        if (!temp(0) || (t[from[0]] & 3) != 2) return;
        if (yes) pos[o[0].reg] |= (uint8_t)o[0].mask;
    };
    auto imm = [&](uint32_t mask, uint32_t v) {                       // one component written: one number, else four
        if (!(mask & (mask - 1))) { nt.push_back(0x00004001u); nt.push_back(v); }
        else { nt.push_back(0x00004002u); for (int k = 0; k < 4; k++) nt.push_back(v); }
    };
    for (uint32_t p = 2; p < n;) {
        const uint32_t op = t[p] & 0x7ff;
        uint32_t m = (t[p] >> 24) & 0x7f;
        if (op == OP_CUSTOMDATA) m = p + 1 < n ? t[p + 1] : 0;
        if (!m || p + m > n) return 0;
        const uint32_t *at = t + p;
        const uint32_t end = p + m;
        p = end;
        if (op == OP_DCL_TEMPS && m == 2) { temps = (uint32_t)nt.size() + 1; tmp = at[1]; pos.assign(tmp, 0); }
        struct After {                                                // (whichever way this instruction's turn ends)
            decltype(note) &f; const uint32_t *at; uint32_t m, op; bool on;
            ~After() { if (on) f(at, m, op); }
        } after = {note, at, m, op, temps && op != OP_DCL_TEMPS && op != OP_CUSTOMDATA};
        const bool want = temps && !((at[0] >> 13) & 1) && (op == OP_RSQ || op == OP_DIV || op == OP_RCP || op == OP_LOG);
        if (!want) { nt.insert(nt.end(), at, at + m); continue; }
        // its operands: the result, then one or two sources
        uint32_t q = (uint32_t)(at - t) + 1, from[4], to[4];
        UnOperand o[4];
        int k = 0;
        bool good = true;
        if (at[0] >> 31) for (bool e = true; e && good;) { good = q < end; if (good) e = (t[q++] >> 31) != 0; }
        const uint32_t first = q;
        while (good && q < end && k < 4) {
            from[k] = q;
            q = un_operand(t, q, end, o[k]);
            if (!q) good = false; else to[k++] = q;
        }
        const int need = op == OP_DIV ? 3 : 2;
        const uint32_t mask = good && k ? o[0].mask : 0;
        if (!good || k != need || q != end || !mask || (t[from[0]] & 3) != 2) { nt.insert(nt.end(), at, at + m); continue; }
        const uint32_t x = from[k - 1], xe = to[k - 1];               // the source that must not be 0
        if (o[k - 1].type == T_IMM32 || o[k - 1].type == T_IMM64 || (t[x] & 3) != 2) { nt.insert(nt.end(), at, at + m); continue; }
        const uint32_t T_D = 0x00100002u | (mask << 4), T_S = 0x00100e46u;   // T, the components the result has; T.xyzw
        if (op == OP_LOG) {
            size_t i = nt.size();
            nt.push_back(0);
            nt.insert(nt.end(), t + (at - t) + 1, t + first);
            nt.push_back(T_D); nt.push_back(tmp);
            nt.insert(nt.end(), t + x, t + xe);
            nt[i] = (at[0] & 0x80ffffffu) | ((uint32_t)(nt.size() - i) << 24);
            i = nt.size();
            nt.push_back(0);
            nt.insert(nt.end(), t + from[0], t + to[0]);
            nt.push_back(T_S); nt.push_back(tmp);
            imm(mask, LOWEST);
            nt[i] = OP_MAX | ((uint32_t)(nt.size() - i) << 24);
        } else {
            const UnOperand &s = o[k - 1];
            const bool one = s.type == T_TEMP && s.reg_known && s.reg < pos.size() && !(t[x] >> 31) && !(s.mask & ~pos[s.reg]);
            size_t i = nt.size();
            nt.push_back(0);
            nt.push_back(T_D); nt.push_back(tmp);
            if (one) {
                nt.insert(nt.end(), t + x, t + xe);
                imm(mask, SMALLEST);
                nt[i] = OP_MAX | ((uint32_t)(nt.size() - i) << 24);
                if (cheap) ++*cheap;
            } else {
                uint32_t b = x + 1;                                   // the test: the register's bits, without - or | |
                if (t[x] >> 31) while (t[b++] >> 31) {}
                nt.push_back(t[x] & 0x7fffffffu);
                nt.insert(nt.end(), t + b, t + xe);
                nt.insert(nt.end(), t + x, t + xe);
                imm(mask, SMALLEST);
                nt[i] = OP_MOVC | ((uint32_t)(nt.size() - i) << 24);
            }
            i = nt.size();
            nt.insert(nt.end(), at, t + x);
            nt.push_back(T_S); nt.push_back(tmp);
            nt[i] = (at[0] & 0x80ffffffu) | ((uint32_t)(nt.size() - i) << 24);
        }
        done++;
    }
    if (!done) return 0;
    nt[temps] = tmp + 1;
    nt[1] = (uint32_t)nt.size();
    return dxbc_with_shex(code, len, nt, out) ? done : 0;
}
