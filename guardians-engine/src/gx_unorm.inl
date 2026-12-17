// gx_unorm.inl - whole-number indices read from 8-bit textures (included by gx.cpp, before make_shader).
//
// Some of the game's pixel shaders keep a small whole number in an 8-bit texture channel and test it against a
// whole-number threshold: index = sample * 255, then "threshold >= index". The HUD's ammo row is one (2026-12-16):
// each round icon carries its index (1-18) in the blue channel, the constants say how many rounds are loaded and how
// many are shown, and the icon whose index equals a threshold sits exactly on it. The console's texture filter returns
// an icon's own value exactly (11/255 * 255 = 11.0 in float); a filtered sample one float step off on a PC GPU gives
// 11.000001, so that icon's pixels fail the test here and there and the pattern moves as the HUD sways: the first
// loaded round "blinks" and a dotted ghost of the next hidden one shows.
//
// The fix: such a multiply's 255.0 becomes 254.99 when the product is the right side of ge / lt (threshold >= index,
// threshold < index), 255.01 when it is the left side: a whole number k then always compares as the console's exact k
// does (k * (1 -+ 4e-5) is within 0.01 of k up to 255), and one float step of filter noise no longer crosses it.
// Only where every instruction that reads the product (until it is overwritten) is such a test: a product also
// truncated, moved, compared for equality or read past flow control is left alone. Pixel shaders only.
// GUARDIANS_UNORM_FIX=0 turns it off.

struct UnOperand { uint32_t type, mask, reg; bool reg_known; };
// one operand at tok[p] (p < end): its kind, the components it names, a temp register's number; returns the next
// token, 0 when it cannot be read
static uint32_t un_operand(const uint32_t *tok, uint32_t p, uint32_t end, UnOperand &o) {
    if (p >= end) return 0;
    uint32_t t = tok[p++];
    uint32_t ncomp = t & 3, type = (t >> 12) & 0xff, dims = (t >> 20) & 3;
    bool ext = (t >> 31) != 0;
    while (ext) { if (p >= end) return 0; ext = (tok[p++] >> 31) != 0; }
    o.type = type; o.reg = 0; o.reg_known = false; o.mask = 0;
    if (ncomp == 2) {
        uint32_t sel = (t >> 2) & 3;
        if (sel == 0) o.mask = (t >> 4) & 15;
        else if (sel == 1) for (int k = 0; k < 4; k++) o.mask |= 1u << ((t >> (4 + 2 * k)) & 3);
        else if (sel == 2) o.mask = 1u << ((t >> 4) & 3);
    } else if (ncomp == 1) o.mask = 1;
    if (type == 4) return p + (ncomp == 1 ? 1 : ncomp == 2 ? 4 : 0) <= end ? p + (ncomp == 1 ? 1 : ncomp == 2 ? 4 : 0) : 0;   // immediate32
    if (type == 5) return p + (ncomp == 1 ? 2 : ncomp == 2 ? 8 : 0) <= end ? p + (ncomp == 1 ? 2 : ncomp == 2 ? 8 : 0) : 0;   // immediate64
    for (uint32_t d = 0; d < dims; d++) {
        uint32_t rep = (t >> (22 + 3 * d)) & 7;
        if (rep == 0) { if (p >= end) return 0; if (d == 0) { o.reg = tok[p]; o.reg_known = true; } p++; }
        else if (rep == 1) p += 2;
        else if (rep == 2 || rep == 3) {
            if (rep == 3) p++;
            UnOperand inner;
            p = un_operand(tok, p, end, inner);
            if (!p) return 0;
        } else return 0;
    }
    return p <= end ? p : 0;
}
static int shader_fix_unorm255(uint8_t *code, size_t len) {
    if (len < 32 || memcmp(code, "DXBC", 4)) return 0;
    uint32_t nch = *(const uint32_t *)(code + 28);
    uint32_t *tok = NULL;
    uint32_t ntok = 0;
    for (uint32_t i = 0; i < nch && 32 + 4 * i + 4 <= len; i++) {
        uint32_t off = *(const uint32_t *)(code + 32 + 4 * i);
        if (off + 8 > len) continue;
        uint32_t sz = *(const uint32_t *)(code + off + 4);
        if ((memcmp(code + off, "SHEX", 4) && memcmp(code + off, "SHDR", 4)) || off + 8 + (uint64_t)sz > len) continue;
        tok = (uint32_t *)(code + off + 8);
        ntok = sz / 4;
        break;
    }
    if (!tok || ntok < 2 || ((tok[0] >> 16) & 0xffff) != 0) return 0;   // program type 0 = pixel shader
    if (tok[1] < ntok) ntok = tok[1];
    enum { OP_GE = 29, OP_LT = 49, OP_MUL = 56, OP_CUSTOMDATA = 53, OP_RET = 62, TYPE_TEMP = 0, TYPE_IMM32 = 4 };
    const uint32_t F255 = 0x437f0000u, F_DOWN = 0x437efd71u, F_UP = 0x437f028fu;   // 255.0, 254.99, 255.01
    struct Ins { uint32_t at, n, op; };
    std::vector<Ins> ins;
    for (uint32_t p = 2; p < ntok;) {
        uint32_t op = tok[p] & 0x7ff, n = (tok[p] >> 24) & 0x7f;
        if (op == OP_CUSTOMDATA) n = p + 1 < ntok ? tok[p + 1] : 0;
        if (!n || p + n > ntok) return 0;
        ins.push_back({p, n, op});
        p += n;
    }
    auto flow = [](uint32_t op) {                     // flow control and discard: the look ends there
        switch (op) { case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 10: case 13: case 18: case 21: case 22: case 23:
                      case 31: case 44: case 48: case 63: case 76: return true; default: return false; }
    };
    // an instruction's operands (after the opcode and its extended tokens); false when they cannot be read
    auto operands = [&](const Ins &x, std::vector<std::pair<UnOperand, uint32_t>> &out) {
        out.clear();
        uint32_t p = x.at + 1, end = x.at + x.n;
        if (tok[x.at] >> 31) { bool e = true; while (e) { if (p >= end) return false; e = (tok[p++] >> 31) != 0; } }
        while (p < end) {
            UnOperand o;
            uint32_t at = p;
            p = un_operand(tok, p, end, o);
            if (!p) return false;
            out.push_back({o, at});
        }
        return true;
    };
    int changed = 0;
    std::vector<std::pair<UnOperand, uint32_t>> ops, ops2;
    for (size_t i = 0; i < ins.size(); i++) {
        if (ins[i].op != OP_MUL || !operands(ins[i], ops) || ops.size() != 3) continue;
        if (ops[0].first.type != TYPE_TEMP || !ops[0].first.reg_known || !ops[0].first.mask) continue;
        int imm = ops[1].first.type == TYPE_IMM32 ? 1 : ops[2].first.type == TYPE_IMM32 ? 2 : 0;
        if (!imm) continue;
        uint32_t ip = ops[imm].second + 1, nimm = (tok[ops[imm].second] & 3) == 2 ? 4 : 1;
        if (tok[ops[imm].second] >> 31) continue;                    // (an immediate with modifiers: not this)
        bool has255 = false;
        for (uint32_t m = 0; m < nimm; m++) has255 |= tok[ip + m] == F255;
        if (!has255) continue;
        uint32_t reg = ops[0].first.reg, live = ops[0].first.mask;
        int dir = 0;                                                  // 1: right side of ge / lt (scale down), 2: left side (up)
        bool ok = true, ended = false;
        for (size_t j = i + 1; j < ins.size() && ok && !ended; j++) {
            if (ins[j].op == OP_RET) { ended = true; break; }
            if (flow(ins[j].op) || !operands(ins[j], ops2)) { ok = false; break; }
            for (size_t k = 1; k < ops2.size() && ok; k++) {
                const UnOperand &o = ops2[k].first;
                if (o.type != TYPE_TEMP || !o.reg_known || o.reg != reg || !(o.mask & live)) continue;
                int want = (ins[j].op == OP_GE || ins[j].op == OP_LT) ? (k == 2 ? 1 : k == 1 ? 2 : 0) : 0;
                if (!want || (dir && dir != want)) ok = false;
                else dir = want;
            }
            if (!ok) break;
            if (!ops2.empty() && ops2[0].first.type == TYPE_TEMP && ops2[0].first.reg_known && ops2[0].first.reg == reg) {
                live &= ~ops2[0].first.mask;
                if (!live) ended = true;
            }
        }
        if (!ok || !dir) continue;
        for (uint32_t m = 0; m < nimm; m++)
            if (tok[ip + m] == F255) { tok[ip + m] = dir == 1 ? F_DOWN : F_UP; changed++; }
    }
    return changed;
}
