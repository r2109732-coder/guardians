// loader.cpp - our PE loader for the game images (game_Release.exe and the package DLLs in Mount\, xg_x.dll in
// EmbeddedXvd\Windows\System32\). Each image: mapped at its preferred base when free (relocated otherwise), registered
// before its imports are bound (the package DLLs import each other), imports and delay-load imports bound now (game
// images through us, everything else through binder.cpp), static TLS (tls.cpp), section protections, and its unwind
// tables registered (exceptions and stack walks through code Windows did not load).
#include "host.h"
#include <map>
#include <algorithm>

static std::map<std::string, Image *> g_images;   // by lower-case module name

static std::string lower(std::string s) { for (char &c : s) c = (char)tolower((unsigned char)c); return s; }

Image *find_image(uint64_t a) {
    for (auto &kv : g_images) {
        Image *im = kv.second;
        if (a >= (uint64_t)im->base && a < (uint64_t)im->base + im->size) return im;
    }
    return NULL;
}
static std::wstring image_path(const std::string &name) {
    const wchar_t *dirs[] = {L"Mount\\", L"EmbeddedXvd\\Windows\\System32\\"};
    for (const wchar_t *d : dirs) {
        std::wstring p = g_game + d + widen(name);
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    return std::wstring();
}
bool is_game_module(const std::string &name) { return !image_path(lower(name)).empty(); }

static bool read_file(const std::wstring &p, std::vector<uint8_t> &out) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    out.resize((size_t)sz.QuadPart);
    size_t done = 0;
    while (done < out.size()) {
        DWORD got = 0, want = (DWORD)std::min<size_t>(out.size() - done, 1 << 30);
        if (!ReadFile(f, out.data() + done, want, &got, NULL) || !got) break;
        done += got;
    }
    CloseHandle(f);
    return done == out.size();
}

static void *resolve(Image *from, const std::string &module, const char *name, uint16_t ordinal);

void *image_export(Image *im, const char *name, uint16_t ordinal) {
    const IMAGE_DATA_DIRECTORY &dd = im->nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dd.VirtualAddress) return NULL;
    const IMAGE_EXPORT_DIRECTORY *ed = (const IMAGE_EXPORT_DIRECTORY *)(im->base + dd.VirtualAddress);
    const uint32_t *funcs = (const uint32_t *)(im->base + ed->AddressOfFunctions);
    const uint32_t *names = (const uint32_t *)(im->base + ed->AddressOfNames);
    const uint16_t *ords = (const uint16_t *)(im->base + ed->AddressOfNameOrdinals);
    uint32_t idx = 0xffffffffu;
    if (name) {
        uint32_t lo = 0, hi = ed->NumberOfNames;      // names are sorted
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            int c = strcmp((const char *)(im->base + names[mid]), name);
            if (!c) { idx = ords[mid]; break; }
            if (c < 0) lo = mid + 1; else hi = mid;
        }
    } else if (ordinal >= ed->Base) idx = ordinal - ed->Base;
    if (idx >= ed->NumberOfFunctions || !funcs[idx]) return NULL;
    uint32_t rva = funcs[idx];
    if (rva >= dd.VirtualAddress && rva < dd.VirtualAddress + dd.Size) {   // a forwarder "module.function"
        std::string fwd = (const char *)(im->base + rva);
        size_t dot = fwd.find('.');
        if (dot == std::string::npos) return NULL;
        std::string mod = lower(fwd.substr(0, dot)) + ".dll", fn = fwd.substr(dot + 1);
        if (!fn.empty() && fn[0] == '#') return resolve(im, mod, NULL, (uint16_t)atoi(fn.c_str() + 1));
        return resolve(im, mod, fn.c_str(), 0);
    }
    return im->base + rva;
}

static void *resolve(Image *from, const std::string &module, const char *name, uint16_t ordinal) {
    std::string m = lower(module);
    if (is_game_module(m)) {
        Image *dep = load_image(m);
        if (!dep) return NULL;
        if (from && std::find(from->deps.begin(), from->deps.end(), dep) == from->deps.end() && dep != from) from->deps.push_back(dep);
        void *p = image_export(dep, name, ordinal);
        if (!p) hlog("loader: %s has no export %s%s (imported by %s)", m.c_str(), name ? name : "#", name ? "" : std::to_string(ordinal).c_str(),
                     from ? from->name.c_str() : "?");
        return p;
    }
    return bind_import(m, name, ordinal);
}

static bool relocate(Image *im, int64_t delta) {
    const IMAGE_DATA_DIRECTORY &dd = im->nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    if (!delta) return true;
    if (!dd.VirtualAddress) { hlog("loader: %s cannot be moved (no relocations)", im->name.c_str()); return false; }
    uint8_t *p = im->base + dd.VirtualAddress, *end = p + dd.Size;
    size_t n = 0;
    while (p + 8 <= end) {
        const IMAGE_BASE_RELOCATION *b = (const IMAGE_BASE_RELOCATION *)p;
        if (!b->SizeOfBlock) break;
        const uint16_t *e = (const uint16_t *)(p + 8);
        for (size_t i = 0; i < (b->SizeOfBlock - 8) / 2; i++) {
            uint16_t type = e[i] >> 12, off = e[i] & 0xfff;
            if (type == IMAGE_REL_BASED_DIR64) { *(int64_t *)(im->base + b->VirtualAddress + off) += delta; n++; }
            else if (type == IMAGE_REL_BASED_HIGHLOW) { *(int32_t *)(im->base + b->VirtualAddress + off) += (int32_t)delta; n++; }
            else if (type != IMAGE_REL_BASED_ABSOLUTE) { hlog("loader: %s: relocation type %u not handled", im->name.c_str(), type); return false; }
        }
        p += b->SizeOfBlock;
    }
    hlog("loader: %s relocated by %+lld (%zu fixups)", im->name.c_str(), (long long)delta, n);
    return true;
}

static size_t g_bound, g_missing;
static void bind_table(Image *im, const std::string &mod, uint64_t *iat, const uint64_t *names) {
    for (size_t i = 0; names[i]; i++) {
        void *p;
        if (names[i] >> 63) p = resolve(im, mod, NULL, (uint16_t)(names[i] & 0xffff));
        else p = resolve(im, mod, (const char *)(im->base + (uint32_t)names[i] + 2), 0);
        if (!p) { g_missing++; p = bind_import("<missing>", names[i] >> 63 ? NULL : (const char *)(im->base + (uint32_t)names[i] + 2), (uint16_t)names[i]); }
        iat[i] = (uint64_t)p;
        g_bound++;
    }
}
static bool bind_imports(Image *im) {
    const IMAGE_DATA_DIRECTORY &dd = im->nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dd.VirtualAddress)
        for (const IMAGE_IMPORT_DESCRIPTOR *d = (const IMAGE_IMPORT_DESCRIPTOR *)(im->base + dd.VirtualAddress); d->Name; d++) {
            std::string mod = lower((const char *)(im->base + d->Name));
            const uint64_t *names = (const uint64_t *)(im->base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
            bind_table(im, mod, (uint64_t *)(im->base + d->FirstThunk), names);
        }
    const IMAGE_DATA_DIRECTORY &dl = im->nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (dl.VirtualAddress)
        for (const IMAGE_DELAYLOAD_DESCRIPTOR *d = (const IMAGE_DELAYLOAD_DESCRIPTOR *)(im->base + dl.VirtualAddress); d->DllNameRVA; d++) {
            std::string mod = lower((const char *)(im->base + d->DllNameRVA));
            bind_table(im, mod, (uint64_t *)(im->base + d->ImportAddressTableRVA), (const uint64_t *)(im->base + d->ImportNameTableRVA));
        }
    return true;
}
static void protect_sections(Image *im) {
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(im->nt);
    DWORD old;
    VirtualProtect(im->base, im->nt->OptionalHeader.SizeOfHeaders, PAGE_READONLY, &old);
    for (int i = 0; i < im->nt->FileHeader.NumberOfSections; i++) {
        DWORD c = s[i].Characteristics, prot;
        bool x = c & IMAGE_SCN_MEM_EXECUTE, w = c & IMAGE_SCN_MEM_WRITE;
        prot = x ? (w ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ) : (w ? PAGE_READWRITE : PAGE_READONLY);
        size_t size = s[i].Misc.VirtualSize ? s[i].Misc.VirtualSize : s[i].SizeOfRawData;
        if (size) VirtualProtect(im->base + s[i].VirtualAddress, size, prot, &old);
    }
    FlushInstructionCache(GetCurrentProcess(), im->base, im->size);
}

Image *load_image(const std::string &name_in) {
    std::string name = lower(name_in);
    auto it = g_images.find(name);
    if (it != g_images.end()) return it->second;
    std::wstring path = image_path(name);
    std::vector<uint8_t> file;
    if (path.empty() || !read_file(path, file)) { hlog("loader: %s not found in the game folder", name.c_str()); return NULL; }
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)file.data();
    const IMAGE_NT_HEADERS64 *fnt = (const IMAGE_NT_HEADERS64 *)(file.data() + dos->e_lfanew);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || fnt->Signature != IMAGE_NT_SIGNATURE || fnt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        hlog("loader: %s is not a 64-bit image", name.c_str());
        return NULL;
    }
    size_t size = fnt->OptionalHeader.SizeOfImage;
    uint8_t *base = (uint8_t *)VirtualAlloc((void *)fnt->OptionalHeader.ImageBase, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!base) base = (uint8_t *)VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!base) { hlog("loader: no memory for %s (%zu bytes)", name.c_str(), size); return NULL; }
    memcpy(base, file.data(), fnt->OptionalHeader.SizeOfHeaders);
    Image *im = new Image();
    im->name = name;
    im->path = path;
    im->base = base;
    im->size = size;
    im->nt = (IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    im->dll = (im->nt->FileHeader.Characteristics & IMAGE_FILE_DLL) != 0;
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(im->nt);
    for (int i = 0; i < im->nt->FileHeader.NumberOfSections; i++)
        if (s[i].SizeOfRawData && s[i].PointerToRawData + s[i].SizeOfRawData <= file.size())
            memcpy(base + s[i].VirtualAddress, file.data() + s[i].PointerToRawData, std::min(s[i].SizeOfRawData, s[i].Misc.VirtualSize ? s[i].Misc.VirtualSize : s[i].SizeOfRawData));
    int64_t delta = (int64_t)((uint64_t)base - im->nt->OptionalHeader.ImageBase);
    if (!relocate(im, delta)) return NULL;
    im->nt->OptionalHeader.ImageBase = (uint64_t)base;
    g_images[name] = im;
    hlog("loader: %s mapped at %p (%zu bytes)%s", name.c_str(), (void *)base, size, delta ? " (moved)" : "");
    bind_imports(im);
    if (!setup_tls(im)) hlog("loader: %s: its static TLS could not be set up", name.c_str());
    protect_sections(im);
    const IMAGE_DATA_DIRECTORY &ex = im->nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (ex.VirtualAddress && !RtlAddFunctionTable((PRUNTIME_FUNCTION)(base + ex.VirtualAddress), ex.Size / sizeof(RUNTIME_FUNCTION), (DWORD64)base))
        hlog("loader: %s: unwind table not registered", name.c_str());
    return im;
}

static void init_one(Image *im, std::vector<Image *> &stack) {
    if (im->initialized || std::find(stack.begin(), stack.end(), im) != stack.end()) return;
    stack.push_back(im);
    for (Image *d : im->deps) init_one(d, stack);
    stack.pop_back();
    im->initialized = true;
    if (!im->dll || !im->nt->OptionalHeader.AddressOfEntryPoint) return;
    typedef BOOL (WINAPI *dllmain_t)(HINSTANCE, DWORD, LPVOID);
    dllmain_t dm = (dllmain_t)(im->base + im->nt->OptionalHeader.AddressOfEntryPoint);
    hlog("loader: %s: DllMain(PROCESS_ATTACH)", im->name.c_str());
    BOOL ok = dm((HINSTANCE)im->base, DLL_PROCESS_ATTACH, NULL);
    hlog("loader: %s: DllMain returned %d", im->name.c_str(), ok);
}
void init_images(Image *root) {
    std::vector<Image *> stack;
    init_one(root, stack);
    hlog("loader: %zu imports bound (%zu with no implementation found)", g_bound, g_missing);
}
