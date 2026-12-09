// libFuzzer target for the pure parsers: STUN, candidate lists, roster, MQTT framing.
// make -C src/native/vlan fuzz && build/vlan/fuzz/fuzz_parse -max_total_time=300
#include "../vlan_parse.h"

using namespace vlan;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* d, size_t n) {
    if (n < 1) return 0;
    uint8_t mode = d[0] & 3;
    d++; n--;
    switch (mode) {
    case 0: {
        uint8_t tx[12] = {0};
        if (n >= 20) std::memcpy(tx, d + 8, 12);   // let the fuzzer pass the transaction id check
        EP e;
        if (parseStun(d, n, tx, e) && !validCand(e)) __builtin_trap();
        break;
    }
    case 1: {
        size_t o = 0;
        std::vector<EP> c;
        if (getCands(d, n, o, c)) {
            if (o > n || c.size() > 4) __builtin_trap();
            for (auto& e : c) if (!validCand(e)) __builtin_trap();
        }
        break;
    }
    case 2: {
        std::vector<RosterEntry> es;
        if (parseRoster(d, n, es)) {
            if (es.size() < 2 || es.size() > MAX_MEMBERS || es[0].ip != HOST_IP) __builtin_trap();
        }
        break;
    }
    case 3: {
        std::vector<uint8_t> rx(d, d + n);
        for (int guard = 0; guard < 1000 && !rx.empty(); guard++) {
            MqttPkt p;
            int r = mqttFrame(rx.data(), rx.size(), 4096, p);
            if (r <= 0) break;
            if (p.total > rx.size() || p.body + p.len > rx.data() + rx.size()) __builtin_trap();
            const uint8_t *t, *pl; size_t tl, pn;
            if (mqttPublish(p, t, tl, pl, pn) && (t + tl > rx.data() + rx.size() || pl + pn > rx.data() + rx.size())) __builtin_trap();
            rx.erase(rx.begin(), rx.begin() + long(p.total));
        }
        break;
    }
    }
    return 0;
}
