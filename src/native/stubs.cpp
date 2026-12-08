// Small self-contained imports: winmm timer periods, shell32/imm32/usp10/psapi/
// dbghelp stubs. Anything else missing logs and stops when called (imports.cpp), so real gaps show up in the log.
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "win.h"

namespace native {

uint32_t NewDirectInput8();  // dinput.cpp
void ClientSize(int* w, int* h);  // user32.cpp


namespace {

// ---- winmm (timeGetTime: misc.cpp) ----
void w_timeBeginPeriod(Ctx* c) { Return(c, 0, 1); }  // TIMERR_NOERROR
void w_timeEndPeriod(Ctx* c) { Return(c, 0, 1); }

// ---- shell32: known folders under C:\Users\Player (native_c next to the game, kernel32.cpp HostRootFor), apart
// from the Windows install's own saves ----
void sh_SHGetFolderPathW(Ctx* c) {
    uint32_t csidl = Arg(c, 1) & 0xff, out = Arg(c, 4);
    const char* path = nullptr;
    switch (csidl) {
        case 0x05: path = "C:\\Users\\Player\\Documents"; break;              // CSIDL_PERSONAL
        case 0x1a: path = "C:\\Users\\Player\\AppData\\Roaming"; break;       // CSIDL_APPDATA
        case 0x1c: path = "C:\\Users\\Player\\AppData\\Local"; break;         // CSIDL_LOCAL_APPDATA
        case 0x23: path = "C:\\ProgramData"; break;                           // CSIDL_COMMON_APPDATA
        case 0x2e: path = "C:\\Users\\Public\\Documents"; break;              // CSIDL_COMMON_DOCUMENTS
        case 0x10: path = "C:\\Users\\Player\\Desktop"; break;                // CSIDL_DESKTOPDIRECTORY
        case 0x27: path = "C:\\Users\\Player\\Pictures"; break;               // CSIDL_MYPICTURES
        case 0x0d: path = "C:\\Users\\Player\\Music"; break;                  // CSIDL_MYMUSIC
        case 0x0e: path = "C:\\Users\\Player\\Videos"; break;                 // CSIDL_MYVIDEO
    }
    if (!path) {
        Log("SHGetFolderPathW(csidl %02x): unknown folder", csidl);
        Return(c, 0x80004005u, 5);
        return;
    }
    // Create it (and its parents) on the host so the game finds it as on a fresh Windows profile.
    std::string host = HostPath(path);
    for (size_t i = 1; i <= host.size(); ++i) {
        if (i == host.size() || host[i] == '/') mkdir(host.substr(0, i).c_str(), 0755);
    }
    PutWideString(out, 260, path);
    Return(c, 0, 5);
}
void sh_DragQueryFileW(Ctx* c) { Return(c, 0, 4); }
void sh_ShellExecuteW(Ctx* c) {
    Log("ShellExecuteW(%s): not supported", WideToUtf8(Arg(c, 2)).c_str());
    Return(c, 2, 6);  // <= 32: failed (ERROR_FILE_NOT_FOUND)
}


// ---- dinput8 (dinput.cpp) ----
uint32_t NewDirectInputObject() { return NewDirectInput8(); }
void di_DirectInput8Create(Ctx* c) {
    if (!Arg(c, 3)) {
        Return(c, 0x80004003u, 5);  // E_POINTER
        return;
    }
    W32(Arg(c, 3), NewDirectInputObject());
    Return(c, 0, 5);
}


// ---- gdi32: the window class brush and display queries; there is no GDI drawing ----
void g_CreateSolidBrush(Ctx* c) { Return(c, 0x00110000u, 1); }
void g_DeleteObject(Ctx* c) { Return(c, 1, 1); }
void g_DeleteDC(Ctx* c) { Return(c, 1, 1); }
void g_CreateDCA(Ctx* c) { Return(c, 0x00050001u, 4); }
void g_ExtEscape(Ctx* c) { Return(c, 0, 6); }
void g_GetDeviceCaps(Ctx* c) {
    int w, h;
    ClientSize(&w, &h);
    uint32_t v = 0;
    switch (Arg(c, 1)) {
        case 8: v = uint32_t(w); break;     // HORZRES
        case 10: v = uint32_t(h); break;    // VERTRES
        case 12: v = 32; break;             // BITSPIXEL
        case 14: v = 1; break;              // PLANES
        case 88: case 90: v = 96; break;    // LOGPIXELSX/Y
        case 116: v = 60; break;            // VREFRESH
    }
    Return(c, v, 2);
}

// ---- ole32: OLE for drag and drop of creations onto the window, which a phone does not have ----
void o_OleInitialize(Ctx* c) { Return(c, 0, 1); }
void o_OleUninitialize(Ctx* c) { Return(c, 0); }
void o_RegisterDragDrop(Ctx* c) { Return(c, 0, 2); }
void o_RevokeDragDrop(Ctx* c) { Return(c, 0, 1); }
void o_CoLockObjectExternal(Ctx* c) { Return(c, 0, 3); }
void o_ReleaseStgMedium(Ctx* c) { Return(c, 0, 1); }

// ---- version: no version resources (callers fall back to their own build number) ----
void v_Fail1(Ctx* c) { Return(c, 0, 2); }  // GetFileVersionInfoSize(name, handle*)
void v_Fail4(Ctx* c) { Return(c, 0, 4); }  // GetFileVersionInfo(name, handle, len, data) / VerQueryValue

// ---- imm32: no input method editor (text comes in as WM_CHAR) ----
void i_Zero1(Ctx* c) { Return(c, 0, 1); }
void i_Zero2(Ctx* c) { Return(c, 0, 2); }
void i_Zero3(Ctx* c) { Return(c, 0, 3); }
void i_Zero4(Ctx* c) { Return(c, 0, 4); }
void i_Zero6(Ctx* c) { Return(c, 0, 6); }
void i_One1(Ctx* c) { Return(c, 1, 1); }
void i_One2(Ctx* c) { Return(c, 1, 2); }

// ---- usp10: one script item for the whole run, line breaks after white space ----
// ScriptItemize(chars, n, max_items, control, state, SCRIPT_ITEM* items, int* count); SCRIPT_ITEM is
// {int iCharPos; SCRIPT_ANALYSIS a (4 bytes)}, followed by a sentinel item at n.
void u_ScriptItemize(Ctx* c) {
    uint32_t n = Arg(c, 1), max_items = Arg(c, 2), items = Arg(c, 5), count = Arg(c, 6);
    if (max_items < 2) {
        Return(c, 0x8007000eu, 7);  // E_OUTOFMEMORY
        return;
    }
    W32(items, 0);
    W32(items + 4, 0);
    W32(items + 8, n);
    W32(items + 12, 0);
    if (count) W32(count, 1);
    Return(c, 0, 7);
}
// ScriptBreak(chars, n, analysis, SCRIPT_LOGATTR* attrs): fSoftBreak 1, fWhiteSpace 2, fCharStop 4, fWordStop 8.
void u_ScriptBreak(Ctx* c) {
    uint32_t chars = Arg(c, 0), n = Arg(c, 1), attrs = Arg(c, 3);
    bool prev_space = false;
    for (uint32_t i = 0; i < n; ++i) {
        uint16_t ch = R16(chars + 2 * i);
        bool space = ch == ' ' || ch == '\t' || ch == 0x3000 || ch == 0xa0;
        uint8_t a = 4;
        if (space) a |= 2;
        if (i > 0 && prev_space && !space) a |= 1 | 8;
        if (i == 0) a |= 8;
        W8(attrs + i, a);
        prev_space = space;
    }
    Return(c, 0, 4);
}

// ---- psapi ----
void p_GetModuleInformation(Ctx* c) {
    uint32_t info = Arg(c, 2);  // MODULEINFO: lpBaseOfDll, SizeOfImage, EntryPoint
    W32(info, g_engine.base);
    W32(info + 4, g_engine.size);
    W32(info + 8, g_engine.entry);
    Return(c, 1, 4);
}

// ---- dbghelp: no symbols (the crash reporter writes addresses only) ----
void dh_SymInitialize(Ctx* c) { Return(c, 0, 3); }
void dh_SymSetOptions(Ctx* c) { Return(c, Arg(c, 0), 1); }
void dh_SymCleanup(Ctx* c) { Return(c, 1, 1); }
void dh_SymLoadModule64(Ctx* c) { Return(c, 0, 8); }  // hProcess, hFile, name, module, base (64), size
void dh_SymGetSymFromAddr64(Ctx* c) { Return(c, 0, 5); }  // hProcess, address (64), displacement*, symbol*
void dh_SymGetLineFromAddr64(Ctx* c) { Return(c, 0, 5); }
void dh_UnDecorateSymbolName(Ctx* c) {
    uint32_t name = Arg(c, 0), out = Arg(c, 1), cap = Arg(c, 2);
    std::string n = Str(name);
    if (cap == 0) {
        Return(c, 0, 4);
        return;
    }
    if (n.size() >= cap) n.resize(cap - 1);
    strcpy(Str(out), n.c_str());
    Return(c, uint32_t(n.size()), 4);
}

const ImportDef kStubs[] = {
    {"gdi32.dll", "CreateSolidBrush", g_CreateSolidBrush}, {"gdi32.dll", "DeleteObject", g_DeleteObject},
    {"gdi32.dll", "DeleteDC", g_DeleteDC}, {"gdi32.dll", "CreateDCA", g_CreateDCA},
    {"gdi32.dll", "ExtEscape", g_ExtEscape}, {"gdi32.dll", "GetDeviceCaps", g_GetDeviceCaps},
    {"ole32.dll", "OleInitialize", o_OleInitialize}, {"ole32.dll", "OleUninitialize", o_OleUninitialize},
    {"ole32.dll", "RegisterDragDrop", o_RegisterDragDrop}, {"ole32.dll", "RevokeDragDrop", o_RevokeDragDrop},
    {"ole32.dll", "CoLockObjectExternal", o_CoLockObjectExternal},
    {"ole32.dll", "ReleaseStgMedium", o_ReleaseStgMedium},
    {"version.dll", "GetFileVersionInfoW", v_Fail4}, {"version.dll", "VerQueryValueW", v_Fail4},
    {"imm32.dll", "ImmGetContext", i_Zero1}, {"imm32.dll", "ImmReleaseContext", i_One2},
    {"imm32.dll", "ImmDisableTextFrameService", i_One1}, {"imm32.dll", "ImmGetCompositionStringW", i_Zero4},
    {"imm32.dll", "ImmSetCompositionStringW", i_Zero6}, {"imm32.dll", "ImmNotifyIME", i_Zero4},
    {"imm32.dll", "ImmSetOpenStatus", i_Zero2}, {"imm32.dll", "ImmGetOpenStatus", i_Zero1},
    {"imm32.dll", "ImmSimulateHotKey", i_Zero2}, {"imm32.dll", "ImmGetConversionStatus", i_Zero3},
    {"imm32.dll", "ImmSetConversionStatus", i_Zero3}, {"imm32.dll", "ImmGetCandidateListW", i_Zero4},
    {"usp10.dll", "ScriptItemize", u_ScriptItemize}, {"usp10.dll", "ScriptBreak", u_ScriptBreak},
    {"psapi.dll", "GetModuleInformation", p_GetModuleInformation},
    {"dbghelp.dll", "SymInitialize", dh_SymInitialize}, {"dbghelp.dll", "SymSetOptions", dh_SymSetOptions},
    {"dbghelp.dll", "SymCleanup", dh_SymCleanup}, {"dbghelp.dll", "SymLoadModule64", dh_SymLoadModule64},
    {"dbghelp.dll", "SymGetSymFromAddr64", dh_SymGetSymFromAddr64},
    {"dbghelp.dll", "SymGetLineFromAddr64", dh_SymGetLineFromAddr64},
    {"dbghelp.dll", "UnDecorateSymbolName", dh_UnDecorateSymbolName},
    {"dinput8.dll", "DirectInput8Create", di_DirectInput8Create},
    {"shell32.dll", "SHGetFolderPathW", sh_SHGetFolderPathW},
    {"shell32.dll", "DragQueryFileW", sh_DragQueryFileW},
    {"shell32.dll", "ShellExecuteW", sh_ShellExecuteW},
    {"winmm.dll", "timeBeginPeriod", w_timeBeginPeriod},
    {"winmm.dll", "timeEndPeriod", w_timeEndPeriod},
};
ImportRegistrar g_stubs(kStubs);

}  // namespace

}  // namespace native
