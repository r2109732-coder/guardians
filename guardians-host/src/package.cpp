// package.cpp - Windows.ApplicationModel.Package: the game's package (Package.Current) as its AppxManifest.xml
// describes it (our process has no package identity, so Windows' own fails). Package.InstalledLocation: the game
// folder as a StorageFolder (storage.cpp).
#include "winrt_coll.h"
#include <bcrypt.h>
#include <mutex>

struct Manifest { std::wstring name, publisher, version, arch, resource; uint16_t ver[4] = {}; };
static const Manifest &manifest() {
    static Manifest m;
    static bool read;
    if (read) return m;
    read = true;
    std::wstring path = g_game + L"Mount\\AppxManifest.xml";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    std::string x;
    if (f != INVALID_HANDLE_VALUE) {
        x.resize(GetFileSize(f, NULL));
        DWORD got = 0;
        ReadFile(f, &x[0], (DWORD)x.size(), &got, NULL);
        x.resize(got);
        CloseHandle(f);
    }
    size_t id = x.find("<Identity");
    std::string tag = id == std::string::npos ? "" : x.substr(id, x.find('>', id) - id);
    auto attr = [&](const char *k) -> std::wstring {
        std::string key = std::string(" ") + k + "=\"";
        size_t p = tag.find(key);
        if (p == std::string::npos) return L"";
        p += key.size();
        return widen(tag.substr(p, tag.find('"', p) - p));
    };
    m.name = attr("Name");
    m.publisher = attr("Publisher");
    m.version = attr("Version");
    m.arch = attr("ProcessorArchitecture");
    m.resource = attr("ResourceId");
    swscanf(m.version.c_str(), L"%hu.%hu.%hu.%hu", &m.ver[0], &m.ver[1], &m.ver[2], &m.ver[3]);
    if (m.name.empty()) hlog("package: no <Identity> in %s", narrow(path).c_str());
    return m;
}
// the WinRT classes the game's own DLLs implement: <InProcessServer><Path>dll</Path> ... <ActivatableClass
// ActivatableClassId="..."/> in the manifest
std::string manifest_class_dll(const wchar_t *cls) {
    static std::vector<std::pair<std::wstring, std::string>> map;
    static bool read;
    static std::mutex lock;
    std::lock_guard<std::mutex> g(lock);
    if (!read) {
        read = true;
        std::wstring path = g_game + L"Mount\\AppxManifest.xml";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        std::string x;
        if (f != INVALID_HANDLE_VALUE) {
            x.resize(GetFileSize(f, NULL));
            DWORD got = 0;
            ReadFile(f, &x[0], (DWORD)x.size(), &got, NULL);
            x.resize(got);
            CloseHandle(f);
        }
        for (size_t p = x.find("<InProcessServer>"); p != std::string::npos; p = x.find("<InProcessServer>", p + 1)) {
            size_t end = x.find("</InProcessServer>", p);
            size_t a = x.find("<Path>", p), b = x.find("</Path>", p);
            if (a == std::string::npos || b == std::string::npos || b > end) continue;
            std::string dll = x.substr(a + 6, b - a - 6);
            for (size_t q = x.find("ActivatableClassId=\"", p); q != std::string::npos && q < end; q = x.find("ActivatableClassId=\"", q + 1)) {
                size_t s0 = q + 20, s1 = x.find('"', s0);
                map.push_back({widen(x.substr(s0, s1 - s0)), dll});
            }
        }
        hlog("package: %zu WinRT classes in the game's own DLLs", map.size());
    }
    for (auto &e : map) if (e.first == cls) return e.second;
    return "";
}

// the publisher id: the first 8 bytes of SHA-256 over the publisher (UTF-16), 13 characters of 5 bits
static std::wstring publisher_id(const std::wstring &publisher) {
    uint8_t h[32] = {};
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)publisher.data(), (ULONG)(publisher.size() * 2), h, 32);
    static const char *abc = "0123456789abcdefghjkmnpqrstvwxyz";
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | h[i];
    std::wstring r;
    for (int i = 0; i < 13; i++) {
        int shift = 59 - 5 * i;                      // 65 bits (64 + a zero bit): the last group takes the low 4 bits << 1
        uint32_t c = shift >= 0 ? (uint32_t)((v >> shift) & 31) : (uint32_t)((v << 1) & 31);
        r += (wchar_t)abc[c];
    }
    return r;
}
static std::wstring arch_name() { return manifest().arch.empty() ? L"x64" : manifest().arch; }
static std::wstring full_name() {
    const Manifest &m = manifest();
    return m.name + L"_" + m.version + L"_" + arch_name() + L"_" + m.resource + L"_" + publisher_id(m.publisher);
}
static std::wstring family_name() { return manifest().name + L"_" + publisher_id(manifest().publisher); }

// ---- PackageId
static WIfaceDesc d_id = {"IPackageId", wguid("1adb665e-37c7-4790-9980-dd7ae74e8bb2"), 8};
static HRESULT STDMETHODCALLTYPE id_name(void *, HSTRING *v) { *v = hs_make(manifest().name.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE id_version(void *, uint16_t *v) { memcpy(v, manifest().ver, 8); return S_OK; }
static HRESULT STDMETHODCALLTYPE id_arch(void *, int *v) {           // ProcessorArchitecture: X64 9, X86 0, Arm 5, Neutral 11
    std::wstring a = arch_name();
    *v = !_wcsicmp(a.c_str(), L"x64") ? 9 : !_wcsicmp(a.c_str(), L"x86") ? 0 : !_wcsicmp(a.c_str(), L"neutral") ? 11 : 9;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE id_resource(void *, HSTRING *v) { *v = hs_make(manifest().resource.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE id_publisher(void *, HSTRING *v) { *v = hs_make(manifest().publisher.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE id_publisher_id(void *, HSTRING *v) { *v = hs_make(publisher_id(manifest().publisher).c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE id_full(void *, HSTRING *v) { *v = hs_make(full_name().c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE id_family(void *, HSTRING *v) { *v = hs_make(family_name().c_str()); return S_OK; }

// ---- Package
static WIfaceDesc d_pkg = {"IPackage", wguid("163c792f-bd75-413c-bf23-b1fe7b95d825"), 4};
static const GUID IID_IPackage = wguid("163c792f-bd75-413c-bf23-b1fe7b95d825");
static WObject *g_pkg, *g_pkg_id;
static HRESULT STDMETHODCALLTYPE pkg_id(void *, void **v) { *v = wdefault(g_pkg_id); waddref(g_pkg_id); return S_OK; }
WObject *storage_folder_for(const std::wstring &path) __attribute__((weak));    // storage.cpp
static HRESULT STDMETHODCALLTYPE pkg_location(void *, void **v) {
    if (!storage_folder_for) { *v = NULL; hlog("package: InstalledLocation asked (no StorageFolder yet)"); return E_NOTIMPL; }
    std::wstring g = g_game;
    if (!g.empty() && g.back() == L'\\') g.pop_back();
    *v = wdefault(storage_folder_for(g));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE pkg_framework(void *, boolean *v) { *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE pkg_dependencies(void *, void **v) {
    *v = wdefault(make_vector(vec_iids(sig_rc("Windows.ApplicationModel.Package", IID_IPackage)), ELEM_OBJECT, {}, "package dependencies"));
    return S_OK;
}

// ---- Package's statics: Current
static WIfaceDesc d_pkgstat = {"IPackageStatics", wguid("4e534bdf-2960-4878-97a4-9624deb72f2d"), 1};
static HRESULT STDMETHODCALLTYPE pkgstat_current(void *, void **v) { *v = wdefault(g_pkg); waddref(g_pkg); return S_OK; }

static WObject *make_package_statics() {
    d_id.impl = {{0, (void *)id_name}, {1, (void *)id_version}, {2, (void *)id_arch}, {3, (void *)id_resource}, {4, (void *)id_publisher},
                 {5, (void *)id_publisher_id}, {6, (void *)id_full}, {7, (void *)id_family}};
    d_pkg.impl = {{0, (void *)pkg_id}, {1, (void *)pkg_location}, {2, (void *)pkg_framework}, {3, (void *)pkg_dependencies}};
    d_pkgstat.impl = {{0, (void *)pkgstat_current}};
    g_pkg_id = new WObject();
    g_pkg_id->class_name = L"Windows.ApplicationModel.PackageId";
    wadd(g_pkg_id, d_id);
    g_pkg = new WObject();
    g_pkg->class_name = L"Windows.ApplicationModel.Package";
    wadd(g_pkg, d_pkg);
    WObject *o = new WObject();
    o->class_name = L"Windows.ApplicationModel.Package";
    wadd(o, d_pkgstat);
    hlog("package: %s (publisher id %s)", narrow(full_name()).c_str(), narrow(publisher_id(manifest().publisher)).c_str());
    return o;
}
static struct Reg { Reg() { winrt_register(L"Windows.ApplicationModel.Package", make_package_statics); } } g_reg;
