// PhysXLoader.dll shim for CellFactor: Revolution (AGEIA PhysX SDK 2.6.4)
//
// CellFactor refuses to run its physics content unless an AGEIA PhysX PPU is
// present: Engine.dll's NxPhysics::IsPhysXHardwareInstalled_CHECK creates a
// 2.6.4 SDK and tries to create a HARDWARE scene (NxSceneDesc.simType = 1).
// NVIDIA's legacy 2.6.4 runtime has no PPU (and no GPU path for 2.6.x), so that
// fails and the game locks the PhysX levels / features.
//
// This shim sits between the game and the original AGEIA loader
// (renamed real_PhysXLoader.dll), which loads NVIDIA's
// PhysX\Engine\v2.6.4\PhysXCore.dll. It:
//   * turns every hardware scene request into a software (CPU) scene,
//   * clears NX_FF_HARDWARE on fluids and NX_CLF_HARDWARE on cloth so they use
//     2.6.4's software fluid / cloth solvers,
//   * reports a PPU from getHWVersion()/getNbPPUs() to callers outside PhysXCore.
//
// Offsets / vtable slots were reverse-engineered from NVIDIA PhysXCore 2.6.4
// (PhysX System Software, file dated 2013-06-04) and the game's Engine.dll:
//   NxPhysicsSDK vtable: [4] createScene, [23] getHWVersion, [24] getNbPPUs
//   NxScene vtable:      [90] createFluid, [99] createCloth
//   NxSceneDesc.simType  @ 0x30   (0 = SW, 1 = HW)
//   NxFluidDesc.flags    @ 0x104  (NX_FF_HARDWARE  = 0x10)
//   NxClothDesc.flags    @ 0xE8   (NX_CLF_HARDWARE = 0x2000)

#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <tlhelp32.h>
#pragma comment(lib, "advapi32.lib")   /* v4.1 built-in loader: registry */

#ifdef HAVE_BRIDGE284
#define SHIM_VERSION "CellFactor PhysX shim v4.1 (GPU fluids)"
#else
#define SHIM_VERSION "CellFactor PhysX shim v4.1 (CPU only build)"
#endif

// ---------------------------------------------------------------- config/log
static HMODULE g_self, g_real, g_core;
static char    g_corePath[MAX_PATH];
static FILE*   g_log;
static CRITICAL_SECTION g_logCs;
static char    g_dir[MAX_PATH];

static int g_cfgLog          = 1;
static int g_cfgFakeHardware = 1;
static int g_cfgForceSW      = 1;
static int g_cfgForceSlots   = 0;  // patch slots even if the PhysXCore build is unknown
static int g_cfgPerfLog      = 0;  // log physics step timings every 5 s
static int g_cfgClothSelfCol = 1;  // 0 = strip NX_CLF_SELFCOLLISION from cloth (big CPU saving)
static int g_cfgClothPressure = 1; // 0 = strip NX_CLF_PRESSURE
static int g_cfgFluidMax     = 0;  // >0 = cap NxFluidDesc.maxParticles (+0x3C)
static int g_cfgProfile      = 0;  // 1 = sample PhysXCore hot spots, dump them for slow windows
static float g_cfgFluidMotion = 3; // >0 = cap NxFluidDesc.motionLimitMultiplier (+0x4C)
static int g_cfgFluidDynCol  = 2;  // 0 = static-only collision for all fluids, 2 = only for motion-capped fluids (+0x88 bit 2)
static int g_cfgGpu          = 1;  // run fluids on an NVIDIA GPU through PhysX 2.8.4 (bridge284.cpp / mirror264.cpp)
static int g_cfgFluidTrace   = 0;  // diagnostics: count calls on the game's NxFluid / NxFluidEmitter objects

static void Log(const char* fmt, ...)
{
    if (!g_cfgLog) return;
    EnterCriticalSection(&g_logCs);
    if (!g_log) {
        char p[MAX_PATH];
        _snprintf(p, MAX_PATH, "%sphysx_shim.log", g_dir);
        g_log = fopen(p, "w");
    }
    if (g_log) {
        SYSTEMTIME t; GetLocalTime(&t);
        fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
        fputc('\n', g_log);
        fflush(g_log);
    }
    LeaveCriticalSection(&g_logCs);
}

static void LoadConfig()
{
    char ini[MAX_PATH];
    _snprintf(ini, MAX_PATH, "%sPhysXShim.ini", g_dir);
    if (GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = fopen(ini, "w");
        if (f) {
            fputs("; CellFactor: Revolution PhysX shim settings\n"
                  "[Shim]\n"
                  "; 1 = tell the game a PhysX accelerator is present (unlocks PhysX levels/features)\n"
                  "FakeHardware=1\n"
                  "; 1 = run hardware scenes, fluids and cloth on the CPU (required without a real AGEIA PPU)\n"
                  "ForceSoftware=1\n"
                  "; 1 = write physx_shim.log next to this file\n"
                  "Log=1\n"
                  "; 1 = patch even if PhysXCore 2.6.4 is an unrecognised build (unsafe)\n"
                  "ForceSlots=0\n"
                  "\n"
                  "; --- GPU fluids -------------------------------------------------------------\n"
                  "; 1 = run fluids on an NVIDIA GPU through NVIDIA's PhysX 2.8.4 runtime (needs a\n"
                  ";     GeForce that runs 32-bit GPU PhysX, with the PhysX processor set to the GPU).\n"
                  ";     Fluids then keep their original settings; the CPU caps below don't apply.\n"
                  ";     If the GPU path isn't available, a fluid falls back to the CPU automatically.\n"
                  "; 0 = run fluids on the CPU (v3 behaviour).\n"
                  "GpuFluids=1\n"
                  "\n"
                  "; --- CPU performance (fluids on the CPU) -----------------------------------\n"
                  "; Cap on a fluid's motionLimitMultiplier. The CPU fluid path builds collision\n"
                  "; geometry for the whole region a particle could reach in one step, so fluids\n"
                  "; authored with big limits (Eastern Weapons' silo trap = 7) crawl at 3-10 fps.\n"
                  "; 0 = off (original behaviour).\n"
                  "FluidMaxMotionLimit=3\n"
                  "; Fluid-vs-moving-object collision (debris, ragdolls) is the other big CPU cost:\n"
                  "; 1 = keep for all fluids, 0 = static level geometry only for all fluids,\n"
                  "; 2 = static only for the fluids FluidMaxMotionLimit had to cap (silo trap).\n"
                  "FluidDynamicCollision=2\n"
                  "; >0 = cap each fluid's maxParticles. 0 = off.\n"
                  "FluidMaxParticles=0\n"
                  "; 0 = turn off cloth self-collision / pressure (inflatable cloth). Saves CPU.\n"
                  "ClothSelfCollision=1\n"
                  "ClothPressure=1\n"
                  "\n"
                  "; --- diagnostics -----------------------------------------------------------\n"
                  "; 1 = log physics fps / step time every 5 s\n"
                  "PerfLog=0\n"
                  "; 1 = sample PhysXCore hot spots and log them for slow windows (adds overhead)\n"
                  "Profile=0\n", f);
            fclose(f);
        }
    }
    g_cfgFakeHardware = GetPrivateProfileIntA("Shim", "FakeHardware", 1, ini);
    g_cfgForceSW      = GetPrivateProfileIntA("Shim", "ForceSoftware", 1, ini);
    g_cfgLog          = GetPrivateProfileIntA("Shim", "Log", 1, ini);
    g_cfgForceSlots   = GetPrivateProfileIntA("Shim", "ForceSlots", 0, ini);
    g_cfgPerfLog      = GetPrivateProfileIntA("Shim", "PerfLog", 0, ini);
    g_cfgClothSelfCol = GetPrivateProfileIntA("Shim", "ClothSelfCollision", 1, ini);
    g_cfgClothPressure= GetPrivateProfileIntA("Shim", "ClothPressure", 1, ini);
    g_cfgProfile      = GetPrivateProfileIntA("Shim", "Profile", 0, ini);
    g_cfgFluidMax     = GetPrivateProfileIntA("Shim", "FluidMaxParticles", 0, ini);
    g_cfgFluidDynCol  = GetPrivateProfileIntA("Shim", "FluidDynamicCollision", 2, ini);
    { char b[32]; GetPrivateProfileStringA("Shim", "FluidMaxMotionLimit", "3", b, sizeof b, ini); g_cfgFluidMotion = (float)atof(b); }
#ifdef HAVE_BRIDGE284
    g_cfgGpu          = GetPrivateProfileIntA("Shim", "GpuFluids", 1, ini);
    g_cfgFluidTrace   = GetPrivateProfileIntA("Shim", "FluidTrace", 0, ini);
#else
    g_cfgGpu          = 0;
#endif
}

// ---------------------------------------------------------------- helpers
static bool InModule(HMODULE m, const void* p)
{
    if (!m || !p) return false;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)m;
    IMAGE_NT_HEADERS* nt  = (IMAGE_NT_HEADERS*)((BYTE*)m + dos->e_lfanew);
    return (BYTE*)p >= (BYTE*)m && (BYTE*)p < (BYTE*)m + nt->OptionalHeader.SizeOfImage;
}

static DWORD Rva(const void* p) { return (DWORD)((BYTE*)p - (BYTE*)g_core); }

// Returns true if the slot now points at the hook. A slot that already holds the
// hook is left alone (its saved original stays valid). The engine releases its
// first SDK, which unloads PhysXCore; the next SDK comes from a freshly mapped
// PhysXCore with pristine vtables, so every new SDK/scene is re-checked.
static bool PatchSlot(void** vtbl, int idx, void* hook, void** orig)
{
    if (vtbl[idx] == hook) return false;
    DWORD old;
    if (!VirtualProtect(&vtbl[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *orig = vtbl[idx];
    vtbl[idx] = hook;
    VirtualProtect(&vtbl[idx], sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), &vtbl[idx], sizeof(void*));
    return true;
}

// Expected function RVAs inside NVIDIA PhysXCore 2.6.4 (image base 0x10000000).
enum { RVA_CREATESCENE = 0x147FB0, RVA_GETHWVERSION = 0x146880, RVA_GETNBPPUS = 0x1468A0,
       RVA_CREATEFLUID = 0x159420, RVA_CREATECLOTH  = 0x15AE00,
       RVA_SIMULATE    = 0x152C20, RVA_FETCHRESULTS = 0x1584B0 };

static bool SlotOk(void** vtbl, int idx, DWORD rva, const char* name)
{
    void* fn = vtbl[idx];
    if (!InModule(g_core, fn)) { Log("  slot %d (%s) -> %p is outside PhysXCore, not patched", idx, name, fn); return false; }
    if (Rva(fn) != rva) {
        Log("  slot %d (%s) RVA 0x%X != expected 0x%X (unknown PhysXCore build)%s",
            idx, name, Rva(fn), rva, g_cfgForceSlots ? " - patching anyway (ForceSlots=1)" : ", not patched");
        return g_cfgForceSlots != 0;
    }
    return true;
}

// ---------------------------------------------------------------- scene hooks
typedef void* (__fastcall *Fn1)(void* self, void* edx, void* arg);
typedef unsigned (__fastcall *Fn0)(void* self, void* edx);

static Fn1 o_createFluid, o_createCloth, o_createScene;
static Fn0 o_getHWVersion, o_getNbPPUs;
static CRITICAL_SECTION g_patchCs;
static volatile LONG g_nFluids, g_nCloths, g_nFluidFail, g_nClothFail;

#ifdef HAVE_BRIDGE284
#include "bridge284.h"
#include "slots264.h"
// ---------------------------------------------------------------- fluid API trace (diagnostics)
// FluidTrace=1: every slot of the 2.6.4 NxFluid / NxFluidEmitter vtables gets a stub
// that counts calls per calling module, so we know which API the game really uses.
struct TraceTab { void** vt; int n; const char* cls; const char* const* names; void* orig[64]; volatile LONG cnt[64][8]; void* first[64][8]; };
static TraceTab g_tt[6]; static int g_ntt;
static const char* const kTraceMods[8] = { "PhysXCore", "Engine", "NxFluidRender", "fluidModel", "Game", "Scripting", "shim", "other" };
static struct { HMODULE m; int idx; } g_modCache[32]; static volatile LONG g_nModCache;

static int ClassifyCaller(void* ret)
{
    HMODULE m = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ret, &m);
    LONG n = g_nModCache;
    for (int i = 0; i < n && i < 32; i++) if (g_modCache[i].m == m) return g_modCache[i].idx;
    char p[MAX_PATH] = ""; if (m) GetModuleFileNameA(m, p, MAX_PATH); _strlwr(p);
    int idx = 7;
    if (strstr(p, "physxcore")) idx = 0; else if (strstr(p, "\\engine.dll")) idx = 1; else if (strstr(p, "nxfluidrender")) idx = 2;
    else if (strstr(p, "fluidmodel")) idx = 3; else if (strstr(p, "\\game.dll")) idx = 4; else if (strstr(p, "scripting")) idx = 5;
    else if (m == g_self) idx = 6;
    if (n < 32) { g_modCache[n].m = m; g_modCache[n].idx = idx; InterlockedIncrement(&g_nModCache); }
    return idx;
}

static void __stdcall TraceNote(int id, void* ret)
{
    TraceTab& t = g_tt[id >> 8]; int s = id & 0xFF, mod = ClassifyCaller(ret);
    InterlockedIncrement(&t.cnt[s][mod]);
    if (!t.first[s][mod]) t.first[s][mod] = ret;
}

static void TraceVtable(void** vt, int n, const char* cls, const char* const* names)
{
    if (!vt || g_ntt >= 6) return;
    for (int i = 0; i < g_ntt; i++) if (g_tt[i].vt == vt) return;
    EnterCriticalSection(&g_patchCs);
    int ti = g_ntt;
    TraceTab& t = g_tt[ti]; t.vt = vt; t.n = n; t.cls = cls; t.names = names;
    BYTE* stubs = (BYTE*)VirtualAlloc(NULL, n * 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    for (int s = 0; s < n; s++) {
        BYTE* p = stubs + s * 32;
        *p++ = 0x51; *p++ = 0x52;                                   // push ecx; push edx
        *p++ = 0xFF; *p++ = 0x74; *p++ = 0x24; *p++ = 0x08;         // push [esp+8]  (return address)
        *p++ = 0x68; *(int*)p = (ti << 8) | s; p += 4;              // push id
        *p++ = 0xB8; *(void**)p = (void*)TraceNote; p += 4;         // mov eax, TraceNote
        *p++ = 0xFF; *p++ = 0xD0;                                   // call eax
        *p++ = 0x5A; *p++ = 0x59;                                   // pop edx; pop ecx
        *p++ = 0xFF; *p++ = 0x25; *(void***)p = &t.orig[s];         // jmp [orig]
        PatchSlot(vt, s, stubs + s * 32, &t.orig[s]);
    }
    g_ntt++;
    LeaveCriticalSection(&g_patchCs);
    Log("trace: %s vtable %p (%d slots) instrumented", cls, vt, n);
}

static void TraceDump()
{
    for (int i = 0; i < g_ntt; i++) {
        TraceTab& t = g_tt[i];
        Log("trace: %s vtable %p call counts by caller module:", t.cls, t.vt);
        for (int s = 0; s < t.n; s++) {
            char line[512]; int o = 0; bool any = false;
            for (int m = 0; m < 8; m++) if (t.cnt[s][m]) {
                any = true; HMODULE hm = NULL;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)t.first[s][m], &hm);
                o += _snprintf(line + o, sizeof line - o, " %s=%ld(+0x%X)", kTraceMods[m], t.cnt[s][m], (DWORD)((BYTE*)t.first[s][m] - (BYTE*)hm));
            }
            if (any) Log("  [%2d] %-28s%s", s, t.names[s], line);
        }
    }
}

static DWORD WINAPI TraceThread(LPVOID) { for (;;) { Sleep(30000); TraceDump(); } }

static void TraceFluid(void* fluid)
{
    if (!g_cfgFluidTrace || !fluid) return;
    TraceVtable(*(void***)fluid, 61, "NxFluid", kNxFluidSlots);
    void* e = Mirror_FluidEmitter(fluid, 0);
    if (e) TraceVtable(*(void***)e, 36, "NxFluidEmitter", kNxFluidEmitterSlots);
}
#else
static void TraceFluid(void*) {}
#endif

static void PatchFluidBounds(void* fluid);
static volatile LONG g_nGpuFluids;

#include <psapi.h>
#pragma comment(lib, "psapi.lib")
static void LogModules()
{
    HMODULE mods[512]; DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return;
    Log("module map:");
    for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 512; i++) {
        MODULEINFO mi; char p[MAX_PATH] = "";
        if (!GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi)) continue;
        GetModuleFileNameA(mods[i], p, MAX_PATH);
        const char* n = strrchr(p, '\\'); n = n ? n + 1 : p;
        Log("  %08X-%08X %s", (DWORD)mi.lpBaseOfDll, (DWORD)mi.lpBaseOfDll + mi.SizeOfImage, n);
    }
}

static void* __fastcall h_createFluid(void* scene, void* edx, void* desc)
{
    unsigned* flags = (unsigned*)((BYTE*)desc + 0x104);
    unsigned  old   = *flags;
#ifdef HAVE_BRIDGE284
    if (g_cfgFluidTrace) Mirror_DumpFluidDesc(desc, Log);
    if (g_cfgGpu) {
        // GPU path: a 2.8.4 hardware twin does the work; the game gets a cheap 2.6.4 stub.
        // NULL means the GPU path is unavailable for this fluid: fall through to the CPU path.
        void* stub = Gpu_CreateFluid(scene, edx, desc, (CreateFluidFn)o_createFluid);
        if (stub) {
            if (InterlockedIncrement(&g_nGpuFluids) == 1) LogModules();   // for mapping crash addresses later
            InterlockedIncrement(&g_nFluids);
            PatchFluidBounds(stub);
            TraceFluid(stub);
            return stub;
        }
    }
#endif
    static LONG dumped;
    if (g_cfgProfile && InterlockedIncrement(&dumped) <= 2) {
        char line[1024]; int o = 0;
        for (int i = 0; i < 0x110; i += 4) {
            DWORD v = *(DWORD*)((BYTE*)desc + i); float fv = *(float*)&v;
            o += _snprintf(line + o, sizeof line - o, " %03X:%X(%g)", i, v, fv);
            if ((i & 0x1F) == 0x1C) { Log("  fluiddesc%s", line); o = 0; }
        }
        if (o) Log("  fluiddesc%s", line);
    }
    bool      sw    = g_cfgForceSW && (old & 0x10) && old < 0x1000;
    if (sw) *flags = old & ~0x10u;
    unsigned* maxP   = (unsigned*)((BYTE*)desc + 0x3C);
    unsigned* colM   = (unsigned*)((BYTE*)desc + 0x88);
    unsigned  oMaxP  = *maxP, oColM = *colM;
    float*    motion = (float*)((BYTE*)desc + 0x4C);
    float     oMotion = *motion;
    bool motionCapped = g_cfgFluidMotion > 0 && *motion > g_cfgFluidMotion;
    if (motionCapped) *motion = g_cfgFluidMotion;
    if (g_cfgFluidMax > 0 && *maxP > (unsigned)g_cfgFluidMax) *maxP = g_cfgFluidMax;
    // 0 = static only for every fluid, 2 = only for the fast fluids the motion cap had to clamp
    bool staticOnly = (*colM & 2) && (g_cfgFluidDynCol == 0 || (g_cfgFluidDynCol == 2 && motionCapped));
    if (staticOnly) *colM &= ~2u;
    void* f = o_createFluid(scene, edx, desc);
    *flags = old; *maxP = oMaxP; *colM = oColM; *motion = oMotion;
    LONG n = InterlockedIncrement(&g_nFluids);
    if (!f) InterlockedIncrement(&g_nFluidFail);
    if (n <= 40 || !f)
        Log("createFluid #%ld scene=%p flags=0x%X%s maxParticles=%u%s motionLimit=%g%s collision=%u%s -> %p", n, scene, old, sw ? " (HW->SW)" : "",
            oMaxP, (g_cfgFluidMax > 0 && oMaxP > (unsigned)g_cfgFluidMax) ? " (capped)" : "",
            oMotion, motionCapped ? " (capped)" : "",
            oColM, staticOnly ? " (static only)" : "", f);
    TraceFluid(f);
#ifdef HAVE_BRIDGE284
    if (f && g_cfgPerfLog) Mirror_NoteCpuFluid(desc);
#endif
    return f;
}

static void* __fastcall h_createCloth(void* scene, void* edx, void* desc)
{
    unsigned* flags = (unsigned*)((BYTE*)desc + 0xE8);
    unsigned  old   = *flags;
    bool      sw    = g_cfgForceSW && (old & 0x2000);
    static LONG dumped;
    if (g_cfgProfile && InterlockedIncrement(&dumped) <= 3) {
        char line[1024]; int o = 0;
        for (int i = 0; i < 0xF8; i += 4) {
            DWORD v = *(DWORD*)((BYTE*)desc + i); float fv = *(float*)&v;
            o += _snprintf(line + o, sizeof line - o, " %03X:%X(%g)", i, v, fv);
            if ((i & 0x1F) == 0x1C) { Log("  clothdesc%s", line); o = 0; }
        }
        if (o) Log("  clothdesc%s", line);
    }
    unsigned nf = old;
    if (sw) nf &= ~0x2000u;
    if (!g_cfgClothSelfCol) nf &= ~0x8u;
    if (!g_cfgClothPressure) nf &= ~0x1u;
    *flags = nf;
    void* c = o_createCloth(scene, edx, desc);
    *flags = old;
    LONG n = InterlockedIncrement(&g_nCloths);
    if (!c) InterlockedIncrement(&g_nClothFail);
    if (n <= 40 || !c)
        Log("createCloth #%ld scene=%p flags=0x%X->0x%X%s -> %p", n, scene, old, nf, sw ? " (HW->SW)" : "", c);
    return c;
}


// ---------------------------------------------------------------- perf stats
// NxScene vtable [104] simulate(NxReal), [106] fetchResults(status, block, errorState*)
typedef void (__fastcall *SimFn)(void* self, void* edx, float dt);
typedef bool (__fastcall *FetchFn)(void* self, void* edx, int status, bool block, unsigned* err);
static SimFn   o_simulate;
static FetchFn o_fetchResults;
static double  g_qpcMs;

struct SceneStat {
    void* scene; LONGLONG simStart, window;
    unsigned sims, steps, fetches;
    double stepMs, stepMax, fetchMs, fetchMax, dt, callMs;
};
static SceneStat g_stat[8];

static LONGLONG Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

static SceneStat* Stat(void* scene)
{
    for (int i = 0; i < 8; i++) if (g_stat[i].scene == scene) return &g_stat[i];
    for (int i = 0; i < 8; i++) if (!g_stat[i].scene) { g_stat[i].scene = scene; return &g_stat[i]; }
    return NULL;
}

static void __fastcall h_simulate(void* scene, void* edx, float dt)
{
#ifdef HAVE_BRIDGE284
    if (g_cfgGpu) Gpu_OnSimulate(scene, dt);     // sync collision + settings, start the GPU twin step
#endif
    if (g_cfgPerfLog || g_cfgProfile) {
        SceneStat* s = Stat(scene);
        if (s) { LONGLONG n = Now(); if (!s->window) s->window = n; s->simStart = n; s->sims++; s->dt += dt; }
        o_simulate(scene, edx, dt);
        if (s) s->callMs += (Now() - s->simStart) * g_qpcMs;   // the 2.6.4 SW step runs inside simulate()
        return;
    }
    o_simulate(scene, edx, dt);
}


// ---------------------------------------------------------------- sampling profiler (diagnostics)
static volatile LONG g_hist[0x300000 >> 6];   // 64-byte buckets over PhysXCore
static volatile LONG g_histTotal, g_histOther;

static DWORD WINAPI ProfThread(LPVOID)
{
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    DWORD tids[256]; int nt = 0; DWORD lastEnum = 0;
    for (;;) {
        Sleep(1);
        HMODULE core = g_core;
        if (!core) continue;
        if (GetTickCount() - lastEnum > 1000) {
            nt = 0; lastEnum = GetTickCount();
            HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te = { sizeof te };
            if (Thread32First(sn, &te)) do {
                if (te.th32OwnerProcessID == pid && te.th32ThreadID != self && nt < 256) tids[nt++] = te.th32ThreadID;
            } while (Thread32Next(sn, &te));
            CloseHandle(sn);
        }
        for (int i = 0; i < nt; i++) {
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tids[i]);
            if (!h) continue;
            if (SuspendThread(h) != (DWORD)-1) {
                CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(h, &c)) {
                    DWORD rva = c.Eip - (DWORD)core;
                    if (rva < 0x300000) { InterlockedIncrement(&g_hist[rva >> 6]); InterlockedIncrement(&g_histTotal); }
                }
                ResumeThread(h);
            }
            CloseHandle(h);
        }
    }
}

static void ProfDump(bool slow)
{
    if (!g_cfgProfile) return;
    if (slow && g_histTotal > 50) {
        Log("  profile: %ld PhysXCore samples, top 64-byte buckets (RVA: share):", g_histTotal);
        for (int k = 0; k < 25; k++) {
            int best = -1; LONG bv = 0;
            for (int i = 0; i < (int)(sizeof g_hist / sizeof g_hist[0]); i++) if (g_hist[i] > bv) { bv = g_hist[i]; best = i; }
            if (best < 0) break;
            Log("    %06X: %.1f%%", best << 6, 100.0 * bv / g_histTotal);
            g_hist[best] = -g_hist[best];   // mark used
        }
    }
    memset((void*)g_hist, 0, sizeof g_hist); g_histTotal = 0;
}

static bool __fastcall h_fetchResults(void* scene, void* edx, int status, bool block, unsigned* err)
{
    LONGLONG t0 = Now();
    bool r = o_fetchResults(scene, edx, status, block, err);
#ifdef HAVE_BRIDGE284
    if (r && g_cfgGpu) Gpu_OnFetched(scene);     // GPU twin results go into the game's particle buffers
#endif
    if (!g_cfgPerfLog && !g_cfgProfile) return r;
    LONGLONG t1 = Now();
    SceneStat* s = Stat(scene);
    if (!s) return r;
    double f = (t1 - t0) * g_qpcMs;
    s->fetches++; s->fetchMs += f; if (f > s->fetchMax) s->fetchMax = f;
    if (r && s->simStart) {
        double st = (t1 - s->simStart) * g_qpcMs;
        s->steps++; s->stepMs += st; if (st > s->stepMax) s->stepMax = st;
        s->simStart = 0;
    }
    if (s->window && (t1 - s->window) * g_qpcMs >= 5000.0) {
        double secs = (t1 - s->window) * g_qpcMs / 1000.0;
        Log("perf scene %p: %.1f simulate/s (dt avg %.1f ms) | CPU in simulate avg %.2f ms | simulate->results avg %.1f ms max %.1f | fetchResults wait avg %.1f ms max %.1f (%u calls)",
            scene, s->sims / secs, s->sims ? s->dt * 1000.0 / s->sims : 0.0, s->sims ? s->callMs / s->sims : 0.0,
            s->steps ? s->stepMs / s->steps : 0.0, s->stepMax,
            s->fetches ? s->fetchMs / s->fetches : 0.0, s->fetchMax, s->fetches);
        if (s->fetchMax > 2.0) ProfDump(s->sims / secs < 40.0);   // only the scene that actually waits
#ifdef HAVE_BRIDGE284
        if (!g_cfgGpu && s == &g_stat[0]) Mirror_LogCpuBuffers(Log);
#endif
        void* keep = s->scene; memset(s, 0, sizeof *s); s->scene = keep; s->window = t1;
    }
    return r;
}

// ---------------------------------------------------------------- GPU bridge lifetime hooks
typedef void (__fastcall *FnV1)(void* self, void* edx, void* arg);
static FnV1 o_releaseFluid, o_releaseScene;

// NxScene [91] releaseFluid(NxFluid&)
static void __fastcall h_releaseFluid(void* scene, void* edx, void* fluid)
{
    Log("releaseFluid %p (scene %p)", fluid, scene);
#ifdef HAVE_BRIDGE284
    if (g_cfgGpu && fluid) Gpu_BeforeReleaseFluid(scene, fluid);
#endif
    o_releaseFluid(scene, edx, fluid);
}

// NxPhysicsSDK [5] releaseScene(NxScene&)
static void __fastcall h_releaseScene(void* sdk, void* edx, void* scene)
{
    Log("releaseScene %p (sdk %p, caller %p)", scene, sdk, _ReturnAddress());
#ifdef HAVE_BRIDGE284
    if (g_cfgGpu && scene) Gpu_BeforeReleaseScene(scene);
#endif
    o_releaseScene(sdk, edx, scene);
}

// NxFluid [55] getWorldBounds(NxBounds3&): the engine culls/draws fluids by these
// bounds every frame; a GPU-run fluid's stub has no particles, so answer for the twin.
static struct { void** vt; FnV1 orig; } g_boundsHooks[8]; static int g_nBoundsHooks;
static void __fastcall h_getWorldBounds(void* fluid, void* edx, void* bounds)
{
#ifdef HAVE_BRIDGE284
    if (Gpu_WorldBounds(fluid, bounds)) return;
#endif
    void** vt = *(void***)fluid;
    for (int i = 0; i < g_nBoundsHooks; i++) if (g_boundsHooks[i].vt == vt) { g_boundsHooks[i].orig(fluid, edx, bounds); return; }
}

static void PatchFluidBounds(void* fluid)
{
    void** vt = *(void***)fluid;
    EnterCriticalSection(&g_patchCs);
    bool known = false;
    for (int i = 0; i < g_nBoundsHooks; i++) if (g_boundsHooks[i].vt == vt) known = true;
    if (!known && g_nBoundsHooks < 8 && vt[55] != (void*)h_getWorldBounds && InModule(g_core, vt[55])) {
        void* orig = NULL;
        if (PatchSlot(vt, 55, (void*)h_getWorldBounds, &orig)) {
            g_boundsHooks[g_nBoundsHooks].vt = vt; g_boundsHooks[g_nBoundsHooks].orig = (FnV1)orig; g_nBoundsHooks++;
            Log("  hooked NxFluid::getWorldBounds (slot 55) on vtable %p", vt);
        }
    }
    LeaveCriticalSection(&g_patchCs);
}

static void PatchScene(void* scene)
{
    if (!g_cfgForceSW) return;
    void** vt = *(void***)scene;
    if (vt[90] == (void*)h_createFluid && vt[99] == (void*)h_createCloth &&
        (!(g_cfgPerfLog || g_cfgProfile || g_cfgGpu) || (vt[104] == (void*)h_simulate && vt[106] == (void*)h_fetchResults)) &&
        (!g_cfgGpu || vt[91] == (void*)h_releaseFluid)) return;
    EnterCriticalSection(&g_patchCs);
    Log("scene vtable %p (PhysXCore+0x%X)", vt, Rva(vt));
    if (vt[90] != (void*)h_createFluid && SlotOk(vt, 90, RVA_CREATEFLUID, "createFluid") &&
        PatchSlot(vt, 90, (void*)h_createFluid, (void**)&o_createFluid))
        Log("  hooked createFluid (slot 90)");
    if (vt[99] != (void*)h_createCloth && SlotOk(vt, 99, RVA_CREATECLOTH, "createCloth") &&
        PatchSlot(vt, 99, (void*)h_createCloth, (void**)&o_createCloth))
        Log("  hooked createCloth (slot 99)");
    if (g_cfgGpu && vt[91] != (void*)h_releaseFluid && InModule(g_core, vt[91]) &&
        PatchSlot(vt, 91, (void*)h_releaseFluid, (void**)&o_releaseFluid))
        Log("  hooked releaseFluid (slot 91)");
    if (g_cfgPerfLog || g_cfgProfile || g_cfgGpu) {
        if (vt[104] != (void*)h_simulate && SlotOk(vt, 104, RVA_SIMULATE, "simulate") &&
            PatchSlot(vt, 104, (void*)h_simulate, (void**)&o_simulate))
            Log("  hooked simulate (slot 104)");
        if (vt[106] != (void*)h_fetchResults && SlotOk(vt, 106, RVA_FETCHRESULTS, "fetchResults") &&
            PatchSlot(vt, 106, (void*)h_fetchResults, (void**)&o_fetchResults))
            Log("  hooked fetchResults (slot 106)");
    }
    LeaveCriticalSection(&g_patchCs);
}

// ---------------------------------------------------------------- SDK hooks
static void* __fastcall h_createScene(void* sdk, void* edx, void* desc)
{
    unsigned* simType = (unsigned*)((BYTE*)desc + 0x30);
    unsigned  old     = *simType;
    bool      sw      = g_cfgForceSW && old == 1;
    if (sw) *simType = 0;
    void* scene = o_createScene(sdk, edx, desc);
    *simType = old;
#ifdef HAVE_BRIDGE284
    if (scene && g_cfgGpu) Gpu_OnSceneCreated(scene, desc);
#endif
    Log("createScene simType=%u%s -> %p", old, sw ? " (HW->SW)" : "", scene);
    if (scene) PatchScene(scene);
    return scene;
}

static unsigned __fastcall h_getHWVersion(void* sdk, void* edx)
{
    unsigned real = o_getHWVersion(sdk, edx);
    if (!g_cfgFakeHardware || InModule(g_core, _ReturnAddress())) return real;
    static LONG once; if (!InterlockedExchange(&once, 1)) Log("getHWVersion real=%u -> reporting 1 (ATHENA_1_0)", real);
    return real ? real : 1;
}

static unsigned __fastcall h_getNbPPUs(void* sdk, void* edx)
{
    unsigned real = o_getNbPPUs(sdk, edx);
    if (!g_cfgFakeHardware || InModule(g_core, _ReturnAddress())) return real;
    static LONG once; if (!InterlockedExchange(&once, 1)) Log("getNbPPUs real=%u -> reporting 1", real);
    return real ? real : 1;
}

static void PatchSdk(void* sdk)
{
    if (!sdk) return;
    void** vt = *(void***)sdk;
    bool needScene = vt[4]  != (void*)h_createScene;
    bool needHW    = g_cfgFakeHardware && vt[23] != (void*)h_getHWVersion;
    bool needPPU   = g_cfgFakeHardware && vt[24] != (void*)h_getNbPPUs;
    bool needRel   = g_cfgGpu && vt[5] != (void*)h_releaseScene;
    if (!needScene && !needHW && !needPPU && !needRel) return;  // this PhysXCore instance is already patched

    EnterCriticalSection(&g_patchCs);
    // The vtable lives in PhysXCore's .rdata, so it identifies the (possibly
    // re-mapped) PhysXCore module even if some slots already point at us.
    HMODULE core = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)vt, &core);
    g_core = core;
    char path[MAX_PATH] = "?";
    if (g_core) GetModuleFileNameA(g_core, path, MAX_PATH);
    strcpy(g_corePath, path);
    Log("PhysX core %p: %s", g_core, path);
    Log("SDK vtable %p (PhysXCore+0x%X) - patching", vt, Rva(vt));

    // createScene is the one slot the game's own hardware check relies on, so
    // it is hooked whenever it lives in PhysXCore; the others need a build match.
    if (needScene && InModule(g_core, vt[4])) {
        if (Rva(vt[4]) != RVA_CREATESCENE) Log("  note: createScene RVA 0x%X differs from known build", Rva(vt[4]));
        if (PatchSlot(vt, 4, (void*)h_createScene, (void**)&o_createScene)) Log("  hooked createScene (slot 4)");
    }
    if (needHW && SlotOk(vt, 23, RVA_GETHWVERSION, "getHWVersion") &&
        PatchSlot(vt, 23, (void*)h_getHWVersion, (void**)&o_getHWVersion))
        Log("  hooked getHWVersion (slot 23)");
    if (needPPU && SlotOk(vt, 24, RVA_GETNBPPUS, "getNbPPUs") &&
        PatchSlot(vt, 24, (void*)h_getNbPPUs, (void**)&o_getNbPPUs))
        Log("  hooked getNbPPUs (slot 24)");
    if (needRel && InModule(g_core, vt[5]) && PatchSlot(vt, 5, (void*)h_releaseScene, (void**)&o_releaseScene))
        Log("  hooked releaseScene (slot 5)");
    LeaveCriticalSection(&g_patchCs);
}

// ---------------------------------------------------------------- exports
typedef void* (__cdecl *CreateSdkFn)(unsigned, void*, void*, const void*, int*);
typedef void* (__cdecl *CreateSdkIdFn)(unsigned, char*, char*, char*, char*, void*, void*, const void*, int*);

static FARPROC Real(const char* name)
{
    FARPROC p = g_real ? GetProcAddress(g_real, name) : NULL;
    if (!p) Log("ERROR: real loader has no export %s", name);
    return p;
}

// v4.1 built-in loader: does what the game's AGEIA PhysXLoader.dll (2.6.3) does, so
// installing is just copying this DLL over the game's. Used when real_PhysXLoader.dll
// (the original, renamed: the older install method) isn't there. The AGEIA loader:
// engine = <HKLM\SOFTWARE\AGEIA Technologies "PhysXCore Path">\v<maj>.<min>.<fix>\PhysXCore.dll
// (cooking: PhysXCooking.dll there); Nx* -> the engine's Np* exports; for versions
// above 2.6.1 the create error goes to the 5th argument; releasing the last SDK frees
// the engine (NpReleasePhysicsSDK returns the remaining count).
typedef int   (__cdecl *NpReleaseFn)(void*);
typedef void* (__cdecl *NpGetFn)(void);
typedef void* (__cdecl *CookIfFn)(unsigned);
static HMODULE g_npCore, g_npCook;
static void*   g_npSdk;

static bool EnginePath(unsigned ver, const char* file, char* out)
{
    char base[MAX_PATH] = "";
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\AGEIA Technologies", 0, KEY_READ | KEY_WOW64_32KEY, &k) == ERROR_SUCCESS) {
        DWORD type = 0, n = sizeof(base) - 1;
        if (RegQueryValueExA(k, "PhysXCore Path", NULL, &type, (BYTE*)base, &n) != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) n = 0;
        base[n < sizeof(base) ? n : sizeof(base) - 1] = 0;
        RegCloseKey(k);
    }
    if (!base[0]) {                                  // not registered: NVIDIA's default folder
        char pf[MAX_PATH];
        if (!GetEnvironmentVariableA("ProgramFiles(x86)", pf, MAX_PATH) && !GetEnvironmentVariableA("ProgramFiles", pf, MAX_PATH)) return false;
        _snprintf(base, MAX_PATH, "%s\\NVIDIA Corporation\\PhysX\\Engine", pf); base[MAX_PATH - 1] = 0;
    }
    size_t l = strlen(base);
    while (l && (base[l - 1] == '\\' || base[l - 1] == ' ')) base[--l] = 0;
    _snprintf(out, MAX_PATH, "%s\\v%u.%u.%u\\%s", base, (ver >> 24) & 0xFF, (ver >> 16) & 0xFF, (ver >> 8) & 0xFF, file);
    out[MAX_PATH - 1] = 0;
    return true;
}

static void* __cdecl Bi_CreateSdk(unsigned ver, void* alloc, void* stream, const void* desc, int* err)
{
    if (!g_npCore) {
        char p[MAX_PATH];
        if (EnginePath(ver, "PhysXCore.dll", p)) {
            g_npCore = LoadLibraryA(p);
            if (!g_npCore) Log("ERROR: could not load %s (%lu) -- is NVIDIA's PhysX Legacy System Software installed?", p, GetLastError());
        }
    }
    CreateSdkFn np = g_npCore ? (CreateSdkFn)GetProcAddress(g_npCore, "NpCreatePhysicsSDK") : NULL;
    if (!np) { if (ver > 0x02060100 && err) *err = 1; return NULL; }   // NXCE_PHYSX_NOT_FOUND
    int e = 0;
    void* sdk = np(ver, alloc, stream, desc, &e);
    g_npSdk = sdk;
    if (ver > 0x02060100 && err) *err = e;
    return sdk;
}
static void* __cdecl Bi_CreateSdkId(unsigned ver, char*, char*, char*, char*, void* alloc, void* stream, const void* desc, int* err)
{
    return Bi_CreateSdk(ver, alloc, stream, desc, err);
}
static void __cdecl Bi_Release(void* sdk)
{
    if (!sdk) return;
    if (g_npSdk) {
        NpReleaseFn r = g_npCore ? (NpReleaseFn)GetProcAddress(g_npCore, "NpReleasePhysicsSDK") : NULL;
        if (!r || r(sdk) != 0) return;               // still referenced
    }
    g_npSdk = NULL;
    if (g_npCore) { FreeLibrary(g_npCore); g_npCore = NULL; }
}
static void* NpGet(const char* name) { NpGetFn f = g_npCore ? (NpGetFn)GetProcAddress(g_npCore, name) : NULL; return f ? f() : NULL; }
static void* __cdecl Bi_GetFoundation()  { return NpGet("NpGetFoundationSDK"); }
static void* __cdecl Bi_GetPhysicsSDK()  { return NpGet("NpGetPhysicsSDK"); }
static void* __cdecl Bi_GetAllocator()   { return NpGet("NpGetPhysicsSDKAllocator"); }
static void* __cdecl Bi_GetUtilLib()     { return NpGet("NpGetUtilLib"); }
static void* __cdecl Bi_GetCooking(unsigned ver)
{
    if (!g_npCook) { char p[MAX_PATH]; if (EnginePath(ver, "PhysXCooking.dll", p)) g_npCook = LoadLibraryA(p); }
    CookIfFn f = g_npCook ? (CookIfFn)GetProcAddress(g_npCook, "NxGetCookingInterface") : NULL;
    return f ? f(ver) : NULL;
}

extern "C" void* __cdecl NxCreatePhysicsSDK(unsigned ver, void* alloc, void* stream, const void* desc, int* err)
{
    CreateSdkFn f = g_real ? (CreateSdkFn)Real("NxCreatePhysicsSDK") : Bi_CreateSdk;
    void* sdk = f ? f(ver, alloc, stream, desc, err) : NULL;
    Log("NxCreatePhysicsSDK(ver=0x%08X) -> %p err=%d", ver, sdk, err ? *err : 0);
    PatchSdk(sdk);
    return sdk;
}

extern "C" void* __cdecl NxCreatePhysicsSDKWithID(unsigned ver, char* company, char* app, char* appVer, char* user,
                                                  void* alloc, void* stream, const void* desc, int* err)
{
    CreateSdkIdFn f = g_real ? (CreateSdkIdFn)Real("NxCreatePhysicsSDKWithID") : Bi_CreateSdkId;
    void* sdk = f ? f(ver, company, app, appVer, user, alloc, stream, desc, err) : NULL;
    Log("NxCreatePhysicsSDKWithID(ver=0x%08X) -> %p err=%d", ver, sdk, err ? *err : 0);
    PatchSdk(sdk);
    return sdk;
}

// Pure pass-throughs (no stack fix-ups needed: tail-jump with the caller's frame).
#define PASSTHRU(name) \
    static FARPROC p_##name; \
    extern "C" __declspec(naked) void __cdecl name() { __asm { jmp dword ptr [p_##name] } }
PASSTHRU(NxGetCookingLib)
PASSTHRU(NxGetCookingLibWithID)
PASSTHRU(NxGetFoundationSDK)
PASSTHRU(NxGetPhysicsSDK)
PASSTHRU(NxGetPhysicsSDKAllocator)
PASSTHRU(NxGetUtilLib)

// Releasing the last SDK unloads PhysXCore 2.6.4 together with every game scene;
// the GPU twins of those scenes are dropped then (without touching 2.6.4 objects).
typedef void (__cdecl *ReleaseSdkFn)(void*);
static FARPROC p_NxReleasePhysicsSDK;
extern "C" void __cdecl NxReleasePhysicsSDK(void* sdk)
{
    ((ReleaseSdkFn)p_NxReleasePhysicsSDK)(sdk);
#ifdef HAVE_BRIDGE284
    if (g_cfgGpu && g_corePath[0] && !GetModuleHandleA(g_corePath)) Gpu_ReleaseAll();
#endif
}

// ---------------------------------------------------------------- DllMain
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_logCs);
        InitializeCriticalSection(&g_patchCs);
        GetModuleFileNameA(h, g_dir, MAX_PATH);
        char* s = strrchr(g_dir, '\\'); if (s) s[1] = 0;
        LoadConfig();
        { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpcMs = 1000.0 / (double)f.QuadPart; }
        Log("%s attached (GpuFluids=%d FakeHardware=%d ForceSoftware=%d FluidMaxMotionLimit=%g FluidMaxParticles=%d FluidDynamicCollision=%d ClothSelfCollision=%d ClothPressure=%d)",
            SHIM_VERSION, g_cfgGpu, g_cfgFakeHardware, g_cfgForceSW, (double)g_cfgFluidMotion, g_cfgFluidMax, g_cfgFluidDynCol, g_cfgClothSelfCol, g_cfgClothPressure);
        if (g_cfgProfile) CloseHandle(CreateThread(NULL, 0, ProfThread, NULL, 0, NULL));
#ifdef HAVE_BRIDGE284
        if (g_cfgFluidTrace) CloseHandle(CreateThread(NULL, 0, TraceThread, NULL, 0, NULL));
        Gpu_SetLog(Log);
#endif

        char real[MAX_PATH];
        _snprintf(real, MAX_PATH, "%sreal_PhysXLoader.dll", g_dir);
        g_real = GetFileAttributesA(real) != INVALID_FILE_ATTRIBUTES ? LoadLibraryA(real) : NULL;
        if (g_real) Log("real loader %s -> %p", real, g_real);
        else {
            // v4.1: no renamed original -- the shim loads NVIDIA's PhysX engine itself
            char p[MAX_PATH];
            Log("no real_PhysXLoader.dll: built-in loader (engine for 2.6.4: %s)", EnginePath(0x02060400, "PhysXCore.dll", p) ? p : "?");
            p_NxGetCookingLib          = (FARPROC)Bi_GetCooking;
            p_NxGetCookingLibWithID    = (FARPROC)Bi_GetCooking;   // (ver, ids...) -- cdecl, extra args ignored
            p_NxGetFoundationSDK       = (FARPROC)Bi_GetFoundation;
            p_NxGetPhysicsSDK          = (FARPROC)Bi_GetPhysicsSDK;
            p_NxGetPhysicsSDKAllocator = (FARPROC)Bi_GetAllocator;
            p_NxGetUtilLib             = (FARPROC)Bi_GetUtilLib;
            p_NxReleasePhysicsSDK      = (FARPROC)Bi_Release;
        }
        if (g_real) {
            p_NxGetCookingLib          = Real("NxGetCookingLib");
            p_NxGetCookingLibWithID    = Real("NxGetCookingLibWithID");
            p_NxGetFoundationSDK       = Real("NxGetFoundationSDK");
            p_NxGetPhysicsSDK          = Real("NxGetPhysicsSDK");
            p_NxGetPhysicsSDKAllocator = Real("NxGetPhysicsSDKAllocator");
            p_NxGetUtilLib             = Real("NxGetUtilLib");
            p_NxReleasePhysicsSDK      = Real("NxReleasePhysicsSDK");
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        Log("detach: fluids created %ld (on GPU %ld, failed %ld), cloths created %ld (failed %ld)",
            g_nFluids, g_nGpuFluids, g_nFluidFail, g_nCloths, g_nClothFail);
        if (g_log) { fclose(g_log); g_log = NULL; }
    }
    return TRUE;
}
