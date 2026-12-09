// Smaller imports of the native host: WINMM timers, SHELL32/SHLWAPI paths, COM and network
// stubs (online features are not ported).
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>

#include "win.h"

namespace native {

bool CreateDirectInput8(uint32_t clsid, uint32_t out, uint32_t* hr);  // dinput.cpp

namespace {

auto g_start = std::chrono::steady_clock::now();

#define F(name) void x_##name(Ctx* c)

// WINMM
F(timeGetTime) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start);
    Return(c, uint32_t(ms.count()));
}
F(timeSetEvent) {
    Log("timeSetEvent(%u ms, callback %08x) ignored", Arg(c, 0), Arg(c, 2));
    Return(c, 1, 5);
}
F(timeKillEvent) { Return(c, 0, 1); }
F(waveOutGetNumDevs) { Return(c, 0); }
F(waveOutGetDevCapsA) { Return(c, 2, 3); }  // MMSYSERR_BADDEVICEID
F(waveOutOpen) { Return(c, 2, 6); }
F(waveOutClose) { Return(c, 0, 1); }
F(waveOutWrite) { Return(c, 0, 3); }
F(waveOutPrepareHeader) { Return(c, 0, 3); }
F(waveOutUnprepareHeader) { Return(c, 0, 3); }
F(waveOutReset) { Return(c, 0, 1); }


// SHELL32 / SHLWAPI
F(SHGetFolderPathA) {
    // Documents / AppData: saves and settings go to C:\Users\Player\... (native_c on the host).
    strcpy(Str(Arg(c, 4)), "C:\\Users\\Player\\Documents");
    std::string host = HostPath("C:\\Users\\Player\\Documents");
    std::string cmd = host;
    for (size_t i = 1; i < cmd.size(); ++i) {
        if (cmd[i] == '/') {
            cmd[i] = 0;
            mkdir(cmd.c_str(), 0755);
            cmd[i] = '/';
        }
    }
    mkdir(host.c_str(), 0755);
    Return(c, 0, 5);
}
F(PathRelativePathToA) { Return(c, 0, 5); }

// ole32 / OLEAUT32: COM is used for hardware queries and online services only.
F(CoInitialize) { Return(c, 0, 1); }
F(CoUninitialize) { Return(c, 0); }
F(CoCreateInstance) {
    uint32_t hr;
    if (CreateDirectInput8(Arg(c, 0), Arg(c, 4), &hr)) {
        Return(c, hr, 5);
        return;
    }
    const uint8_t* g = Ptr<uint8_t>(Arg(c, 0));
    Log("CoCreateInstance({%08x-%04x-%04x-%02x%02x-...}): class not available", R32(Arg(c, 0)), R16(Arg(c, 0) + 4),
        R16(Arg(c, 0) + 6), g[8], g[9]);
    if (Arg(c, 4)) W32(Arg(c, 4), 0);
    Return(c, 0x80040154u, 5);  // REGDB_E_CLASSNOTREG
}
F(CoCreateGuid) {
    for (int i = 0; i < 16; ++i) W8(Arg(c, 0) + i, uint8_t(rand()));
    Return(c, 0, 1);
}
F(CLSIDFromString) { Return(c, 0x800401f3u, 2); }  // CO_E_CLASSSTRING
F(CoSetProxyBlanket) { Return(c, 0, 8); }
F(SysAllocString) { Return(c, 0, 1); }
F(SysAllocStringLen) { Return(c, 0, 2); }
F(SysFreeString) { Return(c, 0, 1); }
F(VariantInit) { Return(c, 0, 1); }
F(VariantClear) { Return(c, 0, 1); }
F(VariantChangeType) { Return(c, 0x80004001u, 4); }
F(CreateErrorInfo) { Return(c, 0x80004001u, 1); }
F(SetErrorInfo) { Return(c, 0, 2); }
F(GetErrorInfo) {
    W32(Arg(c, 1), 0);
    Return(c, 1, 2);  // S_FALSE
}

// SETUPAPI / iphlpapi / RPCRT4: device and network enumeration finds nothing.
F(SetupDiGetClassDevsA) { Return(c, 0xffffffffu, 4); }
F(SetupDiEnumDeviceInterfaces) { Return(c, 0, 5); }
F(SetupDiGetDeviceInterfaceDetailA) { Return(c, 0, 6); }
F(SetupDiGetDeviceRegistryPropertyA) { Return(c, 0, 7); }
F(SetupDiGetDeviceInterfaceAlias) { Return(c, 0, 4); }
F(SetupDiDestroyDeviceInfoList) { Return(c, 1, 1); }
// One Ethernet adapter. The game only reads the MAC (a machine id for LAN play), so peers need distinct ones:
// FO2RE_MAC=aa:bb:cc:dd:ee:ff, else a locally administered address derived from the host name.
F(GetAdaptersInfo) {
    if (getenv("FO2RE_TRACE_NET")) Log("net: GetAdaptersInfo called");
    uint32_t buf = Arg(c, 0), lenp = Arg(c, 1);
    if (!buf || !lenp || R32(lenp) < 640) {
        if (lenp) W32(lenp, 640);
        Return(c, 111, 2);  // ERROR_BUFFER_OVERFLOW
        return;
    }
    uint8_t mac[6] = {0x02, 0, 0, 0, 0, 0};
    unsigned m[6];
    const char* env = getenv("FO2RE_MAC");
    if (env && sscanf(env, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) {
        for (int i = 0; i < 6; ++i) mac[i] = uint8_t(m[i]);
    } else {
        char host[128] = "";
        gethostname(host, sizeof(host));
        uint32_t h = 2166136261u;
        for (const char* p = host; *p; ++p) h = (h ^ uint8_t(*p)) * 16777619u;
        for (int i = 0; i < 4; ++i) mac[2 + i] = uint8_t(h >> (8 * i));
        mac[1] = 0x4f;
    }
    for (uint32_t o = 0; o < 640; o += 4) W32(buf + o, 0);
    strcpy(Ptr<char>(buf + 8), "{00000000-0000-0000-0000-000000000000}");
    strcpy(Ptr<char>(buf + 0x10c), "Ethernet");
    W32(buf + 0x190, 6);
    memcpy(Ptr<void>(buf + 0x194), mac, 6);
    W32(buf + 0x19c, 1);
    W32(buf + 0x1a0, 6);  // MIB_IF_TYPE_ETHERNET
    strcpy(Ptr<char>(buf + 0x1b0), "0.0.0.0");
    strcpy(Ptr<char>(buf + 0x1c0), "0.0.0.0");
    Return(c, 0, 2);
}
F(GetIpAddrTable) { Return(c, 232, 3); }
F(GetIfEntry) { Return(c, 232, 1); }
F(GetPerAdapterInfo) { Return(c, 232, 3); }
F(UuidToStringA) { Return(c, 14, 2); }  // RPC_S_OUT_OF_MEMORY
F(RpcStringFreeA) { Return(c, 0, 1); }

#undef F

#define E(dll, name) {dll, #name, x_##name}
const ImportDef kMisc[] = {
    E("winmm.dll", timeGetTime), E("winmm.dll", timeSetEvent), E("winmm.dll", timeKillEvent),
    E("winmm.dll", waveOutGetNumDevs), E("winmm.dll", waveOutGetDevCapsA), E("winmm.dll", waveOutOpen),
    E("winmm.dll", waveOutClose), E("winmm.dll", waveOutWrite), E("winmm.dll", waveOutPrepareHeader),
    E("winmm.dll", waveOutUnprepareHeader), E("winmm.dll", waveOutReset),
    E("shell32.dll", SHGetFolderPathA), E("shlwapi.dll", PathRelativePathToA),
    E("ole32.dll", CoInitialize), E("ole32.dll", CoUninitialize), E("ole32.dll", CoCreateInstance),
    E("ole32.dll", CoCreateGuid), E("ole32.dll", CLSIDFromString), E("ole32.dll", CoSetProxyBlanket),
    E("oleaut32.dll", SysAllocString), E("oleaut32.dll", SysAllocStringLen), E("oleaut32.dll", SysFreeString),
    E("oleaut32.dll", VariantInit), E("oleaut32.dll", VariantClear), E("oleaut32.dll", VariantChangeType),
    E("oleaut32.dll", CreateErrorInfo), E("oleaut32.dll", SetErrorInfo), E("oleaut32.dll", GetErrorInfo),
    E("setupapi.dll", SetupDiGetClassDevsA), E("setupapi.dll", SetupDiEnumDeviceInterfaces),
    E("setupapi.dll", SetupDiGetDeviceInterfaceDetailA), E("setupapi.dll", SetupDiGetDeviceRegistryPropertyA),
    E("setupapi.dll", SetupDiGetDeviceInterfaceAlias), E("setupapi.dll", SetupDiDestroyDeviceInfoList),
    E("iphlpapi.dll", GetAdaptersInfo), E("iphlpapi.dll", GetIpAddrTable), E("iphlpapi.dll", GetIfEntry),
    E("iphlpapi.dll", GetPerAdapterInfo), E("rpcrt4.dll", UuidToStringA), E("rpcrt4.dll", RpcStringFreeA),
};
#undef E
ImportRegistrar g_misc(kMisc);

}  // namespace

}  // namespace native
