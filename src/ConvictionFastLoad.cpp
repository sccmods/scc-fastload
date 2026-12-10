// ConvictionFastLoad - faster LZX page decompression for Splinter Cell: Conviction map loads.
//
// Every LEAD archive (UMDS\*.umd, *.ass, menu/loc .umd) is stored as 128 KB pages of XMem LZX.
// FPackArchiveReader decodes each page on the loading thread through FXCompressHelper::Decompress
// (0x456EDA), which calls XMemDecompress (0xD7086D) from exactly one place (0x456EF3). This mod
// points that call at src/lzx.h, a decoder that produces byte-identical output (checked against
// the game's XMemDecompress on all 55,977 pages of the retail archives, tests/bench.cpp) about
// 1.2-1.4x faster. Anything it is unsure about goes to the game's own decoder.
//
// It also logs, per load, how many pages were decoded and how long decoding took, so the gain can
// be measured in game (Enabled=0 logs the vanilla decoder's time for comparison).
//
// Addresses above are retail 1.04. The Ubisoft Connect 2015 rebuild has the same code at
// FXCompressHelper::Decompress 0x4576D0, call 0x4576E9, XMemDecompress 0xD7051D. Any other exe:
// nothing is patched.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <share.h>
#include <string.h>
#include <stdint.h>
#include "scc.h"  // scc::GameBuild only
#include "lzx.h"

namespace {

typedef HRESULT(__stdcall* XMemDecompressFn)(void* ctx, void* dst, SIZE_T* dstSize, const void* src, SIZE_T srcSize);

uint32_t kCallSite = 0x456EF3;                // call XMemDecompress in FXCompressHelper::Decompress
uint32_t kXMemDecompress = 0xD7086D;          // retail; Ubisoft Connect values set in DllMain
const uint8_t kCallerBytes[] = {               // 0x456EE9..0x456EF3: lea eax,[ebp+14h]; push eax;
    0x8D, 0x45, 0x14, 0x50, 0xFF, 0x75, 0x10,  //   push [ebp+10h]; push [ecx+8]
    0xFF, 0x71, 0x08,
};
const uint8_t kXMemBytes[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x55, 0x08, 0x8B, 0x4A, 0x04, 0x49 };

HMODULE g_self;
FILE* g_log;
XMemDecompressFn g_orig = (XMemDecompressFn)kXMemDecompress;
DWORD g_tls = TLS_OUT_OF_INDEXES;

struct Cfg {
    int enabled = 1;    // 0 = game decoder (still timed)
    int verify = 0;     // 1 = run both decoders, compare, keep the game's output on a difference
    int log = 1;
    int loadStats = 1;  // log a line per load burst
    int burstGapMs = 1500;
} g_cfg;

void Log(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME st; GetLocalTime(&st);
    char line[1024];
    int n = sprintf_s(line, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt); vsprintf_s(line + n, sizeof(line) - n, fmt, ap); va_end(ap);
    fputs(line, g_log); fputc('\n', g_log); fflush(g_log);
}

// ---- statistics ------------------------------------------------------------------------------
// Updated by the decoding thread(s) with interlocked ops; read by the reporter thread.
volatile LONG g_pages, g_fallbacks, g_mismatches, g_threadsSeen;
volatile LONG64 g_bytesIn, g_bytesOut, g_ticks, g_firstTick, g_lastTick;
volatile LONG64 g_totPages, g_totTicks, g_totOut;
volatile DWORD g_lastThread;
LONG64 g_qpf;

inline LONG64 Qpc() { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart; }
inline double Ms(LONG64 t) { return (double)t * 1000.0 / (double)g_qpf; }

void Account(LONG64 t0, LONG64 t1, SIZE_T in, SIZE_T out) {
    InterlockedIncrement(&g_pages);
    InterlockedAdd64(&g_bytesIn, (LONG64)in);
    InterlockedAdd64(&g_bytesOut, (LONG64)out);
    InterlockedAdd64(&g_ticks, t1 - t0);
    InterlockedCompareExchange64(&g_firstTick, t0, 0);
    InterlockedExchange64(&g_lastTick, t1);
    DWORD tid = GetCurrentThreadId();
    if (InterlockedExchange((volatile LONG*)&g_lastThread, (LONG)tid) != (LONG)tid) InterlockedIncrement(&g_threadsSeen);
}

DWORD WINAPI Reporter(LPVOID) {
    for (;;) {
        Sleep(250);
        LONG64 last = g_lastTick;
        if (!g_pages || !last) continue;
        if (Ms(Qpc() - last) < g_cfg.burstGapMs) continue;
        // a load burst has ended: take the counters
        LONG pages = InterlockedExchange(&g_pages, 0);
        LONG64 in = InterlockedExchange64(&g_bytesIn, 0), out = InterlockedExchange64(&g_bytesOut, 0);
        LONG64 ticks = InterlockedExchange64(&g_ticks, 0);
        LONG64 first = InterlockedExchange64(&g_firstTick, 0);
        LONG64 end = InterlockedExchange64(&g_lastTick, 0);
        LONG fb = InterlockedExchange(&g_fallbacks, 0), mm = InterlockedExchange(&g_mismatches, 0);
        LONG th = InterlockedExchange(&g_threadsSeen, 0);
        InterlockedAdd64(&g_totPages, pages); InterlockedAdd64(&g_totTicks, ticks); InterlockedAdd64(&g_totOut, out);
        if (!g_cfg.loadStats) continue;
        double dec = Ms(ticks), span = Ms(end - first);
        Log("load: %ld pages, %.1f MB -> %.1f MB, decode %.0f ms (%s, %.0f MB/s) over %.0f ms%s%s",
            pages, in / 1e6, out / 1e6, dec, g_cfg.enabled ? "fast" : "game decoder",
            dec > 0 ? out / 1e6 / (dec / 1000.0) : 0.0, span,
            th > 1 ? ", several threads" : "", "");
        if (fb) Log("  %ld page(s) went to the game decoder", fb);
        if (mm) Log("  VERIFY: %ld page(s) differed from the game decoder (game output kept)", mm);
    }
}

// ---- the hook --------------------------------------------------------------------------------
struct ThreadData {
    lzx::State st;
    uint8_t* verifyBuf;
    SIZE_T verifyCap;
};

// One block per thread that decodes pages, never freed: DllMain calls DisableThreadLibraryCalls,
// so there is no DLL_THREAD_DETACH to free it in. Pages are decoded on the loading thread, so in
// practice only one or two blocks are ever made.
ThreadData* Tls() {
    ThreadData* t = (ThreadData*)TlsGetValue(g_tls);
    if (!t) {
        t = (ThreadData*)VirtualAlloc(nullptr, sizeof(ThreadData), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (t) TlsSetValue(g_tls, t);
    }
    return t;
}

HRESULT __stdcall HookXMemDecompress(void* ctx, void* dst, SIZE_T* dstSize, const void* src, SIZE_T srcSize) {
    LONG64 t0 = Qpc();
    if (!g_cfg.enabled || !dst || !dstSize || !src) {
        HRESULT hr = g_orig(ctx, dst, dstSize, src, srcSize);
        Account(t0, Qpc(), srcSize, hr == 0 ? *dstSize : 0);
        return hr;
    }
    ThreadData* t = Tls();
    lzx::Result res{};
    SIZE_T cap = *dstSize;
    // The context must be the FXCompressHelper decompression context (type 1 = decompressor),
    // which XMemDecompress itself checks before decoding.
    bool ok = t && ctx && ((const uint32_t*)ctx)[1] == 1 &&
              lzx::Decode(t->st, (const uint8_t*)src, srcSize, (uint8_t*)dst, cap, nullptr, &res);
    if (!ok) {
        InterlockedIncrement(&g_fallbacks);
        HRESULT hr = g_orig(ctx, dst, dstSize, src, srcSize);
        Account(t0, Qpc(), srcSize, hr == 0 ? *dstSize : 0);
        return hr;
    }
    if (g_cfg.verify) {
        if (t->verifyCap < cap) {
            if (t->verifyBuf) VirtualFree(t->verifyBuf, 0, MEM_RELEASE);
            t->verifyBuf = (uint8_t*)VirtualAlloc(nullptr, cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            t->verifyCap = t->verifyBuf ? cap : 0;
        }
        if (t->verifyBuf) {
            SIZE_T gs = cap;
            HRESULT hr = g_orig(ctx, t->verifyBuf, &gs, src, srcSize);
            if (hr != 0 || gs != res.written || memcmp(t->verifyBuf, dst, gs) != 0) {
                if (InterlockedIncrement(&g_mismatches) <= 5)
                    Log("VERIFY: page src %p len %u: game hr %08X %u bytes, fast %u bytes",
                        src, (unsigned)srcSize, (unsigned)hr, (unsigned)gs, res.written);
                if (hr == 0) memcpy(dst, t->verifyBuf, gs);
                *dstSize = gs;
                Account(t0, Qpc(), srcSize, gs);
                return hr;
            }
        }
    }
    *dstSize = res.written;
    Account(t0, Qpc(), srcSize, res.written);
    return 0;   // S_OK
}

// ---- install ---------------------------------------------------------------------------------
bool Install() {
    const uint8_t* site = (const uint8_t*)(uintptr_t)kCallSite;
    if (memcmp(site - sizeof(kCallerBytes), kCallerBytes, sizeof(kCallerBytes)) != 0 || site[0] != 0xE8) {
        Log("call site 0x%08X: bytes differ, not patched", kCallSite);
        return false;
    }
    int32_t rel; memcpy(&rel, site + 1, 4);
    uint32_t target = kCallSite + 5 + rel;
    if (target != kXMemDecompress || memcmp((void*)(uintptr_t)kXMemDecompress, kXMemBytes, sizeof(kXMemBytes)) != 0) {
        Log("call site 0x%08X calls 0x%08X (expected XMemDecompress 0x%08X), not patched", kCallSite, target, kXMemDecompress);
        return false;
    }
    DWORD old;
    if (!VirtualProtect((void*)(uintptr_t)(kCallSite + 1), 4, PAGE_EXECUTE_READWRITE, &old)) {
        Log("VirtualProtect failed (%lu)", GetLastError());
        return false;
    }
    int32_t nrel = (int32_t)((uint32_t)(uintptr_t)&HookXMemDecompress - (kCallSite + 5));
    memcpy((void*)(uintptr_t)(kCallSite + 1), &nrel, 4);
    VirtualProtect((void*)(uintptr_t)(kCallSite + 1), 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)(uintptr_t)kCallSite, 5);
    return true;
}

void LoadConfig() {
    char path[MAX_PATH];
    GetModuleFileNameA(g_self, path, MAX_PATH);
    char ini[MAX_PATH];
    strcpy_s(ini, path);
    if (char* dot = strrchr(ini, '.')) strcpy_s(dot, ini + MAX_PATH - dot, ".ini");
    g_cfg.enabled = GetPrivateProfileIntA("MAIN", "Enabled", g_cfg.enabled, ini);
    g_cfg.verify = GetPrivateProfileIntA("MAIN", "Verify", g_cfg.verify, ini);
    g_cfg.log = GetPrivateProfileIntA("MAIN", "Log", g_cfg.log, ini);
    g_cfg.loadStats = GetPrivateProfileIntA("MAIN", "LoadStats", g_cfg.loadStats, ini);
    g_cfg.burstGapMs = GetPrivateProfileIntA("MAIN", "BurstGapMs", g_cfg.burstGapMs, ini);
    if (g_cfg.burstGapMs < 250) g_cfg.burstGapMs = 250;
    if (g_cfg.log) {
        char lp[MAX_PATH];                       // logs go in scripts\.log
        strcpy_s(lp, path);
        if (char* s = strrchr(lp, '\\')) s[1] = 0;
        strcat_s(lp, ".log");
        CreateDirectoryA(lp, nullptr);
        strcat_s(lp, "\\ConvictionFastLoad.log");
        g_log = _fsopen(lp, "w", _SH_DENYWR);
    }
}

// Conviction_game.exe has a fixed base, so its header is at 0x400000 (in the game, and in
// tests/bench.cpp, which maps the exe image there to run this hook outside the game).
bool IsGameExe() {
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void*)0x400000, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) return false;
    auto* dos = (const IMAGE_DOS_HEADER*)0x400000;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = (const IMAGE_NT_HEADERS32*)(0x400000 + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.ImageBase == 0x400000 &&
           scc::GameBuild() != scc::BUILD_UNKNOWN;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        LoadConfig();
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpf = f.QuadPart;
        Log("ConvictionFastLoad 1: Enabled=%d Verify=%d LoadStats=%d", g_cfg.enabled, g_cfg.verify, g_cfg.loadStats);
        if (!IsGameExe()) { Log("not a known Conviction_game.exe build, nothing patched"); return TRUE; }
        Log("game build: %s", scc::BuildName(scc::GameBuild()));
        if (scc::UbiLayout()) {
            kCallSite = scc::VA(0, 0x4576E9);
            kXMemDecompress = scc::VA(0, 0xD7051D);
            g_orig = (XMemDecompressFn)kXMemDecompress;
        }
        g_tls = TlsAlloc();
        if (g_tls == TLS_OUT_OF_INDEXES) { Log("TlsAlloc failed, nothing patched"); return TRUE; }
        if (Install())
            Log("XMemDecompress call at 0x%08X -> %s decoder", kCallSite, g_cfg.enabled ? "fast" : "game (timed)");
        if (g_cfg.loadStats) CloseHandle(CreateThread(nullptr, 0, Reporter, nullptr, 0, nullptr));
    }
    return TRUE;
}
