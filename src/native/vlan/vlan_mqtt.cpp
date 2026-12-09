#include "vlan_mqtt.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <cstring>

namespace vlan {

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace {

constexpr size_t MAX_PACKET = 16384;   // larger inbound packets are a protocol violation for us

void putStr(std::vector<uint8_t>& b, const std::string& s) {
    b.push_back(uint8_t(s.size() >> 8)); b.push_back(uint8_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
std::vector<uint8_t> packet(uint8_t hdr, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> p{hdr};
    size_t n = body.size();
    do { uint8_t b = n % 128; n /= 128; if (n) b |= 128; p.push_back(b); } while (n);
    p.insert(p.end(), body.begin(), body.end());
    return p;
}
bool sendAll(int s, const std::vector<uint8_t>& d) {
    size_t o = 0;
    while (o < d.size()) {
        ssize_t n = ::send(s, d.data() + o, d.size() - o, MSG_NOSIGNAL);
        if (n <= 0) return false;
        o += size_t(n);
    }
    return true;
}
bool resolveHost(const std::string& hostport, uint32_t& ip, uint16_t& port) {
    auto c = hostport.rfind(':');
    if (c == std::string::npos) return false;
    std::string host = hostport.substr(0, c), p = hostport.substr(c + 1);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), p.c_str(), &hints, &res) || !res) return false;
    auto* sa = (sockaddr_in*)res->ai_addr;
    ip = ntohl(sa->sin_addr.s_addr);
    port = ntohs(sa->sin_port);
    freeaddrinfo(res);
    return true;
}
int connectTimeout(uint32_t ip, uint16_t port, double secs, const std::atomic<bool>& quit) {
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(ip);
    sa.sin_port = htons(port);
    int r = ::connect(s, (sockaddr*)&sa, sizeof sa);
    if (r != 0) {
        double end = now_s() + secs;
        bool ok = false;
        while (!quit && now_s() < end) {
            pollfd pf{s, POLLOUT, 0};
            if (::poll(&pf, 1, 50) > 0) {
                int err = 0; socklen_t l = sizeof err;
                getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &l);
                ok = err == 0;
                break;
            }
        }
        if (!ok) { ::close(s); return -1; }
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) & ~O_NONBLOCK);
    timeval tv{4, 0};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}

}  // namespace

void Mqtt::start(const std::vector<std::string>& brokers, const std::string& id, const std::vector<std::string>& subs) {
    stop();
    quit_ = false;
    state_ = Connecting;
    th_ = std::thread(&Mqtt::run, this, brokers, id, subs);
}

void Mqtt::stop() {
    quit_ = true;
    if (th_.joinable()) th_.join();
    state_ = Idle;
    std::lock_guard<std::mutex> l(mu_);
    in_.clear(); out_.clear();
}

std::string Mqtt::broker() const { std::lock_guard<std::mutex> l(mu_); return broker_; }

void Mqtt::publish(const std::string& topic, const uint8_t* d, size_t n) {
    std::vector<uint8_t> b;
    putStr(b, topic);
    b.insert(b.end(), d, d + n);
    std::lock_guard<std::mutex> l(mu_);
    if (out_.size() < 1500) out_.push_back(packet(0x30, b));
}

std::vector<Mqtt::Msg> Mqtt::take() {
    std::lock_guard<std::mutex> l(mu_);
    std::vector<Msg> v;
    v.swap(in_);
    return v;
}

void Mqtt::run(std::vector<std::string> brokers, std::string id, std::vector<std::string> subs) {
    for (int attempt = 0; attempt < 3 && !quit_; attempt++)
        for (auto& br : brokers) {
            if (quit_) return;
            uint32_t ip; uint16_t port;
            if (!resolveHost(br, ip, port)) continue;
            int s = connectTimeout(ip, port, 4.0, quit_);
            if (s < 0) continue;
            std::vector<uint8_t> c;
            putStr(c, "MQTT");
            c.push_back(4);       // protocol level 3.1.1
            c.push_back(0x02);    // clean session
            c.push_back(0); c.push_back(60);
            putStr(c, id);
            bool ok = sendAll(s, packet(0x10, c));
            uint16_t pid = 1;
            for (auto& t : subs) {
                std::vector<uint8_t> b{uint8_t(pid >> 8), uint8_t(pid)};
                pid++;
                putStr(b, t);
                b.push_back(0);
                ok = ok && sendAll(s, packet(0x82, b));
            }
            std::vector<uint8_t> rx;
            double lastPing = now_s(), lastRx = now_s();
            bool online = false;
            while (ok && !quit_) {
                pollfd pf{s, POLLIN, 0};
                ::poll(&pf, 1, 15);
                if (pf.revents & (POLLERR | POLLHUP)) break;
                if (pf.revents & POLLIN) {
                    uint8_t buf[8192];
                    ssize_t n = ::recv(s, buf, sizeof buf, 0);
                    if (n <= 0) break;
                    rx.insert(rx.end(), buf, buf + n);
                    lastRx = now_s();
                }
                while (rx.size() >= 2) {
                    size_t len = 0, mul = 1, i = 1;
                    bool complete = false, bad = false;
                    for (; i < rx.size() && i < 5; i++) {
                        len += size_t(rx[i] & 127) * mul;
                        mul *= 128;
                        if (!(rx[i] & 128)) { complete = true; i++; break; }
                    }
                    if (i >= 5 && !complete) bad = true;
                    if (len > MAX_PACKET) bad = true;
                    if (bad) { ok = false; break; }
                    if (!complete || rx.size() < i + len) break;
                    uint8_t type = rx[0] >> 4;
                    const uint8_t* b = rx.data() + i;
                    if (type == 2) {  // CONNACK
                        if (len >= 2 && b[1] == 0) {
                            online = true;
                            state_ = Online;
                            std::lock_guard<std::mutex> l(mu_);
                            broker_ = br;
                        } else ok = false;
                    } else if (type == 3 && len >= 2) {  // PUBLISH
                        size_t tl = size_t(b[0]) << 8 | b[1];
                        size_t off = 2 + tl + (((rx[0] >> 1) & 3) ? 2 : 0);
                        if (off <= len) {
                            Msg m{std::string((const char*)b + 2, tl), std::vector<uint8_t>(b + off, b + len)};
                            std::lock_guard<std::mutex> l(mu_);
                            if (in_.size() < 3000) in_.push_back(std::move(m));
                        }
                    }
                    rx.erase(rx.begin(), rx.begin() + long(i + len));
                }
                std::vector<std::vector<uint8_t>> out;
                { std::lock_guard<std::mutex> l(mu_); if (online) out.swap(out_); }
                for (auto& p : out) if (!sendAll(s, p)) { ok = false; break; }
                double now = now_s();
                if (now - lastPing > 25) { ok = ok && sendAll(s, {0xC0, 0x00}); lastPing = now; }
                if (now - lastRx > 70) break;
                if (!online && now - lastRx > 6) break;
            }
            ::close(s);
            if (quit_) return;
            state_ = Connecting;
        }
    state_ = Failed;
}

}  // namespace vlan
