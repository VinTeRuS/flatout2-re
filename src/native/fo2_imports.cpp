// Leftover imports of FlatOut2.exe and d3dx9_30.dll that need no real implementation: audio devices of winmm/msacm32
// (FMOD falls back to DirectSound, see dsound.cpp), resources, GDI text, event-based Winsock calls, and a few CRT
// functions. Failure codes are the ones a machine without the feature returns, so the game runs on.
#include <cctype>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <string>

#include "win.h"

namespace native {
namespace {

// Stdcall import taking N dwords that returns V.
template <int N, uint32_t V>
void Ret(Ctx* c) { Return(c, V, N); }

constexpr uint32_t kNoDriver = 6;              // MMSYSERR_NODRIVER
constexpr uint32_t kSockErr = 0xffffffffu;     // SOCKET_ERROR / INVALID_SOCKET
constexpr uint32_t kFakeWsaEvent = 0x7e570000u;

// ---- d3d9: shader validator ----
// d3dx9's effect compiler asks d3d9.dll for Direct3DShaderValidatorCreate9 and runs every shader through it; like Wine,
// the validator accepts everything (DXVK checks shaders itself). Object: [0] guest vtable of six thunks.
void sv_QueryInterface(Ctx* c) { Return(c, 0x80004002u, 3); }  // E_NOINTERFACE
void sv_Ref(Ctx* c) { Return(c, 1, 1); }
void sv_Begin(Ctx* c) { Return(c, 0, 4); }
void sv_Instruction(Ctx* c) { Return(c, 0, 5); }
void sv_End(Ctx* c) { Return(c, 0, 1); }
void d_Direct3DShaderValidatorCreate9(Ctx* c) {
    static uint32_t obj = 0;
    if (!obj) {
        static const char* kNames[] = {"QueryInterface", "AddRef", "Release", "Begin", "Instruction", "End"};
        uint32_t vt = HeapAlloc(4 * 6);
        for (uint32_t k = 0; k < 6; ++k) W32(vt + 4 * k, ImportThunk("d3d9.validator", kNames[k]));
        obj = HeapAlloc(16);
        W32(obj, vt);
    }
    Return(c, obj, 0);
}

// ---- d3dx9: D3DXCreateEffect wrapper (bound by the loader) ----
// (device, data, size, defines, include, flags, pool, effect**, errors**): on failure logs the HRESULT and the error
// buffer's text, so effect compile problems show in the log instead of only the game's "Failed to create effect".
void h_D3DXCreateEffect(Ctx* c) {
    uint32_t errs_out = Arg(c, 8), own = 0;
    if (!errs_out) errs_out = own = HeapAlloc(4);
    W32(errs_out, 0);
    uint32_t hr = GuestCall(g_real_d3dx_create_effect, {Arg(c, 0), Arg(c, 1), Arg(c, 2), Arg(c, 3), Arg(c, 4),
                                                       Arg(c, 5), Arg(c, 6), Arg(c, 7), errs_out});
    if (hr) {
        uint32_t buf = R32(errs_out);
        const char* text = "";
        if (buf) text = Str(GuestCall(R32(R32(buf) + 12), {buf}));  // ID3DXBuffer::GetBufferPointer
        Log("D3DXCreateEffect(%u bytes) -> %08x: %.600s", Arg(c, 2), hr, text);
        if (FILE* f = fopen("failed_effect.fx", "wb")) {  // the source, next to the log
            fwrite(Str(Arg(c, 1)), 1, Arg(c, 2), f);
            fclose(f);
        }
    }
    if (own) W32(own, 0);  // shortcut: the error buffer leaks when the game did not ask for it (only on failures)
    Return(c, hr, 9);
}

// ---- kernel32 ----
void k_GetTempPathA(Ctx* c) {
    uint32_t cap = Arg(c, 0), buf = Arg(c, 1);
    static const char kTemp[] = "C:\\Temp\\";
    if (buf && cap > sizeof(kTemp) - 1) memcpy(Str(buf), kTemp, sizeof(kTemp));
    Return(c, sizeof(kTemp) - 1, 2);
}
void k_lstrcmpiA(Ctx* c) { Return(c, uint32_t(strcasecmp(Str(Arg(c, 0)), Str(Arg(c, 1)))), 2); }

// ---- winmm ----
void w_timeGetDevCaps(Ctx* c) {  // TIMECAPS {wPeriodMin, wPeriodMax}
    uint32_t p = Arg(c, 0);
    if (p && Arg(c, 1) >= 8) {
        W32(p, 1);
        W32(p + 4, 1000000);
    }
    Return(c, 0, 2);
}

// ---- CRT (msvcrt.dll / msvcr90.dll) ----
#define C(name) void m_##name(Ctx* c)
C(calloc) {
    uint32_t n = Arg(c, 0) * Arg(c, 1), p = HeapAlloc(n);
    if (p) memset(Str(p), 0, n);
    Return(c, p);
}
C(_strdup) { Return(c, Arg(c, 0) ? GuestStrdup(Str(Arg(c, 0))) : 0); }
C(wcslen) {
    uint32_t p = Arg(c, 0), n = 0;
    while (R16(p + 2 * n)) ++n;
    Return(c, n);
}
C(wcstombs) {  // narrow: the low byte of each unit (names and numbers only)
    uint32_t dst = Arg(c, 0), src = Arg(c, 1), max = Arg(c, 2), n = 0;
    while (R16(src + 2 * n) && (!dst || n < max)) {
        if (dst) W8(dst + n, uint8_t(R16(src + 2 * n)));
        ++n;
    }
    if (dst && n < max) W8(dst + n, 0);
    Return(c, n);
}
C(iswalpha) { Return(c, iswalpha(wint_t(Arg(c, 0) & 0xffff)) ? 0x103 : 0); }
C(iswdigit) { Return(c, iswdigit(wint_t(Arg(c, 0) & 0xffff)) ? 4 : 0); }
C(iswpunct) { Return(c, iswpunct(wint_t(Arg(c, 0) & 0xffff)) ? 0x10 : 0); }
C(_CIexp) {
    c->st[c->st_top] = exp(c->st[c->st_top]);
    c->ret_target = Pop32(c);
}
C(_fpclass) {
    double d = RF64(c->esp + 4);
    Return(c, std::isnan(d) ? 2 : std::isinf(d) ? (d > 0 ? 0x200 : 4) : d == 0 ? (std::signbit(d) ? 0x20 : 0x40) : d > 0 ? 0x100 : 8);
}
C(_clearfp) { Return(c, 0); }
C(_strtime) {
    strcpy(Str(Arg(c, 0)), "00:00:00");
    Return(c, Arg(c, 0));
}
C(_strdate) {
    strcpy(Str(Arg(c, 0)), "01/01/07");
    Return(c, Arg(c, 0));
}
C(_tempnam) { Return(c, 0); }
// setjmp/longjmp are emitted inline by the recompiler (SETJMP_IAT in tools/recomp); the slots only need to exist.
C(_setjmp3) { Return(c, 0); }
C(longjmp) { Return(c, 0); }
C(__CxxFrameHandler) { Return(c, 1); }  // ExceptionContinueSearch: C++ exceptions are not supported
C(op_new) { Return(c, HeapAlloc(Arg(c, 0))); }
C(op_delete) {
    if (Arg(c, 0)) HeapFree(Arg(c, 0));
    Return(c, 0);
}
#undef C

#define M(n) {"msvcr90.dll", #n, m_##n}
const ImportDef kFo2[] = {
    // kernel32
    {"kernel32.dll", "VirtualLock", Ret<2, 1>}, {"kernel32.dll", "GetTempPathA", k_GetTempPathA},
    {"kernel32.dll", "GetOverlappedResult", Ret<4, 0>}, {"kernel32.dll", "CreateFileMappingA", Ret<6, 0>},
    {"kernel32.dll", "FindResourceA", Ret<3, 0>}, {"kernel32.dll", "FindResourceW", Ret<3, 0>},
    {"kernel32.dll", "LoadResource", Ret<2, 0>}, {"kernel32.dll", "LockResource", Ret<1, 0>},
    {"kernel32.dll", "SizeofResource", Ret<2, 0>}, {"kernel32.dll", "FreeResource", Ret<1, 0>},
    {"kernel32.dll", "lstrcmpiA", k_lstrcmpiA}, {"kernel32.dll", "IsDBCSLeadByte", Ret<1, 0>},
    {"kernel32.dll", "GetTempFileNameA", Ret<4, 0>}, {"kernel32.dll", "GetTempFileNameW", Ret<4, 0>},
    {"kernel32.dll", "MoveFileW", Ret<2, 0>}, {"kernel32.dll", "ExpandEnvironmentStringsA", Ret<3, 0>},
    {"kernel32.dll", "DisableThreadLibraryCalls", Ret<1, 1>},
    // user32
    {"user32.dll", "LoadImageA", Ret<6, 0>}, {"user32.dll", "EnableWindow", Ret<2, 0>},
    {"user32.dll", "SendDlgItemMessageA", Ret<5, 0>}, {"user32.dll", "SendDlgItemMessageW", Ret<5, 0>},
    {"user32.dll", "WaitMessage", Ret<0, 1>}, {"user32.dll", "GetClassNameA", Ret<3, 0>},
    {"user32.dll", "GetTitleBarInfo", Ret<2, 0>},
    // gdi32 text and fonts (d3dx9_30 links them for D3DXCreateFont, which the game does not use)
    {"gdi32.dll", "TranslateCharsetInfo", Ret<3, 0>}, {"gdi32.dll", "ExtTextOutW", Ret<8, 0>},
    {"gdi32.dll", "ExtTextOutA", Ret<8, 0>}, {"gdi32.dll", "GetCurrentObject", Ret<2, 0>},
    {"gdi32.dll", "GetOutlineTextMetricsA", Ret<3, 0>}, {"gdi32.dll", "GetGlyphOutlineW", Ret<7, kSockErr>},
    {"gdi32.dll", "GetGlyphOutlineA", Ret<7, kSockErr>}, {"gdi32.dll", "CreateFontIndirectW", Ret<1, 0>},
    {"gdi32.dll", "SetTextAlign", Ret<2, 0>}, {"gdi32.dll", "GetFontLanguageInfo", Ret<1, 0>},
    {"gdi32.dll", "GetTextMetricsW", Ret<2, 0>}, {"gdi32.dll", "GetTextMetricsA", Ret<2, 0>},
    {"gdi32.dll", "GetCharacterPlacementW", Ret<6, 0>}, {"gdi32.dll", "GetCharacterPlacementA", Ret<6, 0>},
    {"gdi32.dll", "GetObjectW", Ret<3, 0>},
    // shell32 / ole32
    {"shell32.dll", "ShellExecuteA", Ret<6, 33>}, {"ole32.dll", "CoInitializeEx", Ret<2, 0>},
    // winmm: no wave devices, no MCI
    {"winmm.dll", "timeGetDevCaps", w_timeGetDevCaps}, {"winmm.dll", "mciSendCommandA", Ret<4, 277>},  // MCIERR_INVALID_DEVICE_ID
    {"winmm.dll", "waveOutGetPosition", Ret<3, kNoDriver>}, {"winmm.dll", "waveInGetNumDevs", Ret<0, 0>},
    {"winmm.dll", "waveInGetDevCapsA", Ret<3, kNoDriver>}, {"winmm.dll", "waveInOpen", Ret<6, kNoDriver>},
    {"winmm.dll", "waveInClose", Ret<1, kNoDriver>}, {"winmm.dll", "waveInReset", Ret<1, kNoDriver>},
    {"winmm.dll", "waveInStart", Ret<1, kNoDriver>}, {"winmm.dll", "waveInAddBuffer", Ret<3, kNoDriver>},
    {"winmm.dll", "waveInPrepareHeader", Ret<3, kNoDriver>}, {"winmm.dll", "waveInUnprepareHeader", Ret<3, kNoDriver>},
    // msacm32: no codecs
    {"msacm32.dll", "acmStreamOpen", Ret<8, kNoDriver>}, {"msacm32.dll", "acmStreamSize", Ret<4, kNoDriver>},
    {"msacm32.dll", "acmStreamPrepareHeader", Ret<3, kNoDriver>}, {"msacm32.dll", "acmStreamUnprepareHeader", Ret<3, kNoDriver>},
    {"msacm32.dll", "acmStreamConvert", Ret<3, kNoDriver>}, {"msacm32.dll", "acmFormatSuggest", Ret<5, kNoDriver>},
    {"msacm32.dll", "acmStreamClose", Ret<2, kNoDriver>},
    // ws2_32: events and overlapped calls (the real socket calls are in winext.cpp); LAN play later
    {"ws2_32.dll", "WSACreateEvent", Ret<0, kFakeWsaEvent>}, {"ws2_32.dll", "WSACloseEvent", Ret<1, 1>},
    {"ws2_32.dll", "WSAResetEvent", Ret<1, 1>}, {"ws2_32.dll", "WSAWaitForMultipleEvents", Ret<5, 0x102>},  // WSA_WAIT_TIMEOUT
    {"ws2_32.dll", "WSAGetOverlappedResult", Ret<5, 0>}, {"ws2_32.dll", "WSARecvFrom", Ret<9, kSockErr>},
    {"ws2_32.dll", "WSASendTo", Ret<9, kSockErr>}, {"ws2_32.dll", "WSAStringToAddressA", Ret<5, kSockErr>},
    {"ws2_32.dll", "WSAAsyncGetHostByName", Ret<5, 0>}, {"ws2_32.dll", "WSACancelAsyncRequest", Ret<1, kSockErr>},
    {"ws2_32.dll", "#103", Ret<5, 0>}, {"ws2_32.dll", "#108", Ret<1, kSockErr>},
    {"d3d9.dll", "Direct3DShaderValidatorCreate9", d_Direct3DShaderValidatorCreate9},
    {"fo2.hooks", "D3DXCreateEffect", h_D3DXCreateEffect},
    {"d3d9.validator", "QueryInterface", sv_QueryInterface}, {"d3d9.validator", "AddRef", sv_Ref},
    {"d3d9.validator", "Release", sv_Ref}, {"d3d9.validator", "Begin", sv_Begin},
    {"d3d9.validator", "Instruction", sv_Instruction}, {"d3d9.validator", "End", sv_End},
    // CRT
    M(calloc), M(_strdup), M(wcslen), M(wcstombs), M(iswalpha), M(iswdigit), M(iswpunct), M(_CIexp), M(_fpclass),
    M(_clearfp), M(_strtime), M(_strdate), M(_tempnam), M(_setjmp3), M(longjmp), M(__CxxFrameHandler),
    {"msvcr90.dll", "??2@YAPAXI@Z", m_op_new}, {"msvcr90.dll", "??3@YAXPAX@Z", m_op_delete},
};
#undef M
ImportRegistrar g_fo2(kFo2);

}  // namespace
}  // namespace native
