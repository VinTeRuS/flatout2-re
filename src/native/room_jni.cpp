// Online room (virtual LAN, src/native/vlan): the JNI side of the ROOM screen (RoomUi.java) and the desktop test
// hooks. FO2RE_ROOM_HOST=1 creates a room at start-up (the code goes to the log; joins are approved only with
// FO2RE_ROOM_AUTOAPPROVE=1), FO2RE_ROOM_JOIN=CODE joins one.
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#ifdef __ANDROID__
#include <jni.h>
#endif

#include "guest.h"
#include "vlan/vlan.h"

namespace native {

static std::mutex g_code_mu;
static std::string g_code;  // the code of the room we host (or last joined)

static void SetCode(const std::string& c) {
    std::lock_guard<std::mutex> l(g_code_mu);
    g_code = c;
}
static std::string GetCode() {
    std::lock_guard<std::mutex> l(g_code_mu);
    return g_code;
}

[[maybe_unused]] static std::string RoomStatusText() {
    VlanStatus s = vlan_status();
    char ip[32] = "";
    if (s.self_ip) snprintf(ip, sizeof(ip), "%u.%u.%u.%u", s.self_ip >> 24, (s.self_ip >> 16) & 255, (s.self_ip >> 8) & 255, s.self_ip & 255);
    return std::to_string(int(s.state)) + "\n" + std::to_string(s.is_host) + "\n" + std::to_string(s.waiting) + "\n" + s.tag + "\n" +
           ip + "\n" + s.info + "\n" + GetCode();
}

// Desktop test: approve joins without a UI.
static void AutoApproveLoop() {
    for (;;) {
        VlanPendingJoin p[4];
        int n = vlan_pending_joins(p, 4);
        for (int i = 0; i < n; ++i) {
            Log("room: join request %08x tag %s, approved (auto)", p[i].id, p[i].tag);
            vlan_approve(p[i].id, true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

void RoomEnvInit() {
    if (SettingInt("room_host", 0)) {
        std::string code;
        if (vlan_host(&code)) {
            SetCode(code);
            Log("room: hosting, code %s", code.c_str());
        } else {
            Log("room: host failed");
        }
        if (SettingInt("room_autoapprove", 0)) std::thread(AutoApproveLoop).detach();
    }
    if (std::string j = Setting("room_join", ""); !j.empty()) {
        SetCode(j);
        Log("room: joining %s: %s", j.c_str(), vlan_join(j) ? "started" : "refused");
    }
    if (SettingInt("room_host", 0) || !Setting("room_join", "").empty()) {
        std::thread([] {
            VlanState last = VLAN_IDLE;
            for (;;) {
                VlanStatus s = vlan_status();
                if (s.state != last) {
                    last = s.state;
                    Log("room: state %d self %u.%u.%u.%u members %d tag %s waiting %d info '%s'", int(s.state), s.self_ip >> 24,
                        (s.self_ip >> 16) & 255, (s.self_ip >> 8) & 255, s.self_ip & 255, s.members, s.tag, s.waiting, s.info);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }).detach();
    }
}

}  // namespace native

#ifdef __ANDROID__
static std::string JStr(JNIEnv* env, jstring s) {
    if (!s) return "";
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string r = c ? c : "";
    if (c) env->ReleaseStringUTFChars(s, c);
    return r;
}

extern "C" JNIEXPORT jstring JNICALL Java_com_flatout2re_game_RoomUi_nativeHost(JNIEnv* env, jclass) {
    std::string code;
    if (!vlan_host(&code)) return nullptr;
    native::SetCode(code);
    native::Log("room: hosting, code %s", code.c_str());
    return env->NewStringUTF(code.c_str());
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_flatout2re_game_RoomUi_nativeJoin(JNIEnv* env, jclass, jstring code) {
    std::string c = JStr(env, code);
    native::SetCode(c);
    bool ok = vlan_join(c);
    native::Log("room: joining %s: %s", c.c_str(), ok ? "started" : "refused");
    return ok ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL Java_com_flatout2re_game_RoomUi_nativeLeave(JNIEnv*, jclass) {
    vlan_leave();
    native::SetCode("");
}
// state, is_host, waiting, tag, self ip, info, code (one per line)
extern "C" JNIEXPORT jstring JNICALL Java_com_flatout2re_game_RoomUi_nativeStatus(JNIEnv* env, jclass) {
    return env->NewStringUTF(native::RoomStatusText().c_str());
}
// one member per line: ip|self|path|rtt
extern "C" JNIEXPORT jstring JNICALL Java_com_flatout2re_game_RoomUi_nativeMembers(JNIEnv* env, jclass) {
    VlanMember m[VLAN_MAX_MEMBERS];
    int n = vlan_members(m, VLAN_MAX_MEMBERS);
    std::string out;
    for (int i = 0; i < n; ++i)
        out += std::to_string(m[i].ip) + "|" + std::to_string(m[i].is_self) + "|" + std::to_string(m[i].path) + "|" +
               std::to_string(m[i].rtt_ms) + "\n";
    return env->NewStringUTF(out.c_str());
}
// one waiting join per line: id|tag
extern "C" JNIEXPORT jstring JNICALL Java_com_flatout2re_game_RoomUi_nativePending(JNIEnv* env, jclass) {
    VlanPendingJoin p[4];
    int n = vlan_pending_joins(p, 4);
    std::string out;
    for (int i = 0; i < n; ++i) out += std::to_string(p[i].id) + "|" + p[i].tag + "\n";
    return env->NewStringUTF(out.c_str());
}
extern "C" JNIEXPORT void JNICALL Java_com_flatout2re_game_RoomUi_nativeApprove(JNIEnv*, jclass, jlong id, jboolean accept) {
    vlan_approve(uint32_t(id), accept == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_flatout2re_game_RoomUi_nativeKick(JNIEnv*, jclass, jlong ip) {
    vlan_kick(uint32_t(ip));
}
#endif

#ifdef __ANDROID__
#include <sys/syscall.h>
#include <unistd.h>
// getrandom() exists in bionic from API 28 only; the vlan sources are built to call this instead (Makefile).
extern "C" ssize_t fo2re_getrandom(void* buf, size_t n, unsigned flags) { return syscall(SYS_getrandom, buf, n, flags); }
#endif
