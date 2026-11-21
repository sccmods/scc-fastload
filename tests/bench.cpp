// bench.cpp - compares src/lzx.h with the game's own XMemDecompress on real archive pages.
//
// Maps Conviction_game.exe at its fixed base (0x400000; the exe has no relocations), resolves only
// its KERNEL32 imports (all the XMem code uses), then for every LZX page listed in the index file
// (tools/page_index.py) decodes with both and compares the bytes. Prints throughput of each.
//
// usage: bench.exe <game exe> <index> [maxArchives] [repeat] [asi]
// With [asi], the built ConvictionFastLoad.asi is loaded (it patches the mapped image) and "mine"
// goes through the game's FXCompressHelper::Decompress (0x456EDA) and the patched call instead of
// calling lzx.h directly - an end-to-end test of the hook.
// The exe may be retail 1.04 or the Ubisoft Connect 2015 rebuild (picked by its timestamp; the
// addresses here are retail, kUbi has the other build's).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include <string>
#define LZX_STATS
#include "../src/lzx.h"

typedef HRESULT(__stdcall* CreateCtxFn)(int type, void* params, DWORD flags, void** ctx);
typedef HRESULT(__stdcall* DecompressFn)(void* ctx, void* dst, SIZE_T* dstSize, const void* src, SIZE_T srcSize);

static void __cdecl MissingImport() {
    fprintf(stderr, "game code called an unresolved import\n");
    ExitProcess(3);
}

static bool MapGame(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> file;
    fseek(f, 0, SEEK_END); file.resize(ftell(f)); fseek(f, 0, SEEK_SET);
    fread(file.data(), 1, file.size(), f); fclose(f);
    auto* dos = (IMAGE_DOS_HEADER*)file.data();
    auto* nt = (IMAGE_NT_HEADERS32*)(file.data() + dos->e_lfanew);
    uint32_t base = nt->OptionalHeader.ImageBase, size = nt->OptionalHeader.SizeOfImage;
    // the parent process reserved this range before the child started (see main)
    uint8_t* img = (uint8_t*)VirtualAlloc((void*)(uintptr_t)base, size, MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (img != (uint8_t*)(uintptr_t)base) {
        fprintf(stderr, "cannot map at %08X (error %lu)\n", base, GetLastError());
        for (uint8_t* q = (uint8_t*)(uintptr_t)base; q < (uint8_t*)(uintptr_t)(base + size);) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery(q, &mi, sizeof(mi))) break;
            if (mi.State != MEM_FREE) {
                char name[MAX_PATH] = "";
                GetModuleFileNameA((HMODULE)mi.AllocationBase, name, MAX_PATH);
                fprintf(stderr, "  %p +%zx state %lx type %lx alloc %p %s\n", mi.BaseAddress, mi.RegionSize,
                        mi.State, mi.Type, mi.AllocationBase, name);
            }
            q = (uint8_t*)mi.BaseAddress + mi.RegionSize;
        }
        return false;
    }
    memcpy(img, file.data(), nt->OptionalHeader.SizeOfHeaders);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        uint32_t n = sec[i].SizeOfRawData;
        if (n > sec[i].Misc.VirtualSize && sec[i].Misc.VirtualSize) n = sec[i].Misc.VirtualSize;
        memcpy(img + sec[i].VirtualAddress, file.data() + sec[i].PointerToRawData, n);
    }
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    int resolved = 0, stubbed = 0;
    for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)(img + dir.VirtualAddress); d->Name; d++) {
        bool isK32 = _stricmp((char*)img + d->Name, "KERNEL32.dll") == 0;
        auto* thunk = (IMAGE_THUNK_DATA32*)(img + d->FirstThunk);
        auto* orig = (IMAGE_THUNK_DATA32*)(img + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        for (; orig->u1.AddressOfData; thunk++, orig++) {
            void* fn = nullptr;
            if (isK32 && !(orig->u1.Ordinal & IMAGE_ORDINAL_FLAG32)) {
                auto* ibn = (IMAGE_IMPORT_BY_NAME*)(img + orig->u1.AddressOfData);
                fn = (void*)GetProcAddress(k32, (char*)ibn->Name);
            }
            if (fn) resolved++; else { fn = (void*)&MissingImport; stubbed++; }
            thunk->u1.Function = (DWORD)(uintptr_t)fn;
        }
    }
    printf("mapped %s at %08X (%u KB), %d kernel32 imports, %d stubbed\n", path, base, size / 1024, resolved, stubbed);
    return true;
}

// XMemCreateDecompressionContext, XMemDecompress, FXCompressHelper vtable, its Decompress and the
// XMemDecompress call inside it.
struct GameAddrs { uint32_t create, xdec, helperVt, helperDecompress, callSite; };
static const GameAddrs kRetail = {0xD70930, 0xD7086D, 0xF4406C, 0x456EDA, 0x456EF3};
static const GameAddrs kUbi = {0xD705E0, 0xD7051D, 0xF440A4, 0x4576D0, 0x4576E9};

// Picks the table by the mapped exe's timestamp (retail 0x4BF6EA5E, Ubisoft Connect 0x55DC9376).
static const GameAddrs* Addrs() {
    auto* nt = (IMAGE_NT_HEADERS32*)(0x400000 + ((IMAGE_DOS_HEADER*)0x400000)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp == 0x4BF6EA5E) return &kRetail;
    if (nt->FileHeader.TimeDateStamp == 0x55DC9376) return &kUbi;
    return nullptr;
}

struct Page { uint32_t off, len, flags, expected; };
struct Archive { std::string path; std::vector<Page> pages; };

static double Now() {
    static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart;
}

// Process start-up fills the low address space, so the game image range is reserved from outside:
// the bench restarts itself suspended, reserves 0x400000.. in the child, then lets it run.
static int RunChild() {
    const uint32_t kBase = 0x400000, kSize = 0x1122000;   // ImageBase / the larger SizeOfImage (Ubisoft Connect)
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string cmd = GetCommandLineA();
    cmd += " --child";
    STARTUPINFOA si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(exe, &cmd[0], nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        fprintf(stderr, "CreateProcess failed %lu\n", GetLastError());
        return 1;
    }
    if (!VirtualAllocEx(pi.hProcess, (void*)(uintptr_t)kBase, kSize, MEM_RESERVE, PAGE_EXECUTE_READWRITE))
        fprintf(stderr, "reserve in child failed %lu\n", GetLastError());
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    return (int)code;
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: bench <exe> <index> [maxArchives] [repeat]\n"); return 2; }
    if (strcmp(argv[argc - 1], "--child") != 0) return RunChild();
    argc--;
    if (!MapGame(argv[1])) return 1;
    int maxArch = argc > 3 ? atoi(argv[3]) : 1 << 30;
    int repeat = argc > 4 ? atoi(argv[4]) : 1;
    const GameAddrs* ga = Addrs();
    if (!ga) { fprintf(stderr, "unknown Conviction_game.exe build\n"); return 1; }
    printf("build: %s\n", ga == &kUbi ? "Ubisoft Connect 2015" : "retail 1.04");
    auto create = (CreateCtxFn)(uintptr_t)ga->create;
    auto xdec = (DecompressFn)(uintptr_t)ga->xdec;
    const uint8_t want[6] = {0x55, 0x8B, 0xEC, 0x8B, 0x55, 0x08};
    if (memcmp((void*)(uintptr_t)ga->xdec, want, 6) != 0) { fprintf(stderr, "XMemDecompress bytes differ\n"); return 1; }
    void* ctx = nullptr;
    HRESULT hr = create(0, nullptr, 0, &ctx);
    if (hr != 0) { fprintf(stderr, "XMemCreateDecompressionContext failed %08X\n", (unsigned)hr); return 1; }

    // FXCompressHelper as the game lays it out: vtable, is-compressor flag, XMem context
    struct Helper { void* vt; int isCompressor; void* ctx; } helper = { (void*)(uintptr_t)ga->helperVt, 0, ctx };
    typedef uint32_t(__fastcall* HelperDecompress)(Helper* self, void* edx, const void* src, uint32_t srcLen, void* dst, uint32_t cap);
    auto helperDecompress = (HelperDecompress)(uintptr_t)ga->helperDecompress;
    const char* asi = argc > 5 ? argv[5] : nullptr;
    if (asi) {
        HMODULE m = LoadLibraryA(asi);
        printf("loaded %s: %p\n", asi, (void*)m);
        if (!m) return 1;
        int32_t rel; memcpy(&rel, (void*)(uintptr_t)(ga->callSite + 1), 4);
        printf("call at 0x%08X now -> %08X\n", (unsigned)ga->callSite, (unsigned)(ga->callSite + 5 + rel));
        if (ga->callSite + 5 + rel == ga->xdec) { fprintf(stderr, "hook not installed\n"); return 1; }
    }

    std::vector<Archive> arcs;
    {
        FILE* f = fopen(argv[2], "rb");
        if (!f) { fprintf(stderr, "no index\n"); return 1; }
        uint32_t n;
        while (fread(&n, 4, 1, f) == 1) {
            Archive a; a.path.resize(n); fread(&a.path[0], 1, n, f);
            uint32_t c; fread(&c, 4, 1, f); a.pages.resize(c);
            if (c) fread(a.pages.data(), sizeof(Page), c, f);
            arcs.push_back(std::move(a));
        }
        fclose(f);
    }

    static lzx::State st;
    std::vector<uint8_t> a(1 << 20), b(1 << 20), scratch(1 << 20);
    uint64_t pages = 0, bytesOut = 0, bytesIn = 0, mismatch = 0, fallback = 0, gameFail = 0, e8 = 0;
    double tGame = 0, tMine = 0;
    int done = 0;
    for (auto& ar : arcs) {
        if (done++ >= maxArch) break;
        if (ar.pages.empty()) continue;
        FILE* f = fopen(ar.path.c_str(), "rb");
        if (!f) { printf("cannot open %s\n", ar.path.c_str()); continue; }
        _fseeki64(f, 0, SEEK_END); size_t fs = (size_t)_ftelli64(f); _fseeki64(f, 0, SEEK_SET);
        std::vector<uint8_t> raw(fs); fread(raw.data(), 1, fs, f); fclose(f);
        uint64_t am = 0, af = 0, ag = 0;
        double g0 = 0, m0 = 0;
        for (auto& p : ar.pages) {
            if ((uint64_t)p.off + p.len > fs || p.expected > a.size()) { af++; continue; }
            const uint8_t* src = raw.data() + p.off;
            SIZE_T gs = 0; HRESULT ghr = 0;
            double t0 = Now();
            for (int r = 0; r < repeat; r++) { gs = p.expected; ghr = xdec(ctx, a.data(), &gs, src, p.len); }
            double t1 = Now();
            lzx::Result res{}; bool ok = false;
            if (asi) {
                for (int r = 0; r < repeat; r++) {
                    res.written = helperDecompress(&helper, nullptr, src, p.len, b.data(), p.expected);
                    ok = res.written != 0;
                }
            } else {
                for (int r = 0; r < repeat; r++) ok = lzx::Decode(st, src, p.len, b.data(), p.expected, scratch.data(), &res);
            }
            double t2 = Now();
            g0 += t1 - t0; m0 += t2 - t1;
            pages++; bytesIn += p.len; bytesOut += p.expected;
            if (ghr != 0) { ag++; continue; }
            if (!ok) { af++; if (af <= 3) printf("  fallback: %s page @%08X len %u (lzx.h line %d)\n", ar.path.c_str(), p.off, p.len, lzx::g_failLine); continue; }
            if (res.e8) e8++;
            if (res.written != gs || memcmp(a.data(), b.data(), gs) != 0) {
                am++;
                if (am <= 3) {
                    size_t i = 0; while (i < gs && a[i] == b[i]) i++;
                    printf("  MISMATCH %s page @%08X: game %u bytes, mine %u, first diff at %u\n",
                           ar.path.c_str(), p.off, (unsigned)gs, res.written, (unsigned)i);
                }
            }
        }
        mismatch += am; fallback += af; gameFail += ag;
        tGame += g0; tMine += m0;
        const char* name = strrchr(ar.path.c_str(), '/'); name = name ? name + 1 : ar.path.c_str();
        double mb = 0; for (auto& p : ar.pages) mb += p.expected; mb = mb * repeat / 1e6;
        printf("%-34s %5zu pages  game %6.0f ms (%4.0f MB/s)  mine %6.0f ms (%4.0f MB/s)  x%.2f  mism %llu fb %llu gfail %llu\n",
               name, ar.pages.size(), g0 * 1000, mb / g0, m0 * 1000, mb / m0, g0 / m0,
               (unsigned long long)am, (unsigned long long)af, (unsigned long long)ag);
    }
    double mbOut = (double)bytesOut * repeat / 1e6;
    printf("\nTOTAL %llu pages, %.0f MB in -> %.0f MB out\n", (unsigned long long)pages, bytesIn / 1e6, bytesOut / 1e6);
    printf("game XMemDecompress %.2f s (%.0f MB/s), lzx.h %.2f s (%.0f MB/s), speedup x%.2f\n",
           tGame, mbOut / tGame, tMine, mbOut / tMine, tGame / tMine);
    printf("mismatches %llu, fallbacks %llu, game failures %llu, E8 pages %llu\n",
           (unsigned long long)mismatch, (unsigned long long)fallback, (unsigned long long)gameFail, (unsigned long long)e8);
    {
        auto& z = lzx::g_stats;
        printf("stats (x%d): frames %llu, blocks V %llu A %llu U %llu, literals %llu, matches %llu (%.1f MB, avg %.1f), raw %.1f MB, slow-path %llu\n",
               repeat, (unsigned long long)z.frames, (unsigned long long)z.blocks[1], (unsigned long long)z.blocks[2], (unsigned long long)z.blocks[3],
               (unsigned long long)z.lit, (unsigned long long)z.match, z.matchBytes / 1e6, z.match ? (double)z.matchBytes / z.match : 0.0,
               z.rawBytes / 1e6, (unsigned long long)z.slow);
    }
    return mismatch ? 1 : 0;
}
