#include "vlan.h"
#include "vlan_crypto.h"
#include "vlan_mqtt.h"
#include "vlan_parse.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace vlan;

namespace {

// ------------------------------------------------------------------ constants
const char* const BROKERS[] = {"broker.hivemq.com:1883", "broker.emqx.io:1883", "test.mosquitto.org:1883"};
const char* const STUN_SERVERS[] = {"stun.l.google.com:19302", "stun1.l.google.com:19302", "stun.cloudflare.com:3478"};
const char* const ALPHABET = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";   // 31 symbols, no 0/O/1/I/L
constexpr int CODE_LEN = 8;                                          // 31^8 = 2^39.6, Argon2id protected
constexpr size_t MAX_FRAME = 1400;                                   // largest datagram we accept
constexpr size_t MAX_HELLO = 200;
constexpr size_t SEG = 1000;                                         // stream segment payload
constexpr size_t SND_CAP = 65536, RCV_CAP = 65536, WIN_MAX = 32768;
constexpr size_t UDP_QUEUE = 256, UDP_QUEUE_BYTES = 128 * 1024, MAX_STREAMS = 64, MAX_HANDLES = 128, BACKLOG = 16;
constexpr size_t PEER_STREAMS = 12, MAX_PENDING = 3, MAX_BANNED = 64, MAX_OOO = 48;
constexpr double PEER_DEAD = 20.0, JOIN_TIMEOUT = 30.0, WAIT_TIMEOUT = 75.0, APPROVE_TIMEOUT = 60.0, DIRECT_DEAD = 4.0;
const uint8_t HELLO_AAD[11] = {'f','o','2','r','e','-','h','e','l','l','o'};

enum : uint8_t { T_PING = 1, T_PONG, T_DATA, T_STREAM, T_BYE, T_KICK, T_JOIN = 10, T_ROSTER };
enum : uint8_t { H_JOIN = 1, H_ACCEPT, H_FULL, H_WAIT, H_DENY };
enum : uint8_t { F_SYN = 1, F_FIN = 2, F_RST = 4 };

std::string hex32(uint32_t v) { char b[16]; std::snprintf(b, sizeof b, "%08x", v); return b; }

bool normalizeCode(const std::string& in, std::string& out) {
    out.clear();
    for (char c : in) {
        if (c == '-' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (c == 0 || !std::strchr(ALPHABET, c)) return false;
        out.push_back(c);
    }
    return out.size() == CODE_LEN;
}

// ------------------------------------------------------------------ state
struct Bucket {   // token bucket; time never runs backwards
    double tok = 0, ts = 0; bool init = false;
    bool take(double t, double rate, double burst) {
        if (!init) { init = true; tok = burst; ts = t; }
        double dt = t - ts; if (dt < 0) dt = 0; if (dt > 1e6) dt = 1e6;
        tok = std::min(burst, tok + dt * rate); ts = t;
        if (tok >= 1.0) { tok -= 1.0; return true; }
        return false;
    }
};

struct Win {
    uint64_t max = 0, bits = 0;
    bool check(uint64_t c) const {
        if (c > max) return true;
        uint64_t d = max - c;
        return d < 64 && !((bits >> d) & 1);
    }
    void mark(uint64_t c) {
        if (c > max) { uint64_t s = c - max; bits = s >= 64 ? 0 : bits << s; max = c; bits |= 1; }
        else bits |= 1ULL << (max - c);
    }
};

// Pairwise session: directional keys, strictly increasing send counter, replay window.
struct Session {
    uint8_t tx[32] = {0}, rx[32] = {0};
    uint64_t txCtr = 0;
    Win win;
    Session() = default;
    Session(const Session&) = default;
    Session& operator=(const Session&) = default;
    ~Session() { wipe(tx, 32); wipe(rx, 32); }
};

struct Peer {
    uint32_t id = 0, ip = 0;
    uint8_t pk[32] = {0};
    Session ses;
    std::vector<EP> cands;
    EP direct;                       // learned from authenticated packets, same IP as a candidate
    double lastDirect = -1e9, lastRelay = -1e9, nextPing = 0, nextRelayPing = 0, created = 0, lastAccept = -1e9;
    int rttDirect = -1, rttRelay = -1;
    Bucket rxB;
    bool directAlive(double now) const { return now - lastDirect < DIRECT_DEAD; }
    bool relayAlive(double now) const { return now - lastRelay < DIRECT_DEAD + 2; }
    bool alive(double now) const { return now - std::max(lastDirect, lastRelay) < PEER_DEAD; }
};

struct Pending {   // join request waiting for the host app (host side only)
    uint32_t id = 0;
    uint8_t pk[32] = {0};
    Session ses;
    bool approved = false;
    double created = 0, approvedAt = 0, lastReply = -1e9;
};

struct SrcStat { uint32_t ip; double winStart; int fails; double banUntil; };

struct Dgram { uint32_t ip; uint16_t port; std::vector<uint8_t> d; };
struct UdpSock { uint16_t port = 0; std::deque<Dgram> q; size_t bytes = 0; };
struct Listener { uint16_t port = 0; std::deque<int> pending; };

struct Stream {
    int id = 0;
    uint32_t peer = 0;        // peer id
    uint32_t pip = 0;
    uint16_t lport = 0, rport = 0;
    bool established = false, passive = false, appClosed = false, failed = false, accepted = false;
    std::deque<uint8_t> snd, rcv;
    uint32_t una = 0, nxt = 0, dataEnd = 0, rnxt = 0;
    bool finQ = false, rfin = false;
    uint16_t peerWin = 8192;
    double lastTx = 0, lastProgress = 0, created = 0, closedAt = 0, rto = 0.3;
    bool ackDue = false;
    size_t advWin = RCV_CAP;
    std::map<uint32_t, std::vector<uint8_t>> ooo;   // out-of-order segments (relay path reorders)
    uint32_t cwnd = 4 * SEG, ssthresh = WIN_MAX;   // congestion control (the relay path is a shared public broker)
    bool finAcked() const { return finQ && una == dataEnd + 1; }
};

struct Handle { enum K { Udp, Listen, Strm } k; UdpSock u; Listener l; };

struct Net {
    std::recursive_mutex life;           // serialises host/join/leave
    std::mutex mu;
    std::condition_variable cv;
    uint64_t gen = 0;
    bool force_relay = false;
    // lifecycle
    bool active = false, host = false;
    VlanState state = VLAN_IDLE;
    std::string info;
    std::thread th;
    std::atomic<bool> quit{false};
    int sock = -1;
    uint16_t lport = 0;
    Mqtt mqtt;
    RoomKeys rk{};
    uint8_t sk[32] = {0}, pk[32] = {0};
    uint32_t myId = 0, hostId = 0, selfIp = 0;
    int brokerRot = 0;
    double started = 0, nextJoin = 0, nextRoster = 0, deadline = 0;
    bool rosterDirty = false, waiting = false;
    // addresses
    EP pub, lan;
    std::vector<EP> stun;
    bool resolved = false;
    std::thread resolver;
    uint8_t stunTx[12];
    double nextStun = 0;
    int stunTries = 0;
    // abuse control
    Bucket helloB, unkB, punchB, rosterB;
    std::map<uint64_t, Bucket> epB;
    std::vector<SrcStat> src;
    std::deque<double> joinTimes;
    double joinBlock = 0;
    std::vector<std::array<uint8_t, 32>> banned;   // kicked keys, room lifetime
    // tables
    std::map<uint32_t, Peer> peers;
    std::map<uint32_t, Pending> pend;
    std::map<int, Handle> handles;       // udp + listeners
    std::map<int, Stream> streams;
    int nextHandle = 1;
    uint16_t nextEph = 49152;
    ~Net() { quit = true; if (th.joinable()) th.join(); if (resolver.joinable()) resolver.join(); }
};
Net N;

double now() { return now_s(); }
void notify() { N.gen++; N.cv.notify_all(); }
int allocHandle() {
    for (;;) {
        if (N.nextHandle <= 0 || N.nextHandle > 0x3FFFFFFF) N.nextHandle = 1;
        int h = N.nextHandle++;
        if (!N.handles.count(h) && !N.streams.count(h)) return h;
    }
}

std::string inboxTopic(uint32_t id) { return "fo2re/v2/" + std::string(N.rk.tag) + "/" + hex32(id); }
std::string hostTopic() { return "fo2re/v2/" + std::string(N.rk.tag) + "/h"; }

bool isBanned(const uint8_t* pk) {
    for (auto& b : N.banned) if (std::memcmp(b.data(), pk, 32) == 0) return true;
    return false;
}

// ------------------------------------------------------------------ framing
// session frame = senderId(4) ctr(8) XChaCha20-Poly1305(plain) | tag ; nonce = ctr, key is per direction
std::vector<uint8_t> seal(Session& s, const std::vector<uint8_t>& plain) {
    std::vector<uint8_t> f(12 + plain.size() + 16);
    for (int i = 0; i < 4; i++) f[i] = uint8_t(N.myId >> (8 * i));
    p64(f.data() + 4, ++s.txCtr);
    uint8_t nonce[24] = {0};
    std::memcpy(nonce, f.data() + 4, 8);
    aead_seal(s.tx, nonce, f.data(), 12, plain.data(), plain.size(), f.data() + 12);
    return f;
}
// hello frame = 0x00 nonce(24) AEAD_roomKey(plain) ; only used for the key exchange
std::vector<uint8_t> helloSeal(const std::vector<uint8_t>& plain) {
    std::vector<uint8_t> f(1 + 24 + plain.size() + 16);
    f[0] = 0;
    random_bytes(f.data() + 1, 24);
    aead_seal(N.rk.hello, f.data() + 1, HELLO_AAD, sizeof HELLO_AAD, plain.data(), plain.size(), f.data() + 25);
    return f;
}

void rawSend(const EP& to, const uint8_t* d, size_t n) {
    if (N.sock < 0) return;
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(to.ip);
    sa.sin_port = htons(to.port);
    ::sendto(N.sock, d, n, 0, (sockaddr*)&sa, sizeof sa);
}

bool ipKnownTo(const Peer& p, uint32_t ip) {
    if (p.direct.ip == ip) return true;
    for (auto& c : p.cands) if (c.ip == ip) return true;
    return false;
}

// The only door for UDP to a non-STUN address. Destination must belong to a current member (same IP as
// one of its roster candidates or authenticated source). Unverified endpoints (hole punching) are rate
// limited per endpoint and globally; a verified live direct path is not.
void rawPeer(const Peer& p, const EP& to, const uint8_t* d, size_t n) {
    if (N.force_relay || N.sock < 0 || !validCand(to) || !ipKnownTo(p, to.ip)) return;
    double t = now();
    bool verified = p.directAlive(t) && to == p.direct;
    if (!verified) {
        if (N.epB.size() > 64) N.epB.clear();
        if (!N.epB[uint64_t(to.ip) << 16 | to.port].take(t, 4.0, 8.0)) return;
        if (!N.punchB.take(t, 300.0, 100.0)) return;
    }
    rawSend(to, d, n);
}

void sendRelay(uint32_t peer, const std::vector<uint8_t>& frame) { N.mqtt.publish(inboxTopic(peer), frame.data(), frame.size()); }

enum Via { AUTO, DIRECT_ONLY, RELAY_ONLY };
void sendPlain(Peer& p, const std::vector<uint8_t>& plain, Via via = AUTO) {
    auto f = seal(p.ses, plain);
    double t = now();
    if (via == DIRECT_ONLY) { for (auto& c : p.cands) rawPeer(p, c, f.data(), f.size()); return; }
    if (via == AUTO && !N.force_relay && p.directAlive(t)) rawPeer(p, p.direct, f.data(), f.size());
    else sendRelay(p.id, f);
}

void helloTo(uint32_t id, const std::vector<uint8_t>& plain) { auto f = helloSeal(plain); sendRelay(id, f); }

std::vector<EP> selfCands() {
    std::vector<EP> v;
    if (N.pub.ok()) v.push_back(N.pub);
    if (N.lan.ok() && !(N.lan == N.pub)) v.push_back(N.lan);
    return v;
}

// A candidate list may not claim an endpoint another member already owns.
void claimCands(uint32_t owner, std::vector<EP>& c) {
    for (size_t i = 0; i < c.size();) {
        bool taken = false;
        for (auto& [id, p] : N.peers) if (id != owner) for (auto& e : p.cands) taken |= e == c[i];
        if (taken) c.erase(c.begin() + long(i)); else i++;
    }
}

// ------------------------------------------------------------------ roster (host authoritative)
void sendRoster(uint32_t only = 0) {
    std::vector<uint8_t> b{T_ROSTER, uint8_t(N.peers.size() + 1)};
    p32(b, N.myId); p32(b, HOST_IP);
    b.insert(b.end(), N.pk, N.pk + 32);
    putCands(b, selfCands());
    for (auto& [id, p] : N.peers) {
        p32(b, id); p32(b, p.ip);
        b.insert(b.end(), p.pk, p.pk + 32);
        putCands(b, p.cands);
    }
    for (auto& [id, p] : N.peers)
        if (!only || only == id) sendRelay(id, seal(p.ses, b));
}

uint32_t allocIp() {
    for (uint32_t i = 2; i < 10; i++) {
        uint32_t ip = NET_BASE | i;
        bool used = false;
        for (auto& [id, p] : N.peers) used |= p.ip == ip;
        if (!used) return ip;
    }
    return 0;
}

void failStreamsOf(uint32_t peer) {
    for (auto& [id, s] : N.streams) if (s.peer == peer && !s.failed) { s.failed = true; }
}

bool newPeer(uint32_t id, const uint8_t pk[32], uint32_t ip, Peer& out) {
    out = Peer();
    out.id = id; out.ip = ip;
    std::memcpy(out.pk, pk, 32);
    return derive_session(N.rk.key, N.sk, N.pk, pk, out.ses.tx, out.ses.rx);
}

// ------------------------------------------------------------------ streams
void sendSeg(Stream& s, uint8_t flags, uint32_t seq, const uint8_t* d, size_t n) {
    auto it = N.peers.find(s.peer);
    if (it == N.peers.end()) return;
    std::vector<uint8_t> b{T_STREAM};
    p16(b, s.lport); p16(b, s.rport);
    b.push_back(flags);
    p32(b, seq); p32(b, s.rnxt);
    size_t freeSpace = RCV_CAP - s.rcv.size();
    s.advWin = freeSpace;
    p16(b, uint16_t(std::min<size_t>(freeSpace, 65535)));
    if (n) b.insert(b.end(), d, d + n);
    sendPlain(it->second, b);
    s.ackDue = false;
}

double baseRto(Stream& s) {
    auto it = N.peers.find(s.peer);
    int rtt = 150;
    if (it != N.peers.end()) {
        double t = now();
        int r = (!N.force_relay && it->second.directAlive(t)) ? it->second.rttDirect : it->second.rttRelay;
        if (r > 0) rtt = r;
    }
    return std::min(2.0, std::max(0.2, rtt * 2.5 / 1000.0 + 0.1));
}

void pumpStream(Stream& s, double t) {
    if (s.failed) return;
    if (!s.established) {
        if (!s.passive && t - s.lastTx >= s.rto) {
            sendSeg(s, F_SYN, 0, nullptr, 0);
            s.lastTx = t;
            s.rto = std::min(2.0, s.rto * 1.5);
        }
        if (t - s.created > 15.0) s.failed = true;
        return;
    }
    if (s.una != s.nxt && t - s.lastTx > s.rto) {   // timeout: go back
        s.nxt = s.una;
        s.rto = std::min(2.0, s.rto * 2);
        s.ssthresh = std::max<uint32_t>(2 * SEG, s.cwnd / 2);
        s.cwnd = 2 * SEG;
    }
    uint32_t win = std::min<uint32_t>({uint32_t(s.peerWin), uint32_t(WIN_MAX), s.cwnd});
    if (win < SEG && s.una == s.nxt) win = SEG;   // window probe
    int budget = 40;
    while (budget-- > 0) {
        if (int32_t(s.dataEnd - s.nxt) > 0) {
            uint32_t inflight = s.nxt - s.una;
            if (inflight >= win) break;
            size_t off = s.nxt - s.una;
            size_t n = std::min<size_t>({SEG, s.dataEnd - s.nxt, size_t(win - inflight)});
            uint8_t tmp[SEG];
            for (size_t i = 0; i < n; i++) tmp[i] = s.snd[off + i];
            sendSeg(s, 0, s.nxt, tmp, n);
            s.nxt += uint32_t(n);
            s.lastTx = t;
        } else if (s.finQ && s.nxt == s.dataEnd) {
            sendSeg(s, F_FIN, s.nxt, nullptr, 0);
            s.nxt++;
            s.lastTx = t;
        } else break;
    }
    // window reopened after the app drained the buffer
    if (s.advWin < SEG && RCV_CAP - s.rcv.size() >= SEG) s.ackDue = true;
    if (s.ackDue) sendSeg(s, 0, s.nxt, nullptr, 0);
    if (s.una != s.nxt && t - s.lastProgress > 30.0) s.failed = true;
}

Stream* findStream(uint32_t peer, uint16_t lport, uint16_t rport) {
    for (auto& [id, s] : N.streams) if (s.peer == peer && s.lport == lport && s.rport == rport && !s.failed) return &s;
    return nullptr;
}

void sendRst(Peer& p, uint16_t lport, uint16_t rport) {
    std::vector<uint8_t> b{T_STREAM};
    p16(b, lport); p16(b, rport); b.push_back(F_RST); p32(b, 0); p32(b, 0); p16(b, 0);
    sendPlain(p, b);
}

void onStream(Peer& p, const uint8_t* d, size_t n) {
    if (n < 15) return;
    uint16_t sp = g16(d), dp = g16(d + 2);
    uint8_t flags = d[4];
    uint32_t seq = g32(d + 5), ack = g32(d + 9);
    uint16_t win = g16(d + 13);
    const uint8_t* data = d + 15;
    size_t dn = n - 15;
    if (dn > SEG) return;
    double t = now();
    Stream* s = findStream(p.id, dp, sp);
    if (flags & F_RST) { if (s) { s->failed = true; notify(); } return; }
    if (flags & F_SYN) {
        if (s) {
            if (s->passive) sendSeg(*s, F_SYN, 0, nullptr, 0);   // retransmitted SYN: repeat the answer
            else if (!s->established) { s->established = true; s->lastProgress = t; s->rto = baseRto(*s); notify(); }
            return;
        }
        Handle* l = nullptr;
        for (auto& [h, hd] : N.handles) if (hd.k == Handle::Listen && hd.l.port == dp) { l = &hd; break; }
        size_t mine = 0;
        for (auto& [sid, ss] : N.streams) mine += ss.peer == p.id && !ss.failed;
        if (!l || l->l.pending.size() >= BACKLOG || mine >= PEER_STREAMS || N.streams.size() >= MAX_STREAMS || N.handles.size() + N.streams.size() >= MAX_HANDLES) {
            sendRst(p, dp, sp);
            return;
        }
        Stream ns;
        ns.id = allocHandle();
        ns.peer = p.id; ns.pip = p.ip; ns.lport = dp; ns.rport = sp;
        ns.established = ns.passive = true;
        ns.created = ns.lastProgress = t;
        ns.rto = 0.3;
        int id = ns.id;
        N.streams[id] = std::move(ns);
        l->l.pending.push_back(id);
        sendSeg(N.streams[id], F_SYN, 0, nullptr, 0);
        notify();
        return;
    }
    if (!s) { if (dn || (flags & F_FIN)) sendRst(p, dp, sp); return; }
    if (!s->established) { s->established = true; s->lastProgress = t; s->rto = baseRto(*s); notify(); }
    s->peerWin = win;
    // acknowledgements
    uint32_t top = s->dataEnd + (s->finQ ? 1 : 0);
    if (int32_t(ack - s->una) > 0 && int32_t(ack - top) <= 0) {
        uint32_t oldUna = s->una;
        s->una = ack;
        if (int32_t(s->nxt - ack) < 0) s->nxt = ack;
        uint32_t popTo = std::min(ack, s->dataEnd);
        if (int32_t(popTo - oldUna) > 0) s->snd.erase(s->snd.begin(), s->snd.begin() + (popTo - oldUna));
        s->lastProgress = t;
        s->rto = baseRto(*s);
        uint32_t acked = ack - oldUna;
        s->cwnd = std::min<uint32_t>(WIN_MAX, s->cwnd + (s->cwnd < s->ssthresh ? acked : std::max<uint32_t>(1, uint32_t(uint64_t(SEG) * acked / s->cwnd))));
        notify();
    }
    // payload / FIN, in order only (go-back-N sender retransmits)
    if (dn || (flags & F_FIN)) {
        if (seq == s->rnxt && !s->rfin && dn <= RCV_CAP - s->rcv.size()) {
            s->rcv.insert(s->rcv.end(), data, data + dn);
            s->rnxt += uint32_t(dn);
            if (flags & F_FIN) { s->rfin = true; s->rnxt++; }
            // drain segments that were waiting for this one
            for (auto o = s->ooo.begin(); o != s->ooo.end() && !s->rfin;) {
                uint32_t d2 = o->first - s->rnxt;
                if (int32_t(d2) < 0) { o = s->ooo.erase(o); continue; }
                if (d2 != 0 || o->second.size() > RCV_CAP - s->rcv.size()) break;
                s->rcv.insert(s->rcv.end(), o->second.begin(), o->second.end());
                s->rnxt += uint32_t(o->second.size());
                o = s->ooo.erase(o);
            }
            notify();
        } else if (dn && !(flags & F_FIN) && int32_t(seq - s->rnxt) > 0 && seq - s->rnxt < RCV_CAP && s->ooo.size() < MAX_OOO && !s->ooo.count(seq)) {
            s->ooo[seq] = std::vector<uint8_t>(data, data + dn);
        }
        s->ackDue = true;
    }
    pumpStream(*s, t);
}

void reapStreams(double t) {
    for (auto it = N.streams.begin(); it != N.streams.end();) {
        Stream& s = it->second;
        bool drop = false;
        if (s.appClosed) {
            if (s.failed) drop = true;
            else if (s.finAcked() && (s.rfin || t - s.closedAt > 5.0)) drop = true;
            else if (t - s.closedAt > 30.0) drop = true;
        }
        if (s.passive && !s.accepted && !s.failed && t - s.created > 30.0) s.failed = true;   // nobody accepted it
        if (!s.accepted && s.passive && s.failed) drop = true;
        if (drop) it = N.streams.erase(it); else ++it;
    }
}

// ------------------------------------------------------------------ frame receive
void onRoster(Peer& hp, const uint8_t* d, size_t n) {
    if (N.host) return;
    double t = now();
    if (!N.rosterB.take(t, 4.0, 4.0)) return;   // each new member costs an X25519
    std::vector<RosterEntry> es;
    if (!parseRoster(d, n, es)) return;
    if (es[0].id != hp.id || es[0].ip != HOST_IP || std::memcmp(es[0].pk, hp.pk, 32) != 0) return;
    uint32_t mine = 0;
    for (auto& e : es) {
        if (id_of(e.pk) != e.id) return;
        if (e.id == N.myId) { if (std::memcmp(e.pk, N.pk, 32) != 0) return; mine = e.ip; }
    }
    if (!mine || mine == HOST_IP) return;
    N.selfIp = mine;
    for (auto it = N.peers.begin(); it != N.peers.end();) {
        bool keep = false;
        for (auto& e : es) keep |= e.id == it->first && std::memcmp(e.pk, it->second.pk, 32) == 0;
        if (!keep) { failStreamsOf(it->first); it = N.peers.erase(it); } else ++it;
    }
    for (auto& e : es) {
        if (e.id == N.myId) continue;
        auto it = N.peers.find(e.id);
        if (it == N.peers.end()) {
            Peer np;
            if (!newPeer(e.id, e.pk, e.ip, np)) continue;
            np.created = t; np.nextPing = t;
            it = N.peers.emplace(e.id, std::move(np)).first;
        }
        it->second.ip = e.ip;
        it->second.cands = e.c;
    }
    if (N.state != VLAN_CONNECTED) { N.state = VLAN_CONNECTED; N.info = "joined"; N.waiting = false; }
    notify();
}

void deliverUdp(uint32_t srcIp, uint16_t sp, uint16_t dp, const uint8_t* d, size_t n) {
    for (auto& [h, hd] : N.handles)
        if (hd.k == Handle::Udp && hd.u.port == dp && hd.u.q.size() < UDP_QUEUE && hd.u.bytes + n <= UDP_QUEUE_BYTES) {
            hd.u.bytes += n;
            hd.u.q.push_back({srcIp, sp, std::vector<uint8_t>(d, d + n)});
            notify();
        }
}

void noteFail(uint32_t ip, double t) {
    for (auto& s : N.src)
        if (s.ip == ip) {
            if (t - s.winStart > 10.0) { s.winStart = t; s.fails = 0; }
            if (++s.fails >= 20) s.banUntil = t + 60.0;
            return;
        }
    if (N.src.size() >= 128) N.src.erase(N.src.begin());
    N.src.push_back({ip, t, 1, 0});
}

// Datagram source filter, before any crypto. Members pass; strangers share a small budget and are
// banned for a minute after repeated authentication failures.
bool acceptSrc(const EP& src, double t) {
    for (auto& [id, p] : N.peers) if (ipKnownTo(p, src.ip)) return true;
    for (auto& s : N.src) if (s.ip == src.ip && t < s.banUntil) return false;
    return N.unkB.take(t, 300.0, 300.0);
}

void promote(const Pending& pd, const uint8_t* b, size_t bn, double t) {
    size_t o = 1;
    std::vector<EP> c;
    if (!getCands(b, bn, o, c)) return;
    uint32_t ip = allocIp();
    if (!ip || N.peers.size() + 1 >= VLAN_MAX_MEMBERS) return;
    Peer np;
    np.id = pd.id; np.ip = ip; std::memcpy(np.pk, pd.pk, 32);
    np.ses = pd.ses; np.created = t; np.nextPing = t; np.lastRelay = t;
    claimCands(np.id, c);
    np.cands = c;
    uint32_t id = pd.id;
    N.pend.erase(id);
    N.peers.emplace(id, std::move(np));
    N.rosterDirty = true;
    notify();
}

void onHello(const uint8_t* d, size_t n, bool viaRelay);

void onFrame(const uint8_t* d, size_t n, bool viaRelay, const EP& src) {
    if (n < 1) return;
    if (d[0] == 0) { onHello(d, n, viaRelay); return; }
    if (n < 12 + 1 + 16 || n > MAX_FRAME) return;
    if (!viaRelay && N.force_relay) return;
    uint32_t sid = g32(d);
    uint64_t ctr = g64(d + 4);
    if (sid == N.myId) return;
    double t = now();
    Peer* p = nullptr;
    Pending* pd = nullptr;
    Session* ses = nullptr;
    auto pit = N.peers.find(sid);
    if (pit != N.peers.end()) { p = &pit->second; ses = &p->ses; }
    else if (N.host) {
        auto q = N.pend.find(sid);
        if (q != N.pend.end() && q->second.approved) { pd = &q->second; ses = &pd->ses; }
    }
    if (!ses) { if (!viaRelay) noteFail(src.ip, t); return; }   // unknown sender: no crypto spent
    if (p && !p->rxB.take(t, 3000.0, 3000.0)) return;
    if (!ses->win.check(ctr)) return;
    uint8_t nonce[24] = {0};
    std::memcpy(nonce, d + 4, 8);
    std::vector<uint8_t> pl(n - 28);
    if (!aead_open(ses->rx, nonce, d, 12, d + 12, n - 12, pl.data())) { if (!viaRelay) noteFail(src.ip, t); return; }
    ses->win.mark(ctr);
    if (pl.empty()) return;
    uint8_t type = pl[0];
    const uint8_t* b = pl.data();
    size_t bn = pl.size();
    // an approved applicant proves it holds its private key with its first frame: JOIN
    if (pd) { if (type == T_JOIN) promote(*pd, b, bn, t); return; }
    if (viaRelay) p->lastRelay = t;
    else if (ipKnownTo(*p, src.ip)) { p->lastDirect = t; p->direct = src; }
    else return;
    switch (type) {
    case T_JOIN:
        if (N.host) {
            size_t o = 1;
            std::vector<EP> c;
            if (getCands(b, bn, o, c)) { claimCands(sid, c); p->cands = c; sendRoster(sid); }
        }
        break;
    case T_ROSTER:
        if (sid == N.hostId) onRoster(*p, b, bn);
        break;
    case T_PING:
        if (bn >= 5) {
            std::vector<uint8_t> r{T_PONG};
            r.insert(r.end(), b + 1, b + 5);
            auto f = seal(p->ses, r);
            if (viaRelay) sendRelay(sid, f); else rawPeer(*p, src, f.data(), f.size());
        }
        break;
    case T_PONG:
        if (bn >= 5) {
            int rtt = int(uint32_t(uint64_t(t * 1000.0)) - g32(b + 1));
            if (rtt < 0 || rtt > 60000) break;
            (viaRelay ? p->rttRelay : p->rttDirect) = rtt;
        }
        break;
    case T_BYE:
        if (sid == N.hostId && !N.host) { N.state = VLAN_FAILED; N.info = "host left"; for (auto& [id, pp] : N.peers) failStreamsOf(id); }
        else if (N.host) { failStreamsOf(sid); N.peers.erase(sid); N.rosterDirty = true; }
        notify();
        break;
    case T_KICK:
        if (sid == N.hostId && !N.host) { N.state = VLAN_KICKED; N.info = "kicked by host"; for (auto& [id, pp] : N.peers) failStreamsOf(id); notify(); }
        break;
    case T_DATA:
        if (bn >= 6 && N.state == VLAN_CONNECTED) {
            uint16_t sp = g16(b + 1), dp = g16(b + 3);
            if (bn - 6 > VLAN_MAX_UDP) break;
            deliverUdp(p->ip, sp, dp, b + 6, bn - 6);
        }
        break;
    case T_STREAM:
        if (N.state == VLAN_CONNECTED) onStream(*p, b + 1, bn - 1);
        break;
    }
}

// ------------------------------------------------------------------ hello (key exchange)
void sendHostAnswer(Pending& pd, double t) {
    pd.lastReply = t;
    std::vector<uint8_t> b{pd.approved ? uint8_t(H_ACCEPT) : uint8_t(H_WAIT)};
    b.insert(b.end(), pd.pk, pd.pk + 32);
    if (pd.approved) b.insert(b.end(), N.pk, N.pk + 32);
    helloTo(pd.id, b);
}

void onJoinReq(const uint8_t* pk, double t) {
    if (!N.host || N.state != VLAN_CONNECTED) return;
    uint32_t id = id_of(pk);
    if (id == N.myId || isBanned(pk)) return;
    auto pi = N.peers.find(id);
    if (pi != N.peers.end()) {   // already a member: its ACCEPT was lost
        if (std::memcmp(pi->second.pk, pk, 32) == 0 && t - pi->second.lastAccept >= 1.0) {
            pi->second.lastAccept = t;
            std::vector<uint8_t> b{H_ACCEPT};
            b.insert(b.end(), pk, pk + 32); b.insert(b.end(), N.pk, N.pk + 32);
            helloTo(id, b);
        }
        return;
    }
    auto qi = N.pend.find(id);
    if (qi != N.pend.end()) {
        if (std::memcmp(qi->second.pk, pk, 32) == 0 && t - qi->second.lastReply >= 1.0) sendHostAnswer(qi->second, t);
        return;
    }
    // a new request: at most 5 per 10 s, then back off for 10 s
    if (t < N.joinBlock) return;
    while (!N.joinTimes.empty() && t - N.joinTimes.front() > 10.0) N.joinTimes.pop_front();
    if (N.joinTimes.size() >= 5) { N.joinBlock = t + 10.0; return; }
    size_t waitingN = 0, approvedN = 0;
    for (auto& [i, q] : N.pend) (q.approved ? approvedN : waitingN)++;
    N.joinTimes.push_back(t);
    if (N.peers.size() + approvedN + 1 >= VLAN_MAX_MEMBERS) {
        std::vector<uint8_t> b{H_FULL};
        b.insert(b.end(), pk, pk + 32);
        helloTo(id, b);
        return;
    }
    if (waitingN >= MAX_PENDING) return;   // the host is already looking at 3 requests
    Pending pd;
    pd.id = id; std::memcpy(pd.pk, pk, 32); pd.created = t;
    if (!derive_session(N.rk.key, N.sk, N.pk, pk, pd.ses.tx, pd.ses.rx)) return;
    auto& ref = N.pend.emplace(id, std::move(pd)).first->second;
    sendHostAnswer(ref, t);
    notify();
}

void onHello(const uint8_t* d, size_t n, bool viaRelay) {
    if (!viaRelay || n < 1 + 24 + 1 + 16 || n > MAX_HELLO) return;
    double t = now();
    if (!N.helloB.take(t, 100.0, 60.0)) return;
    uint8_t pl[MAX_HELLO];
    size_t pn = n - 1 - 24 - 16;
    if (!aead_open(N.rk.hello, d + 1, HELLO_AAD, sizeof HELLO_AAD, d + 25, n - 25, pl)) return;
    if (pn < 33) return;
    switch (pl[0]) {
    case H_JOIN:
        if (pn == 33) onJoinReq(pl + 1, t);
        break;
    case H_ACCEPT:
        if (!N.host && pn == 65 && !N.hostId && N.state == VLAN_CONNECTING && std::memcmp(pl + 1, N.pk, 32) == 0) {
            const uint8_t* hpk = pl + 33;
            uint32_t hid = id_of(hpk);
            if (hid == N.myId) return;
            Peer hp;
            if (!newPeer(hid, hpk, HOST_IP, hp)) return;
            hp.created = t; hp.nextPing = t; hp.lastRelay = t;
            N.peers.emplace(hid, std::move(hp));
            N.hostId = hid;
            N.waiting = false;
            N.info = "joining";
            N.deadline = t + JOIN_TIMEOUT;
            N.nextJoin = 0;
            notify();
        }
        break;
    case H_WAIT:
        if (!N.host && pn == 33 && !N.hostId && N.state == VLAN_CONNECTING && std::memcmp(pl + 1, N.pk, 32) == 0 && !N.waiting) {
            N.waiting = true; N.info = "waiting for host"; N.deadline = t + WAIT_TIMEOUT; notify();
        }
        break;
    case H_DENY:
        if (!N.host && pn == 33 && !N.hostId && N.state == VLAN_CONNECTING && std::memcmp(pl + 1, N.pk, 32) == 0) {
            N.state = VLAN_FAILED; N.info = "rejected by host"; N.waiting = false; notify();
        }
        break;
    case H_FULL:
        if (!N.host && pn == 33 && !N.hostId && N.state == VLAN_CONNECTING && std::memcmp(pl + 1, N.pk, 32) == 0) {
            N.state = VLAN_FAILED; N.info = "room is full"; notify();
        }
        break;
    }
}

// ------------------------------------------------------------------ STUN
void stunRx(const uint8_t* d, size_t n, const EP& from) {
    if (N.pub.ok()) return;
    bool known = false;
    for (auto& s : N.stun) known |= s.ip == from.ip && s.port == from.port;
    if (!known) return;
    EP e;
    if (parseStun(d, n, N.stunTx, e)) N.pub = e;
}

EP lanAddr(uint16_t port) {
    EP e;
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return e;
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &sa.sin_addr);
    if (::connect(s, (sockaddr*)&sa, sizeof sa) == 0) {
        socklen_t l = sizeof sa;
        getsockname(s, (sockaddr*)&sa, &l);
        e.ip = ntohl(sa.sin_addr.s_addr);
        e.port = port;
    }
    ::close(s);
    if (!validCand(e)) e = EP();
    return e;
}

// ------------------------------------------------------------------ main loop
void startMqtt() {
    std::vector<std::string> subs = {inboxTopic(N.myId)};
    if (N.host) subs.push_back(hostTopic());
    std::vector<std::string> brokers(std::begin(BROKERS), std::end(BROKERS));
    std::rotate(brokers.begin(), brokers.begin() + N.brokerRot, brokers.end());
    uint8_t r[6] = {0};
    random_bytes(r, 6);   // unrelated to the member id: a stranger can not kick us off the broker by reusing it
    std::string cid = "fo2re-";
    for (uint8_t c : r) { char h[3]; std::snprintf(h, sizeof h, "%02x", c); cid += h; }
    N.mqtt.start(brokers, cid, subs);
}

void kickPeer(Peer& p) {
    const uint32_t pid = p.id;
    std::vector<uint8_t> b{T_KICK};
    for (int i = 0; i < 3; i++) {   // best effort, over both paths
        auto f = seal(p.ses, b);
        sendRelay(p.id, f);
        for (auto& c : p.cands) rawPeer(p, c, f.data(), f.size());
        if (p.directAlive(now())) rawPeer(p, p.direct, f.data(), f.size());
    }
    if (N.banned.size() < MAX_BANNED) { std::array<uint8_t, 32> a; std::memcpy(a.data(), p.pk, 32); N.banned.push_back(a); }
    failStreamsOf(pid);
    N.peers.erase(pid);
    N.rosterDirty = true;
    notify();
}

void tick(double t) {
    // STUN until we know our public endpoint (bounded: 3 servers, 0.5 s apart, 40 tries)
    if (!N.force_relay && N.resolved && !N.pub.ok() && t >= N.nextStun && N.stunTries < 40) {
        uint8_t req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
        std::memcpy(req + 8, N.stunTx, 12);
        for (auto& s : N.stun) rawSend(s, req, sizeof req);
        N.nextStun = t + 0.5;
        N.stunTries++;
    }
    bool stunReady = N.pub.ok() || N.force_relay || t - N.started > 2.5;

    if (!N.host && N.state == VLAN_CONNECTING) {
        if (N.mqtt.state() == Mqtt::Online && stunReady && t >= N.nextJoin) {
            if (!N.hostId) {   // ask for a seat (key exchange hello)
                std::vector<uint8_t> b{H_JOIN};
                b.insert(b.end(), N.pk, N.pk + 32);
                auto f = helloSeal(b);
                N.mqtt.publish(hostTopic(), f.data(), f.size());
                N.nextJoin = t + (N.waiting ? 5.0 : 1.5);
            } else {           // approved: prove key possession and hand over our endpoints
                auto hp = N.peers.find(N.hostId);
                if (hp != N.peers.end()) {
                    std::vector<uint8_t> b{T_JOIN};
                    putCands(b, selfCands());
                    sendRelay(N.hostId, seal(hp->second.ses, b));
                }
                N.nextJoin = t + 1.5;
            }
        }
        // the host may sit on another broker (ours was briefly down at its start): rotate while unanswered
        if (!N.hostId && !N.waiting && t - N.started > 7.0 * (N.brokerRot + 1) && N.brokerRot < 2) { N.brokerRot++; startMqtt(); }
        if (N.mqtt.state() == Mqtt::Failed) { N.state = VLAN_FAILED; N.info = "no broker reachable"; notify(); }
        else if (t > N.deadline) { N.state = VLAN_FAILED; N.info = N.waiting ? "host did not answer" : "room not found"; N.waiting = false; notify(); }
    }
    if (N.host && N.state == VLAN_CONNECTING) {
        if (N.mqtt.state() == Mqtt::Online) { N.state = VLAN_CONNECTED; N.info = "room open via " + N.mqtt.broker(); notify(); }
        else if (N.mqtt.state() == Mqtt::Failed) { N.state = VLAN_FAILED; N.info = "no broker reachable"; notify(); }
    }
    if (N.state != VLAN_CONNECTED) return;
    if (!N.host && N.mqtt.state() == Mqtt::Failed && N.peers.empty()) { N.state = VLAN_FAILED; N.info = "broker lost"; notify(); }

    if (N.host) {
        for (auto it = N.pend.begin(); it != N.pend.end();) {
            Pending& q = it->second;
            bool drop = false;
            if (!q.approved && t - q.created > APPROVE_TIMEOUT) {   // unanswered = rejected
                std::vector<uint8_t> b{H_DENY};
                b.insert(b.end(), q.pk, q.pk + 32);
                helloTo(q.id, b);
                drop = true;
            } else if (q.approved && t - q.approvedAt > 15.0) drop = true;
            if (drop) { it = N.pend.erase(it); notify(); } else ++it;
        }
        for (auto it = N.peers.begin(); it != N.peers.end();) {
            double last = std::max({it->second.lastDirect, it->second.lastRelay, it->second.created});
            if (t - last > PEER_DEAD) { failStreamsOf(it->first); it = N.peers.erase(it); N.rosterDirty = true; notify(); }
            else ++it;
        }
        if (N.rosterDirty || t >= N.nextRoster) { sendRoster(); N.rosterDirty = false; N.nextRoster = t + 5.0; }
    } else {
        double last = 0;
        auto h = N.peers.find(N.hostId);
        if (h != N.peers.end()) last = std::max({h->second.lastDirect, h->second.lastRelay, h->second.created});
        if (h == N.peers.end() || t - last > PEER_DEAD * 1.5) { N.state = VLAN_FAILED; N.info = "lost the host"; notify(); return; }
    }
    // peer links: punch / keepalive / relay probes
    for (auto& [id, p] : N.peers) {
        if (t < p.nextPing) continue;
        bool da = p.directAlive(t);
        std::vector<uint8_t> ping{T_PING};
        p32(ping, uint32_t(uint64_t(t * 1000.0)));
        if (!N.force_relay) {
            auto f = seal(p.ses, ping);
            if (da) rawPeer(p, p.direct, f.data(), f.size());
            else for (auto& c : p.cands) rawPeer(p, c, f.data(), f.size());
        }
        if (t >= p.nextRelayPing) { sendRelay(id, seal(p.ses, ping)); p.nextRelayPing = t + (da ? 15.0 : 1.5); }
        double age = t - p.created;
        p.nextPing = t + (da ? 1.0 : (age < 10 ? 0.3 : age < 30 ? 1.5 : 10.0));   // stop hammering endpoints that never answer
    }
    for (auto& [id, s] : N.streams) pumpStream(s, t);
    reapStreams(t);
}

void loop() {
    uint8_t buf[2048];
    while (!N.quit) {
        pollfd pf{N.sock, POLLIN, 0};
        ::poll(&pf, 1, 8);
        std::lock_guard<std::mutex> l(N.mu);
        double t = now();
        for (int i = 0; i < 256; i++) {
            sockaddr_in sa{};
            socklen_t sl = sizeof sa;
            ssize_t n = ::recvfrom(N.sock, buf, sizeof buf, MSG_DONTWAIT, (sockaddr*)&sa, &sl);
            if (n <= 0) break;
            EP src{ntohl(sa.sin_addr.s_addr), ntohs(sa.sin_port)};
            if (n >= 20 && buf[0] == 0x01 && g32(buf + 4) == 0x42A41221u) stunRx(buf, size_t(n), src);
            else if (acceptSrc(src, t)) onFrame(buf, size_t(n), false, src);
        }
        std::string inbox = inboxTopic(N.myId), htop = N.host ? hostTopic() : std::string();
        for (auto& m : N.mqtt.take()) {
            // only our own topics are subscribed; a broker sending anything else is ignored
            if (m.topic == inbox) onFrame(m.payload.data(), m.payload.size(), true, EP{});
            else if (N.host && m.topic == htop && !m.payload.empty() && m.payload[0] == 0) onFrame(m.payload.data(), m.payload.size(), true, EP{});
        }
        tick(now());
    }
}

// ------------------------------------------------------------------ lifecycle
void resetTables() {
    N.peers.clear(); N.pend.clear(); N.handles.clear(); N.streams.clear();
    N.pub = EP(); N.lan = EP(); N.stun.clear(); N.resolved = false;
    N.selfIp = 0; N.hostId = 0; N.rosterDirty = false; N.waiting = false;
    N.src.clear(); N.epB.clear(); N.joinTimes.clear(); N.banned.clear(); N.joinBlock = 0; N.stunTries = 0;
    N.helloB = N.unkB = N.punchB = N.rosterB = Bucket();
    wipe(N.sk, 32); wipe(N.pk, 32); wipe(&N.rk, sizeof N.rk);
    N.myId = 0;
}

bool startRoom(bool host, const std::string& code) {
    RoomKeys rk;
    uint8_t sk[32], pk[32];
    if (!derive_room(code.data(), code.size(), rk) || !new_keypair(sk, pk)) return false;
    uint8_t stunTx[12];
    if (!random_bytes(stunTx, 12)) return false;
    std::lock_guard<std::mutex> l(N.mu);   // only held for setup; the thread starts after
    resetTables();
    N.rk = rk;
    std::memcpy(N.sk, sk, 32); std::memcpy(N.pk, pk, 32);
    wipe(sk, 32);
    N.myId = id_of(pk);
    std::memcpy(N.stunTx, stunTx, 12);
    N.host = host;
    N.state = VLAN_CONNECTING;
    N.info = "connecting";
    N.started = now(); N.nextJoin = 0; N.nextRoster = 0; N.nextStun = 0; N.deadline = N.started + JOIN_TIMEOUT;
    N.sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (N.sock < 0) { N.state = VLAN_FAILED; return false; }
    int big = 1 << 20;
    setsockopt(N.sock, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(N.sock, (sockaddr*)&sa, sizeof sa) < 0) { ::close(N.sock); N.sock = -1; N.state = VLAN_FAILED; return false; }
    socklen_t sl = sizeof sa;
    getsockname(N.sock, (sockaddr*)&sa, &sl);
    N.lport = ntohs(sa.sin_port);
    N.lan = lanAddr(N.lport);
    if (host) { N.selfIp = HOST_IP; }
    N.quit = false;
    N.active = true;
    N.resolver = std::thread([] {
        std::vector<EP> v;
        for (auto* s : STUN_SERVERS) {
            std::string hp = s;
            auto c = hp.rfind(':');
            addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(hp.substr(0, c).c_str(), hp.substr(c + 1).c_str(), &hints, &res) == 0 && res) {
                auto* a = (sockaddr_in*)res->ai_addr;
                v.push_back({ntohl(a->sin_addr.s_addr), ntohs(a->sin_port)});
                freeaddrinfo(res);
            }
        }
        std::lock_guard<std::mutex> g(N.mu);
        if (N.active) { N.stun = v; N.resolved = true; }
    });
    N.brokerRot = 0;
    startMqtt();
    N.th = std::thread(loop);
    return true;
}

}  // namespace

// ================================================================== public API
void vlan_set_force_relay(bool on) { std::lock_guard<std::mutex> l(N.mu); N.force_relay = on; }

void vlan_leave() {
    std::lock_guard<std::recursive_mutex> life(N.life);
    {
        std::lock_guard<std::mutex> l(N.mu);
        if (!N.active) return;
        if (N.state == VLAN_CONNECTED) {
            std::vector<uint8_t> b{T_BYE};
            for (auto& [id, p] : N.peers) {
                auto f = seal(p.ses, b);
                sendRelay(id, f);
                for (auto& c : p.cands) rawPeer(p, c, f.data(), f.size());
            }
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));   // let the broker thread flush BYE
    N.quit = true;
    if (N.th.joinable()) N.th.join();
    N.mqtt.stop();
    std::thread r;
    {
        std::lock_guard<std::mutex> l(N.mu);
        N.active = false;
        if (N.sock >= 0) ::close(N.sock);
        N.sock = -1;
        N.state = VLAN_IDLE;
        N.info.clear();
        r.swap(N.resolver);
    }
    if (r.joinable()) r.join();
    std::lock_guard<std::mutex> l(N.mu);
    resetTables();
    notify();
}

bool vlan_host(std::string* code_out) {
    std::lock_guard<std::recursive_mutex> life(N.life);
    try {
        vlan_leave();
        std::string code;
        while (code.size() < CODE_LEN) {
            uint8_t r;
            if (!random_bytes(&r, 1)) return false;
            if (r < 248) code.push_back(ALPHABET[r % 31]);   // 248 = 8*31, no modulo bias
        }
        if (!startRoom(true, code)) return false;
        if (code_out) *code_out = code.substr(0, 4) + "-" + code.substr(4);
        return true;
    } catch (...) { return false; }
}

bool vlan_join(const std::string& code_in) {
    std::lock_guard<std::recursive_mutex> life(N.life);
    try {
        std::string code;
        if (!normalizeCode(code_in, code)) return false;
        vlan_leave();
        return startRoom(false, code);
    } catch (...) { return false; }
}

VlanStatus vlan_status() {
    std::lock_guard<std::mutex> l(N.mu);
    VlanStatus s{};
    s.state = N.state;
    s.is_host = N.host;
    s.self_ip = N.state == VLAN_CONNECTED ? N.selfIp : 0;
    s.members = N.state == VLAN_CONNECTED ? int(N.peers.size()) + 1 : 0;
    if (N.active) fingerprint(N.pk, s.tag);
    s.waiting = N.waiting && N.state == VLAN_CONNECTING;
    std::snprintf(s.info, sizeof s.info, "%s", N.info.c_str());
    return s;
}

uint32_t vlan_self_ip() { std::lock_guard<std::mutex> l(N.mu); return N.state == VLAN_CONNECTED ? N.selfIp : 0; }

int vlan_members(VlanMember* out, int cap) {
    std::lock_guard<std::mutex> l(N.mu);
    if (N.state != VLAN_CONNECTED || !out || cap <= 0) return 0;
    int n = 0;
    double t = now();
    out[n++] = {N.selfIp, 1, VLAN_PATH_NONE, 0};
    for (auto& [id, p] : N.peers) {
        if (n >= cap) break;
        bool d = !N.force_relay && p.directAlive(t), r = p.relayAlive(t);
        out[n++] = {p.ip, 0, d ? VLAN_PATH_DIRECT : (r ? VLAN_PATH_RELAY : VLAN_PATH_NONE), d ? p.rttDirect : (r ? p.rttRelay : -1)};
    }
    return n;
}

bool vlan_wait(int timeout_ms) {
    std::unique_lock<std::mutex> l(N.mu);
    uint64_t g = N.gen;
    return N.cv.wait_for(l, std::chrono::milliseconds(timeout_ms), [&] { return N.gen != g; });
}

static Stream* stream(int h) {
    auto it = N.streams.find(h);
    return (it == N.streams.end() || it->second.appClosed) ? nullptr : &it->second;
}

uint32_t vlan_ready(int h) {
    std::lock_guard<std::mutex> l(N.mu);
    if (Stream* s = stream(h)) {
        uint32_t r = 0;
        if (s->failed) return VLAN_READ | VLAN_ERR;
        if (!s->rcv.empty() || s->rfin) r |= VLAN_READ;
        if (s->established && s->snd.size() < SND_CAP && !s->finQ) r |= VLAN_WRITE;
        return r;
    }
    auto it = N.handles.find(h);
    if (it == N.handles.end()) return VLAN_ERR;
    if (it->second.k == Handle::Udp) return VLAN_WRITE | (it->second.u.q.empty() ? 0 : VLAN_READ);
    return it->second.l.pending.empty() ? 0 : VLAN_READ;
}

void vlan_close(int h) {
    std::lock_guard<std::mutex> l(N.mu);
    if (Stream* s = stream(h)) {
        s->appClosed = true; s->closedAt = now(); s->rcv.clear();
        if (s->established && !s->failed && !s->finQ) { s->finQ = true; pumpStream(*s, now()); }
        else s->failed = true;
        return;
    }
    auto it = N.handles.find(h);
    if (it == N.handles.end()) return;
    if (it->second.k == Handle::Listen)
        for (int sid : it->second.l.pending) { auto si = N.streams.find(sid); if (si != N.streams.end()) { si->second.appClosed = true; si->second.failed = true; } }
    N.handles.erase(it);
}

static bool portUsed(uint16_t port) {
    for (auto& [h, hd] : N.handles) if (hd.k == Handle::Udp ? hd.u.port == port : false) return true;
    return false;
}

int vlan_udp_bind(uint16_t port) {
    std::lock_guard<std::mutex> l(N.mu);
    if (!N.active || N.handles.size() + N.streams.size() >= MAX_HANDLES) return VLAN_ERROR;
    if (!port) { do { port = N.nextEph++; if (N.nextEph < 49152) N.nextEph = 49152; } while (portUsed(port)); }
    else if (portUsed(port)) return VLAN_ERROR;
    int h = allocHandle();
    Handle hd{Handle::Udp, {}, {}};
    hd.u.port = port;
    N.handles[h] = std::move(hd);
    return h;
}

int vlan_udp_sendto(int h, uint32_t dst, uint16_t dport, const void* data, size_t len) {
    std::lock_guard<std::mutex> l(N.mu);
    auto it = N.handles.find(h);
    if (it == N.handles.end() || it->second.k != Handle::Udp || len > VLAN_MAX_UDP || (!data && len)) return VLAN_ERROR;
    if (N.state != VLAN_CONNECTED) return VLAN_ERROR;
    uint16_t sp = it->second.u.port;
    bool bc = dst == 0xFFFFFFFFu || dst == (NET_BASE | 0xFFFF);
    std::vector<uint8_t> b{T_DATA};
    p16(b, sp); p16(b, dport); b.push_back(bc ? 1 : 0);
    if (len) b.insert(b.end(), (const uint8_t*)data, (const uint8_t*)data + len);
    if (bc) {
        double t = now();
        for (auto& [id, p] : N.peers) if (p.alive(t)) sendPlain(p, b);
        return int(len);
    }
    if (dst == N.selfIp) { deliverUdp(N.selfIp, sp, dport, (const uint8_t*)data, len); return int(len); }
    for (auto& [id, p] : N.peers) if (p.ip == dst) { sendPlain(p, b); return int(len); }
    return VLAN_ERROR;
}

int vlan_udp_recvfrom(int h, void* buf, size_t cap, uint32_t* sip, uint16_t* sport) {
    std::lock_guard<std::mutex> l(N.mu);
    auto it = N.handles.find(h);
    if (it == N.handles.end() || it->second.k != Handle::Udp) return VLAN_ERROR;
    auto& q = it->second.u.q;
    if (q.empty()) return VLAN_WOULDBLOCK;
    Dgram& d = q.front();
    size_t n = std::min(cap, d.d.size());
    if (n) std::memcpy(buf, d.d.data(), n);
    if (sip) *sip = d.ip;
    if (sport) *sport = d.port;
    it->second.u.bytes -= std::min(it->second.u.bytes, d.d.size());
    q.pop_front();
    return int(n);
}

int vlan_tcp_listen(uint16_t port) {
    std::lock_guard<std::mutex> l(N.mu);
    if (!N.active || !port || N.handles.size() + N.streams.size() >= MAX_HANDLES) return VLAN_ERROR;
    for (auto& [h, hd] : N.handles) if (hd.k == Handle::Listen && hd.l.port == port) return VLAN_ERROR;
    int h = allocHandle();
    Handle hd{Handle::Listen, {}, {}};
    hd.l.port = port;
    N.handles[h] = std::move(hd);
    return h;
}

int vlan_tcp_accept(int lh, uint32_t* ip, uint16_t* port) {
    std::lock_guard<std::mutex> l(N.mu);
    auto it = N.handles.find(lh);
    if (it == N.handles.end() || it->second.k != Handle::Listen) return VLAN_ERROR;
    auto& q = it->second.l.pending;
    while (!q.empty()) {
        int id = q.front(); q.pop_front();
        auto si = N.streams.find(id);
        if (si == N.streams.end() || si->second.failed) continue;
        si->second.accepted = true;
        if (ip) *ip = si->second.pip;
        if (port) *port = si->second.rport;
        return id;
    }
    return VLAN_WOULDBLOCK;
}

int vlan_tcp_connect(uint32_t dst, uint16_t dport) {
    std::lock_guard<std::mutex> l(N.mu);
    if (N.state != VLAN_CONNECTED || !dport || N.streams.size() >= MAX_STREAMS || N.handles.size() + N.streams.size() >= MAX_HANDLES) return VLAN_ERROR;
    Peer* p = nullptr;
    for (auto& [id, pp] : N.peers) if (pp.ip == dst) p = &pp;
    if (!p) return VLAN_ERROR;
    size_t mine = 0;
    for (auto& [sid, ss] : N.streams) mine += ss.peer == p->id && !ss.failed;
    if (mine >= PEER_STREAMS) return VLAN_ERROR;
    Stream s;
    s.id = allocHandle();
    s.peer = p->id; s.pip = p->ip; s.rport = dport;
    do { s.lport = N.nextEph++; if (N.nextEph < 49152) N.nextEph = 49152; } while (findStream(p->id, s.lport, dport));
    s.created = s.lastProgress = now();
    s.lastTx = 0; s.rto = 0.5;
    int id = s.id;
    N.streams[id] = std::move(s);
    pumpStream(N.streams[id], now());
    return id;
}

VlanStreamState vlan_stream_state(int h) {
    std::lock_guard<std::mutex> l(N.mu);
    Stream* s = stream(h);
    if (!s || s->failed) return VLAN_S_CLOSED;
    return s->established ? VLAN_S_OPEN : VLAN_S_CONNECTING;
}

int vlan_tcp_send(int h, const void* data, size_t len) {
    std::lock_guard<std::mutex> l(N.mu);
    Stream* s = stream(h);
    if (!s || s->failed || s->finQ) return VLAN_ERROR;
    if (!s->established) return VLAN_WOULDBLOCK;
    size_t room = SND_CAP - s->snd.size();
    size_t n = std::min(room, len);
    if (!n) return len ? VLAN_WOULDBLOCK : 0;
    s->snd.insert(s->snd.end(), (const uint8_t*)data, (const uint8_t*)data + n);
    s->dataEnd += uint32_t(n);
    pumpStream(*s, now());
    return int(n);
}

int vlan_tcp_recv(int h, void* buf, size_t cap) {
    std::lock_guard<std::mutex> l(N.mu);
    Stream* s = stream(h);
    if (!s) return VLAN_ERROR;
    if (!s->rcv.empty()) {
        size_t n = std::min(cap, s->rcv.size());
        std::copy(s->rcv.begin(), s->rcv.begin() + long(n), (uint8_t*)buf);
        s->rcv.erase(s->rcv.begin(), s->rcv.begin() + long(n));
        return int(n);
    }
    if (s->failed) return VLAN_ERROR;
    if (s->rfin) return 0;
    return VLAN_WOULDBLOCK;
}

int vlan_stream_peer(int h, uint32_t* ip, uint16_t* port) {
    std::lock_guard<std::mutex> l(N.mu);
    Stream* s = stream(h);
    if (!s) return VLAN_ERROR;
    if (ip) *ip = s->pip;
    if (port) *port = s->rport;
    return 0;
}


int vlan_pending_joins(VlanPendingJoin* out, int cap) {
    std::lock_guard<std::mutex> l(N.mu);
    if (!N.host || N.state != VLAN_CONNECTED || !out || cap <= 0) return 0;
    int n = 0;
    for (auto& [id, q] : N.pend) {
        if (q.approved || n >= cap) continue;
        out[n].id = id;
        fingerprint(q.pk, out[n].tag);
        n++;
    }
    return n;
}

bool vlan_approve(uint32_t id, bool accept) {
    std::lock_guard<std::mutex> l(N.mu);
    if (!N.host || N.state != VLAN_CONNECTED) return false;
    auto it = N.pend.find(id);
    if (it == N.pend.end() || it->second.approved) return false;
    Pending& q = it->second;
    double t = now();
    if (accept) {
        q.approved = true; q.approvedAt = t;
        sendHostAnswer(q, t);
    } else {
        std::vector<uint8_t> b{H_DENY};
        b.insert(b.end(), q.pk, q.pk + 32);
        helloTo(q.id, b);
        N.pend.erase(it);
    }
    notify();
    return true;
}

bool vlan_kick(uint32_t member_ip) {
    std::lock_guard<std::mutex> l(N.mu);
    if (!N.host || N.state != VLAN_CONNECTED) return false;
    for (auto& [id, p] : N.peers)
        if (p.ip == member_ip) { kickPeer(p); return true; }
    return false;
}

int vlan_selftest() { return crypto_selftest(); }
