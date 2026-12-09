// Pure, allocation-light parsers for everything that arrives from the network. No global state,
// so they can be fuzzed on their own (fuzz/fuzz_parse.cpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace vlan {

constexpr uint32_t NET_BASE = 0x0A4D0000u;   // 10.77.0.0
constexpr uint32_t HOST_IP = NET_BASE | 1;
constexpr size_t MAX_MEMBERS = 8;

struct EP {
    uint32_t ip = 0; uint16_t port = 0;
    bool ok() const { return ip && port; }
    bool operator==(const EP& o) const { return ip == o.ip && port == o.port; }
};

inline uint16_t g16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t g32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint64_t g64(const uint8_t* p) { return uint64_t(g32(p)) | uint64_t(g32(p + 4)) << 32; }
inline void p16(std::vector<uint8_t>& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
inline void p32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i))); }
inline void p64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = uint8_t(v >> (8 * i)); }

// Endpoints we are willing to send UDP to. Rejects anything that is not an ordinary unicast
// address and low ports (DNS, NTP, memcached ... are classic reflection targets).
inline bool validCand(const EP& e) {
    if (!e.ip || e.port < 1024) return false;
    uint32_t a = e.ip >> 24;
    if (a == 0 || a == 127 || a >= 224) return false;
    if ((e.ip >> 16) == 0xA9FE) return false;   // link local
    return true;
}

inline void putCands(std::vector<uint8_t>& b, const std::vector<EP>& c) {
    b.push_back(uint8_t(c.size()));
    for (auto& e : c) { p32(b, e.ip); p16(b, e.port); }
}
inline bool getCands(const uint8_t* d, size_t n, size_t& o, std::vector<EP>& out) {
    if (o >= n) return false;
    size_t k = d[o++];
    if (k > 4 || o + 6 * k > n) return false;
    for (size_t i = 0; i < k; i++, o += 6) {
        EP e{g32(d + o), g16(d + o + 4)};
        if (!validCand(e)) continue;
        bool dup = false;
        for (auto& x : out) dup |= x == e;
        if (!dup) out.push_back(e);
    }
    return true;
}

// STUN binding success response with our transaction id -> mapped address.
inline bool parseStun(const uint8_t* d, size_t n, const uint8_t txid[12], EP& out) {
    if (n < 20 || d[0] != 0x01 || d[1] != 0x01 || g32(d + 4) != 0x42A41221u) return false;
    if (std::memcmp(d + 8, txid, 12) != 0) return false;
    size_t i = 20;
    while (i + 4 <= n) {
        uint16_t type = uint16_t(d[i] << 8 | d[i + 1]);
        size_t len = size_t(d[i + 2]) << 8 | d[i + 3];
        const uint8_t* v = d + i + 4;
        if (len > n - (i + 4)) return false;
        if ((type == 0x0020 || type == 0x0001) && len >= 8 && v[1] == 0x01) {
            uint16_t port = uint16_t(v[2] << 8 | v[3]);
            uint32_t ip = uint32_t(v[4]) << 24 | uint32_t(v[5]) << 16 | uint32_t(v[6]) << 8 | v[7];
            if (type == 0x0020) { port ^= 0x2112; ip ^= 0x2112A442u; }
            EP e{ip, port};
            if (!validCand(e)) return false;
            out = e;
            return true;
        }
        i += 4 + ((len + 3) & ~size_t(3));
    }
    return false;
}

// Roster: [type][count] then per member id(4) ip(4) pk(32) cands. Entry 0 is the host.
struct RosterEntry { uint32_t id, ip; uint8_t pk[32]; std::vector<EP> c; };
inline bool parseRoster(const uint8_t* d, size_t n, std::vector<RosterEntry>& es) {
    es.clear();
    if (n < 2) return false;
    size_t cnt = d[1], o = 2;
    if (cnt < 2 || cnt > MAX_MEMBERS) return false;
    for (size_t i = 0; i < cnt; i++) {
        if (o + 40 > n) return false;
        RosterEntry e;
        e.id = g32(d + o); e.ip = g32(d + o + 4);
        std::memcpy(e.pk, d + o + 8, 32);
        o += 40;
        uint32_t host = e.ip & 0xFFFF;
        if ((e.ip & 0xFFFF0000u) != NET_BASE || host < 1 || host > 9 || (i == 0) != (host == 1)) return false;
        if (!getCands(d, n, o, e.c)) return false;
        for (auto& x : es) {
            if (x.id == e.id || x.ip == e.ip) return false;
            for (auto& a : x.c) for (auto& b : e.c) if (a == b) return false;   // one endpoint, one member
        }
        es.push_back(std::move(e));
    }
    return true;
}

// MQTT: one packet at the start of rx. 1 = complete (total bytes), 0 = need more, -1 = violation.
struct MqttPkt { uint8_t type, flags; const uint8_t* body; size_t len, total; };
inline int mqttFrame(const uint8_t* rx, size_t n, size_t maxLen, MqttPkt& p) {
    if (n < 2) return 0;
    size_t len = 0, mul = 1, i = 1;
    bool complete = false;
    for (; i < n && i < 5; i++) {
        len += size_t(rx[i] & 127) * mul;
        mul *= 128;
        if (!(rx[i] & 128)) { complete = true; i++; break; }
    }
    if (!complete && i >= 5) return -1;
    if (len > maxLen) return -1;
    if (!complete || n < i + len) return 0;
    p = {uint8_t(rx[0] >> 4), uint8_t(rx[0] & 15), rx + i, len, i + len};
    return 1;
}
// PUBLISH body -> topic view + payload view. false if malformed.
inline bool mqttPublish(const MqttPkt& p, const uint8_t*& topic, size_t& tl, const uint8_t*& payload, size_t& pl) {
    if (p.type != 3 || p.len < 2) return false;
    tl = size_t(p.body[0]) << 8 | p.body[1];
    size_t off = 2 + tl + (((p.flags >> 1) & 3) ? 2 : 0);
    if (off > p.len) return false;
    topic = p.body + 2; payload = p.body + off; pl = p.len - off;
    return true;
}

}  // namespace vlan
