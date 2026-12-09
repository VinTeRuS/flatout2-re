// Minimal MQTT 3.1.1 client (QoS 0, plain TCP, no TLS: every payload we publish is
// authenticated and encrypted by the caller). One background thread.
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstdint>

namespace vlan {

double now_s();   // monotonic seconds

class Mqtt {
public:
    ~Mqtt() { stop(); }
    void start(const std::vector<std::string>& brokers, const std::string& clientId, const std::vector<std::string>& subs);
    void stop();
    void publish(const std::string& topic, const uint8_t* d, size_t n);
    struct Msg { std::string topic; std::vector<uint8_t> payload; };
    std::vector<Msg> take();
    enum State { Idle, Connecting, Online, Failed };
    State state() const { return state_; }
    std::string broker() const;
private:
    void run(std::vector<std::string> brokers, std::string id, std::vector<std::string> subs);
    std::thread th_;
    std::atomic<bool> quit_{false};
    std::atomic<State> state_{Idle};
    mutable std::mutex mu_;
    std::vector<Msg> in_;
    std::vector<std::vector<uint8_t>> out_;
    std::string broker_;
    size_t inBytes_ = 0, outBytes_ = 0;
};

}  // namespace vlan
