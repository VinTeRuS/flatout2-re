// Imports a statically linked MSVC CRT exe needs on top of the main shims: ANSI kernel32 leftovers, a few
// user32/gdi32 calls, Winsock (real BSD sockets), DirectSound ordinals, COM.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <vector>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <ctime>

#include "vlan/vlan.h"
#include "win.h"

namespace native {

uint32_t HostWindow();

namespace {

#define F(name) void f_##name(Ctx* c)

// ---------------------------------------------------------------- kernel32
F(CompareStringA) {
    uint32_t flags = Arg(c, 1), a = Arg(c, 2), b = Arg(c, 4);
    int32_t na = int32_t(Arg(c, 3)), nb = int32_t(Arg(c, 5));
    if (na < 0) na = int32_t(strlen(Str(a)));
    if (nb < 0) nb = int32_t(strlen(Str(b)));
    int32_t n = na < nb ? na : nb;
    int r = 0;
    for (int32_t i = 0; i < n && !r; ++i) {
        int x = uint8_t(Str(a)[i]), y = uint8_t(Str(b)[i]);
        if (flags & 1) x = tolower(x), y = tolower(y);  // NORM_IGNORECASE
        r = x - y;
    }
    if (!r) r = na - nb;
    Return(c, r < 0 ? 1 : r > 0 ? 3 : 2, 6);
}
uint32_t PutString(uint32_t buf, uint32_t cap, const char* s) {
    uint32_t n = uint32_t(strlen(s));
    if (buf && cap > n) memcpy(Str(buf), s, n + 1);
    return n;
}
F(GetWindowsDirectoryA) { Return(c, PutString(Arg(c, 0), Arg(c, 1), "C:\\Windows"), 2); }
F(GetSystemDirectoryA) { Return(c, PutString(Arg(c, 0), Arg(c, 1), "C:\\Windows\\System32"), 2); }
F(IsProcessorFeaturePresent) { Return(c, 0, 1); }
F(IsBadCodePtr) { Return(c, Arg(c, 0) ? 0 : 1, 1); }
F(IsBadReadPtr) { Return(c, Arg(c, 0) ? 0 : 1, 2); }
F(IsBadWritePtr) { Return(c, Arg(c, 0) ? 0 : 1, 2); }
F(GetStringTypeA) {
    uint32_t src = Arg(c, 2), out = Arg(c, 4);
    int32_t n = int32_t(Arg(c, 3));
    if (n < 0) n = int32_t(strlen(Str(src))) + 1;
    for (int32_t i = 0; i < n; ++i) {
        int ch = uint8_t(Str(src)[i]);
        uint32_t t = 0;
        if (isupper(ch)) t |= 0x1 | 0x100;
        if (islower(ch)) t |= 0x2 | 0x100;
        if (isdigit(ch)) t |= 0x4;
        if (isspace(ch)) t |= 0x8;
        if (ispunct(ch)) t |= 0x10;
        if (iscntrl(ch)) t |= 0x20;
        if (ch == ' ' || ch == '\t') t |= 0x40;
        if (isxdigit(ch)) t |= 0x80;
        W16(out + 2 * uint32_t(i), uint16_t(t));
    }
    Return(c, 1, 5);
}
F(GetEnvironmentStrings) {
    static uint32_t block = 0;
    if (!block) {
        static const char kEnv[] = "SystemRoot=C:\\Windows\0windir=C:\\Windows\0TEMP=C:\\Temp\0TMP=C:\\Temp\0";
        block = HeapAlloc(sizeof(kEnv) + 2);
        memcpy(Str(block), kEnv, sizeof(kEnv) - 1);
        Str(block)[sizeof(kEnv) - 1] = 0;
        Str(block)[sizeof(kEnv)] = 0;
    }
    Return(c, block, 0);
}
F(FreeEnvironmentStringsA) { Return(c, 1, 1); }
F(HeapCreate) { Return(c, 0x00ee0000u, 3); }
F(HeapDestroy) { Return(c, 1, 1); }
F(HeapSize) { Return(c, Arg(c, 2) ? HeapSize(Arg(c, 2)) : 0xffffffffu, 3); }
F(HeapReAlloc) {
    uint32_t old = Arg(c, 2), size = Arg(c, 3);
    uint32_t oldsize = HeapSize(old);
    uint32_t n = HeapRealloc(old, size);
    if (n && (Arg(c, 1) & 8) && size > oldsize) memset(Str(n) + oldsize, 0, size - oldsize);
    Return(c, n, 4);
}
F(SetStdHandle) { Return(c, 1, 2); }
F(SetHandleCount) { Return(c, Arg(c, 0), 1); }
F(LCMapStringA) {
    uint32_t flags = Arg(c, 1), src = Arg(c, 2), dst = Arg(c, 4), cap = Arg(c, 5);
    int32_t n = int32_t(Arg(c, 3));
    if (n < 0) n = int32_t(strlen(Str(src))) + 1;
    if (cap == 0) {
        Return(c, uint32_t(n), 6);
        return;
    }
    int32_t m = n < int32_t(cap) ? n : int32_t(cap);
    for (int32_t i = 0; i < m; ++i) {
        int ch = uint8_t(Str(src)[i]);
        if (flags & 0x100) ch = tolower(ch);
        if (flags & 0x200) ch = toupper(ch);
        Str(dst)[i] = char(ch);
    }
    Return(c, uint32_t(m), 6);
}
F(VirtualProtect) {
    if (Arg(c, 3)) W32(Arg(c, 3), 4);
    Return(c, 1, 4);
}
F(PeekNamedPipe) { Return(c, 0, 6); }
F(RtlUnwind) {
    Log("RtlUnwind called (SEH unwinding is not supported)");
    Return(c, 0, 4);
}
F(GetCPInfo) {  // single-byte code pages only (the CRT asks for 1252/437 while setting up its ctype tables)
    uint32_t p = Arg(c, 1);
    W32(p, 1);
    Str(p + 4)[0] = '?';
    Str(p + 4)[1] = 0;
    for (uint32_t i = 0; i < 12; ++i) Str(p + 6)[i] = 0;
    Return(c, 1, 2);
}
F(GetOEMCP) { Return(c, 437, 0); }
F(ExitProcess) {
    Log("ExitProcess(%u)", Arg(c, 0));
    fflush(nullptr);
    _exit(int(Arg(c, 0)));
}
F(GetDiskFreeSpaceA) {
    if (Arg(c, 1)) W32(Arg(c, 1), 64);
    if (Arg(c, 2)) W32(Arg(c, 2), 512);
    if (Arg(c, 3)) W32(Arg(c, 3), 1u << 20);
    if (Arg(c, 4)) W32(Arg(c, 4), 1u << 21);
    Return(c, 1, 5);
}
F(GetUserDefaultLangID) { Return(c, 0x0409, 0); }
F(lstrcpyA) {
    strcpy(Str(Arg(c, 0)), Str(Arg(c, 1)));
    Return(c, Arg(c, 0), 2);
}
void FileTimeToTm(uint64_t ft, struct tm* tm, uint32_t* ms) {
    uint64_t secs = ft / 10000000ull;
    *ms = uint32_t((ft / 10000ull) % 1000);
    time_t t = time_t(int64_t(secs) - 11644473600ll);
    gmtime_r(&t, tm);
}
F(FileTimeToSystemTime) {
    uint32_t in = Arg(c, 0), out = Arg(c, 1);
    uint64_t ft = uint64_t(R32(in)) | (uint64_t(R32(in + 4)) << 32);
    struct tm tm;
    uint32_t ms;
    FileTimeToTm(ft, &tm, &ms);
    W16(out, uint16_t(tm.tm_year + 1900));
    W16(out + 2, uint16_t(tm.tm_mon + 1));
    W16(out + 4, uint16_t(tm.tm_wday));
    W16(out + 6, uint16_t(tm.tm_mday));
    W16(out + 8, uint16_t(tm.tm_hour));
    W16(out + 10, uint16_t(tm.tm_min));
    W16(out + 12, uint16_t(tm.tm_sec));
    W16(out + 14, uint16_t(ms));
    Return(c, 1, 2);
}
F(FileTimeToLocalFileTime) {  // the guest's time zone is UTC
    W32(Arg(c, 1), R32(Arg(c, 0)));
    W32(Arg(c, 1) + 4, R32(Arg(c, 0) + 4));
    Return(c, 1, 2);
}
// GetDateFormatA / GetTimeFormatA(locale, flags, SYSTEMTIME*, format, buf, cch): fixed US formats.
uint32_t FormatTo(Ctx* c, const char* text) {
    uint32_t buf = Arg(c, 4), cap = Arg(c, 5);
    uint32_t n = uint32_t(strlen(text)) + 1;
    if (cap == 0) return n;
    if (cap < n) {
        SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
        return 0;
    }
    memcpy(Str(buf), text, n);
    return n;
}
F(GetDateFormatA) {
    char t[32];
    uint32_t st = Arg(c, 2);
    if (st) snprintf(t, sizeof(t), "%u/%u/%u", R16(st + 2), R16(st + 6), R16(st));
    else strcpy(t, "1/1/2005");
    Return(c, FormatTo(c, t), 6);
}
F(GetTimeFormatA) {
    char t[32];
    uint32_t st = Arg(c, 2);
    if (st) {
        unsigned h = R16(st + 8);
        snprintf(t, sizeof(t), "%u:%02u:%02u %s", h % 12 ? h % 12 : 12, R16(st + 10), R16(st + 12), h < 12 ? "AM" : "PM");
    } else {
        strcpy(t, "12:00:00 AM");
    }
    Return(c, FormatTo(c, t), 6);
}

// Fiber-local storage on thread-local slots (the UCRT of hook.dll asks for FlsAlloc through GetProcAddress).
thread_local uint32_t t_fls[128];
uint32_t g_fls_next = 1;
F(FlsAlloc) { Return(c, __atomic_fetch_add(&g_fls_next, 1, __ATOMIC_RELAXED), 1); }
F(FlsFree) { Return(c, 1, 1); }
F(FlsGetValue) { Return(c, Arg(c, 0) < 128 ? t_fls[Arg(c, 0)] : 0, 1); }
F(FlsSetValue) {
    if (Arg(c, 0) < 128) t_fls[Arg(c, 0)] = Arg(c, 1);
    Return(c, 1, 2);
}

// hook.dll's own needs (Detours patching, path checks, the UCRT startup)
F(VerifyVersionInfoW) { Return(c, 1, 4); }  // (info, type mask, 64-bit condition mask)
F(VerSetConditionMask) {  // (ULONGLONG mask, DWORD type, BYTE cond) -> ULONGLONG in edx:eax
    uint64_t mask = uint64_t(Arg(c, 0)) | (uint64_t(Arg(c, 1)) << 32);
    uint32_t type = Arg(c, 2), cond = Arg(c, 3) & 7;
    int bit = type == 1 ? 0 : type == 2 ? 1 : type == 4 ? 2 : type == 8 ? 3 : type == 16 ? 4 : type == 32 ? 5 : type == 128 ? 7 : 6;
    mask = (mask & ~(7ull << (3 * bit))) | (uint64_t(cond) << (3 * bit));
    c->edx = uint32_t(mask >> 32);
    Return(c, uint32_t(mask), 4);
}
F(WriteProcessMemory) {
    memcpy(Ptr<void>(Arg(c, 1)), Ptr<void>(Arg(c, 2)), Arg(c, 3));
    if (Arg(c, 4)) W32(Arg(c, 4), Arg(c, 3));
    Return(c, 1, 5);
}
F(UnmapViewOfFile) { Return(c, 1, 1); }
F(MapViewOfFile) { Return(c, 0, 5); }
F(CreateFileMappingW) { Return(c, 0, 6); }
F(QueryDosDeviceW) { Return(c, 0, 3); }
F(GetMappedFileNameW) { Return(c, 0, 4); }
F(GetLogicalDriveStringsW) {
    if (Arg(c, 0) >= 5 && Arg(c, 1)) {
        const uint16_t s[] = {'C', ':', '\\', 0, 0};
        for (int i = 0; i < 5; ++i) W16(Arg(c, 1) + 2u * uint32_t(i), s[i]);
    }
    Return(c, 4, 2);
}
F(EncodePointer) { Return(c, Arg(c, 0), 1); }
F(DecodePointer) { Return(c, Arg(c, 0), 1); }
F(GetStringTypeW) {  // (type, src, cch, out)
    uint32_t src = Arg(c, 1), out = Arg(c, 3);
    int32_t n = int32_t(Arg(c, 2));
    if (n < 0) {
        n = 0;
        while (R16(src + 2 * uint32_t(n))) ++n;
        ++n;
    }
    for (int32_t i = 0; i < n; ++i) {
        wint_t ch = R16(src + 2 * uint32_t(i));
        uint32_t t = 0;
        if (iswupper(ch)) t |= 0x1 | 0x100;
        if (iswlower(ch)) t |= 0x2 | 0x100;
        if (iswdigit(ch)) t |= 0x4;
        if (iswspace(ch)) t |= 0x8;
        if (iswpunct(ch)) t |= 0x10;
        if (iswcntrl(ch)) t |= 0x20;
        if (ch == ' ' || ch == '\t') t |= 0x40;
        if (iswxdigit(ch)) t |= 0x80;
        if (iswalpha(ch)) t |= 0x100;
        W16(out + 2 * uint32_t(i), uint16_t(t));
    }
    Return(c, 1, 4);
}
F(FlushInstructionCache) { Return(c, 1, 3); }
F(SetThreadContext) { Return(c, 1, 2); }
F(GetThreadContext) { Return(c, 1, 2); }
F(GetCurrentDirectoryW) {
    static const char kDir[] = "C:\\Game";
    uint32_t n = uint32_t(sizeof(kDir) - 1);
    if (Arg(c, 0) > n) {
        for (uint32_t i = 0; i <= n; ++i) W16(Arg(c, 1) + 2 * i, uint16_t(uint8_t(kDir[i])));
        Return(c, n, 2);
    } else {
        Return(c, n + 1, 2);
    }
}
F(IsValidCodePage) { Return(c, 1, 1); }
F(GetStartupInfoW) {
    for (uint32_t o = 0; o < 68; o += 4) W32(Arg(c, 0) + o, 0);
    W32(Arg(c, 0), 68);
    Return(c, 0, 1);
}
F(GetEnvironmentStringsW) {
    static uint32_t block = 0;
    if (!block) {
        block = HeapAlloc(16);
        for (int i = 0; i < 8; ++i) W16(block + 2u * uint32_t(i), 0);
    }
    Return(c, block, 0);
}
F(FreeEnvironmentStringsW) { Return(c, 1, 1); }
F(GetUserDefaultLCID) { Return(c, 0x0409, 0); }
F(EnumSystemLocalesA) { Return(c, 1, 2); }
F(IsValidLocale) { Return(c, 1, 2); }
F(GetDriveTypeW) { Return(c, 3, 1); }
F(GetConsoleCP) { Return(c, 437, 0); }
F(GetConsoleMode) { Return(c, 0, 2); }
F(WriteConsoleW) { Return(c, 0, 5); }

// ---------------------------------------------------------------- user32 / gdi32
F(FindWindowA) { Return(c, 0, 2); }
F(GetDlgItem) { Return(c, 0, 2); }
// Modal dialogs (FlatOut 2's first-run setup, which writes Savegame/device.cfg) run headless: the dialog procedure gets
// WM_INITDIALOG (it fills in its defaults) and then IDOK, as if the player confirmed them.
static uint32_t g_dlg_result;
static bool g_dlg_ended;
F(EndDialog) {
    g_dlg_result = Arg(c, 1);
    g_dlg_ended = true;
    Return(c, 1, 2);
}
F(SetWindowTextA) { Return(c, 1, 2); }
F(DialogBoxParamA) {
    const uint32_t hdlg = 0xd1a0, proc = Arg(c, 3), lparam = Arg(c, 4);
    g_dlg_ended = false;
    g_dlg_result = 1;  // IDOK
    if (proc) {
        GuestCall(proc, {hdlg, 0x0110u /* WM_INITDIALOG */, 0, lparam});
        if (!g_dlg_ended) GuestCall(proc, {hdlg, 0x0111u /* WM_COMMAND */, 1 /* IDOK */, 0});
    }
    Log("DialogBoxParamA(template %08x): auto-confirmed, result %u", Arg(c, 1), g_dlg_result);
    Return(c, g_dlg_result, 5);
}
F(GetFocus) { Return(c, HostWindow(), 0); }
F(DestroyMenu) { Return(c, 1, 1); }
F(DrawTextA) { Return(c, 0, 5); }
F(SetRect) {
    uint32_t r = Arg(c, 0);
    for (int i = 0; i < 4; ++i) W32(r + 4 * uint32_t(i), Arg(c, 1 + i));
    Return(c, 1, 5);
}
F(AdjustWindowRect) { Return(c, 1, 3); }  // borderless: the client area is the window
F(GetWindowPlacement) {
    uint32_t p = Arg(c, 1);
    for (uint32_t o = 0; o < 44; o += 4) W32(p + o, 0);
    W32(p, 44);
    W32(p + 8, 1);  // SW_SHOWNORMAL
    Return(c, 1, 2);
}
F(MapVirtualKeyA) { Return(c, MapVirtualKeyHost(Arg(c, 0), Arg(c, 1)), 2); }

// US layout: virtual key + shift state -> character (0: none).
int VkToChar(uint32_t vk, bool shift, bool caps) {
    if (vk >= 'A' && vk <= 'Z') return (shift != caps) ? int(vk) : int(vk) + 32;
    if (vk >= '0' && vk <= '9') return shift ? ")!@#$%^&*("[vk - '0'] : int(vk);
    if (vk >= 0x60 && vk <= 0x69) return int('0' + (vk - 0x60));
    switch (vk) {
        case 0x20: return ' ';
        case 0xba: return shift ? ':' : ';';
        case 0xbb: return shift ? '+' : '=';
        case 0xbc: return shift ? '<' : ',';
        case 0xbd: return shift ? '_' : '-';
        case 0xbe: return shift ? '>' : '.';
        case 0xbf: return shift ? '?' : '/';
        case 0xc0: return shift ? '~' : '`';
        case 0xdb: return shift ? '{' : '[';
        case 0xdc: return shift ? '|' : '\\';
        case 0xdd: return shift ? '}' : ']';
        case 0xde: return shift ? '"' : '\'';
        case 0x6a: return '*';
        case 0x6b: return '+';
        case 0x6d: return '-';
        case 0x6e: return '.';
        case 0x6f: return '/';
        default: return 0;
    }
}
int KeyChar(Ctx* c) {
    uint32_t state = Arg(c, 2);
    bool shift = state && (Str(state)[0x10] & 0x80);
    bool caps = state && (Str(state)[0x14] & 1);
    return VkToChar(Arg(c, 0), shift, caps);
}
F(ToAscii) {
    int ch = KeyChar(c);
    if (ch) W16(Arg(c, 3), uint16_t(ch));
    Return(c, ch ? 1 : 0, 5);
}
F(ToUnicode) {
    int ch = KeyChar(c);
    if (ch && Arg(c, 4) >= 1) W16(Arg(c, 3), uint16_t(ch));
    Return(c, ch ? 1 : 0, 6);
}

F(CreateCompatibleDC) { Return(c, 0x5001, 1); }
F(SetMapMode) { Return(c, 1, 2); }
F(GetObjectA) { Return(c, 0, 3); }
F(TextOutA) { Return(c, 1, 5); }
F(LineTo) { Return(c, 1, 3); }
F(SetTextColor) { Return(c, 0, 2); }
F(SetBkColor) { Return(c, 0, 2); }
F(SetBkMode) { Return(c, 1, 2); }
F(CreateDIBSection) {
    uint32_t bmi = Arg(c, 1), pbits = Arg(c, 3);
    int32_t w = int32_t(R32(bmi + 4)), h = int32_t(R32(bmi + 8));
    uint32_t bpp = R16(bmi + 14);
    if (h < 0) h = -h;
    uint32_t size = ((uint32_t(w) * bpp + 31) / 32 * 4) * uint32_t(h);
    uint32_t bits = size ? HeapAlloc(size) : 0;
    if (bits) memset(Str(bits), 0, size);
    if (pbits) W32(pbits, bits);
    Return(c, bits ? 0x5005 : 0, 6);
}
F(CreateFontIndirectA) { Return(c, 0x5002, 1); }
F(GdiFlush) { Return(c, 1, 0); }
F(GetDeviceGammaRamp) { Return(c, 0, 2); }
F(SetICMMode) { Return(c, 1, 2); }
F(SelectObject) { Return(c, 0x5003, 2); }
F(GetStockObject) { Return(c, 0x5004, 1); }
F(MoveToEx) { Return(c, 1, 4); }

// ---------------------------------------------------------------- ole32 / winmm
F(CoInitialize) { Return(c, 0, 1); }
F(CoUninitialize) { Return(c, 0, 0); }
F(CoCreateInstance) {
    if (Arg(c, 4)) W32(Arg(c, 4), 0);
    Return(c, 0x80040154u, 5);  // REGDB_E_CLASSNOTREG
}
F(timeGetTime) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    static const timespec t0 = [] { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t; }();
    double ms = double(ts.tv_sec - t0.tv_sec) * 1000.0 + double(ts.tv_nsec - t0.tv_nsec) / 1e6;
    static const double scale = SettingInt("time_scale", 1) > 1 ? double(SettingInt("time_scale", 1)) : 1.0;
    Return(c, uint32_t(ms * scale), 0);
}

// ---------------------------------------------------------------- DirectSound ordinals
// DirectSoundEnumerateA: one default device (NULL GUID).
F(DirectSoundEnumerateA) {
    uint32_t cb = Arg(c, 0), ctx = Arg(c, 1);
    static uint32_t desc = GuestStrdup("Primary Sound Driver"), mod = GuestStrdup("");
    // audio = 0: list no device, so FMOD picks its no-sound output instead of failing DirectSoundCreate half-way
    if (cb && SettingInt("audio", 1) != 0) GuestCall(cb, {0, desc, mod, ctx});
    Return(c, 0, 2);
}
F(DirectSoundCaptureEnumerateA) { Return(c, 0, 2); }
F(DirectSoundCaptureCreate8) {
    if (Arg(c, 1)) W32(Arg(c, 1), 0);
    Return(c, 0x88780078u, 3);  // DSERR_NODRIVER
}

// ---------------------------------------------------------------- Winsock on BSD sockets
thread_local uint32_t t_wsa_error = 0;
static std::string HexHead(uint32_t addr, size_t n) {
    std::string out;
    const uint8_t* p = Ptr<uint8_t>(addr);
    char b[4];
    for (size_t i = 0; i < n && i < 40; ++i) { snprintf(b, sizeof(b), "%02x", p[i]); out += b; }
    return out;
}

// FO2RE_TRACE_NET=1: log the guest's Winsock traffic (addresses, sizes) for LAN tunnelling work.
static const char* const kRoomHost = "fo2re-room";
static bool NetTrace() {
    static const bool on = getenv("FO2RE_TRACE_NET") != nullptr;
    return on;
}
static const char* SockAddrStr(uint32_t addr, char* buf, size_t n) {
    if (!addr) { snprintf(buf, n, "-"); return buf; }
    uint16_t fam = uint16_t(R32(addr) & 0xffff);
    if (fam != 2) { snprintf(buf, n, "fam%u", fam); return buf; }
    const uint8_t* p = Ptr<uint8_t>(addr);
    snprintf(buf, n, "%u.%u.%u.%u:%u", p[4], p[5], p[6], p[7], p[2] << 8 | p[3]);
    return buf;
}

uint32_t WsaError(int e) {
    switch (e) {
        case EWOULDBLOCK: return 10035;
        case EINPROGRESS: return 10036;
        case EALREADY: return 10037;
        case ENOTSOCK: return 10038;
        case EMSGSIZE: return 10040;
        case EPROTONOSUPPORT: return 10043;
        case EOPNOTSUPP: return 10045;
        case EAFNOSUPPORT: return 10047;
        case EADDRINUSE: return 10048;
        case EADDRNOTAVAIL: return 10049;
        case ENETUNREACH: return 10051;
        case ECONNABORTED: return 10053;
        case ECONNRESET: return 10054;
        case ENOTCONN: return 10057;
        case ETIMEDOUT: return 10060;
        case ECONNREFUSED: return 10061;
        case EHOSTUNREACH: return 10065;
        case EINVAL: return 10022;
        case EBADF: return 10009;
        case EACCES: return 10013;
        case EFAULT: return 10014;
        case EINTR: return 10004;
        default: return 10000u + uint32_t(e);
    }
}
uint32_t SockResult(Ctx* c, long r, int args) {
    if (r < 0) {
        t_wsa_error = WsaError(errno);
        Return(c, 0xffffffffu, args);
        return 0;
    }
    Return(c, uint32_t(r), args);
    return 1;
}

// ---- virtual LAN routing ----
// While a room is connected (vlan state CONNECTED) every bound UDP socket of the game goes through the vlan instead
// of the real network: bind -> vlan_udp_bind, sends to 10.77.x.y / broadcast -> vlan_udp_sendto, receives come from
// vlan_udp_recvfrom with the 10.77.x.y source. The decision is lazy and per operation: a UDP socket that was bound
// before the room came up (real bind) switches over on its next use, so the order "open room / open LAN menu" does
// not matter. The real fd stays open as a placeholder (fd numbers, SO_BROADCAST/FIONBIO calls still work). Without a
// room nothing changes and real LAN works as before.
struct VSock {
    bool dgram = false, bound = false, virt = false;
    uint16_t port = 0;
    int vh = -1;
};
static std::mutex g_vs_mu;
static std::map<int, VSock> g_vs;
static bool RoomUp() { return vlan_status().state == VLAN_CONNECTED; }
// vlan handle of a routed socket; -1 = a real socket; -2 = routed, but the room is down right now
static int VHandle(int fd) {
    std::lock_guard<std::mutex> lock(g_vs_mu);
    auto it = g_vs.find(fd);
    if (it == g_vs.end() || !it->second.dgram || !it->second.bound) return -1;
    VSock& v = it->second;
    if (!RoomUp()) return v.virt ? -2 : -1;
    v.virt = true;
    if (v.vh < 0 || (vlan_ready(v.vh) & VLAN_ERR)) {
        v.vh = vlan_udp_bind(v.port);
        if (NetTrace()) Log("net: socket %d routed to the vlan, port %u -> handle %d", fd, v.port, v.vh);
    }
    return v.vh >= 0 ? v.vh : -2;
}
static void VFill(uint32_t sa, uint32_t ip, uint16_t port) {
    if (!sa) return;
    for (uint32_t o = 0; o < 16; o += 4) W32(sa + o, 0);
    W16(sa, 2);
    W16(sa + 2, __builtin_bswap16(port));
    W32(sa + 4, __builtin_bswap32(ip));
}
static long VSend(int vh, const void* data, size_t len, uint32_t to) {
    uint32_t ip = 0;
    uint16_t port = 0;
    if (!to || uint16_t(R32(to) & 0xffff) != 2) { errno = EINVAL; return -1; }
    ip = __builtin_bswap32(R32(to + 4));
    port = __builtin_bswap16(uint16_t(R32(to) >> 16));
    if (vh < 0) { errno = ENETDOWN; return -1; }
    if (ip != 0xffffffffu && (ip >> 16) != 0x0a4d) { errno = ENETUNREACH; return -1; }
    int r = vlan_udp_sendto(vh, ip, port, data, len);
    if (r < 0) { errno = EWOULDBLOCK; return -1; }
    return long(len);
}
static long VRecv(int vh, uint32_t buf, uint32_t len, uint32_t from, uint32_t fromlen) {
    uint32_t ip = 0;
    uint16_t port = 0;
    if (vh < 0) { errno = EWOULDBLOCK; return -1; }  // room down: nothing arrives, the receive stays pending
    int r = vlan_udp_recvfrom(vh, Ptr<void>(buf), len, &ip, &port);
    if (r == VLAN_WOULDBLOCK) { errno = EWOULDBLOCK; return -1; }
    if (r < 0) { errno = ENETDOWN; return -1; }
    VFill(from, ip, port);
    if (from && fromlen) W32(fromlen, 16);
    return r;
}

F(WSAStartup) {
    uint32_t d = Arg(c, 1);
    if (d) {
        for (uint32_t o = 0; o < 400; o += 4) W32(d + o, 0);
        W16(d, uint16_t(Arg(c, 0)));
        W16(d + 2, 0x0202);
        strcpy(Str(d + 4), "WinSock 2.0");
        W16(d + 390, 32767);
        W16(d + 392, 65467);
    }
    Return(c, 0, 2);
}
F(WSACleanup) { Return(c, 0, 0); }
F(WSAGetLastError) { Return(c, t_wsa_error, 0); }
F(socket) {
    int type = int(Arg(c, 1)), proto = int(Arg(c, 2));
    long r = ::socket(int(Arg(c, 0)), type, proto);
    // test only: two instances on one machine can share the UDP ports
    if (r >= 0 && type == 2 && getenv("FO2RE_NET_REUSE")) {
        int one = 1;
        ::setsockopt(int(r), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }
    if (r >= 0) {
        std::lock_guard<std::mutex> lock(g_vs_mu);
        g_vs[int(r)] = VSock{type == 2};
    }
    if (NetTrace()) Log("net: socket(af %u, type %d, proto %d) = %ld", Arg(c, 0), type, proto, r);
    SockResult(c, r, 3);
}
static void DropPending(int fd);
F(closesocket) {
    DropPending(int(Arg(c, 0)));
    {
        std::lock_guard<std::mutex> lock(g_vs_mu);
        auto it = g_vs.find(int(Arg(c, 0)));
        if (it != g_vs.end()) {
            if (it->second.vh >= 0) vlan_close(it->second.vh);
            g_vs.erase(it);
        }
    }
    SockResult(c, ::close(int(Arg(c, 0))), 1);
}
F(bind) {
    if (Arg(c, 2) >= 8 && uint16_t(R32(Arg(c, 1)) & 0xffff) == 2) {
        bool dgram = false;
        {
            std::lock_guard<std::mutex> lock(g_vs_mu);
            auto it = g_vs.find(int(Arg(c, 0)));
            if (it != g_vs.end() && it->second.dgram) {
                dgram = true;
                it->second.bound = true;
                it->second.port = __builtin_bswap16(uint16_t(R32(Arg(c, 1)) >> 16));
            }
        }
        if (dgram && RoomUp()) {  // routed socket: the real port is not taken
            int vh = VHandle(int(Arg(c, 0)));
            if (NetTrace()) { char b[48]; Log("net: bind(%u, %s) = vlan handle %d", Arg(c, 0), SockAddrStr(Arg(c, 1), b, 48), vh); }
            if (vh < 0) { t_wsa_error = 10048; Return(c, 0xffffffffu, 3); return; }
            Return(c, 0, 3);
            return;
        }
    }
    long r = ::bind(int(Arg(c, 0)), Ptr<sockaddr>(Arg(c, 1)), socklen_t(Arg(c, 2)));
    if (NetTrace()) { char b[48]; Log("net: bind(%u, %s) = %ld", Arg(c, 0), SockAddrStr(Arg(c, 1), b, 48), r); }
    SockResult(c, r, 3);
}
F(connect) {
    long r = ::connect(int(Arg(c, 0)), Ptr<sockaddr>(Arg(c, 1)), socklen_t(Arg(c, 2)));
    if (NetTrace()) { char b[48]; Log("net: connect(%u, %s) = %ld", Arg(c, 0), SockAddrStr(Arg(c, 1), b, 48), r); }
    if (r < 0 && errno == EINPROGRESS) errno = EWOULDBLOCK;
    SockResult(c, r, 3);
}
F(listen) {
    if (NetTrace()) Log("net: listen(%u, %u)", Arg(c, 0), Arg(c, 1));
    SockResult(c, ::listen(int(Arg(c, 0)), int(Arg(c, 1))), 2);
}
F(accept) {
    socklen_t len = Arg(c, 2) ? socklen_t(R32(Arg(c, 2))) : 0;
    long r = ::accept(int(Arg(c, 0)), Ptr<sockaddr>(Arg(c, 1)), Arg(c, 2) ? &len : nullptr);
    if (r >= 0 && Arg(c, 2)) W32(Arg(c, 2), len);
    if (NetTrace() && r >= 0) { char b[48]; Log("net: accept(%u) = %ld from %s", Arg(c, 0), r, SockAddrStr(Arg(c, 1), b, 48)); }
    SockResult(c, r, 3);
}
F(send) {
    long r = ::send(int(Arg(c, 0)), Ptr<void>(Arg(c, 1)), Arg(c, 2), MSG_NOSIGNAL);
    if (NetTrace()) Log("net: send(%u, %u bytes) = %ld", Arg(c, 0), Arg(c, 2), r);
    SockResult(c, r, 4);
}
F(recv) {
    long r = ::recv(int(Arg(c, 0)), Ptr<void>(Arg(c, 1)), Arg(c, 2), int(Arg(c, 3)) & 2);
    if (NetTrace() && r > 0) Log("net: recv(%u) = %ld", Arg(c, 0), r);
    SockResult(c, r, 4);
}
F(sendto) {
    if (int vh = VHandle(int(Arg(c, 0))); vh != -1) {
        long r = VSend(vh, Ptr<void>(Arg(c, 1)), Arg(c, 2), Arg(c, 4));
        if (NetTrace()) { char b[48]; Log("net: vlan sendto(%u, %u bytes, %s) = %ld", Arg(c, 0), Arg(c, 2), SockAddrStr(Arg(c, 4), b, 48), r); }
        SockResult(c, r, 6);
        return;
    }
    long r = ::sendto(int(Arg(c, 0)), Ptr<void>(Arg(c, 1)), Arg(c, 2), MSG_NOSIGNAL, Ptr<sockaddr>(Arg(c, 4)),
                      socklen_t(Arg(c, 5)));
    if (NetTrace()) { char b[48]; Log("net: sendto(%u, %u bytes, %s) = %ld [%s]", Arg(c, 0), Arg(c, 2), SockAddrStr(Arg(c, 4), b, 48), r, HexHead(Arg(c, 1), Arg(c, 2)).c_str()); }
    SockResult(c, r, 6);
}
F(recvfrom) {
    if (int vh = VHandle(int(Arg(c, 0))); vh != -1) {
        long r = VRecv(vh, Arg(c, 1), Arg(c, 2), Arg(c, 4), Arg(c, 5));
        if (NetTrace() && r > 0) { char b[48]; Log("net: vlan recvfrom(%u) = %ld from %s", Arg(c, 0), r, SockAddrStr(Arg(c, 4), b, 48)); }
        SockResult(c, r, 6);
        return;
    }
    socklen_t len = Arg(c, 5) ? socklen_t(R32(Arg(c, 5))) : 0;
    long r = ::recvfrom(int(Arg(c, 0)), Ptr<void>(Arg(c, 1)), Arg(c, 2), int(Arg(c, 3)) & 2, Ptr<sockaddr>(Arg(c, 4)),
                        Arg(c, 5) ? &len : nullptr);
    if (r >= 0 && Arg(c, 5)) W32(Arg(c, 5), len);
    if (NetTrace() && r > 0) { char b[48]; Log("net: recvfrom(%u) = %ld from %s", Arg(c, 0), r, SockAddrStr(Arg(c, 4), b, 48)); }
    SockResult(c, r, 6);
}
F(ioctlsocket) {
    int fd = int(Arg(c, 0));
    uint32_t cmd = Arg(c, 1), arg = Arg(c, 2);
    if (cmd == 0x8004667eu) {  // FIONBIO
        int fl = fcntl(fd, F_GETFL, 0);
        fl = R32(arg) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
        SockResult(c, fcntl(fd, F_SETFL, fl), 3);
    } else if (cmd == 0x4004667fu) {  // FIONREAD
        int n = 0;
        long r = ioctl(fd, FIONREAD, &n);
        W32(arg, uint32_t(n));
        SockResult(c, r, 3);
    } else {
        t_wsa_error = 10022;
        Return(c, 0xffffffffu, 3);
    }
}
bool MapSockOpt(uint32_t level, uint32_t opt, int* hl, int* ho) {
    if (level == 0xffff) {
        *hl = SOL_SOCKET;
        switch (opt) {
            case 0x4: *ho = SO_REUSEADDR; return true;
            case 0x8: *ho = SO_KEEPALIVE; return true;
            case 0x20: *ho = SO_BROADCAST; return true;
            case 0x1001: *ho = SO_SNDBUF; return true;
            case 0x1002: *ho = SO_RCVBUF; return true;
            case 0x1007: *ho = SO_ERROR; return true;
            case 0x1008: *ho = SO_TYPE; return true;
            default: return false;
        }
    }
    if (level == 6 && opt == 1) {
        *hl = IPPROTO_TCP;
        *ho = TCP_NODELAY;
        return true;
    }
    return false;
}
F(setsockopt) {
    int hl, ho;
    if (!MapSockOpt(Arg(c, 1), Arg(c, 2), &hl, &ho)) {
        Return(c, 0, 5);  // options with no host equivalent (SO_DONTLINGER, ...) are accepted
        return;
    }
    int v = 0;
    memcpy(&v, Ptr<void>(Arg(c, 3)), Arg(c, 4) < 4 ? Arg(c, 4) : 4);
    if (NetTrace()) Log("net: setsockopt(%u, level %x, opt %x, val %d)", Arg(c, 0), Arg(c, 1), Arg(c, 2), v);
    SockResult(c, ::setsockopt(int(Arg(c, 0)), hl, ho, &v, sizeof(v)), 5);
}
F(getsockopt) {
    int hl, ho;
    if (!MapSockOpt(Arg(c, 1), Arg(c, 2), &hl, &ho)) {
        t_wsa_error = 10042;  // WSAENOPROTOOPT
        Return(c, 0xffffffffu, 5);
        return;
    }
    int v = 0;
    socklen_t len = sizeof(v);
    long r = ::getsockopt(int(Arg(c, 0)), hl, ho, &v, &len);
    if (r == 0) {
        W32(Arg(c, 3), uint32_t(v));
        W32(Arg(c, 4), 4);
    }
    SockResult(c, r, 5);
}
F(getsockname) {
    if (int vh = VHandle(int(Arg(c, 0))); vh != -1) {
        uint16_t port;
        { std::lock_guard<std::mutex> lock(g_vs_mu); port = g_vs[int(Arg(c, 0))].port; }
        VFill(Arg(c, 1), vlan_self_ip(), port);
        W32(Arg(c, 2), 16);
        Return(c, 0, 3);
        return;
    }
    socklen_t len = socklen_t(R32(Arg(c, 2)));
    long r = ::getsockname(int(Arg(c, 0)), Ptr<sockaddr>(Arg(c, 1)), &len);
    if (r == 0) W32(Arg(c, 2), len);
    SockResult(c, r, 3);
}
F(shutdown) { SockResult(c, ::shutdown(int(Arg(c, 0)), int(Arg(c, 1))), 2); }
// fd_set of Winsock: u_int count; SOCKET array[64].
F(select) {
    struct Set {
        uint32_t addr;
        short events;
    } sets[3] = {{Arg(c, 1), POLLIN}, {Arg(c, 2), POLLOUT}, {Arg(c, 3), POLLPRI}};
    std::vector<pollfd> fds;
    std::vector<int> vhs;  // vlan handle per entry of fds (-1 real; the pollfd of a routed socket is not polled)
    bool anyVirt = false, anyReal = false;
    for (auto& s : sets) {
        if (!s.addr) continue;
        uint32_t n = R32(s.addr);
        for (uint32_t i = 0; i < n && i < 64; ++i) {
            int fd = int(R32(s.addr + 4 + 4 * i));
            int vh = VHandle(fd);
            vhs.push_back(vh == -1 ? -1 : (vh < 0 ? -2 : vh));
            (vh == -1 ? anyReal : anyVirt) = true;
            fds.push_back({fd, s.events, 0});
        }
    }
    int timeout = -1;
    if (Arg(c, 4)) timeout = int(int32_t(R32(Arg(c, 4))) * 1000 + int32_t(R32(Arg(c, 4) + 4)) / 1000);
    int r = 0;
    if (fds.empty()) {
        if (timeout > 0) usleep(useconds_t(timeout) * 1000);
    } else if (!anyVirt) {
        r = ::poll(fds.data(), fds.size(), timeout);
    } else {
        // routed (vlan) sockets: poll the real ones without blocking, ask the vlan for the others, and wait in
        // short slices (vlan_wait wakes at once on traffic; no busy spin)
        auto start = std::chrono::steady_clock::now();
        for (;;) {
            std::vector<pollfd> real;
            for (size_t k = 0; k < fds.size(); ++k) {
                fds[k].revents = 0;
                if (vhs[k] == -1) real.push_back(fds[k]);
            }
            if (!real.empty()) ::poll(real.data(), real.size(), 0);
            size_t ri = 0;
            r = 0;
            for (size_t k = 0; k < fds.size(); ++k) {
                if (vhs[k] == -1) {
                    fds[k].revents = real[ri++].revents;
                } else if (vhs[k] == -2) {
                    fds[k].revents = POLLERR;
                } else {
                    uint32_t rd = vlan_ready(vhs[k]);
                    if (fds[k].events == POLLIN && (rd & (VLAN_READ | VLAN_ERR))) fds[k].revents = POLLIN;
                    if (fds[k].events == POLLOUT && (rd & VLAN_WRITE)) fds[k].revents = POLLOUT;
                }
                if (fds[k].revents) ++r;
            }
            if (r > 0) break;
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            if (timeout >= 0 && ms >= timeout) break;
            int slice = timeout < 0 ? 5 : int(std::min<int64_t>(5, timeout - ms));
            if (anyReal) usleep(2000);
            else vlan_wait(slice);
        }
    }
    if (r < 0) {
        SockResult(c, -1, 5);
        return;
    }
    size_t k = 0;
    uint32_t total = 0;
    for (auto& s : sets) {
        if (!s.addr) continue;
        uint32_t n = R32(s.addr), out = 0;
        for (uint32_t i = 0; i < n && i < 64; ++i, ++k) {
            short re = fds[k].revents;
            bool hit = s.events == POLLIN ? (re & (POLLIN | POLLHUP | POLLERR)) : s.events == POLLOUT ? (re & (POLLOUT | POLLERR)) : (re & POLLPRI);
            if (hit) W32(s.addr + 4 + 4 * out++, uint32_t(fds[k].fd));
        }
        W32(s.addr, out);
        total += out;
    }
    Return(c, total, 5);
}
F(__WSAFDIsSet) {
    uint32_t s = Arg(c, 0), set = Arg(c, 1), n = R32(set);
    uint32_t r = 0;
    for (uint32_t i = 0; i < n && i < 64; ++i)
        if (R32(set + 4 + 4 * i) == s) r = 1;
    Return(c, r, 2);
}
F(gethostname) {
    char buf[256];
    if (RoomUp()) strcpy(buf, kRoomHost);  // the game resolves this name to learn its own address
    else if (::gethostname(buf, sizeof(buf)) != 0) strcpy(buf, "localhost");
    if (NetTrace()) Log("net: gethostname = %s", buf);
    PutString(Arg(c, 0), Arg(c, 1), buf);
    Return(c, 0, 2);
}
// Best non-loopback IPv4 of this device (host order), for real LAN when no room is up.
// Android's hostname often resolves only to 127.0.0.1, which the game discards — without a usable
// address, join requests advertise nothing and home Wi‑Fi multiplayer fails. FO2RE_LAN_IP=a.b.c.d overrides.
static uint32_t LocalLanIp() {
    if (const char* e = getenv("FO2RE_LAN_IP")) {
        in_addr a{};
        if (inet_pton(AF_INET, e, &a) == 1) return ntohl(a.s_addr);
    }
    struct ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0) return 0;
    uint32_t best = 0;
    int bestScore = -1;
    for (struct ifaddrs* p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !p->ifa_name) continue;
        if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
        uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(p->ifa_addr)->sin_addr.s_addr);
        if ((ip >> 24) == 127 || ip == 0 || ip == 0xffffffffu) continue;
        const char* n = p->ifa_name;
        bool named = !strncmp(n, "wlan", 4) || !strncmp(n, "wl", 2) || !strncmp(n, "eth", 3) ||
                     !strncmp(n, "en", 2) || !strcmp(n, "ap0");
        bool priv = (ip >> 24) == 10 || ((ip >> 24) == 192 && ((ip >> 16) & 0xff) == 168) ||
                    ((ip >> 24) == 172 && ((ip >> 16) & 0xff) >= 16 && ((ip >> 16) & 0xff) <= 31);
        int score = (named ? 4 : 0) + (priv ? 2 : 0);
        if (score > bestScore) {
            bestScore = score;
            best = ip;
        }
    }
    freeifaddrs(ifa);
    return best;
}
// hostent with a single IPv4 (ip is host order); name copied into the block.
static uint32_t HostentIpv4(uint32_t ip, const char* name) {
    static thread_local uint32_t block = 0;
    if (!block) block = HeapAlloc(128);
    uint32_t b = block;
    W32(b, b + 32);
    W32(b + 4, b + 24);
    W16(b + 8, 2);
    W16(b + 10, 4);
    W32(b + 12, b + 16);
    W32(b + 16, b + 28);
    W32(b + 20, 0);
    W32(b + 24, 0);
    W32(b + 28, __builtin_bswap32(ip));
    strncpy(Str(b + 32), name, 90);
    Str(b + 32)[90] = 0;
    return b;
}
F(gethostbyname) {
    if (NetTrace()) Log("net: gethostbyname(%s)", Str(Arg(c, 0)));
    struct addrinfo hints = {}, *res = nullptr;
    hints.ai_family = AF_INET;
    const char* name = Str(Arg(c, 0));
    char own[256] = "";
    ::gethostname(own, sizeof(own));
    bool self = !strcmp(name, own) || !strcmp(name, kRoomHost) || !strcmp(name, "localhost");
    if (self) {
        if (uint32_t roomIp = RoomUp() ? vlan_self_ip() : 0) {
            // own name while a room is up: the virtual address (the game drops 127.0.0.1)
            Return(c, HostentIpv4(roomIp, kRoomHost), 1);
            return;
        }
        if (uint32_t lanIp = LocalLanIp()) {
            // real LAN: advertise the Wi‑Fi (or other) address instead of loopback
            if (NetTrace()) {
                Log("net: gethostbyname(%s) -> local %u.%u.%u.%u", name, (lanIp >> 24) & 255, (lanIp >> 16) & 255,
                    (lanIp >> 8) & 255, lanIp & 255);
            }
            Return(c, HostentIpv4(lanIp, name), 1);
            return;
        }
    }
    if (getaddrinfo(name, nullptr, &hints, &res) != 0 || !res) {
        t_wsa_error = 11001;  // WSAHOST_NOT_FOUND
        Return(c, 0, 1);
        return;
    }
    uint32_t net = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    // Hostname resolved only to loopback: still prefer a real interface IP for self lookups.
    if (self && (net == htonl(INADDR_LOOPBACK) || net == 0)) {
        if (uint32_t lanIp = LocalLanIp()) {
            Return(c, HostentIpv4(lanIp, name), 1);
            return;
        }
    }
    Return(c, HostentIpv4(ntohl(net), name), 1);
}
F(inet_addr) {
    in_addr_t a = ::inet_addr(Str(Arg(c, 0)));
    Return(c, a, 1);
}
F(inet_ntoa) {
    static thread_local uint32_t buf = 0;
    if (!buf) buf = HeapAlloc(32);
    in_addr a;
    a.s_addr = Arg(c, 0);
    strcpy(Str(buf), ::inet_ntoa(a));
    Return(c, buf, 1);
}
F(htons) { Return(c, uint32_t(__builtin_bswap16(uint16_t(Arg(c, 0)))), 1); }
F(ntohs) { Return(c, uint32_t(__builtin_bswap16(uint16_t(Arg(c, 0)))), 1); }
F(htonl) { Return(c, __builtin_bswap32(Arg(c, 0)), 1); }
F(ntohl) { Return(c, __builtin_bswap32(Arg(c, 0)), 1); }

// ---- overlapped UDP (WSASendTo / WSARecvFrom + WSAWaitForMultipleEvents) ----
// The game's LAN transport posts WSARecvFrom with an OVERLAPPED + event per socket and waits for the events.
// Sends complete at once; a receive with no datagram is parked here and completed by the waiting thread.
struct PendingRecv {
    int fd;
    uint32_t buf, len, from, fromlen, event;
    bool done = false;
    long bytes = 0;
    uint32_t err = 0;
};
static std::mutex g_pend_mutex;
static std::map<uint32_t, PendingRecv> g_pending;  // by guest OVERLAPPED address

static long RecvInto(PendingRecv& p) {
    if (int vh = VHandle(p.fd); vh != -1) {
        long r = VRecv(vh, p.buf, p.len, p.from, p.fromlen);
        if (r > 0 && NetTrace()) {
            char b[48];
            Log("net: overlapped vlan recvfrom(%d) = %ld from %s [%s]", p.fd, r, SockAddrStr(p.from, b, 48), HexHead(p.buf, size_t(r)).c_str());
        }
        return r;
    }
    socklen_t fl = p.fromlen ? socklen_t(R32(p.fromlen)) : 0;
    long r = ::recvfrom(p.fd, Ptr<void>(p.buf), p.len, MSG_DONTWAIT, p.from ? Ptr<sockaddr>(p.from) : nullptr, p.fromlen ? &fl : nullptr);
    if (r >= 0 && p.fromlen) W32(p.fromlen, fl);
    if (r > 0 && NetTrace()) {
        char b[48];
        Log("net: overlapped recvfrom(%d) = %ld from %s [%s]", p.fd, r, SockAddrStr(p.from, b, 48), HexHead(p.buf, size_t(r)).c_str());
    }
    return r;
}
static void DropPending(int fd) {
    std::lock_guard<std::mutex> lock(g_pend_mutex);
    for (auto it = g_pending.begin(); it != g_pending.end();) it = it->second.fd == fd ? g_pending.erase(it) : std::next(it);
}
F(WSACreateEvent) { Return(c, NewManualEvent(), 0); }
F(WSACloseEvent) { Return(c, 1, 1); }
F(WSAResetEvent) {
    ResetEventHandle(Arg(c, 0));
    Return(c, 1, 1);
}
F(WSASendTo) {
    // s, WSABUF*, count, &sent, flags, to, tolen, overlapped, routine
    std::string data;
    for (uint32_t i = 0; i < Arg(c, 2); ++i) {
        uint32_t len = R32(Arg(c, 1) + 8 * i), p = R32(Arg(c, 1) + 8 * i + 4);
        data.append(Ptr<char>(p), len);
    }
    int vh = VHandle(int(Arg(c, 0)));
    long r = vh != -1 ? VSend(vh, data.data(), data.size(), Arg(c, 5))
                      : ::sendto(int(Arg(c, 0)), data.data(), data.size(), MSG_NOSIGNAL, Ptr<sockaddr>(Arg(c, 5)), socklen_t(Arg(c, 6)));
    if (NetTrace()) {
        char b[48], h[100] = "";
        for (size_t i = 0; i < data.size() && i < 40; ++i) snprintf(h + 2 * i, 4, "%02x", uint8_t(data[i]));
        Log("net: WSASendTo(%u, %zu bytes, %s) = %ld [%s]", Arg(c, 0), data.size(), SockAddrStr(Arg(c, 5), b, 48), r, h);
    }
    if (r >= 0 && Arg(c, 3)) W32(Arg(c, 3), uint32_t(r));
    SockResult(c, r < 0 ? -1 : 0, 9);
}
F(WSARecvFrom) {
    // s, WSABUF*, count, &recvd, &flags, from, &fromlen, overlapped, routine
    PendingRecv p{int(Arg(c, 0)), R32(Arg(c, 1) + 4), R32(Arg(c, 1)), Arg(c, 5), Arg(c, 6), 0};
    uint32_t ov = Arg(c, 7);
    if (ov) p.event = R32(ov + 0x10);
    long r = RecvInto(p);
    if (r >= 0) {
        if (Arg(c, 3)) W32(Arg(c, 3), uint32_t(r));
        if (Arg(c, 4)) W32(Arg(c, 4), 0);
        SockResult(c, 0, 9);
        return;
    }
    if ((errno == EWOULDBLOCK || errno == EAGAIN) && ov) {
        std::lock_guard<std::mutex> lock(g_pend_mutex);
        g_pending[ov] = p;
        if (NetTrace()) Log("net: WSARecvFrom(%d) pending, buf %u bytes", p.fd, p.len);
        t_wsa_error = 997;  // WSA_IO_PENDING
        Return(c, 0xffffffffu, 9);
        return;
    }
    SockResult(c, -1, 9);
}
F(WSAWaitForMultipleEvents) {
    uint32_t n = Arg(c, 0), handles = Arg(c, 1), timeout = Arg(c, 3);
    if (NetTrace()) { static std::atomic<int> k{0}; if (k++ < 5) Log("net: WSAWaitForMultipleEvents(%u events, timeout %u)", n, timeout); }
    auto start = std::chrono::steady_clock::now();
    for (;;) {
        bool virt = false, real = false;
        {
            std::lock_guard<std::mutex> lock(g_pend_mutex);
            std::vector<pollfd> fds;
            std::vector<uint32_t> keys;
            for (auto& [ov, p] : g_pending) {
                if (!p.done && VHandle(p.fd) != -1) {
                    bool w = false;
                    for (uint32_t i = 0; i < n; ++i) w |= R32(handles + 4 * i) == p.event;
                    if (!w) continue;
                    virt = true;
                    long r = RecvInto(p);
                    if (r < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) continue;
                    p.done = true;
                    p.bytes = r;
                    p.err = r < 0 ? WsaError(errno) : 0;
                    SignalEventHandle(p.event);
                    continue;
                }
                if (p.done) continue;
                bool wanted = false;
                for (uint32_t i = 0; i < n; ++i) wanted |= R32(handles + 4 * i) == p.event;
                if (!wanted) continue;
                fds.push_back({p.fd, POLLIN, 0});
                keys.push_back(ov);
                real = true;
            }
            if (!fds.empty()) {
                ::poll(fds.data(), fds.size(), 0);
                for (size_t k = 0; k < fds.size(); ++k) {
                    if (!(fds[k].revents & (POLLIN | POLLERR | POLLHUP))) continue;
                    PendingRecv& p = g_pending[keys[k]];
                    long r = RecvInto(p);
                    if (r < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) continue;
                    p.done = true;
                    p.bytes = r;
                    p.err = r < 0 ? WsaError(errno) : 0;
                    SignalEventHandle(p.event);
                }
            }
        }
        for (uint32_t i = 0; i < n; ++i)
            if (EventIsSet(R32(handles + 4 * i))) {
                Return(c, i, 5);
                return;
            }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (timeout != 0xffffffffu && uint64_t(ms) >= timeout) break;
        // routed sockets: block on the vlan (wakes at once on traffic) in <= 5 ms slices so events set by other
        // threads (the game's wake-up event) are still seen quickly
        if (virt && !real) vlan_wait(timeout == 0xffffffffu ? 5 : int(std::min<uint64_t>(5, timeout - uint64_t(ms))));
        else usleep(2000);
    }
    Return(c, 0x102, 5);  // WSA_WAIT_TIMEOUT
}
F(WSAGetOverlappedResult) {
    // s, overlapped, &transferred, wait, &flags
    std::lock_guard<std::mutex> lock(g_pend_mutex);
    auto it = g_pending.find(Arg(c, 1));
    if (it == g_pending.end() || !it->second.done) {
        t_wsa_error = it == g_pending.end() ? 6 : 996;  // WSA_INVALID_HANDLE / WSA_IO_INCOMPLETE
        Return(c, 0, 5);
        return;
    }
    PendingRecv p = it->second;
    g_pending.erase(it);
    if (p.err) {
        t_wsa_error = p.err;
        Return(c, 0, 5);
        return;
    }
    if (Arg(c, 2)) W32(Arg(c, 2), uint32_t(p.bytes));
    if (Arg(c, 4)) W32(Arg(c, 4), 0);
    Return(c, 1, 5);
}
F(WSAStringToAddressA) {
    // "a.b.c.d[:port]" -> sockaddr_in
    std::string str = Str(Arg(c, 0));
    uint16_t port = 0;
    size_t colon = str.find(':');
    if (colon != std::string::npos) {
        port = uint16_t(atoi(str.c_str() + colon + 1));
        str.resize(colon);
    }
    in_addr a;
    if (Arg(c, 1) != 2 || inet_pton(AF_INET, str.c_str(), &a) != 1 || !Arg(c, 3)) {
        t_wsa_error = 10022;
        Return(c, 0xffffffffu, 5);
        return;
    }
    uint32_t sa = Arg(c, 3);
    for (uint32_t o = 0; o < 16; o += 4) W32(sa + o, 0);
    W16(sa, 2);
    W16(sa + 2, __builtin_bswap16(port));
    W32(sa + 4, a.s_addr);
    if (Arg(c, 4)) W32(Arg(c, 4), 16);
    Return(c, 0, 5);
}

#undef F

#define K(n) {"kernel32.dll", #n, f_##n}
#define U(n) {"user32.dll", #n, f_##n}
#define G(n) {"gdi32.dll", #n, f_##n}
#define W(n) {"ws2_32.dll", #n, f_##n}, {"wsock32.dll", #n, f_##n}
const ImportDef kWinExt[] = {
    K(CompareStringA), K(GetWindowsDirectoryA), K(GetSystemDirectoryA), K(IsProcessorFeaturePresent), K(IsBadCodePtr),
    K(IsBadReadPtr), K(IsBadWritePtr), K(GetStringTypeA), K(GetEnvironmentStrings), K(FreeEnvironmentStringsA),
    K(HeapCreate), K(HeapDestroy), K(HeapSize), K(HeapReAlloc), K(SetStdHandle), K(SetHandleCount), K(LCMapStringA),
    K(VirtualProtect), K(PeekNamedPipe), K(RtlUnwind), K(GetOEMCP), K(GetCPInfo), K(ExitProcess), K(GetDiskFreeSpaceA),
    K(GetUserDefaultLangID), K(lstrcpyA), K(FileTimeToSystemTime), K(FileTimeToLocalFileTime), K(GetDateFormatA),
    K(GetTimeFormatA), K(VerifyVersionInfoW), K(VerSetConditionMask), K(WriteProcessMemory), K(UnmapViewOfFile),
    K(MapViewOfFile), K(CreateFileMappingW), K(QueryDosDeviceW), K(GetLogicalDriveStringsW), K(EncodePointer),
    K(DecodePointer), K(GetStringTypeW), K(FlushInstructionCache), K(SetThreadContext), K(GetThreadContext),
    K(GetCurrentDirectoryW), K(IsValidCodePage), K(GetStartupInfoW), K(GetEnvironmentStringsW),
    K(FreeEnvironmentStringsW), K(GetUserDefaultLCID), K(EnumSystemLocalesA), K(IsValidLocale), K(GetDriveTypeW),
    K(FlsAlloc), K(FlsFree), K(FlsGetValue), K(FlsSetValue), K(GetConsoleCP), K(GetConsoleMode), K(WriteConsoleW),
    {"psapi.dll", "GetMappedFileNameW", f_GetMappedFileNameW},
    U(FindWindowA), U(GetDlgItem), U(EndDialog), U(SetWindowTextA), U(DialogBoxParamA), U(GetFocus), U(DestroyMenu),
    U(DrawTextA), U(SetRect), U(AdjustWindowRect), U(GetWindowPlacement), U(MapVirtualKeyA), U(ToAscii), U(ToUnicode),
    G(CreateCompatibleDC), G(SetMapMode), G(GetObjectA), G(TextOutA), G(LineTo), G(SetTextColor), G(SetBkColor),
    G(SetBkMode), G(CreateDIBSection), G(CreateFontIndirectA), G(GdiFlush), G(GetDeviceGammaRamp), G(SetICMMode),
    G(SelectObject), G(GetStockObject), G(MoveToEx),
    {"ole32.dll", "CoInitialize", f_CoInitialize}, {"ole32.dll", "CoUninitialize", f_CoUninitialize},
    {"ole32.dll", "CoCreateInstance", f_CoCreateInstance}, {"winmm.dll", "timeGetTime", f_timeGetTime},
    {"dsound.dll", "#2", f_DirectSoundEnumerateA}, {"dsound.dll", "#7", f_DirectSoundCaptureEnumerateA},
    {"dsound.dll", "#12", f_DirectSoundCaptureCreate8},
    // FMOD 3.75 looks these up by name with GetProcAddress
    {"dsound.dll", "DirectSoundEnumerateA", f_DirectSoundEnumerateA},
    {"dsound.dll", "DirectSoundCaptureEnumerateA", f_DirectSoundCaptureEnumerateA},
    {"dsound.dll", "DirectSoundCaptureCreate8", f_DirectSoundCaptureCreate8},
    W(WSAStartup), W(WSACleanup), W(WSAGetLastError), W(socket), W(closesocket), W(bind), W(connect), W(listen),
    W(accept), W(send), W(recv), W(sendto), W(recvfrom), W(ioctlsocket), W(setsockopt), W(getsockopt),
    W(getsockname), W(shutdown), W(select), W(__WSAFDIsSet), W(gethostname), W(gethostbyname), W(inet_addr),
    W(WSACreateEvent), W(WSACloseEvent), W(WSAResetEvent), W(WSASendTo), W(WSARecvFrom),
    W(WSAWaitForMultipleEvents), W(WSAGetOverlappedResult), W(WSAStringToAddressA),
    W(inet_ntoa), W(htons), W(ntohs), W(htonl), W(ntohl),
    // ws2_32 imports by ordinal
    {"ws2_32.dll", "#1", f_accept},
    {"ws2_32.dll", "#2", f_bind},
    {"ws2_32.dll", "#3", f_closesocket},
    {"ws2_32.dll", "#4", f_connect},
    {"ws2_32.dll", "#6", f_getsockname},
    {"ws2_32.dll", "#7", f_getsockopt},
    {"ws2_32.dll", "#8", f_htonl},
    {"ws2_32.dll", "#9", f_htons},
    {"ws2_32.dll", "#10", f_ioctlsocket},
    {"ws2_32.dll", "#11", f_inet_addr},
    {"ws2_32.dll", "#12", f_inet_ntoa},
    {"ws2_32.dll", "#13", f_listen},
    {"ws2_32.dll", "#14", f_ntohl},
    {"ws2_32.dll", "#15", f_ntohs},
    {"ws2_32.dll", "#16", f_recv},
    {"ws2_32.dll", "#17", f_recvfrom},
    {"ws2_32.dll", "#18", f_select},
    {"ws2_32.dll", "#19", f_send},
    {"ws2_32.dll", "#20", f_sendto},
    {"ws2_32.dll", "#21", f_setsockopt},
    {"ws2_32.dll", "#22", f_shutdown},
    {"ws2_32.dll", "#23", f_socket},
    {"ws2_32.dll", "#52", f_gethostbyname},
    {"ws2_32.dll", "#57", f_gethostname},
    {"ws2_32.dll", "#111", f_WSAGetLastError},
    {"ws2_32.dll", "#115", f_WSAStartup},
    {"ws2_32.dll", "#116", f_WSACleanup},
    {"ws2_32.dll", "#151", f___WSAFDIsSet},
};
ImportRegistrar g_winext(kWinExt);

}  // namespace
}  // namespace native
