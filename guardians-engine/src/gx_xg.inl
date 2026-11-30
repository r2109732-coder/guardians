// Tiled textures: the console's own layout library (xg_x.dll from the player's game files, loaded by xgload.h)
// untiles each subresource from title memory into the upload ring. Included by gx_render.inl.
//
// XG's texture descriptor is D3D11_TEXTURE2D_DESC followed by ESRAMOffsetBytes, ESRAMUsageBytes, TileMode, Pitch
// (checked: XGComputeTexture2DLayout of a 1024x1024 BC3 texture with 11 mips in tile mode 14 gives 1402880 bytes,
// mip 1 at 1 MiB). The address computer's methods (checked by calling them and by a byte-exact round trip):
// 0 AddRef, 1 Release, 2 GetResourceLayout, 3 GetResourceSizeBytes, 4 GetResourceBaseAlignmentBytes,
// 5 GetMipLevelOffsetBytes(plane, mip), 6 GetTexelElementOffsetBytes(plane, mip, x, y, z, sample),
// 8 CopyIntoSubresource(tiled, plane, subresource, linear, row pitch, slice pitch),
// 9 CopyFromSubresource(linear, plane, subresource, tiled, row pitch, slice pitch).
#include "xgload.h"

struct XgDesc2D {
    UINT Width, Height, MipLevels, ArraySize, Format, SampleCount, SampleQuality, Usage, BindFlags, CPUAccessFlags, MiscFlags;
    UINT ESRAMOffsetBytes, ESRAMUsageBytes, TileMode, Pitch;
};
struct XgDesc3D {
    UINT Width, Height, Depth, MipLevels, Format, Usage, BindFlags, CPUAccessFlags, MiscFlags;
    UINT ESRAMOffsetBytes, ESRAMUsageBytes, TileMode, Pitch;
};
static XgModule g_xg;
static HRESULT(WINAPI *g_xg_create2d)(const XgDesc2D *, void **);
// 3D: D3D11_TEXTURE3D_DESC + the same four fields (checked: 32x32x32 B8G8R8A8 in tile mode 13 = 131072 bytes, byte-exact
// round trip in modes 13 and 14). The title's colour-grading LUT is one: without it the tone-mapped picture was 0.
static HRESULT(WINAPI *g_xg_create3d)(const XgDesc3D *, void **);
static int g_xg_state;                            // 0 not tried, 1 ready, -1 unavailable

// The game folder: GUARDIANS_XG (the DLL's full path: the host sets it to the xg_x.dll it found in the game's files),
// else guardians.ini's [title-0d174c79] folder= (UTF-16) + EmbeddedXvd\Windows\System32\xg_x.dll.
static bool xg_path(wchar_t *out, size_t cap) {
    DWORD n = GetEnvironmentVariableW(L"GUARDIANS_XG", out, (DWORD)cap);   // wide: paths with any characters
    if (n && n < cap) return true;
    char v[MAX_PATH * 2];
    if (env_get("GUARDIANS_XG", v, sizeof v) && v[0]) { MultiByteToWideChar(CP_UTF8, 0, v, -1, out, (int)cap); return true; }
    std::wstring ini = std::wstring(g_dir) + L"data\\guardians.ini";
    HANDLE f = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    std::vector<wchar_t> buf(1 << 16);
    DWORD got = 0;
    ReadFile(f, buf.data(), (DWORD)(buf.size() * 2 - 2), &got, NULL);
    CloseHandle(f);
    buf[got / 2] = 0;
    std::wstring s(buf.data());
    size_t sec = s.find(L"[title-0d174c79]");
    if (sec == std::wstring::npos) return false;
    size_t k = s.find(L"folder=", sec);
    size_t next = s.find(L"[", sec + 1);
    if (k == std::wstring::npos || (next != std::wstring::npos && k > next)) return false;
    size_t e = s.find_first_of(L"\r\n", k);
    std::wstring folder = s.substr(k + 7, e == std::wstring::npos ? std::wstring::npos : e - k - 7);
    if (!folder.empty() && folder.back() != L'\\') folder += L'\\';
    folder += L"EmbeddedXvd\\Windows\\System32\\xg_x.dll";
    wcsncpy(out, folder.c_str(), cap - 1);
    out[cap - 1] = 0;
    return true;
}
static bool xg_ready() {
    if (g_xg_state) return g_xg_state > 0;
    g_xg_state = -1;
    wchar_t path[MAX_PATH * 2];
    if (!xg_path(path, sizeof path / sizeof *path)) { hlog("own: xg_x.dll: the game folder is not in guardians.ini (or set GUARDIANS_XG): tiled textures stay out"); return false; }
    char err[256] = "";
    if (!xg_load(path, &g_xg, err, sizeof err)) { hlog("own: xg_x.dll (%ls): %s: tiled textures stay out", path, err); return false; }
    g_xg_create2d = (HRESULT(WINAPI *)(const XgDesc2D *, void **))g_xg.proc("XGCreateTexture2DComputer");
    g_xg_create3d = (HRESULT(WINAPI *)(const XgDesc3D *, void **))g_xg.proc("XGCreateTexture3DComputer");
    if (!g_xg_create2d || !g_xg_create3d) { hlog("own: xg_x.dll has no XGCreateTexture2DComputer / 3DComputer"); return false; }
    hlog("own: xg_x.dll loaded from the game's files (%zu KiB): tiled textures are untiled with the console's layouts", g_xg.size >> 10);
    g_xg_state = 1;
    return true;
}
// an address computer for a placement texture (Release with xg_release)
struct XgSrc { int dim; const D3D11_TEXTURE2D_DESC *t2p; const D3D11_TEXTURE3D_DESC *t3p; UINT tile, pitch; };
static void *xg_computer_of(const XgSrc &s);
static void *xg_computer(GxResource *r) { return xg_computer_of(XgSrc{r->dim, &r->t2, &r->t3, r->tile, r->pitch}); }
static void *xg_computer_of(const XgSrc &s) {
    struct { int dim; D3D11_TEXTURE2D_DESC t2; D3D11_TEXTURE3D_DESC t3; UINT tile, pitch; } rr = {s.dim, *s.t2p, *s.t3p, s.tile, s.pitch};
    auto *r = &rr;
    if (!xg_ready() || (r->dim != 3 && r->dim != 4)) return NULL;
    if (r->dim == 4) {
        XgDesc3D d = {};
        d.Width = r->t3.Width; d.Height = r->t3.Height; d.Depth = r->t3.Depth; d.MipLevels = r->t3.MipLevels; d.Format = r->t3.Format;
        d.Usage = r->t3.Usage; d.BindFlags = r->t3.BindFlags; d.CPUAccessFlags = r->t3.CPUAccessFlags; d.MiscFlags = r->t3.MiscFlags;
        d.TileMode = r->tile; d.Pitch = r->pitch;
        void *c = NULL;
        HRESULT hr = g_xg_create3d(&d, &c);
        if (FAILED(hr) || !c) {
            static volatile int32_t n;
            if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
                hlog("own: XGCreateTexture3DComputer hr=0x%08lx for %ux%ux%u fmt %u mips %u tile %u pitch %u", (unsigned long)hr, d.Width,
                     d.Height, d.Depth, d.Format, d.MipLevels, d.TileMode, d.Pitch);
            return NULL;
        }
        return c;
    }
    XgDesc2D d = {};
    d.Width = r->t2.Width; d.Height = r->t2.Height; d.MipLevels = r->t2.MipLevels; d.ArraySize = r->t2.ArraySize;
    d.Format = r->t2.Format; d.SampleCount = r->t2.SampleDesc.Count ? r->t2.SampleDesc.Count : 1; d.SampleQuality = r->t2.SampleDesc.Quality;
    d.Usage = r->t2.Usage; d.BindFlags = r->t2.BindFlags; d.CPUAccessFlags = r->t2.CPUAccessFlags; d.MiscFlags = r->t2.MiscFlags;
    d.TileMode = r->tile; d.Pitch = r->pitch;
    void *c = NULL;
    HRESULT hr = g_xg_create2d(&d, &c);
    if (FAILED(hr) || !c) {
        static volatile int32_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
            hlog("own: XGCreateTexture2DComputer hr=0x%08lx for %ux%u fmt %u mips %u array %u tile %u pitch %u", (unsigned long)hr, d.Width,
                 d.Height, d.Format, d.MipLevels, d.ArraySize, d.TileMode, d.Pitch);
        return NULL;
    }
    return c;
}
static void xg_release(void *c) {
    if (c) ((ULONG(*)(void *))(*(void ***)c)[1])(c);
}
// Is mip `mip`'s tiled memory there yet? The title streams its textures: it creates them with every mip and commits
// the large ones later (SetResourceMinLOD), so the top mips' memory may not be mapped yet - XG reading it faulted in
// msvcrt's memcpy and the game's crash handler ended the title (game+0x1efad4f). XG_RESOURCE_LAYOUT (method 2):
// plane 0's mips from byte 64, 96 bytes each, SizeBytes then OffsetBytes.
static bool xg_mip_present(void *c, UINT mip, const uint8_t *tiled) {
    static thread_local uint8_t layout[32768];
    typedef HRESULT (*layout_t)(void *, void *);
    if (FAILED(((layout_t)(*(void ***)c)[2])(c, layout))) return false;
    const uint64_t *m = (const uint64_t *)(layout + 64 + 96 * mip);
    return m[0] && readable(tiled + m[1], m[0]);
}
static bool xg_untile(void *c, UINT sub, const void *tiled, void *linear, UINT row_pitch, UINT slice_pitch) {
    typedef HRESULT (*copy_t)(void *, void *, UINT, UINT, const void *, UINT, UINT);
    return SUCCEEDED(((copy_t)(*(void ***)c)[9])(c, linear, 0, sub, tiled, row_pitch, slice_pitch));
}
