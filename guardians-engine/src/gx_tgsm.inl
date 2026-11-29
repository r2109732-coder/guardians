// ---------------------------------------------------------------------------------------------------------------
// Groupshared ordering for compute shaders (included by gx.cpp before make_shader).
// The Xbox One runs such a group as ONE wave in lockstep: every groupshared write is seen by the next instruction of
// every other thread, with no GroupMemoryBarrierWithGroupSync. On 32-wide warps the two halves of the group run apart,
// so a hand-off with no sync between its write and its read (or a read and the write that overwrites it) is a race.
// Bigger groups run as several such waves: hand-offs between waves have their syncs, the ones inside a wave may not
// (the video's 512-thread pass reads its neighbours' slots at the top of a loop and rewrites its own at the bottom with
// no sync between: the other warp overwrote slots before they were read).
// The start-up and cinematic videos (Bink, decoded by five compute shaders of 64 threads) left wrong blocks this way:
// green / yellow squares that later frames carried on (the first pass, shader_fix_tgsm, only saw hand-offs at the top
// level in program order; these are in loops: written at the end of one iteration, read at the start of the next).
// Here: a structured walk of the shader (if / else, loop with its back edge, switch, break, continue, return) that
// tracks
//   - which temp components hold the same value in every thread of the group (uniform): thread ids are not, groupshared
//     and SRV loads at uniform addresses are, UAV loads and atomics are not; values written inside thread-varying flow
//     are not. An if / loop / switch is uniform when its condition is and all its exits are (fxc refuses a sync in
//     varying flow, so a construct that already holds a sync is uniform too);
//   - the groupshared accesses (per g register: plain writes, reads, atomics) since the last sync;
// and puts a sync in front of every access that conflicts with a pending one (write -> read, read -> write,
// write -> write, atomic <-> plain) where the flow is uniform. An access inside thread-varying flow that conflicts with
// what came before the construct gets the sync in front of the construct; conflicts entirely inside such a construct
// cannot be ordered with a sync and are counted.
struct TgIns { uint32_t pos, len, op; int end, els; };
struct TgState {
    std::vector<uint8_t> nu;                     // per temp: components that may differ between threads
    uint32_t gw = 0, gr = 0, ga = 0;             // per g register: writes / reads / atomics since the last sync
    bool exited = false;                         // some threads returned in varying flow
    bool dead = false;                           // unreachable (after break / continue / ret)
};
static void tg_merge(TgState &a, const TgState &b) {
    bool ex = a.exited || b.exited;
    if (b.dead) { a.exited = ex; return; }
    if (a.dead) { a = b; a.exited = ex; return; }
    for (size_t i = 0; i < a.nu.size() && i < b.nu.size(); i++) a.nu[i] |= b.nu[i];
    a.gw |= b.gw; a.gr |= b.gr; a.ga |= b.ga; a.exited = ex;
}
static bool tg_same(const TgState &a, const TgState &b) {
    return a.dead == b.dead && a.exited == b.exited && a.gw == b.gw && a.gr == b.gr && a.ga == b.ga && a.nu == b.nu;
}
struct TgOpnd { uint32_t type = 0, reg = 0, comps = 0; bool rel_ok = true; };
static bool tg_uniform(const TgOpnd &o, const std::vector<uint8_t> *nu) {
    if (!o.rel_ok) return false;
    switch (o.type) {
    case 0: return nu && o.reg < nu->size() && !((*nu)[o.reg] & o.comps);
    case 4: case 5: case 6: case 7: case 8: case 9: case 13: case 0x1e: case 0x1f: case 0x21: return true;   // immediates,
        // samplers, resources, constant buffers, null, UAV / groupshared handles, vThreadGroupID
    default: return false;                       // thread ids, indexable temps, anything else
    }
}
// one operand from t[q] (q moves past it); its relative indices are checked against nu
static bool tg_operand(const uint32_t *t, uint32_t &q, uint32_t end, const std::vector<uint8_t> *nu, TgOpnd &o) {
    if (q >= end) return false;
    uint32_t tok = t[q++];
    uint32_t nc = tok & 3, sel = (tok >> 2) & 3, dim = (tok >> 20) & 3;
    o = TgOpnd();
    o.type = (tok >> 12) & 0xff;
    if (tok >> 31) { while (q < end && (t[q] >> 31)) q++; q++; }
    if (nc == 1) o.comps = 1;
    else if (nc == 2) {
        if (sel == 0) o.comps = (tok >> 4) & 0xf;
        else if (sel == 1) for (int k = 0; k < 4; k++) o.comps |= 1u << ((tok >> (4 + 2 * k)) & 3);
        else o.comps = 1u << ((tok >> 4) & 3);
    }
    if (o.type == 4 || o.type == 5) { q += nc == 2 ? (o.type == 5 ? 8 : 4) : (o.type == 5 ? 2 : 1); return q <= end; }
    for (uint32_t d = 0; d < dim; d++) {
        uint32_t rep = (tok >> (22 + 3 * d)) & 7;
        if (rep == 0 || rep == 3) { if (d == 0) o.reg = t[q]; q += 1; }
        else if (rep == 1 || rep == 4) q += 2;
        else if (rep != 2) return false;
        if (rep >= 2) {
            TgOpnd s;
            if (!tg_operand(t, q, end, nu, s)) return false;
            if (!tg_uniform(s, nu)) o.rel_ok = false;
        }
    }
    return q <= end;
}
static int tg_ndst(uint32_t op) {
    switch (op) {
    case 38: case 77: case 78: case 81: case 132: case 133: case 142: return 2;   // imul sincos udiv umul uaddc usubb swapc
    case 164: case 166: case 168: return 0;      // stores: operand 0 is the memory
    default:
        if (op >= 169 && op <= 177) return 0;    // atomic_*: operand 0 is the memory
        return 1;                                // imm_atomic_*: operand 0 is the result (operand 1 the memory)
    }
}
static bool tg_flow_op(uint32_t op) {
    switch (op) {
    case 2: case 3: case 6: case 7: case 8: case 10: case 18: case 21: case 22: case 23: case 31: case 48: case 62: case 63: case 76: case 190:
    case 44: case 4: case 5: case 13: return true;
    default: return false;
    }
}
struct TgShader {
    const uint32_t *t;
    std::vector<TgIns> ins;
    std::vector<uint32_t> acc_r, acc_w, acc_a;   // per instruction: g registers it reads / writes / updates atomically
    std::vector<uint32_t> sum_r, sum_w, sum_a;   // per construct opening: the same over the whole construct
    std::vector<uint8_t> has_sync;               // per construct opening: holds a sync (fxc: uniform)
    std::vector<uint8_t> loop_bad, sync_before;
    uint32_t ntemps = 0;
    int unresolved = 0, changed = 0;
    struct Frame { bool loop; int at; std::vector<TgState> brk, cont; };
    std::vector<Frame> frames;
    // the operands of instruction i
    bool operands(int i, std::vector<TgOpnd> &out, const std::vector<uint8_t> *nu) const {
        const TgIns &I = ins[i];
        uint32_t q = I.pos + 1, end = I.pos + I.len;
        if (t[I.pos] >> 31) { while (q < end && (t[q] >> 31)) q++; q++; }
        out.clear();
        while (q < end) { TgOpnd o; if (!tg_operand(t, q, end, nu, o)) return false; out.push_back(o); }
        return true;
    }
    bool cond_uniform(int i, const TgState &s) const {
        std::vector<TgOpnd> o;
        if (!operands(i, o, &s.nu) || o.empty()) return false;
        return tg_uniform(o[0], &s.nu);
    }
    static uint32_t conflict(const TgState &s, uint32_t r, uint32_t w, uint32_t a) {
        return (r & (s.gw | s.ga)) | (w & (s.gw | s.gr | s.ga)) | (a & (s.gw | s.gr));
    }
    void clear_g(TgState &s) { s.gw = s.gr = s.ga = 0; }
    // the innermost loop / switch frame a break targets, the innermost loop for continue
    Frame *target(bool loop_only) {
        for (size_t k = frames.size(); k-- > 0;) if (frames[k].loop || !loop_only) return &frames[k];
        return NULL;
    }
    void mark_loops_bad() {
        for (Frame &f : frames) if (f.loop && !loop_bad[f.at]) { loop_bad[f.at] = 1; changed++; }
    }
    // a thread-varying construct entered from uniform flow: a sync in front of it when what it touches conflicts
    void enter_varying(int i, TgState &s, bool flow_u) {
        if (!flow_u || s.dead) return;
        if (conflict(s, sum_r[i], sum_w[i], sum_a[i])) { sync_before[i] = 1; clear_g(s); }
    }
    void run(int i0, int i1, TgState &s, bool flow_u) {
        for (int i = i0; i < i1;) {
            const TgIns &I = ins[i];
            bool fu = flow_u && !s.exited && !s.dead;
            switch (I.op) {
            case 31: {                                                        // if
                bool u = fu && (cond_uniform(i, s) || has_sync[i]);
                if (!u) enter_varying(i, s, fu);
                TgState a = s, b = s;
                run(i + 1, I.els >= 0 ? I.els : I.end, a, u);
                if (I.els >= 0) run(I.els + 1, I.end, b, u);
                s = a;
                tg_merge(s, b);
                i = I.end + 1;
                continue;
            }
            case 48: {                                                        // loop
                bool u = fu && (!loop_bad[i] || has_sync[i]);
                if (!u) enter_varying(i, s, fu);
                frames.push_back(Frame{true, i, {}, {}});
                TgState head = s, body;
                for (int it = 0; it < 12; it++) {
                    frames.back().brk.clear();
                    frames.back().cont.clear();
                    body = head;
                    run(i + 1, I.end, body, u);
                    TgState nh = head;
                    tg_merge(nh, body);
                    for (const TgState &c : frames.back().cont) tg_merge(nh, c);
                    if (tg_same(nh, head)) break;
                    head = nh;
                }
                TgState out;
                out.dead = true;
                out.nu.assign(ntemps, 0);
                for (const TgState &b : frames.back().brk) tg_merge(out, b);
                if (frames.back().brk.empty()) out = body;
                frames.pop_back();
                s = out;
                i = I.end + 1;
                continue;
            }
            case 76: {                                                        // switch
                bool u = fu && (cond_uniform(i, s) || has_sync[i]);
                if (!u) enter_varying(i, s, fu);
                frames.push_back(Frame{false, i, {}, {}});
                TgState entry = s, cur = s;
                cur.dead = true;
                for (int k = i + 1; k < I.end; k++) {                         // case / default labels: entered from the top
                    const TgIns &K = ins[k];
                    if (K.op == 6 || K.op == 10) { tg_merge(cur, entry); continue; }
                    int stop = k + 1;
                    if (K.op == 31 || K.op == 48 || K.op == 76) stop = K.end + 1;
                    run(k, stop, cur, u);
                    k = stop - 1;
                }
                TgState out = cur;
                for (const TgState &b : frames.back().brk) tg_merge(out, b);
                frames.pop_back();
                s = out;
                i = I.end + 1;
                continue;
            }
            case 2: case 3: case 7: case 8: {                                 // break(c), continue(c)
                bool cont = I.op == 7 || I.op == 8, cond = I.op == 3 || I.op == 8;
                Frame *f = target(cont);
                if (f && !s.dead) {
                    bool u = fu && (!cond || cond_uniform(i, s));
                    if (!u && f->loop && !has_sync[f->at] && !loop_bad[f->at]) { loop_bad[f->at] = 1; changed++; }
                    (cont ? f->cont : f->brk).push_back(s);
                }
                if (!cond) s.dead = true;
                break;
            }
            case 62: case 63: {                                               // ret, retc
                bool cond = I.op == 63;
                bool u = fu && (!cond || cond_uniform(i, s));
                if (!u) { s.exited = true; mark_loops_bad(); }
                if (!cond) s.dead = true;
                break;
            }
            case 190:                                                         // sync: fxc only allows it in uniform flow
                if (((t[I.pos] >> 11) & 3) == 3) clear_g(s);                // (threads and groupshared memory)
                break;
            default: {
                if (s.dead || sm_is_dcl(I.op)) break;
                uint32_t c = conflict(s, acc_r[i], acc_w[i], acc_a[i]);
                if (c) {
                    if (fu) { sync_before[i] = 1; clear_g(s); }
                    else unresolved++;
                }
                s.gr |= acc_r[i]; s.gw |= acc_w[i]; s.ga |= acc_a[i];
                if (tg_flow_op(I.op)) break;
                std::vector<TgOpnd> o;
                if (!operands(i, o, &s.nu)) break;
                int nd = tg_ndst(I.op);
                bool uni = fu;
                for (size_t k = (size_t)nd; k < o.size() && uni; k++) if (!tg_uniform(o[k], &s.nu)) uni = false;
                if (I.op >= 178 && I.op <= 189) uni = false;                  // atomics with a result
                if (I.op == 163) uni = false;                                 // typed UAV load
                if ((I.op == 165 || I.op == 167) && !o.empty() && o.back().type == 0x1e) uni = false;   // raw / structured UAV load
                for (int k = 0; k < nd && k < (int)o.size(); k++)
                    if (o[k].type == 0 && o[k].reg < s.nu.size()) {
                        if (uni) s.nu[o[k].reg] &= (uint8_t)~o[k].comps;      // a uniform value written in uniform flow
                        else s.nu[o[k].reg] |= (uint8_t)o[k].comps;
                    }
            }
            }
            i++;
        }
    }
};
// the shader with syncs added (out: the new SHEX/SHDR tokens), false when nothing was added or it cannot be read
static bool tgsm_order(const uint32_t *t, uint32_t total, std::vector<uint32_t> &nt, int *added, int *unresolved, uint32_t *threads) {
    TgShader S;
    S.t = t;
    std::vector<int> stack;
    *threads = 0;
    bool any_g = false;
    for (uint32_t p = 2; p < total;) {
        uint32_t op = t[p] & 0x7ff, ln = op == 0x35 ? t[p + 1] : (t[p] >> 24) & 0x7f;
        if (!ln || p + ln > total) return false;
        int i = (int)S.ins.size();
        S.ins.push_back(TgIns{p, ln, op, -1, -1});
        if (op == 155 && ln >= 4) *threads = t[p + 1] * t[p + 2] * t[p + 3];
        if (op == 104 && ln >= 2) S.ntemps = t[p + 1];
        if (op == 0x9f || op == 0xa0) any_g = true;                    // dcl_tgsm_raw / structured
        if (op == 31 || op == 48 || op == 76) stack.push_back(i);
        else if (op == 18) { if (stack.empty()) return false; S.ins[stack.back()].els = i; }
        else if (op == 21 || op == 22 || op == 23) {
            if (stack.empty()) return false;
            int o = stack.back();
            stack.pop_back();
            uint32_t want = op == 21 ? 31 : op == 22 ? 48 : 76;
            if (S.ins[o].op != want) return false;
            S.ins[o].end = i;
        } else if (op == 4 || op == 5 || op == 44) return false;      // subroutines: not handled
        p += ln;
    }
    if (!stack.empty() || !any_g || !*threads || *threads > 1024) return false;
    size_t n = S.ins.size();
    S.acc_r.assign(n, 0); S.acc_w.assign(n, 0); S.acc_a.assign(n, 0);
    std::vector<TgOpnd> o;
    for (size_t i = 0; i < n; i++) {
        uint32_t op = S.ins[i].op;
        if (!((op >= 165 && op <= 189))) continue;
        if (!S.operands((int)i, o, NULL)) return false;
        const TgOpnd *m = NULL;
        if (op == 165 || op == 167) m = o.empty() ? NULL : &o.back();
        else if (op == 166 || op == 168 || (op >= 169 && op <= 177)) m = o.empty() ? NULL : &o[0];
        else if (op >= 178 && op <= 189) m = o.size() > 1 ? &o[1] : NULL;
        if (!m || m->type != 0x1f) continue;
        if (m->reg >= 32) return false;
        uint32_t bit = 1u << m->reg;
        if (op == 165 || op == 167) S.acc_r[i] = bit;
        else if (op == 166 || op == 168) S.acc_w[i] = bit;
        else S.acc_a[i] = bit;
    }
    S.sum_r.assign(n, 0); S.sum_w.assign(n, 0); S.sum_a.assign(n, 0); S.has_sync.assign(n, 0);
    for (size_t i = 0; i < n; i++) {
        if (S.ins[i].end < 0) continue;
        for (int k = (int)i; k <= S.ins[i].end; k++) {
            S.sum_r[i] |= S.acc_r[k]; S.sum_w[i] |= S.acc_w[k]; S.sum_a[i] |= S.acc_a[k];
            if (S.ins[k].op == 190) S.has_sync[i] = 1;
        }
    }
    S.loop_bad.assign(n, 0);
    for (int round = 0; round < 8; round++) {
        S.sync_before.assign(n, 0);
        S.unresolved = 0;
        S.changed = 0;
        TgState st;
        st.nu.assign(S.ntemps, 0);
        S.run(0, (int)n, st, true);
        if (!S.changed) break;
    }
    *added = 0;
    for (size_t i = 0; i < n; i++) *added += S.sync_before[i];
    *unresolved = S.unresolved;
    if (!*added) return false;
    nt.assign(t, t + 2);
    for (size_t i = 0; i < n; i++) {
        if (S.sync_before[i]) nt.push_back(190u | (3u << 11) | (1u << 24));
        nt.insert(nt.end(), t + S.ins[i].pos, t + S.ins[i].pos + S.ins[i].len);
    }
    nt[1] = (uint32_t)nt.size();
    return true;
}
// the container with its shader chunk replaced by tokens nt (size and checksum: set by the caller)
static bool dxbc_with_shex(const uint8_t *code, size_t len, const std::vector<uint32_t> &nt, std::vector<uint8_t> &out) {
    if (len < 32 || memcmp(code, "DXBC", 4)) return false;
    uint32_t nchunks = *(const uint32_t *)(code + 28);
    out.assign(code, code + 32 + 4 * nchunks);
    for (uint32_t i = 0; i < nchunks; i++) {
        uint32_t off = *(const uint32_t *)(code + 32 + 4 * i);
        uint32_t csize = *(const uint32_t *)(code + off + 4);
        *(uint32_t *)(out.data() + 32 + 4 * i) = (uint32_t)out.size();
        if (!memcmp(code + off, "SHEX", 4) || !memcmp(code + off, "SHDR", 4)) {
            uint32_t ns = (uint32_t)nt.size() * 4;
            out.insert(out.end(), code + off, code + off + 4);
            out.insert(out.end(), (const uint8_t *)&ns, (const uint8_t *)&ns + 4);
            out.insert(out.end(), (const uint8_t *)nt.data(), (const uint8_t *)nt.data() + ns);
        } else out.insert(out.end(), code + off, code + off + 8 + csize);
    }
    *(uint32_t *)(out.data() + 24) = (uint32_t)out.size();
    return true;
}
// make_shader's entry: compute shaders with groupshared memory
static bool shader_fix_tgsm2(const uint8_t *code, size_t len, std::vector<uint8_t> &out, int *added, int *unresolved, uint32_t *threads) {
    const uint8_t *sd;
    uint32_t ssize;
    *added = *unresolved = 0;
    *threads = 0;
    int ch = dxbc_find(code, len, "SHEX", &sd, &ssize);
    if (ch < 0) ch = dxbc_find(code, len, "SHDR", &sd, &ssize);
    if (ch < 0 || ssize < 8) return false;
    const uint32_t *t = (const uint32_t *)sd;
    uint32_t ntok = ssize / 4, total = t[1] < ntok ? t[1] : ntok;
    if (((t[0] >> 16) & 0xffff) != 5) return false;                  // compute shaders only
    std::vector<uint32_t> nt;
    if (!tgsm_order(t, total, nt, added, unresolved, threads)) return false;
    return dxbc_with_shex(code, len, nt, out);
}
