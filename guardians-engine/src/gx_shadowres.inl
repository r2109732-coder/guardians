// gx_shadowres.inl - the live shadow maps drawn larger (included by gx_render.inl; the shader edit by gx.cpp's make_shader).
//
// The game draws its live shadows into three 1024x1024 D16 textures. Two are for the sun: one covers 18 m around the player
// (texels of 1.8 cm), the other 98 m (texels of 9.5 cm). The third (two slices) goes with the lit shaders' own lights. In the
// far one a wire of a fence is thinner than a texel, and its shadow is blurred over up to 14 cm: gone. So the lines a fence
// throws on the ground began about 9 m in front of the player and grew forward while walking (Meridian Station, 2026-12-22).
//
// The three are made GUARDIANS_SHADOW_RES pixels wide here (4096, 2048, or 1024 = the game's); the game knows nothing of it:
//   - every shader samples them at 0..1 coordinates (sample_l), so what reads them needs no change;
//   - viewports and scissors of draws into them are scaled (shadow_vp, shadow_sc);
//   - the slope-scaled depth bias counts per texel, so it is multiplied to stay what it was in the world (gfx_desc: these
//     are the only 16-bit depth targets the game has, so its pipelines are told apart by the format);
//   - the far one's blur is made narrower (gx_shadowblur.inl): about what the near one's is (5 cm), so that the step between
//     the two is hardly seen.
// The host asks for 2048 in the game's 1080p mode. Cost at 4096: none that could be measured (RTX 5090, 4 ms a frame both
// ways at the fence); about 120 MiB of video memory.

// how much larger than the game thinks this texture is made (the 1080p mode's maps too, whatever their size)
static int shadow_scale_of(uint32_t w, uint32_t h, uint32_t mips, DXGI_FORMAT typeless, uint32_t bind) {
    return w == h && w <= 1024 && mips <= 1 && typeless == DXGI_FORMAT_R16_TYPELESS && (bind & D3D11_BIND_DEPTH_STENCIL) ? shadow_scale() : 1;
}
static const D3D12_VIEWPORT *shadow_vp(const D3D12_VIEWPORT *vp, UINT n, int s, D3D12_VIEWPORT *t) {
    if (s <= 1) return vp;
    for (UINT i = 0; i < n; i++) {
        t[i] = vp[i];
        t[i].TopLeftX *= s; t[i].TopLeftY *= s; t[i].Width *= s; t[i].Height *= s;
    }
    return t;
}
static const D3D12_RECT *shadow_sc(const D3D12_RECT *sc, UINT n, int s, D3D12_RECT *t) {
    if (s <= 1) return sc;
    // (the game's "no limit" is 0..0x7fffffff: times 4 that is -4, and nothing was drawn)
    auto by = [s](LONG v) { return v >= 16384 / s ? 16384l : v <= 0 ? 0l : v * s; };
    for (UINT i = 0; i < n; i++) t[i] = {by(sc[i].left), by(sc[i].top), by(sc[i].right), by(sc[i].bottom)};
    return t;
}
