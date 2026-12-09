// Native host (no Wine): runs the recompiled engine in a 64-bit process. Guest memory is a private 4 GiB window of
// the host address space at kGuestBase (RECOMP_FLAT_MEMORY, RECOMP_GUEST_BASE): a guest address is an offset into it.
#pragma once

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>

#include "runtime.h"

namespace native {

// ---- logging ----
void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// A start that cannot go on: logs, shows `what` to the user and ends the process (main.cpp).
[[noreturn]] void StartupFailure(const char* what);
[[noreturn]] void Fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// ---- guest memory (memory.cpp) ----
// Reserves the guest address space. Must run before anything is mapped.
void InitGuestMemory();
// Page-granular allocation (VirtualAlloc). `at` != 0 requests a fixed address. Returns 0 on failure.
uint32_t PageAlloc(uint32_t size, uint32_t at = 0);
void PageFree(uint32_t addr);
int GuestRegionInfo(uint32_t addr, uint32_t* start, uint32_t* end);  // 1 allocated, 0 free, 2 other
// Byte-granular heap (malloc, HeapAlloc, operator new of the host-side shims).
uint32_t HeapAlloc(uint32_t size);
extern uint32_t g_real_d3dx_create_effect;  // guest D3DXCreateEffect (loader.cpp binds the wrapper)
std::string ArenaBlocks();
void HeapFree(uint32_t addr);
uint32_t HeapSize(uint32_t addr);
uint32_t HeapRealloc(uint32_t addr, uint32_t size);

// Guest address <-> host pointer. The guest's NULL stays nullptr (host code tests optional arguments for null).
constexpr uint64_t kGuestBase = RECOMP_GUEST_BASE;
template <typename T>
inline T* Ptr(uint32_t a) { return a ? reinterpret_cast<T*>(static_cast<uintptr_t>(kGuestBase + a)) : nullptr; }
inline char* Str(uint32_t a) { return Ptr<char>(a); }
inline uint32_t Addr(const void* p) {
    return p ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p) - kGuestBase) : 0;
}
// Copies a host string into a new guest heap block.
uint32_t GuestStrdup(const char* s);

// ---- threads (thread.cpp) ----
// Per guest thread state: its TEB in guest memory and the Ctx of the code currently running on it.
struct GuestThread {
    uint32_t teb;
    uint32_t stack_lo, stack_hi;
    uint32_t id;
    uint32_t last_error;
    uint32_t current_fiber;  // guest fiber handle (0 when the thread is not a fiber)
};
GuestThread* CurrentThread();
// Creates the guest state for the calling host thread (main thread or a thread started by CreateThread).
GuestThread* AttachThread(uint32_t stack_size);
// Hang diagnostics (watchdog.cpp): guest threads register themselves; the watchdog watches the frame counter.
void RegisterGuestThread();

// ---- calls into guest code ----
// Calls the recompiled function at `va` with stdcall/cdecl arguments on the current guest thread's stack; returns
// eax (edx in *edx_out when given). ecx is passed for thiscall.
uint32_t GuestCallFrom(Ctx* c, uint32_t va, std::initializer_list<uint32_t> args);
uint32_t GuestCall(uint32_t va, std::initializer_list<uint32_t> args, uint32_t ecx = 0, uint32_t* edx_out = nullptr);

// ---- imports (imports.cpp) ----
// An import handler runs with the guest return address at [esp] and the arguments above it.
using ImportFn = void (*)(Ctx*);
struct ImportDef {
    const char* dll;    // lower case, e.g. "kernel32.dll"
    const char* name;   // export name, or "#<ordinal>"
    ImportFn fn;
};
// Guest address that dispatches to the handler for dll!name (unimplemented ones log and abort when called).
uint32_t ImportThunk(const char* dll, const char* name);
// True and runs the handler when `target` is an import thunk.
bool DispatchImport(Ctx* ctx, uint32_t target);
bool InImportArea(uint32_t target);  // an import thunk: no recompiled function lives there
// True when the host implements dll!name (GetProcAddress: NULL for everything else, as on Windows).
uint32_t DetourImport(uint32_t target, uint32_t detour);  // Detours on an import thunk; returns the trampoline
bool HasImport(const char* dll, const char* name);
void RegisterImports(const ImportDef* defs, size_t count);

// Argument i (0-based) of an import call: [esp + 4 + 4*i].
inline uint32_t Arg(Ctx* c, int i) { return R32(c->esp + 4 + 4 * i); }
inline float ArgF(Ctx* c, int i) { return RF32(c->esp + 4 + 4 * i); }
inline double ArgD(Ctx* c, int i) { return RF64(c->esp + 4 + 4 * i); }
// Return from a stdcall import (callee pops `args` dwords) or a cdecl one (args = 0).
inline void Return(Ctx* c, uint32_t eax, int args = 0) {
    c->eax = eax;
    c->ret_target = Pop32(c);
    c->esp += 4 * args;
}
// x87 return value (st0) for CRT math functions.
inline void ReturnF(Ctx* c, double v) {
    c->st_top = (c->st_top - 1) & 7;
    c->st[c->st_top] = v;
    c->ret_target = Pop32(c);
}

// Each shim module registers its table from a static initializer.
struct ImportRegistrar {
    template <size_t N>
    explicit ImportRegistrar(const ImportDef (&defs)[N]) { RegisterImports(defs, N); }
};

// ---- PE loading (loader.cpp) ----
struct LoadedImage {
    uint32_t base, size, entry;
};
// Maps a PE32 image at `load_base` (0: its preferred base; otherwise base relocations are applied), resolving
// imports to thunks. Returns false when the file is unusable.
bool LoadImage(const char* path, LoadedImage* out, uint32_t load_base = 0);
// FlatOut2.exe sits at its preferred base: guest memory is a window of its own (kGuestBase), so nothing on the host
// competes for low guest addresses, and the recompiled code is generated for that base (no --base).
constexpr uint32_t kEngineBase = 0x00400000u;
// d3dx9_30.dll (preferred base 0x400000, so relocated) is recompiled as an extra image; its range is reserved at startup.
constexpr uint32_t kExtraBase = 0x10000000u;
constexpr uint32_t kExtraReserve = 0x00400000u;  // 0x10000000..0x10400000
constexpr uint32_t kEngineReserve = 0x01e00000u;  // image (0x195d000 from 0x400000 = 0x1d5d000) rounded up; kept out of the arena
uint32_t FindExport(const LoadedImage& image, const char* name);
// Static TLS of the image (IMAGE_TLS_DIRECTORY, absolute addresses): every guest thread gets a copy of the template
// at TEB.ThreadLocalStoragePointer[0] (AttachThread; main.cpp for the main thread, attached before the load).
struct StaticTls {
    uint32_t start, end, index_addr, callbacks, zero_fill;
};
extern StaticTls g_static_tls;
void SetupStaticTls(GuestThread* t);

// Address range of the engine image (thunk following in the dispatcher).
extern uint32_t g_engine_lo, g_engine_hi;

void RunSelfTest();  // runtime.cpp (debug)
uint32_t ExtraDllExport(const char* dll, const char* name);
uint32_t ExtraDllImport(const char* dll, const char* name);  // loader: bind an import to a recompiled image's export  // kernel32.cpp: export of a recompiled extra image

// Directory with the game files (cwd for the engine's relative paths).
extern const char* g_game_dir;
extern const char* g_data_dir;  // Android: the app's external files folder; nullptr elsewhere

// ---- settings (config.cpp): fo2re.ini, overridden by FO2RE_<KEY> environment variables ----
std::string Setting(const char* key, const char* def);
int SettingInt(const char* key, int def);
// A file next to fo2re.ini (the app's files folder on Android, the working directory elsewhere).
std::string DataPath(const char* name);
// Online room: starts the FO2RE_ROOM_HOST / FO2RE_ROOM_JOIN test hooks (room_jni.cpp).
void RoomEnvInit();
// mod.bfs with the in-game room screens (room_mod.cpp); RoomModHostPath serves the synthetic `patch` and `mod.bfs`.
void RoomModInit();
std::string RoomModHostPath(const std::string& rest);
// Lua side of the room (room_lua.cpp): turns Network.CableDisconnected into Network:RoomCmd. Needs the image loaded.
void RoomLuaInit();
void RoomJoinAsync(const std::string& code);  // vlan join on a worker thread (Lua, deep link)
void RoomSetCode(const std::string& code);
std::string RoomGetCode();

// Android performance hints (perf_hint.cpp): frame budget and per-frame work for the system's CPU clocking.
void PerfHintStart(int fps_target);
void PerfHintAddThread(int tid);
void PerfHintTarget(int fps_target);
void PerfHintFrame(int64_t work_ns);
void DebugAfterDraw(void* dev);  // d3d9.cpp
extern std::atomic<uint64_t> g_trace_until_ns;
void TraceAdd(uint32_t va);
// runtime.cpp: call tracing of recompiled functions (debug console `fn`)
void TraceClear();
void TraceWatch(uint32_t va, uint32_t addr);
void TraceLog(uint32_t va);
void DebugMouse(int x, int y, bool click);
uint32_t MapVirtualKeyHost(uint32_t code, uint32_t type);
std::string TraceDump(bool reset);  // kernel32.cpp (FO2RE_DUMP_PATCHES)

}  // namespace native
