// libFuzzer target for the whole receive path (frames, hello, roster, streams, UDP delivery, timers).
// Built with VLAN_FUZZ_NOAUTH so the AEAD tag check is skipped and the fuzzer reaches the parsers
// behind authentication. Includes vlan.cpp to get at its internals.
#include "../vlan.cpp"

namespace {

void setup(bool host, bool connected) {
    resetTables();
    N.mqtt.stop();
    for (auto& s : N.src) (void)s;
    N.active = true; N.host = host; N.force_relay = false; N.sock = -1;
    std::memset(N.rk.key, 7, 32); std::memset(N.rk.hello, 9, 32); std::strcpy(N.rk.tag, "0123456789abcdef");
    std::memset(N.pk, 3, 32); std::memset(N.sk, 5, 32);
    N.myId = id_of(N.pk);
    N.state = connected ? VLAN_CONNECTED : VLAN_CONNECTING;
    N.selfIp = host ? HOST_IP : (NET_BASE | 2);
    N.started = now(); N.deadline = N.started + 30;
    for (uint32_t i = 0; i < 2; i++) {
        Peer p;
        p.id = 0x101 + 2 * i; p.ip = NET_BASE | (host ? 2 + i : 1 + i);
        std::memset(p.pk, 20 + int(i), 32);
        p.cands.push_back(EP{0x08080808u + i, 4000});
        p.created = p.lastRelay = now();
        if (!host && i == 0) { p.ip = HOST_IP; N.hostId = p.id; }
        N.peers.emplace(p.id, std::move(p));
    }
    if (host) {
        Pending q; q.id = 0x301; std::memset(q.pk, 40, 32); q.approved = true; q.created = q.approvedAt = now();
        N.pend.emplace(q.id, std::move(q));
    }
    int u = allocHandle(); Handle hu{Handle::Udp, {}, {}}; hu.u.port = 7777; N.handles[u] = std::move(hu);
    int l = allocHandle(); Handle hl{Handle::Listen, {}, {}}; hl.l.port = 80; N.handles[l] = std::move(hl);
    // one established stream towards peer 0x101
    Stream s; s.id = allocHandle(); s.peer = 0x101; s.pip = N.peers.begin()->second.ip; s.lport = 5000; s.rport = 80;
    s.established = true; s.created = s.lastProgress = now();
    s.snd.assign(3000, 1); s.dataEnd = 3000;
    N.streams[s.id] = std::move(s);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* d, size_t n) {
    if (n < 2) return 0;
    std::lock_guard<std::mutex> l(N.mu);
    setup(d[0] & 1, d[0] & 2 || !(d[0] & 1));
    size_t i = 1;
    double t = now();
    int frames = 0;
    while (i < n && frames++ < 64) {
        size_t len = d[i++];
        if (i + len > n) len = n - i;
        const uint8_t* c = d + i;
        i += len;
        if (len < 2) continue;
        uint8_t sel = c[0], flags = c[1];
        const uint8_t* body = c + 2; size_t bn = len - 2;
        bool relay = flags & 1;
        EP src{0x08080808u + (flags >> 1 & 1), uint16_t(4000 + (flags >> 2 & 3))};
        if (flags & 0x80) {   // raw datagram, any shape (hello frames, truncated frames, garbage)
            onFrame(body, bn, relay, src);
        } else {              // well formed envelope with fuzzed plaintext
            static const uint32_t ids[] = {0x101, 0x103, 0x301, 0x777};
            std::vector<uint8_t> f(12 + bn + 16, 0);
            uint32_t sid = ids[sel & 3];
            for (int k = 0; k < 4; k++) f[k] = uint8_t(sid >> (8 * k));
            p64(f.data() + 4, 1 + (uint64_t(sel >> 2) << 3) + uint64_t(frames));
            if (bn) std::memcpy(f.data() + 12, body, bn);
            onFrame(f.data(), f.size(), relay, src);
        }
        if (frames % 8 == 0) { t += 0.5; tick(t); }
    }
    for (int k = 0; k < 20; k++) { t += 1.0; tick(t); }
    // application side
    uint8_t buf[2048]; uint32_t ip; uint16_t port;
    for (auto& [h, hd] : N.handles) {
        if (hd.k == Handle::Udp) while (!hd.u.q.empty()) hd.u.q.pop_front();
        else hd.l.pending.clear();
    }
    for (auto& [id, s] : N.streams) { size_t k = std::min<size_t>(s.rcv.size(), sizeof buf); s.rcv.erase(s.rcv.begin(), s.rcv.begin() + long(k)); }
    (void)buf; (void)ip; (void)port;
    N.mqtt.stop();
    resetTables();
    return 0;
}
