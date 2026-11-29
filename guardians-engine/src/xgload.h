// Loads the console's xg_x.dll (Microsoft's texture layout library, part of the player's game files under
// EmbeddedXvd\Windows\System32) into this process without the Xbox kernel: sections mapped, relocations applied,
// imports resolved (msvcrt / ntdll from the system; kernelx's 17 functions to kernel32 or small stand-ins), its
// unwind table registered, its DllMain run. The engine uses it to untile textures.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <malloc.h>

struct XgModule {
    uint8_t *base = nullptr;
    size_t size = 0;
    void *proc(const char *name) const;
};

namespace xgload {
// XMemAlloc / XMemFree: aligned blocks (XG only needs ordinary heap memory), zeroed
static void *WINAPI x_mem_alloc(SIZE_T size, ULONGLONG) {
    void *p = _aligned_malloc(size ? size : 1, 64);
    if (p) memset(p, 0, size);
    return p;
}
static void WINAPI x_mem_free(PVOID p, ULONGLONG) { _aligned_free(p); }
// the DLL's CRT must not replace the process's unhandled-exception filter
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI x_set_filter(LPTOP_LEVEL_EXCEPTION_FILTER) { return NULL; }

static void *kernelx_import(const char *name) {
    if (!strcmp(name, "XMemAlloc")) return (void *)x_mem_alloc;
    if (!strcmp(name, "XMemFree")) return (void *)x_mem_free;
    if (!strcmp(name, "SetUnhandledExceptionFilter")) return (void *)x_set_filter;
    return (void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
}
}  // namespace xgload

inline void *XgModule::proc(const char *name) const {
    if (!base) return NULL;
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dd.Size) return NULL;
    IMAGE_EXPORT_DIRECTORY *ed = (IMAGE_EXPORT_DIRECTORY *)(base + dd.VirtualAddress);
    const DWORD *names = (const DWORD *)(base + ed->AddressOfNames);
    const WORD *ords = (const WORD *)(base + ed->AddressOfNameOrdinals);
    const DWORD *funcs = (const DWORD *)(base + ed->AddressOfFunctions);
    for (DWORD i = 0; i < ed->NumberOfNames; i++)
        if (!strcmp((const char *)(base + names[i]), name)) return base + funcs[ords[i]];
    return NULL;
}

// err: a short reason on failure
inline bool xg_load(const wchar_t *path, XgModule *m, char *err, size_t errcap) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { snprintf(err, errcap, "cannot open it (%lu)", GetLastError()); return false; }
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    uint8_t *file = (uint8_t *)malloc((size_t)sz.QuadPart);
    DWORD got = 0;
    bool ok = file && ReadFile(f, file, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart;
    CloseHandle(f);
    if (!ok) { free(file); snprintf(err, errcap, "cannot read it"); return false; }
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)file;
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(file + dos->e_lfanew);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
        free(file);
        snprintf(err, errcap, "not an x64 DLL");
        return false;
    }
    size_t image = nt->OptionalHeader.SizeOfImage;
    uint8_t *base = (uint8_t *)VirtualAlloc(NULL, image, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!base) { free(file); snprintf(err, errcap, "no memory"); return false; }
    memcpy(base, file, nt->OptionalHeader.SizeOfHeaders);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (sec[i].SizeOfRawData) memcpy(base + sec[i].VirtualAddress, file + sec[i].PointerToRawData, sec[i].SizeOfRawData);
    free(file);
    nt = (IMAGE_NT_HEADERS64 *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    sec = IMAGE_FIRST_SECTION(nt);
    // relocations
    int64_t delta = (int64_t)(base - (uint8_t *)nt->OptionalHeader.ImageBase);
    IMAGE_DATA_DIRECTORY rd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    if (delta && rd.Size) {
        uint8_t *p = base + rd.VirtualAddress, *e = p + rd.Size;
        while (p < e) {
            IMAGE_BASE_RELOCATION *b = (IMAGE_BASE_RELOCATION *)p;
            if (!b->SizeOfBlock) break;
            const WORD *w = (const WORD *)(b + 1);
            size_t n = (b->SizeOfBlock - sizeof *b) / 2;
            for (size_t i = 0; i < n; i++) {
                if ((w[i] >> 12) == IMAGE_REL_BASED_DIR64) *(int64_t *)(base + b->VirtualAddress + (w[i] & 0xfff)) += delta;
                else if ((w[i] >> 12) != IMAGE_REL_BASED_ABSOLUTE) { snprintf(err, errcap, "relocation type %u", w[i] >> 12); return false; }
            }
            p += b->SizeOfBlock;
        }
    }
    // imports
    IMAGE_DATA_DIRECTORY id = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + id.VirtualAddress); id.Size && d->Name; d++) {
        const char *dll = (const char *)(base + d->Name);
        bool kx = !_stricmp(dll, "kernelx.dll");
        HMODULE h = kx ? NULL : LoadLibraryExA(dll, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!kx && !h) { snprintf(err, errcap, "%s missing", dll); return false; }
        IMAGE_THUNK_DATA64 *names = (IMAGE_THUNK_DATA64 *)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA64 *iat = (IMAGE_THUNK_DATA64 *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            void *fn;
            const char *nm;
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) {
                nm = "(ordinal)";
                fn = kx ? NULL : (void *)GetProcAddress(h, (LPCSTR)(uintptr_t)IMAGE_ORDINAL64(names->u1.Ordinal));
            } else {
                nm = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData))->Name;
                fn = kx ? xgload::kernelx_import(nm) : (void *)GetProcAddress(h, nm);
            }
            if (!fn) { snprintf(err, errcap, "%s!%s missing", dll, nm); return false; }
            iat->u1.Function = (ULONGLONG)fn;
        }
    }
    // section protections
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        DWORD c = sec[i].Characteristics, prot = PAGE_READONLY, old;
        bool x = c & IMAGE_SCN_MEM_EXECUTE, w = c & IMAGE_SCN_MEM_WRITE;
        prot = x ? (w ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ) : (w ? PAGE_READWRITE : PAGE_READONLY);
        DWORD vs = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
        if (vs) VirtualProtect(base + sec[i].VirtualAddress, vs, prot, &old);
    }
    FlushInstructionCache(GetCurrentProcess(), base, image);
    // unwind data (XG's C++ exceptions and the CRT's SEH need it)
    IMAGE_DATA_DIRECTORY xd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (xd.Size) RtlAddFunctionTable((PRUNTIME_FUNCTION)(base + xd.VirtualAddress), xd.Size / sizeof(RUNTIME_FUNCTION), (DWORD64)base);
    if (nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].Size) { snprintf(err, errcap, "has TLS (not supported)"); return false; }
    typedef BOOL(WINAPI * entry_t)(HINSTANCE, DWORD, LPVOID);
    entry_t entry = nt->OptionalHeader.AddressOfEntryPoint ? (entry_t)(base + nt->OptionalHeader.AddressOfEntryPoint) : NULL;
    if (entry && !entry((HINSTANCE)base, DLL_PROCESS_ATTACH, NULL)) { snprintf(err, errcap, "its DllMain failed"); return false; }
    m->base = base;
    m->size = image;
    return true;
}
