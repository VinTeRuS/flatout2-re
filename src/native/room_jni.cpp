// Online room (virtual LAN, src/native/vlan): the deep link join (RoomLink.java) and the desktop test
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

void RoomSetCode(const std::string& c) {
    std::lock_guard<std::mutex> l(g_code_mu);
    g_code = c;
}
std::string RoomGetCode() {
    std::lock_guard<std::mutex> l(g_code_mu);
    return g_code;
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
            RoomSetCode(code);
            Log("room: hosting, code %s", code.c_str());
        } else {
            Log("room: host failed");
        }
        if (SettingInt("room_autoapprove", 0)) std::thread(AutoApproveLoop).detach();
    }
    if (std::string j = Setting("room_join", ""); !j.empty()) {
        RoomSetCode(j);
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
// Deep link flatout2re://join/CODE (GameActivity): the in-game room screens show the state.
extern "C" JNIEXPORT jboolean JNICALL Java_com_flatout2re_game_RoomLink_nativeJoin(JNIEnv* env, jclass, jstring code) {
    const char* c = code ? env->GetStringUTFChars(code, nullptr) : nullptr;
    std::string s = c ? c : "";
    if (c) env->ReleaseStringUTFChars(code, c);
    native::RoomJoinAsync(s);
    return JNI_TRUE;
}
#endif

#ifdef __ANDROID__
#include <sys/syscall.h>
#include <unistd.h>
// getrandom() exists in bionic from API 28 only; the vlan sources are built to call this instead (Makefile).
extern "C" ssize_t fo2re_getrandom(void* buf, size_t n, unsigned flags) { return syscall(SYS_getrandom, buf, n, flags); }
#endif
