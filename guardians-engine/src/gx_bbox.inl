// gx_bbox.inl - (diagnostic, dump frame) where the level geometry lands: GUARDIANS_DUMP_BBOX=1
// For every draw of the level-instance depth shader (VS bd12e90d696a7fcf) in the dump frame, the vertices it draws are
// transformed on the CPU the way that shader does it, from the bytes it is given: position = POSITION (16-bit UNORM x4,
// VB0 offset 0) * cb9[0] + cb9[1]; world, relative to the camera = rows cb4[3i..3i+2] (i = cb9[3].x) less cb8[7];
// clip = cb8[19..22]. Logged as "own: bbox" lines: the box relative to the camera, the nearest vertex, how many vertices
// are inside the view. A piece of ground under the player with none inside would be drawn wrong; no piece there at all:
// the game did not draw it.
static bool bbox_on() {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = env_get("GUARDIANS_DUMP_BBOX", v, sizeof v) && v[0] == '1'; }
    return on > 0;
}
static bool bbox_cb(const StageState &s, UINT slot, UINT row, float out[4]) {
    GxResource *cb = s.cb[slot];
    if (!cb || cb->dim != 1) return false;
    uint64_t off = (uint64_t)s.cb_off[slot] + row * 16ull;
    if (off + 16 > cb->bd.ByteWidth) return false;
    return safe_copy((uint8_t *)out, res_cpu(cb) + off, 16);
}
static void dump_bbox(RState *rs, int q, DrawKind k, UINT a, UINT b, INT d) {
    if (q < 0 || !bbox_on()) return;
    GxShader *vs = rs->st[ST_VS].shader;
    // the depth pass's level shader and the color pass's two (same placement: cb9[3].x selects the transform in cb4)
    if (!vs || (vs->hash != 0xbd12e90d696a7fcfull && vs->hash != 0x0c8d308a143bffe0ull && vs->hash != 0x33ab59b9c2e32574ull)) return;
    const StageState &s = rs->st[ST_VS];
    uint32_t count = 0, start = 0, inst = 1;
    int32_t base = 0;
    if (k == DK_INDEXED) { count = a; start = b; base = d; }
    else if (k == DK_INDIRECT && g_ind_args && g_ind_indexed) {
        uint32_t w[5];
        if (!safe_copy((uint8_t *)w, res_cpu(g_ind_args) + g_ind_off, 20)) { hlog("own: bbox %d: record unreadable", q); return; }
        count = w[0]; inst = w[1]; start = w[2]; base = (int32_t)w[3];
    } else { hlog("own: bbox %d: kind %d not looked at", q, (int)k); return; }
    float c0[4], c1[4], c3[4], cam[4], vp[4][4], t[3][4];
    if (!bbox_cb(s, 9, 0, c0) || !bbox_cb(s, 9, 1, c1) || !bbox_cb(s, 9, 3, c3) || !bbox_cb(s, 8, 7, cam)) { hlog("own: bbox %d: constants unreadable", q); return; }
    for (int i = 0; i < 4; i++) if (!bbox_cb(s, 8, 19 + i, vp[i])) { hlog("own: bbox %d: view unreadable", q); return; }
    uint32_t ti;
    memcpy(&ti, &c3[0], 4);
    for (int i = 0; i < 3; i++) if (!bbox_cb(s, 4, ti * 3 + i, t[i])) { hlog("own: bbox %d: transform %u unreadable", q, ti); return; }
    GxResource *vb = rs->vb[0], *ib = rs->ib;
    if (!vb || !ib || vb->dim != 1 || ib->dim != 1) { hlog("own: bbox %d: no vertex / index buffer", q); return; }
    uint32_t stride = rs->vb_stride[0], isz = rs->ib_fmt == DXGI_FORMAT_R32_UINT ? 4 : 2;
    const uint8_t *vp0 = res_cpu(vb) + rs->vb_off[0], *ip0 = res_cpu(ib) + rs->ib_off;
    uint64_t vbn = vb->bd.ByteWidth > rs->vb_off[0] ? vb->bd.ByteWidth - rs->vb_off[0] : 0, ibn = ib->bd.ByteWidth > rs->ib_off ? ib->bd.ByteWidth - rs->ib_off : 0;
    float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f}, near_d = 1e30f;
    uint32_t inside = 0, looked = 0, bad = 0, zero_pos = 0;
    for (uint32_t j = 0; j < count && j < 300000; j++) {
        uint64_t io = (uint64_t)(start + j) * isz;
        if (io + isz > ibn) { bad++; continue; }
        uint32_t idx = 0;
        if (!safe_copy((uint8_t *)&idx, ip0 + io, isz)) { bad++; continue; }
        int64_t v = (int64_t)idx + base;
        if (v < 0 || (uint64_t)v * stride + 8 > vbn) { bad++; continue; }
        uint16_t u[4];
        if (!safe_copy((uint8_t *)u, vp0 + (uint64_t)v * stride, 8)) { bad++; continue; }
        if (!u[0] && !u[1] && !u[2]) zero_pos++;
        float p[3] = {u[0] / 65535.f * c0[0] + c1[0], u[1] / 65535.f * c0[1] + c1[1], u[2] / 65535.f * c0[2] + c1[2]}, r[4];
        for (int i = 0; i < 3; i++) r[i] = t[i][0] * p[0] + t[i][1] * p[1] + t[i][2] * p[2] + (t[i][3] - cam[i]);
        r[3] = 1;
        float cl[4];
        for (int i = 0; i < 4; i++) cl[i] = vp[i][0] * r[0] + vp[i][1] * r[1] + vp[i][2] * r[2] + vp[i][3];
        looked++;
        for (int i = 0; i < 3; i++) { if (r[i] < mn[i]) mn[i] = r[i]; if (r[i] > mx[i]) mx[i] = r[i]; }
        float dd = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (dd < near_d) near_d = dd;
        if (cl[3] > 0 && fabsf(cl[0]) <= cl[3] && fabsf(cl[1]) <= cl[3] && cl[2] >= 0 && cl[2] <= cl[3]) inside++;
    }
    hlog("own: bbox %d: %s count %u inst %u start %u base %d, transform %u, VB %p (%u B) IB %p; relative to the camera %.1f..%.1f %.1f..%.1f %.1f..%.1f, nearest %.1f; "
         "%u of %u vertices inside the view; %u unreadable, %u at the origin of their box; VS %.8s; record %p+%u",
         q, k == DK_INDIRECT ? "indirect" : "indexed", count, inst, start, base, ti, (void *)vb, vb->bd.ByteWidth, (void *)ib, mn[0], mx[0], mn[1], mx[1], mn[2], mx[2],
         near_d, inside, looked, bad, zero_pos, vs->hash == 0xbd12e90d696a7fcfull ? "bd12e90d" : vs->hash == 0x0c8d308a143bffe0ull ? "0c8d308a" : "33ab59b9",
         k == DK_INDIRECT ? (void *)g_ind_args : NULL, k == DK_INDIRECT ? g_ind_off : 0u);
}
