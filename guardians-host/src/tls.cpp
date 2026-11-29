// tls.cpp - static TLS for images we map ourselves. Windows gives a static TLS slot (and a block in every thread,
// initialized from the TLS template) only to DLLs it loads. For each game image with a TLS directory we write a small
// DLL with no code at all, whose TLS template is the image's own, into data\cache\guardians-tls-<image>.dll, load it, and
// write the slot Windows gave it into the image's _tls_index: the image's TLS accesses (gs:[0x58][_tls_index]) then find
// a block every thread has, initialized as the image expects.
#include "host.h"
#include <tlhelp32.h>

static uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

// the DLL, laid out as a linker would: headers (0x400), .rdata (the TLS directory, RVA 0x1000), .data (the index at RVA
// 0x2000, an empty callback list at 0x2008), .tls (the template, RVA 0x3000), .reloc (the four addresses in the TLS
// directory), .text (an entry point that only returns TRUE). With the directory and the index in one writable section
// (and no alignment in its characteristics) Windows gave these DLLs no TLS slot.
static const uint32_t TLS_INDEX_RVA = 0x2000;
static std::vector<uint8_t> tls_dll(const uint8_t *tmpl, uint32_t raw, uint32_t zero_fill) {
    const uint64_t base = 0x10000000;
    const uint32_t tlsdir_rva = 0x1000, data_rva = 0x2000, tls_rva = 0x3000, vraw = raw ? raw : 1, tls_raw = align_up(vraw, 0x200);
    const uint32_t reloc_rva = align_up(tls_rva + vraw, 0x1000), text_rva = reloc_rva + 0x1000;
    const uint32_t rdata_off = 0x400, data_off = 0x600, tls_off = 0x800, reloc_off = tls_off + tls_raw, text_off = reloc_off + 0x200;
    std::vector<uint8_t> f(text_off + 0x200, 0);
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)f.data();
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x40;
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(f.data() + 0x40);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->FileHeader.NumberOfSections = 5;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt->FileHeader.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_LARGE_ADDRESS_AWARE | IMAGE_FILE_DLL;
    IMAGE_OPTIONAL_HEADER64 &oh = nt->OptionalHeader;
    oh.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    oh.MajorLinkerVersion = 14;
    oh.SizeOfCode = 0x200;
    oh.SizeOfInitializedData = 0x200 + 0x200 + tls_raw + 0x200;
    oh.AddressOfEntryPoint = text_rva;
    oh.BaseOfCode = text_rva;
    oh.ImageBase = base;
    oh.SectionAlignment = 0x1000;
    oh.FileAlignment = 0x200;
    oh.MajorOperatingSystemVersion = 6;
    oh.MajorSubsystemVersion = 6;
    oh.SizeOfImage = text_rva + 0x1000;
    oh.SizeOfHeaders = 0x400;                    // five section headers end at 0x210: past 0x200 the .rdata data overwrote the last
    oh.Subsystem = IMAGE_SUBSYSTEM_WINDOWS_GUI;
    oh.DllCharacteristics = IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA | IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE | IMAGE_DLLCHARACTERISTICS_NX_COMPAT;
    oh.SizeOfStackReserve = 0x100000; oh.SizeOfStackCommit = 0x1000;
    oh.SizeOfHeapReserve = 0x100000; oh.SizeOfHeapCommit = 0x1000;
    oh.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS] = {tlsdir_rva, sizeof(IMAGE_TLS_DIRECTORY64)};
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC] = {reloc_rva, 16};
    // one import (KERNEL32!GetLastError) after the TLS directory: Windows sets up TLS only for DLLs that import something
    const uint32_t imp_rva = tlsdir_rva + 0x40, int_rva = imp_rva + 40, iat_rva = imp_rva + 56, hn_rva = imp_rva + 72, nm_rva = imp_rva + 96;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT] = {imp_rva, 40};
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT] = {iat_rva, 16};
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    struct { const char *name; uint32_t vsize, rva, raw, off, chars; } secs[5] = {
        {".rdata", nm_rva - tlsdir_rva + 13, tlsdir_rva, 0x200, rdata_off, IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ},
        {".data", 0x10, data_rva, 0x200, data_off, IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE},
        {".tls", vraw, tls_rva, tls_raw, tls_off, IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE},
        {".reloc", 16, reloc_rva, 0x200, reloc_off, IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_DISCARDABLE | IMAGE_SCN_MEM_READ},
        {".text", 6, text_rva, 0x200, text_off, IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ},
    };
    for (int i = 0; i < 5; i++) {
        memcpy(s[i].Name, secs[i].name, strlen(secs[i].name));
        s[i].Misc.VirtualSize = secs[i].vsize; s[i].VirtualAddress = secs[i].rva; s[i].SizeOfRawData = secs[i].raw;
        s[i].PointerToRawData = secs[i].off; s[i].Characteristics = secs[i].chars;
    }
    static const uint8_t entry[] = {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3};   // mov eax, 1; ret
    memcpy(f.data() + text_off, entry, sizeof entry);
    IMAGE_TLS_DIRECTORY64 *td = (IMAGE_TLS_DIRECTORY64 *)(f.data() + rdata_off);
    td->StartAddressOfRawData = base + tls_rva;
    td->EndAddressOfRawData = base + tls_rva + raw;
    td->AddressOfIndex = base + data_rva;
    td->AddressOfCallBacks = base + data_rva + 8;
    td->SizeOfZeroFill = zero_fill;
    td->Characteristics = IMAGE_SCN_ALIGN_16BYTES;
    if (raw) memcpy(f.data() + tls_off, tmpl, raw);
    uint8_t *rd = f.data() + rdata_off - tlsdir_rva;              // .rdata by RVA
    IMAGE_IMPORT_DESCRIPTOR *id = (IMAGE_IMPORT_DESCRIPTOR *)(rd + imp_rva);
    id->OriginalFirstThunk = int_rva;
    id->Name = nm_rva;
    id->FirstThunk = iat_rva;
    *(uint64_t *)(rd + int_rva) = hn_rva;
    *(uint64_t *)(rd + iat_rva) = hn_rva;
    memcpy(rd + hn_rva + 2, "GetLastError", 13);
    memcpy(rd + nm_rva, "KERNEL32.dll", 13);
    IMAGE_BASE_RELOCATION *rb = (IMAGE_BASE_RELOCATION *)(f.data() + reloc_off);
    rb->VirtualAddress = tlsdir_rva;
    rb->SizeOfBlock = 16;
    uint16_t *e = (uint16_t *)(rb + 1);
    for (int i = 0; i < 4; i++) e[i] = (uint16_t)((IMAGE_REL_BASED_DIR64 << 12) | (i * 8));
    return f;
}

// The game's exe: its code reads its thread-local data from TLS slot 0 directly (an exe's TLS index is always 0, so
// the compiler does not read _tls_index). Slot 0 is our exe's, so our exe's TLS block is made big enough (this area in
// our .tls section) and, before the game runs, holds the game's TLS template from offset 0: our template is
// overwritten (threads made later start from it) and so is the slot-0 block of every thread already running.
__attribute__((section(".tls$AAB"), used, aligned(64))) char g_exe_tls_area[0x8000] = {1};
typedef LONG (NTAPI *query_thread_t)(HANDLE, int, void *, ULONG, ULONG *);
struct ThreadBasicInfo { LONG status; void *teb; uint64_t pid, tid; uint64_t affinity; LONG priority, base_priority; };
static bool exe_tls(Image *im, IMAGE_TLS_DIRECTORY64 *td) {
    uint32_t raw = (uint32_t)(td->EndAddressOfRawData - td->StartAddressOfRawData), total = raw + td->SizeOfZeroFill;
    uint8_t *host = (uint8_t *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(host + ((IMAGE_DOS_HEADER *)host)->e_lfanew);
    const IMAGE_DATA_DIRECTORY &hd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (!hd.VirtualAddress) { hlog("tls: our exe has no TLS directory: the game's thread-local data has nowhere to go"); return false; }
    IMAGE_TLS_DIRECTORY64 *ht = (IMAGE_TLS_DIRECTORY64 *)(host + hd.VirtualAddress);
    uint8_t *tpl = (uint8_t *)ht->StartAddressOfRawData;
    uint32_t have = (uint32_t)(ht->EndAddressOfRawData - ht->StartAddressOfRawData) + ht->SizeOfZeroFill;
    uint32_t slot = *(uint32_t *)ht->AddressOfIndex;
    if (have < total || slot != 0) {
        hlog("tls: our exe's TLS block is %u bytes in slot %u; the game needs %u bytes in slot 0", have, slot, total);
        return false;
    }
    DWORD old;
    VirtualProtect(tpl, total, PAGE_READWRITE, &old);
    memcpy(tpl, (const void *)td->StartAddressOfRawData, raw);
    memset(tpl + raw, 0, td->SizeOfZeroFill);
    // the threads already running: their slot-0 blocks
    static query_thread_t q = (query_thread_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
    int fixed = 0, failed = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = {sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
        HANDLE th = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        ThreadBasicInfo bi = {};
        if (th && q && q(th, 0, &bi, sizeof bi, NULL) >= 0 && bi.teb) {
            void **arr = *(void ***)((uint8_t *)bi.teb + 0x58);
            if (arr && arr[0]) { memcpy(arr[0], tpl, total); fixed++; } else failed++;
        } else failed++;
        if (th) CloseHandle(th);
    }
    CloseHandle(snap);
    *(uint32_t *)td->AddressOfIndex = 0;
    hlog("tls: %s: its %u-byte TLS template is our exe's (slot 0, %u bytes); %d running threads given it%s", im->name.c_str(), total, have, fixed,
         failed ? " (some could not be read)" : "");
    return true;
}

bool setup_tls(Image *im) {
    const IMAGE_DATA_DIRECTORY &dd = im->nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (!dd.VirtualAddress) return true;
    IMAGE_TLS_DIRECTORY64 *td = (IMAGE_TLS_DIRECTORY64 *)(im->base + dd.VirtualAddress);
    if (!im->dll) return exe_tls(im, td);
    uint32_t raw = (uint32_t)(td->EndAddressOfRawData - td->StartAddressOfRawData);
    std::vector<uint8_t> dll = tls_dll((const uint8_t *)td->StartAddressOfRawData, raw, td->SizeOfZeroFill);
    CreateDirectoryW((g_dir + L"data\\cache").c_str(), NULL);
    std::string stem = im->name.substr(0, im->name.rfind('.'));
    std::wstring path = g_dir + L"data\\cache\\guardians-tls-" + widen(stem) + L".dll";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { hlog("tls: %s could not be written (error %lu)", narrow(path).c_str(), GetLastError()); return false; }
    DWORD w = 0;
    WriteFile(f, dll.data(), (DWORD)dll.size(), &w, NULL);
    CloseHandle(f);
    HMODULE h = LoadLibraryW(path.c_str());
    if (!h) { hlog("tls: %s did not load (error %lu)", narrow(path).c_str(), GetLastError()); return false; }
    uint32_t index = *(volatile uint32_t *)((uint8_t *)h + TLS_INDEX_RVA);
    {
        const uint64_t *d = (const uint64_t *)((uint8_t *)h + 0x1000);
        void **arr = (void **)__readgsqword(0x58);
        hlog("tls: %s: module %p, directory %llx %llx %llx %llx, index word %08x; this thread's TLS array %p, [index] %p", im->name.c_str(),
             (void *)h, d[0], d[1], d[2], d[3], index, (void *)arr, arr ? arr[index] : NULL);
    }
    *(uint32_t *)td->AddressOfIndex = index;
    if (td->AddressOfCallBacks && *(uint64_t *)td->AddressOfCallBacks)
        hlog("tls: %s has TLS callbacks (not run yet)", im->name.c_str());
    hlog("tls: %s: template %u bytes + %u zero, slot %u", im->name.c_str(), raw, td->SizeOfZeroFill, index);
    return true;
}
