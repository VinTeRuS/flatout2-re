// Lua side of the online room: Network.CableDisconnected (unused on PC, 0x4e25c0) becomes Network:RoomCmd(cmd [, arg]).
//   "status"      -> "state|host|code|members|selfip|tag|waiting|pending_id|pending_tag|info|ip,self,path,rtt|..."
//   "host", "join CODE", "approve ID", "deny ID", "kick IP", "leave", "log TEXT"
// host/join run on a worker thread; status shows state 1 (connecting) meanwhile. Lua API (FlatOut2.exe, Lua 5.1 with
// float numbers): lua_gettop 0x5b3c70, lua_type 0x5b4070, lua_tolstring 0x5b4400, lua_pushstring 0x5b4790,
// lua_pushboolean 0x5b49c0.
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "guest.h"
#include "vlan/vlan.h"

namespace native {

bool OverrideRecomp(uint32_t va, RecompFn fn);

namespace {

constexpr uint32_t kCableDisconnected = 0x4e25c0, kNetworkSlotName = 0x674dac;
constexpr uint32_t kGettop = 0x5b3c70, kType = 0x5b4070, kTolstring = 0x5b4400, kPushstring = 0x5b4790, kPushbool = 0x5b49c0;

std::atomic<int> g_busy{0};  // a host/join worker is running

std::string Ip(uint32_t a) {
    char b[24];
    snprintf(b, sizeof b, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    return b;
}

std::string Clean(std::string s) {
    for (char& c : s) if (c == '|' || c == '\n' || c == ',') c = ' ';
    return s;
}

std::string StatusText() {
    VlanStatus s = vlan_status();
    int state = int(s.state);
    if (g_busy && state == VLAN_IDLE) state = VLAN_CONNECTING;
    VlanPendingJoin p[1];
    int np = s.is_host ? vlan_pending_joins(p, 1) : 0;
    std::string out = std::to_string(state) + "|" + std::to_string(s.is_host) + "|" + RoomGetCode() + "|" + std::to_string(s.members) +
                      "|" + (s.self_ip ? Ip(s.self_ip) : "") + "|" + s.tag + "|" + std::to_string(s.waiting) + "|" +
                      (np ? std::to_string(p[0].id) : "0") + "|" + (np ? p[0].tag : "") + "|" + Clean(s.info);
    if (state == VLAN_CONNECTED) {
        VlanMember m[VLAN_MAX_MEMBERS];
        int n = vlan_members(m, VLAN_MAX_MEMBERS);
        for (int i = 0; i < n; ++i)
            out += "|" + Ip(m[i].ip) + "," + std::to_string(m[i].is_self) + "," + std::to_string(m[i].path) + "," + std::to_string(m[i].rtt_ms);
    }
    return out;
}

void RoomHostAsync() {
    if (g_busy.exchange(1)) return;
    std::thread([] {
        std::string code;
        if (vlan_host(&code)) {
            RoomSetCode(code);
            Log("room: hosting, code %s", code.c_str());
        } else {
            Log("room: host failed");
        }
        g_busy = 0;
    }).detach();
}

uint32_t ParseIp(const std::string& s) {
    unsigned a, b, c, d;
    return sscanf(s.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) == 4 ? (a << 24) | (b << 16) | (c << 8) | d : 0;
}

std::string Command(const std::string& cmd, const std::string& arg) {
    if (cmd == "status") return StatusText();
    if (cmd == "host") RoomHostAsync();
    else if (cmd == "join") RoomJoinAsync(arg);
    else if (cmd == "approve" || cmd == "deny") vlan_approve(uint32_t(strtoul(arg.c_str(), nullptr, 10)), cmd == "approve");
    else if (cmd == "kick") vlan_kick(ParseIp(arg));
    else if (cmd == "leave") { vlan_leave(); RoomSetCode(""); }
    else if (cmd == "log") Log("room lua: %s", arg.c_str());
    return "";
}

uint32_t g_scratch = 0;  // guest buffer for result strings

// Network:RoomCmd(cmd [, arg]): the strings among the arguments; no string = the old CableDisconnected (false).
void RoomCmdNative(Ctx* c) {
    uint32_t L = Arg(c, 0);
    int top = int(GuestCallFrom(c, kGettop, {L}));
    std::vector<std::string> a;
    for (int i = 1; i <= top; ++i)
        if (GuestCallFrom(c, kType, {L, uint32_t(i)}) == 4)
            if (uint32_t p = GuestCallFrom(c, kTolstring, {L, uint32_t(i), 0})) a.push_back(Str(p));
    if (a.empty()) {
        GuestCallFrom(c, kPushbool, {L, 0});
        Return(c, 1);
        return;
    }
    std::string r = Command(a[0], a.size() > 1 ? a[1] : "");
    if (r.size() > 2000) r.resize(2000);
    memcpy(Str(g_scratch), r.c_str(), r.size() + 1);
    GuestCallFrom(c, kPushstring, {L, g_scratch});
    Return(c, 1);
}

}  // namespace

void RoomJoinAsync(const std::string& code) {
    if (g_busy.exchange(1)) return;
    std::string cd = code;
    RoomSetCode(cd);
    std::thread([cd] {
        Log("room: joining %s: %s", cd.c_str(), vlan_join(cd) ? "started" : "refused");
        g_busy = 0;
    }).detach();
}

void RoomLuaInit() {
    g_scratch = HeapAlloc(2048 + 16);
    if (strcmp(Str(kNetworkSlotName), "CableDisconnected") != 0 || !OverrideRecomp(kCableDisconnected, RoomCmdNative)) {
        Log("room lua: Network.CableDisconnected not found, in-game room disabled");
        return;
    }
    memcpy(Str(kNetworkSlotName), "RoomCmd", 8);
    Log("room lua: Network:RoomCmd installed");
}

}  // namespace native
