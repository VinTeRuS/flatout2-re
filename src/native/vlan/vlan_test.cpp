// vlan-test host [--relay] [--secs N]   |   vlan-test join CODE [--relay]   |   vlan-test selftest
#include "vlan.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <unistd.h>
#include <string>
#include <thread>
#include <vector>

static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static std::string ipstr(uint32_t ip) { char b[20]; std::snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); return b; }
static const char* pathName(int p) { return p == VLAN_PATH_DIRECT ? "direct" : p == VLAN_PATH_RELAY ? "relay" : "none"; }

static bool waitConnected(double secs) {
    double end = now() + secs;
    while (now() < end) {
        VlanStatus s = vlan_status();
        if (s.state == VLAN_CONNECTED) return true;
        if (s.state == VLAN_FAILED) { std::printf("FAILED: %s\n", s.info); return false; }
        vlan_wait(100);
    }
    return false;
}

static void printMembers() {
    VlanMember m[VLAN_MAX_MEMBERS];
    int n = vlan_members(m, VLAN_MAX_MEMBERS);
    for (int i = 0; i < n; i++)
        std::printf("member %s%s path=%s rtt=%dms\n", ipstr(m[i].ip).c_str(), m[i].is_self ? " (self)" : "", pathName(m[i].path), m[i].rtt_ms);
    std::fflush(stdout);
}

static bool optApprove = false, optDeny = false, optExpectKick = false, optExpectReject = false;
static int optKickAfter = -1;

// host: approve join requests (auto with --approve, refused with --deny, otherwise ask on stdin)
static void handleJoinRequests() {
    VlanPendingJoin pj[4];
    int n = vlan_pending_joins(pj, 4);
    for (int i = 0; i < n; i++) {
        bool yes;
        if (optApprove || optDeny) yes = optApprove;
        else {
            std::printf("join request %08x tag %s - approve? [y/N] ", pj[i].id, pj[i].tag);
            std::fflush(stdout);
            pollfd pf{0, POLLIN, 0};
            if (poll(&pf, 1, 100) <= 0) return;
            char line[16] = {0};
            if (!std::fgets(line, sizeof line, stdin)) return;
            yes = line[0] == 'y' || line[0] == 'Y';
        }
        std::printf("%s join %08x (tag %s)\n", yes ? "approve" : "reject", pj[i].id, pj[i].tag);
        vlan_approve(pj[i].id, yes);
    }
}

static int doHost(bool relay, int secs) {
    vlan_set_force_relay(relay);
    std::string code;
    if (!vlan_host(&code)) { std::printf("host failed\n"); return 1; }
    std::printf("CODE %s\n", code.c_str());
    std::fflush(stdout);
    if (!waitConnected(30)) { vlan_leave(); return 1; }
    VlanStatus st = vlan_status();
    std::printf("room open, self %s (%s)\n", ipstr(st.self_ip).c_str(), st.info);
    std::fflush(stdout);
    int u = vlan_udp_bind(7777), l = vlan_tcp_listen(7778);
    std::vector<int> conns;
    double end = now() + secs, nextPrint = 0, kickAt = 0;
    bool kicked = false;
    uint8_t buf[2048];
    while (now() < end) {
        uint32_t ip; uint16_t port;
        int n;
        handleJoinRequests();
        if (optKickAfter >= 0 && !kicked) {
            VlanMember mm[VLAN_MAX_MEMBERS];
            int cnt = vlan_members(mm, VLAN_MAX_MEMBERS);
            if (cnt > 1 && kickAt == 0) kickAt = now() + optKickAfter;
            if (kickAt && now() >= kickAt) {
                for (int i = 0; i < cnt; i++) if (!mm[i].is_self) { std::printf("kicking %s: %s\n", ipstr(mm[i].ip).c_str(), vlan_kick(mm[i].ip) ? "ok" : "failed"); kicked = true; break; }
            }
        }
        while ((n = vlan_udp_recvfrom(u, buf, sizeof buf, &ip, &port)) >= 0) {
            std::printf("udp %d bytes from %s:%u\n", n, ipstr(ip).c_str(), port);
            std::string r = "echo:" + std::string((char*)buf, n);
            vlan_udp_sendto(u, ip, port, r.data(), r.size());
        }
        int c;
        while ((c = vlan_tcp_accept(l, &ip, &port)) >= 0) { std::printf("tcp accepted from %s:%u\n", ipstr(ip).c_str(), port); conns.push_back(c); }
        for (size_t i = 0; i < conns.size();) {
            bool gone = false;
            while ((n = vlan_tcp_recv(conns[i], buf, sizeof buf)) > 0) {
                int off = 0;
                while (off < n) { int k = vlan_tcp_send(conns[i], buf + off, n - off); if (k > 0) off += k; else vlan_wait(5); }
            }
            if (n == 0 || n == VLAN_ERROR) { vlan_close(conns[i]); gone = true; std::printf("tcp conn closed\n"); }
            if (gone) conns.erase(conns.begin() + i); else i++;
        }
        if (now() > nextPrint) { printMembers(); nextPrint = now() + 5; }
        vlan_wait(20);
    }
    vlan_leave();
    return 0;
}

static int fails = 0;
static void check(bool ok, const char* what) { std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }

static int doJoin(const std::string& code, bool relay) {
    vlan_set_force_relay(relay);
    if (std::getenv("VLT_HOLD")) { /* keep the member alive for mesh tests */ }
    if (!vlan_join(code)) { std::printf("bad code\n"); return 1; }
    double t0 = now();
    if (optExpectReject) {
        double e = now() + 40;
        while (now() < e && vlan_status().state == VLAN_CONNECTING) vlan_wait(100);
        VlanStatus st = vlan_status();
        check(st.state == VLAN_FAILED && !std::strcmp(st.info, "rejected by host"), "join rejected by host");
        vlan_leave();
        std::printf(fails ? "RESULT FAIL\n" : "RESULT OK\n");
        return fails ? 1 : 0;
    }
    bool shown = false;
    for (double e = now() + 70; now() < e;) {
        VlanStatus st = vlan_status();
        if (st.waiting && !shown) { std::printf("waiting for host approval, my tag %s\n", st.tag); shown = true; }
        if (st.state != VLAN_CONNECTING) break;
        vlan_wait(100);
    }
    if (vlan_status().state != VLAN_CONNECTED) { std::printf("FAIL: join: %s\n", vlan_status().info); vlan_leave(); return 1; }
    std::printf("joined in %.2fs, self %s\n", now() - t0, ipstr(vlan_self_ip()).c_str());
    // wait for a live path to the host
    uint32_t hostIp = (10u << 24) | (77u << 16) | 1;
    double end = now() + 15;
    VlanMember m[VLAN_MAX_MEMBERS];
    int n = 0, hostPath = 0, hostRtt = -1;
    while (now() < end) {
        n = vlan_members(m, VLAN_MAX_MEMBERS);
        for (int i = 0; i < n; i++) if (m[i].ip == hostIp) { hostPath = m[i].path; hostRtt = m[i].rtt_ms; }
        if (hostPath && hostRtt >= 0) break;
        vlan_wait(100);
    }
    printMembers();
    std::printf("host path=%s rtt=%dms\n", pathName(hostPath), hostRtt);
    if (std::getenv("VLT_HOLD")) { double e = now() + std::atoi(std::getenv("VLT_HOLD")); while (now() < e) { vlan_wait(500); } printMembers(); }
    check(hostPath == (relay ? VLAN_PATH_RELAY : VLAN_PATH_DIRECT), relay ? "relay path in use" : "direct path established");

    int u = vlan_udp_bind(0);
    uint8_t buf[2048];
    uint32_t ip; uint16_t port;
    // unicast
    vlan_udp_sendto(u, hostIp, 7777, "hello-uni", 9);
    bool got = false;
    for (int i = 0; i < 100 && !got; i++) {
        int r = vlan_udp_recvfrom(u, buf, sizeof buf, &ip, &port);
        if (r >= 0) { got = std::string((char*)buf, r) == "echo:hello-uni" && ip == hostIp && port == 7777; }
        else vlan_wait(50);
    }
    check(got, "UDP unicast echo");
    // broadcast (host echoes it back to our source)
    vlan_udp_sendto(u, 0x0A4DFFFFu, 7777, "hello-bc", 8);
    got = false;
    for (int i = 0; i < 100 && !got; i++) {
        int r = vlan_udp_recvfrom(u, buf, sizeof buf, &ip, &port);
        if (r >= 0) got = std::string((char*)buf, r) == "echo:hello-bc";
        else vlan_wait(50);
    }
    check(got, "UDP broadcast reached host");
    // oversize datagram is refused
    check(vlan_udp_sendto(u, hostIp, 7777, buf, 1201) == VLAN_ERROR, "oversize UDP refused");
    // TCP stream round trip, 300000 bytes
    int s = vlan_tcp_connect(hostIp, 7778);
    check(s >= 0, "tcp connect started");
    const size_t TOTAL = std::getenv("VLT_BYTES") ? std::atoi(std::getenv("VLT_BYTES")) : 300000;
    std::vector<uint8_t> out(TOTAL), in;
    for (size_t i = 0; i < TOTAL; i++) out[i] = uint8_t((i * 31) ^ (i >> 8));
    size_t sent = 0;
    double ts = now(), tend = ts + 60;
    while (now() < tend && in.size() < TOTAL) {
        if (sent < TOTAL) { int k = vlan_tcp_send(s, out.data() + sent, std::min<size_t>(TOTAL - sent, 8192)); if (k > 0) sent += k; }
        int r = vlan_tcp_recv(s, buf, sizeof buf);
        if (r > 0) in.insert(in.end(), buf, buf + r);
        else if (r == VLAN_ERROR || r == 0) break;
        else if (sent >= TOTAL || vlan_ready(s) == 0) vlan_wait(10);
    }
    double dt = now() - ts;
    check(in == out, "TCP stream round trip");
    std::printf("tcp: %zu bytes echoed in %.2fs (%.0f KB/s each way)\n", in.size(), dt, in.size() / 1024.0 / dt);
    vlan_close(s);
    printMembers();
    if (optExpectKick) {
        double e = now() + 40;
        while (now() < e && vlan_status().state == VLAN_CONNECTED) vlan_wait(100);
        VlanStatus st = vlan_status();
        check(st.state == VLAN_KICKED, "kicked by host");
        check(vlan_udp_sendto(u, hostIp, 7777, "x", 1) == VLAN_ERROR, "no sending after kick");
        vlan_leave();
        std::printf(fails ? "RESULT FAIL\n" : "RESULT OK\n");
        return fails ? 1 : 0;
    }
    vlan_leave();
    std::printf(fails ? "RESULT FAIL\n" : "RESULT OK\n");
    return fails ? 1 : 0;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc >= 2 && !std::strcmp(argv[1], "selftest")) { int r = vlan_selftest(); std::printf("selftest %s (%d)\n", r ? "FAIL" : "ok", r); return r; }
    bool relay = false;
    int secs = 120;
    std::string code;
    for (int i = 2; i < argc; i++) {
        if (!std::strcmp(argv[i], "--relay")) relay = true;
        else if (!std::strcmp(argv[i], "--approve")) optApprove = true;
        else if (!std::strcmp(argv[i], "--deny")) optDeny = true;
        else if (!std::strcmp(argv[i], "--kick-after") && i + 1 < argc) optKickAfter = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--expect-kick")) optExpectKick = true;
        else if (!std::strcmp(argv[i], "--expect-reject")) optExpectReject = true;
        else if (!std::strcmp(argv[i], "--secs") && i + 1 < argc) secs = std::atoi(argv[++i]);
        else code = argv[i];
    }
    if (argc >= 2 && !std::strcmp(argv[1], "host")) return doHost(relay, secs);
    if (argc >= 3 && !std::strcmp(argv[1], "join")) return doJoin(code, relay);
    std::printf("usage: vlan-test host [--relay] [--secs N] [--approve|--deny] [--kick-after S] | join CODE [--relay] [--expect-kick|--expect-reject] | selftest\n");
    return 2;
}
