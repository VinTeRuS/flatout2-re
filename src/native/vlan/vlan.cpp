#include "vlan.h"
#include "vlan_crypto.h"
#include "vlan_mqtt.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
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
constexpr int CODE_LEN = 8;                                          // 31^8 = 2^39.6
constexpr uint32_t NET_BASE = 0x0A4D0000u;                           // 10.77.0.0
constexpr uint32_t HOST_IP = NET_BASE | 1;
constexpr size_t MAX_FRAME = 1400;                                   // largest datagram we accept
constexpr size_t SEG = 1000;                                         // stream segment payload
constexpr size_t SND_CAP = 65536, RCV_CAP = 65536, WIN_MAX = 32768;
constexpr size_t UDP_QUEUE = 256, MAX_STREAMS = 64, MAX_HANDLES = 128, BACKLOG = 16;
constexpr double PEER_DEAD = 20.0, JOIN_TIMEOUT = 30.0, DIRECT_DEAD = 4.0;

enum : uint8_t { T_PING = 1, T_PONG, T_DATA, T_STREAM, T_BYE, T_JOIN = 10, T_ROSTER, T_FULL };
enum : uint8_t { F_SYN = 1, F_FIN = 2, F_RST = 4 };

struct EP { uint32_t ip = 0; uint16_t port = 0; bool ok() const { return ip && port; } };

inline void p16(std::vector<uint8_t>& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
inline void p32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i))); }
inline uint16_t g16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t g32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint64_t g64(const uint8_t* p) { return uint64_t(g32(p)) | uint64_t(g32(p + 4)) << 32; }
inline void p64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = uint8_t(v >> (8 * i)); }

bool validCand(const EP& e) {
    if (!e.ip || !e.port) return false;
    uint32_t a = e.ip >> 24;
    return a != 0 && a < 224;   // no multicast/reserved/broadcast
}

std::string hex32(uint32_t v) { char b[16]; std::snprintf(b, sizeof b, "%08x", v); return b; }

// ------------------------------------------------------------------ room key
struct RoomKeys { uint8_t key[32]; std::string tag; };

bool normalizeCode(const std::string& in, std::string& out) {
    out.clear();
    for (char c : in) {
        if (c == '-' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (!std::strchr(ALPHABET, c) || c == 0) return false;
        out.push_back(c);
    }
    return out.size() == CODE_LEN;
}

RoomKeys deriveKeys(const std::string& code) {
    uint8_t k[32] = {0}, nonce[12] = {0}, blk[64];
    std::memcpy(k, code.data(), CODE_LEN);
    std::memcpy(k + 8, "fo2re/v1", 8);
    for (uint32_t i = 0; i < 4096; i++) {
        chacha_block(k, i, nonce, blk);
        std::memcpy(k, blk, 32);
    }
    chacha_block(k, 0xFFFF, nonce, blk);
    RoomKeys r;
    std::memcpy(r.key, blk, 32);
    char t[17];
    for (int i = 0; i < 8; i++) std::snprintf(t + 2 * i, 3, "%02x", blk[32 + i]);
    r.tag = t;   // the room code itself never leaves the device
    return r;
}

// ------------------------------------------------------------------ state
struct Cands { std::vector<EP> v; };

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

struct Peer {
    uint32_t id = 0, ip = 0;
    std::vector<EP> cands;
    EP direct;                       // learned from authenticated packets
    double lastDirect = -1e9, lastRelay = -1e9, nextPing = 0, nextRelayPing = 0, created = 0;
    int rttDirect = -1, rttRelay = -1;
    Win win;
    bool directAlive(double now) const { return now - lastDirect < DIRECT_DEAD; }
    bool relayAlive(double now) const { return now - lastRelay < DIRECT_DEAD + 2; }
    bool alive(double now) const { return now - std::max(lastDirect, lastRelay) < PEER_DEAD; }
};

struct Dgram { uint32_t ip; uint16_t port; std::vector<uint8_t> d; };
struct UdpSock { uint16_t port; std::deque<Dgram> q; };
struct Listener { uint16_t port; std::deque<int> pending; };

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
    uint32_t myId = 0, hostId = 0, selfIp = 0;
    uint64_t txCtr = 0;
    int brokerRot = 0;
    double started = 0, nextJoin = 0, nextRoster = 0;
    bool rosterDirty = false;
    // addresses
    EP pub, lan;
    std::vector<EP> stun;
    bool resolved = false;
    std::thread resolver;
    uint8_t stunTx[12];
    double nextStun = 0;
    // tables
    std::map<uint32_t, Peer> peers;
    std::map<int, Handle> handles;       // udp + listeners
    std::map<int, Stream> streams;
    int nextHandle = 1;
    uint16_t nextEph = 49152;
    ~Net() { quit = true; if (th.joinable()) th.join(); if (resolver.joinable()) resolver.join(); }
};
Net N;

double now() { return now_s(); }
void notify() { N.gen++; N.cv.notify_all(); }

std::string inboxTopic(uint32_t id) { return "fo2re/v1/" + N.rk.tag + "/" + hex32(id); }
std::string hostTopic() { return "fo2re/v1/" + N.rk.tag + "/h"; }

// ------------------------------------------------------------------ framing
// frame = senderId(4) ctr(8) AEAD(plain) ; header is authenticated; nonce = header
std::vector<uint8_t> seal(const std::vector<uint8_t>& plain) {
    uint8_t hdr[12], nonce[12];
    std::memcpy(hdr, &N.myId, 4);
    p64(hdr + 4, ++N.txCtr);
    std::memcpy(nonce, hdr, 12);
    auto ct = aead_seal(N.rk.key, nonce, hdr, 12, plain.data(), plain.size());
    std::vector<uint8_t> f(hdr, hdr + 12);
    f.insert(f.end(), ct.begin(), ct.end());
    return f;
}

void rawUdp(const EP& to, const uint8_t* d, size_t n) {
    if (N.sock < 0 || N.force_relay || !validCand(to)) return;
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(to.ip);
    sa.sin_port = htons(to.port);
    ::sendto(N.sock, d, n, 0, (sockaddr*)&sa, sizeof sa);
}

void sendRelay(uint32_t peer, const std::vector<uint8_t>& frame) { N.mqtt.publish(inboxTopic(peer), frame.data(), frame.size()); }

enum Via { AUTO, DIRECT_ONLY, RELAY_ONLY };
void sendPlain(Peer& p, const std::vector<uint8_t>& plain, Via via = AUTO) {
    auto f = seal(plain);
    double t = now();
    if (via == DIRECT_ONLY) { for (auto& c : p.cands) rawUdp(c, f.data(), f.size()); return; }
    if (via == AUTO && !N.force_relay && p.directAlive(t)) rawUdp(p.direct, f.data(), f.size());
    else sendRelay(p.id, f);
}

std::vector<EP> selfCands() {
    std::vector<EP> v;
    if (N.pub.ok()) v.push_back(N.pub);
    if (N.lan.ok()) v.push_back(N.lan);
    return v;
}
void putCands(std::vector<uint8_t>& b, const std::vector<EP>& c) {
    b.push_back(uint8_t(c.size()));
    for (auto& e : c) { p32(b, e.ip); p16(b, e.port); }
}
bool getCands(const uint8_t* d, size_t n, size_t& o, std::vector<EP>& out) {
    if (o >= n) return false;
    size_t k = d[o++];
    if (k > 4 || o + 6 * k > n) return false;
    for (size_t i = 0; i < k; i++, o += 6) {
        EP e{g32(d + o), g16(d + o + 4)};
        if (validCand(e)) out.push_back(e);
    }
    return true;
}

// ------------------------------------------------------------------ roster (host authoritative)
void sendRoster(uint32_t only = 0) {
    std::vector<uint8_t> b{T_ROSTER, uint8_t(N.peers.size() + 1)};
    p32(b, N.myId); p32(b, HOST_IP); putCands(b, selfCands());
    for (auto& [id, p] : N.peers) { p32(b, id); p32(b, p.ip); putCands(b, p.cands); }
    for (auto& [id, p] : N.peers)
        if (!only || only == id) { auto f = seal(b); sendRelay(id, f); }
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
        if (s.nxt < s.dataEnd) {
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
        if (!l || l->l.pending.size() >= BACKLOG || N.streams.size() >= MAX_STREAMS || N.handles.size() + N.streams.size() >= MAX_HANDLES) {
            sendRst(p, dp, sp);
            return;
        }
        Stream ns;
        ns.id = N.nextHandle++;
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
        } else if (dn && !(flags & F_FIN) && int32_t(seq - s->rnxt) > 0 && seq - s->rnxt < RCV_CAP && s->ooo.size() < 48 && !s->ooo.count(seq)) {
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
        if (!s.accepted && s.passive && s.failed) drop = true;
        if (drop) it = N.streams.erase(it); else ++it;
    }
}

// ------------------------------------------------------------------ frame receive
void setPeerAddrs(Peer& p, const std::vector<EP>& c) { p.cands = c; }

void onRoster(uint32_t from, const uint8_t* d, size_t n) {
    if (N.host) return;
    if (n < 2) return;
    size_t cnt = d[1], o = 2;
    if (cnt < 2 || cnt > VLAN_MAX_MEMBERS) return;
    struct E { uint32_t id, ip; std::vector<EP> c; };
    std::vector<E> es;
    for (size_t i = 0; i < cnt; i++) {
        if (o + 8 > n) return;
        E e{g32(d + o), g32(d + o + 4), {}};
        o += 8;
        if ((e.ip & 0xFFFF0000u) != NET_BASE || (e.ip & 0xFFFF) < 1 || (e.ip & 0xFFFF) > 9) return;
        if (!getCands(d, n, o, e.c)) return;
        for (auto& x : es) if (x.id == e.id || x.ip == e.ip) return;
        es.push_back(std::move(e));
    }
    if (es[0].id != from || es[0].ip != HOST_IP) return;
    if (N.hostId && N.hostId != from) return;
    uint32_t mine = 0;
    for (auto& e : es) if (e.id == N.myId) mine = e.ip;
    if (!mine || mine == HOST_IP) return;
    N.hostId = from;
    N.selfIp = mine;
    double t = now();
    for (auto it = N.peers.begin(); it != N.peers.end();) {
        bool keep = false;
        for (auto& e : es) keep |= e.id == it->first;
        if (!keep) { failStreamsOf(it->first); it = N.peers.erase(it); } else ++it;
    }
    for (auto& e : es) {
        if (e.id == N.myId) continue;
        Peer& p = N.peers[e.id];
        if (!p.id) { p.id = e.id; p.created = t; p.nextPing = t; }
        p.ip = e.ip;
        setPeerAddrs(p, e.c);
    }
    if (N.state != VLAN_CONNECTED) { N.state = VLAN_CONNECTED; N.info = "joined"; }
    notify();
}

void deliverUdp(uint32_t srcIp, uint16_t sp, uint16_t dp, bool bcast, uint32_t dstIp, const uint8_t* d, size_t n) {
    (void)bcast; (void)dstIp;
    for (auto& [h, hd] : N.handles)
        if (hd.k == Handle::Udp && hd.u.port == dp && hd.u.q.size() < UDP_QUEUE) {
            hd.u.q.push_back({srcIp, sp, std::vector<uint8_t>(d, d + n)});
            notify();
        }
}

void onFrame(const uint8_t* d, size_t n, bool viaRelay, const EP& src) {
    if (n < 12 + 1 + 16 || n > MAX_FRAME) return;
    uint32_t sid = g32(d);
    uint64_t ctr = g64(d + 4);
    if (sid == N.myId || sid == 0) return;
    if (!viaRelay && N.force_relay) return;
    auto pit = N.peers.find(sid);
    Peer* p = pit == N.peers.end() ? nullptr : &pit->second;
    if (p && !p->win.check(ctr)) return;
    std::vector<uint8_t> pl;
    if (!aead_open(N.rk.key, d, d, 12, d + 12, n - 12, pl) || pl.empty()) return;
    uint8_t type = pl[0];
    const uint8_t* b = pl.data();
    size_t bn = pl.size();
    double t = now();
    if (p) p->win.mark(ctr);
    // frames from non-members are only valid for the join handshake
    if (!p) {
        if (type == T_JOIN && N.host) {
            size_t o = 1;
            std::vector<EP> c;
            if (!getCands(b, bn, o, c)) return;
            if (N.peers.size() + 1 >= VLAN_MAX_MEMBERS) {
                std::vector<uint8_t> f{T_FULL};
                sendRelay(sid, seal(f));
                return;
            }
            Peer np;
            np.id = sid; np.ip = allocIp(); np.created = t; np.cands = c; np.nextPing = t;
            np.lastRelay = t;
            if (!np.ip) return;
            N.peers[sid] = np;
            N.peers[sid].win.mark(ctr);
            N.rosterDirty = true;
            notify();
        } else if (type == T_ROSTER && !N.host && (N.hostId == 0 || sid == N.hostId)) {
            onRoster(sid, b, bn);
        } else if (type == T_FULL && !N.host && N.hostId == 0) {
            N.state = VLAN_FAILED; N.info = "room is full"; notify();
        }
        return;
    }
    if (viaRelay) p->lastRelay = t;
    else { p->lastDirect = t; p->direct = src; }
    switch (type) {
    case T_JOIN:
        if (N.host) {
            size_t o = 1;
            std::vector<EP> c;
            if (getCands(b, bn, o, c)) { p->cands = c; sendRoster(sid); }
        }
        break;
    case T_ROSTER:
        if (sid == N.hostId) onRoster(sid, b, bn);
        break;
    case T_PING:
        if (bn >= 5) {
            std::vector<uint8_t> r{T_PONG};
            r.insert(r.end(), b + 1, b + 5);
            auto f = seal(r);
            if (viaRelay) sendRelay(sid, f); else rawUdp(src, f.data(), f.size());
        }
        break;
    case T_PONG:
        if (bn >= 5) {
            int rtt = int(uint32_t(t * 1000.0) - g32(b + 1));
            if (rtt < 0 || rtt > 60000) break;
            (viaRelay ? p->rttRelay : p->rttDirect) = rtt;
        }
        break;
    case T_BYE:
        if (sid == N.hostId && !N.host) { N.state = VLAN_FAILED; N.info = "host left"; for (auto& [id, pp] : N.peers) failStreamsOf(id); }
        else if (N.host) { failStreamsOf(sid); N.peers.erase(sid); N.rosterDirty = true; }
        notify();
        break;
    case T_DATA:
        if (bn >= 6 && N.state == VLAN_CONNECTED) {
            uint16_t sp = g16(b + 1), dp = g16(b + 3);
            bool bc = b[5] & 1;
            if (bn - 6 > VLAN_MAX_UDP) break;
            deliverUdp(p->ip, sp, dp, bc, bc ? 0xFFFFFFFFu : N.selfIp, b + 6, bn - 6);
        }
        break;
    case T_STREAM:
        if (N.state == VLAN_CONNECTED) onStream(*p, b + 1, bn - 1);
        break;
    }
}

// ------------------------------------------------------------------ STUN
void stunRx(const uint8_t* d, size_t n, const EP& from) {
    if (n < 20 || d[0] != 0x01 || d[1] != 0x01 || g32(d + 4) != 0x42A41221u) return;
    if (std::memcmp(d + 8, N.stunTx, 12) != 0) return;
    bool known = false;
    for (auto& s : N.stun) known |= s.ip == from.ip;
    if (!known) return;
    size_t i = 20;
    while (i + 4 <= n) {
        uint16_t type = uint16_t(d[i] << 8 | d[i + 1]), len = uint16_t(d[i + 2] << 8 | d[i + 3]);
        const uint8_t* v = d + i + 4;
        if (i + 4 + len > n) break;
        if ((type == 0x0020 || type == 0x0001) && len >= 8 && v[1] == 0x01) {
            uint16_t port = uint16_t(v[2] << 8 | v[3]);
            uint32_t ip = uint32_t(v[4]) << 24 | uint32_t(v[5]) << 16 | uint32_t(v[6]) << 8 | v[7];
            if (type == 0x0020) { port ^= 0x2112; ip ^= 0x2112A442u; }
            EP e{ip, port};
            if (validCand(e)) N.pub = e;
            return;
        }
        i += 4 + ((len + 3u) & ~3u);
    }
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
    return e;
}

// ------------------------------------------------------------------ main loop
void startMqtt() {
    std::vector<std::string> subs = {inboxTopic(N.myId)};
    if (N.host) subs.push_back(hostTopic());
    std::vector<std::string> brokers(std::begin(BROKERS), std::end(BROKERS));
    std::rotate(brokers.begin(), brokers.begin() + N.brokerRot, brokers.end());
    N.mqtt.start(brokers, "fo2re-" + hex32(N.myId), subs);
}

void tick(double t) {
    // STUN until we know our public endpoint
    if (!N.force_relay && N.resolved && !N.pub.ok() && t >= N.nextStun) {
        uint8_t req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
        std::memcpy(req + 8, N.stunTx, 12);
        for (auto& s : N.stun) rawUdp(s, req, sizeof req);
        N.nextStun = t + 0.5;
    }
    bool stunReady = N.pub.ok() || N.force_relay || t - N.started > 2.5;

    // joiner: ask the host until the roster arrives
    if (!N.host && N.state == VLAN_CONNECTING) {
        if (N.mqtt.state() == Mqtt::Online && stunReady && t >= N.nextJoin) {
            std::vector<uint8_t> b{T_JOIN};
            putCands(b, selfCands());
            auto f = seal(b);
            N.mqtt.publish(hostTopic(), f.data(), f.size());
            N.nextJoin = t + 1.5;
        }
        // the host may sit on another broker (ours was briefly down at its start): rotate while unanswered
        if (t - N.started > 7.0 * (N.brokerRot + 1) && N.brokerRot < 2) { N.brokerRot++; startMqtt(); }
        if (N.mqtt.state() == Mqtt::Failed) { N.state = VLAN_FAILED; N.info = "no broker reachable"; notify(); }
        else if (t - N.started > JOIN_TIMEOUT) { N.state = VLAN_FAILED; N.info = "room not found"; notify(); }
    }
    if (N.host && N.state == VLAN_CONNECTING) {
        if (N.mqtt.state() == Mqtt::Online) { N.state = VLAN_CONNECTED; N.info = "room open via " + N.mqtt.broker(); notify(); }
        else if (N.mqtt.state() == Mqtt::Failed) { N.state = VLAN_FAILED; N.info = "no broker reachable"; notify(); }
    }
    if (N.state != VLAN_CONNECTED) return;
    if (N.state == VLAN_CONNECTED && !N.host && N.mqtt.state() == Mqtt::Failed && N.peers.empty()) { N.state = VLAN_FAILED; N.info = "broker lost"; notify(); }

    // host: member timeouts and roster pushes
    if (N.host) {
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
        p32(ping, uint32_t(t * 1000.0));
        if (!N.force_relay) {
            auto f = seal(ping);
            if (da) rawUdp(p.direct, f.data(), f.size());
            else for (auto& c : p.cands) rawUdp(c, f.data(), f.size());
        }
        bool needRelay = N.force_relay || !da;
        if (needRelay || t >= p.nextRelayPing) {
            if (t >= p.nextRelayPing) { sendRelay(id, seal(ping)); p.nextRelayPing = t + (da ? 15.0 : 1.5); }
        }
        double age = t - p.created;
        p.nextPing = t + (da ? 1.0 : (age < 10 ? 0.3 : 1.5));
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
        for (int i = 0; i < 256; i++) {
            sockaddr_in sa{};
            socklen_t sl = sizeof sa;
            ssize_t n = ::recvfrom(N.sock, buf, sizeof buf, MSG_DONTWAIT, (sockaddr*)&sa, &sl);
            if (n <= 0) break;
            EP src{ntohl(sa.sin_addr.s_addr), ntohs(sa.sin_port)};
            if (n >= 20 && buf[0] == 0x01 && g32(buf + 4) == 0x42A41221u) stunRx(buf, size_t(n), src);
            else onFrame(buf, size_t(n), false, src);
        }
        for (auto& m : N.mqtt.take()) {
            // only our own topics are subscribed; anything else is ignored
            onFrame(m.payload.data(), m.payload.size(), true, EP{});
        }
        tick(now());
    }
}

// ------------------------------------------------------------------ lifecycle
void resetTables() {
    N.peers.clear(); N.handles.clear(); N.streams.clear();
    N.pub = EP(); N.lan = EP(); N.stun.clear(); N.resolved = false;
    N.selfIp = 0; N.hostId = 0; N.txCtr = 0; N.rosterDirty = false;
}

bool startRoom(bool host, const std::string& code) {
    RoomKeys rk = deriveKeys(code);
    std::lock_guard<std::mutex> l(N.mu);   // only held for setup; the thread starts after
    resetTables();
    N.rk = rk;
    N.host = host;
    N.state = VLAN_CONNECTING;
    N.info = "connecting";
    random_bytes(&N.myId, 4);
    N.myId |= 1;
    random_bytes(N.stunTx, 12);
    N.started = now(); N.nextJoin = 0; N.nextRoster = 0; N.nextStun = 0;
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
    {
        std::lock_guard<std::mutex> l(N.mu);
        if (!N.active) return;
        if (N.state == VLAN_CONNECTED) {
            std::vector<uint8_t> b{T_BYE};
            for (auto& [id, p] : N.peers) {
                auto f = seal(b);
                sendRelay(id, f);
                for (auto& c : p.cands) rawUdp(c, f.data(), f.size());
            }
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));   // let the broker thread flush BYE
    N.quit = true;
    if (N.th.joinable()) N.th.join();
    N.mqtt.stop();
    std::lock_guard<std::mutex> l(N.mu);
    N.active = false;
    if (N.sock >= 0) ::close(N.sock);
    N.sock = -1;
    N.state = VLAN_IDLE;
    N.info.clear();
    std::thread r;
    r.swap(N.resolver);
    N.mu.unlock();
    if (r.joinable()) r.join();
    N.mu.lock();
    resetTables();
    notify();
}

bool vlan_host(std::string* code_out) {
    try {
        vlan_leave();
        std::string code;
        while (code.size() < CODE_LEN) {
            uint8_t r;
            random_bytes(&r, 1);
            if (r < 248) code.push_back(ALPHABET[r % 31]);   // 248 = 8*31, no modulo bias
        }
        if (!startRoom(true, code)) return false;
        if (code_out) *code_out = code.substr(0, 4) + "-" + code.substr(4);
        return true;
    } catch (...) { return false; }
}

bool vlan_join(const std::string& code_in) {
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
    int h = N.nextHandle++;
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
    if (dst == N.selfIp) { deliverUdp(N.selfIp, sp, dport, false, dst, (const uint8_t*)data, len); return int(len); }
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
    q.pop_front();
    return int(n);
}

int vlan_tcp_listen(uint16_t port) {
    std::lock_guard<std::mutex> l(N.mu);
    if (!N.active || !port || N.handles.size() + N.streams.size() >= MAX_HANDLES) return VLAN_ERROR;
    for (auto& [h, hd] : N.handles) if (hd.k == Handle::Listen && hd.l.port == port) return VLAN_ERROR;
    int h = N.nextHandle++;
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
    Stream s;
    s.id = N.nextHandle++;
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

int vlan_selftest() {
    // RFC 8439 2.5.2 Poly1305
    const uint8_t key[32] = {0x85,0xd6,0xbe,0x78,0x57,0x55,0x6d,0x33,0x7f,0x44,0x52,0xfe,0x42,0xd5,0x06,0xa8,
                             0x01,0x03,0x80,0x8a,0xfb,0x0d,0xb2,0xfd,0x4a,0xbf,0xf6,0xaf,0x41,0x49,0xf5,0x1b};
    const char* msg = "Cryptographic Forum Research Group";
    const uint8_t want[16] = {0xa8,0x06,0x1d,0xc1,0x30,0x51,0x36,0xc6,0xc2,0x2b,0x8b,0xaf,0x0c,0x01,0x27,0xa9};
    uint8_t tag[16];
    poly1305(key, (const uint8_t*)msg, std::strlen(msg), tag);
    if (std::memcmp(tag, want, 16)) return 1;
    // RFC 8439 2.3.2 ChaCha20 block
    uint8_t k2[32], n2[12] = {0,0,0,9,0,0,0,0x4a,0,0,0,0}, out[64];
    for (int i = 0; i < 32; i++) k2[i] = uint8_t(i);
    chacha_block(k2, 1, n2, out);
    const uint8_t first[4] = {0x10,0xf1,0xe7,0xe4};
    if (std::memcmp(out, first, 4)) return 2;
    // AEAD round trip + tamper detection
    uint8_t aad[12] = {1,2,3}, pt[40];
    for (int i = 0; i < 40; i++) pt[i] = uint8_t(i * 7);
    auto ct = aead_seal(k2, n2, aad, 12, pt, 40);
    std::vector<uint8_t> back;
    if (!aead_open(k2, n2, aad, 12, ct.data(), ct.size(), back) || back.size() != 40 || std::memcmp(back.data(), pt, 40)) return 3;
    ct[5] ^= 1;
    if (aead_open(k2, n2, aad, 12, ct.data(), ct.size(), back)) return 4;
    return 0;
}
