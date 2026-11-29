// ---------------------------------------------------------------------------------------------------------------
// VS -> PS linkage (included by gx_render.inl before the pipelines).
// The console links a pixel shader's inputs to the last vertex stage's outputs by semantic when it draws; an input no
// output provides reads 0 (the hardware's default parameter value). D3D12 refuses the whole pipeline instead (debug
// layer: "Vertex Shader - Pixel Shader linkage error: ... requires Semantic / Index(TEXCOORD, 0) as input, but it is
// not provided by the output stage"), so every draw with it was skipped: 37 pipelines by two minutes into mission 1,
// the first at the title (a depth-only pass whose pixel shader reads TEXCOORD0/1). Such a pixel shader gets a copy here
// whose missing inputs read 0: they leave its input signature, and the register is read through a temp that holds 0
// (and the components another element of that register still brings in).
// The same holds for the input layout: a vertex shader input no layout element provides reads 0 on the console, while
// D3D12 refuses the pipeline ("CreateInputLayout: The provided input signature expects to read an element with
// SemanticName/Index: 'TANGENT'/0, but the declaration doesn't provide a matching name"; 2 pipelines in mission 1's
// start). Such inputs get an element in input slot LINK_NULL_SLOT, which no draw binds a buffer to: reads give 0.
static const UINT LINK_NULL_SLOT = 31;
static void dxbc_checksum(const uint8_t *data, size_t size, uint32_t out[4]);
struct SigElem { const char *name; uint32_t index, sysval, reg, stream, comptype; uint8_t mask; };
// the chunk with this fourcc: its data (after the 8-byte header) and size; -1 if there is none
static int dxbc_find(const uint8_t *c, size_t len, const char *fourcc, const uint8_t **data, uint32_t *size) {
    if (len < 32 || memcmp(c, "DXBC", 4)) return -1;
    uint32_t n = *(const uint32_t *)(c + 28);
    for (uint32_t i = 0; i < n && 32 + 4 * i + 4 <= len; i++) {
        uint32_t off = *(const uint32_t *)(c + 32 + 4 * i);
        if (off + 8 > len) continue;
        uint32_t sz = *(const uint32_t *)(c + off + 4);
        if (memcmp(c + off, fourcc, 4) || off + 8 + (uint64_t)sz > len) continue;
        *data = c + off + 8;
        *size = sz;
        return (int)i;
    }
    return -1;
}
// a signature chunk's elements; kind: 0 = ISGN/OSGN (24 bytes), 1 = OSG5 (stream first, 28), 2 = ISG1/OSG1 (32)
static bool sig_parse(const uint8_t *d, uint32_t size, int kind, std::vector<SigElem> &out) {
    if (size < 8) return false;
    uint32_t n = *(const uint32_t *)d, es = kind == 0 ? 24 : kind == 1 ? 28 : 32;
    if (8 + (uint64_t)n * es > size) return false;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t *e = (const uint32_t *)(d + 8 + i * es);
        uint32_t k = kind ? 1 : 0, nameoff = e[k];
        if (nameoff >= size) return false;
        SigElem s;
        s.stream = kind ? e[0] : 0;
        s.name = (const char *)d + nameoff;
        s.index = e[k + 1];
        s.sysval = e[k + 2];
        s.comptype = e[k + 3];
        s.reg = e[k + 4];
        s.mask = (uint8_t)(e[k + 5] & 0xff);
        out.push_back(s);
    }
    return true;
}
// the output signature of a vertex stage / the input signature of a pixel shader
static bool sig_of(const GxShader *s, bool input, std::vector<SigElem> &out, int *kind = NULL, int *chunk = NULL) {
    const uint8_t *d;
    uint32_t size;
    static const char *in_cc[2] = {"ISGN", "ISG1"}, *out_cc[3] = {"OSGN", "OSG5", "OSG1"};
    static const int in_k[2] = {0, 2}, out_k[3] = {0, 1, 2};
    for (int i = 0; i < (input ? 2 : 3); i++) {
        int ch = dxbc_find(s->code, s->len, input ? in_cc[i] : out_cc[i], &d, &size);
        if (ch < 0) continue;
        int k = input ? in_k[i] : out_k[i];
        if (kind) *kind = k;
        if (chunk) *chunk = ch;
        return sig_parse(d, size, k, out);
    }
    return false;
}
// pixel shader inputs the rasterizer makes itself (no vertex stage output needed): SV_PrimitiveID, SV_IsFrontFace,
// SV_SampleIndex
static bool sig_generated(uint32_t sysval) { return sysval == 7 || sysval == 9 || sysval == 10; }
// walks the operands of one instruction from token q to end; f(token index) is called for every operand token (also
// the ones inside relative indices); false when an operand cannot be read
static bool sm_operands(const uint32_t *t, uint32_t q, uint32_t end, const std::function<void(uint32_t)> &f) {
    std::function<bool(uint32_t &)> operand = [&](uint32_t &p) -> bool {
        if (p >= end) return false;
        uint32_t at = p, tok = t[p++];
        uint32_t nc = tok & 3, type = (tok >> 12) & 0xff, dim = (tok >> 20) & 3;
        if (tok >> 31) { while (p < end && (t[p] >> 31)) p++; p++; }
        f(at);
        if (type == 4 || type == 5) { p += nc == 2 ? (type == 5 ? 8 : 4) : (type == 5 ? 2 : 1); return p <= end; }
        for (uint32_t i = 0; i < dim; i++) {
            uint32_t rep = (tok >> (22 + 3 * i)) & 7;
            if (rep == 0) p += 1;
            else if (rep == 1) p += 2;
            else if (rep == 2) { if (!operand(p)) return false; }
            else if (rep == 3) { p += 1; if (!operand(p)) return false; }
            else if (rep == 4) { p += 2; if (!operand(p)) return false; }
            else return false;
        }
        return p <= end;
    };
    while (q < end) if (!operand(q)) return false;
    return true;
}
static bool sm_is_dcl(uint32_t op) { return op == 0x35 || (op >= 0x58 && op <= 0x6a) || (op >= 0x8f && op <= 0xa2) || op == 0xce; }
// the copy of ps that reads 0 for what pre does not output; false (out untouched) when nothing is missing or the shader
// cannot be rewritten. *what: the missing semantics, for the log.
static bool ps_link_fix(const GxShader *pre, const GxShader *ps, std::vector<uint8_t> &out, std::string *what) {
    std::vector<SigElem> vo, pi;
    int pk = 0, pch = -1;
    if (!sig_of(pre, false, vo) || !sig_of(ps, true, pi, &pk, &pch)) return false;
    uint8_t miss[32] = {}, keep[32] = {};
    std::vector<bool> drop(pi.size(), false);
    std::vector<uint8_t> part(pi.size(), 0);       // elements the vertex stage writes only some components of: those
    bool any = false;
    for (size_t i = 0; i < pi.size(); i++) {
        const SigElem &e = pi[i];
        if (e.reg >= 32) return false;
        bool found = sig_generated(e.sysval);
        uint8_t have = found ? e.mask : 0;
        for (const SigElem &o : vo)
            if (!found && o.stream == 0 && o.index == e.index && !_stricmp(o.name, e.name)) {
                found = true;
                if (o.reg != e.reg) return false;      // another register: not this fix
                have = e.mask & o.mask;
            }
        if (found && have == e.mask) { keep[e.reg] |= e.mask; continue; }
        if (found && have) { part[i] = have; keep[e.reg] |= have; miss[e.reg] |= e.mask & ~have; }
        else { drop[i] = true; miss[e.reg] |= e.mask; }
        any = true;
        char b[96];
        if (found) snprintf(b, sizeof b, "%s%s%u (v%u) beyond .%s%s%s%s", what->empty() ? "" : ", ", e.name, e.index, e.reg,
                            have & 1 ? "x" : "", have & 2 ? "y" : "", have & 4 ? "z" : "", have & 8 ? "w" : "");
        else snprintf(b, sizeof b, "%s%s%u (v%u)", what->empty() ? "" : ", ", e.name, e.index, e.reg);
        *what += b;
    }
    if (!any) return false;
    // the shader's tokens
    const uint8_t *sd;
    uint32_t ssize;
    int sch = dxbc_find(ps->code, ps->len, "SHEX", &sd, &ssize);
    if (sch < 0) sch = dxbc_find(ps->code, ps->len, "SHDR", &sd, &ssize);
    if (sch < 0 || ssize < 8) return false;
    const uint32_t *t = (const uint32_t *)sd;
    uint32_t ntok = ssize / 4, total = t[1] < ntok ? t[1] : ntok;
    if (((t[0] >> 16) & 0xffff) != 0) return false;                  // pixel shaders only
    uint32_t temps = 0;
    bool has_temps = false;
    for (uint32_t p = 2; p < total;) {
        uint32_t op = t[p] & 0x7ff, ln = op == 0x35 ? t[p + 1] : (t[p] >> 24) & 0x7f;
        if (!ln || p + ln > total) return false;
        if (op == 0x68 && ln >= 2) { temps = t[p + 1]; has_temps = true; }
        p += ln;
    }
    uint32_t treg[32];
    uint32_t ntemps = temps;
    for (int r = 0; r < 32; r++) treg[r] = miss[r] ? ntemps++ : 0xffffffffu;
    std::vector<uint32_t> nt(t, t + 2);
    bool inited = false, bad = false;
    auto init = [&]() {
        if (!has_temps) { nt.push_back(0x68u | (2u << 24)); nt.push_back(ntemps); }
        for (int r = 0; r < 32; r++) {
            if (treg[r] == 0xffffffffu) continue;
            uint32_t z[8] = {0x36u | (8u << 24), 0x001000f2u, treg[r], 0x00004002u, 0, 0, 0, 0};   // mov rT.xyzw, l(0, 0, 0, 0)
            nt.insert(nt.end(), z, z + 8);
            if (keep[r]) {                                              // mov rT.<kept>, vR.xyzw
                uint32_t m[5] = {0x36u | (5u << 24), 0x00100002u | ((uint32_t)keep[r] << 4), treg[r], 0x00101e46u, (uint32_t)r};
                nt.insert(nt.end(), m, m + 5);
            }
        }
        inited = true;
    };
    for (uint32_t p = 2; p < total;) {
        uint32_t op = t[p] & 0x7ff, ln = op == 0x35 ? t[p + 1] : (t[p] >> 24) & 0x7f;
        size_t at = nt.size();
        if (!sm_is_dcl(op) && !inited) { init(); at = nt.size(); }
        nt.insert(nt.end(), t + p, t + p + ln);
        if (op >= 0x62 && op <= 0x64 && ln >= 3) {                     // dcl_input_ps(_sgv/_siv) vR.mask
            uint32_t tok = t[p + 1], type = (tok >> 12) & 0xff, r = t[p + 2], m = (tok >> 4) & 0xf;
            if (type == 1 && r < 32 && miss[r]) {
                if (!(m & keep[r])) nt.resize(at);                     // only missing components: gone
                else nt[at + 1] = (tok & ~0xf0u) | ((m & keep[r]) << 4);   // the components still brought in
            }
        } else if (op == 0x68 && ln >= 2) {
            nt[at + 1] = ntemps;
        } else if (op == 0x5b) {                                        // dcl_index_range over an input
            if (ln >= 4 && ((t[p + 1] >> 12) & 0xff) == 1)
                for (uint32_t r = t[p + 2]; r < t[p + 2] + t[p + 3] && r < 32; r++) if (miss[r]) bad = true;
        } else if (!sm_is_dcl(op)) {
            uint32_t q = (uint32_t)at + 1;
            if (nt[at] >> 31) { while (q < nt.size() && (nt[q] >> 31)) q++; q++; }
            bool eval = op >= 0xcb && op <= 0xcd;
            if (!sm_operands(nt.data(), q, (uint32_t)nt.size(), [&](uint32_t k) {
                    uint32_t tok = nt[k], type = (tok >> 12) & 0xff, dim = (tok >> 20) & 3, rep = (tok >> 22) & 7;
                    if (type != 1) return;
                    uint32_t ix = k + 1;
                    if (tok >> 31) { while (ix < nt.size() && (nt[ix] >> 31)) ix++; ix++; }
                    if (dim != 1 || rep != 0) { bad = true; return; }    // an indexed input
                    uint32_t r = nt[ix];
                    if (r >= 32 || treg[r] == 0xffffffffu) return;
                    if (eval) { bad = true; return; }                     // eval_* needs the input itself
                    nt[k] = tok & ~(0xffu << 12);                       // type 0: a temp
                    nt[ix] = treg[r];
                }))
                bad = true;
        }
        if (bad) return false;
        p += ln;
    }
    if (!inited) return false;
    nt[1] = (uint32_t)nt.size();
    // the input signature without the dropped elements (names written again after the smaller element table)
    const uint8_t *id;
    uint32_t isize;
    static const char *icc[3] = {"ISGN", "", "ISG1"};
    if (dxbc_find(ps->code, ps->len, icc[pk], &id, &isize) != pch) return false;
    uint32_t es = pk == 0 ? 24 : 32, nkeep = 0;
    for (size_t i = 0; i < pi.size(); i++) nkeep += !drop[i];
    std::vector<uint8_t> sig(8 + nkeep * es, 0);
    *(uint32_t *)sig.data() = nkeep;
    *(uint32_t *)(sig.data() + 4) = *(const uint32_t *)(id + 4);
    uint32_t w = 0;
    for (size_t i = 0; i < pi.size(); i++) {
        if (drop[i]) continue;
        uint8_t *e = sig.data() + 8 + w * es;
        memcpy(e, id + 8 + i * es, es);
        uint32_t k = pk ? 1 : 0;
        if (part[i]) { e[(k + 5) * 4] = part[i]; e[(k + 5) * 4 + 1] &= part[i]; }   // mask, read mask
        ((uint32_t *)e)[k] = (uint32_t)sig.size();
        size_t nl = strlen(pi[i].name) + 1;
        sig.insert(sig.end(), (const uint8_t *)pi[i].name, (const uint8_t *)pi[i].name + nl);
        while (sig.size() & 3) sig.push_back(0xab);
        w++;
    }
    // the container again with the two chunks replaced
    const uint8_t *c = ps->code;
    uint32_t nch = *(const uint32_t *)(c + 28);
    out.assign(c, c + 32 + 4 * nch);
    for (uint32_t i = 0; i < nch; i++) {
        uint32_t off = *(const uint32_t *)(c + 32 + 4 * i), csize = *(const uint32_t *)(c + off + 4);
        *(uint32_t *)(out.data() + 32 + 4 * i) = (uint32_t)out.size();
        const uint8_t *body = c + off + 8;
        uint32_t bsize = csize;
        if ((int)i == sch) { body = (const uint8_t *)nt.data(); bsize = (uint32_t)nt.size() * 4; }
        else if ((int)i == pch) { body = sig.data(); bsize = (uint32_t)sig.size(); }
        out.insert(out.end(), c + off, c + off + 4);
        out.insert(out.end(), (const uint8_t *)&bsize, (const uint8_t *)&bsize + 4);
        out.insert(out.end(), body, body + bsize);
    }
    *(uint32_t *)(out.data() + 24) = (uint32_t)out.size();
    dxbc_checksum(out.data(), out.size(), (uint32_t *)(out.data() + 4));
    return true;
}
