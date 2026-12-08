// ESP32-S3 TWAI on Port A (M5 Unit CAN: RX white = G1, TX yellow = G2), 20 kbit/s.
#pragma once
#include <cstdint>

namespace canbus {

struct Frame {
    int64_t t_us;  // esp_timer time of reception/transmission
    uint32_t id;
    uint8_t len;
    uint8_t data[8];
    bool ext;
    bool tx;       // true for frames we sent
};

struct Stats {
    uint32_t rx = 0, tx = 0, tx_failed = 0, rx_missed = 0, rx_overrun = 0, bus_errors = 0, arb_lost = 0;
    uint32_t tec = 0, rec = 0;
    const char* state = "stopped";
    bool listen_only = true;
};

bool begin(bool listenOnly);
void end();
bool running();
// Pops one frame (received or own transmissions) from the internal queue.
bool pop(Frame& f, uint32_t timeoutMs = 0);
bool send(uint32_t id, const uint8_t* data, uint8_t len);
Stats stats();
void tick();  // bus-off recovery, call from loop
// Bus running, error-active (someone ACKs our frames) and the TX queue empty:
// only then is a write sent, so no write waits in the queue for a bus to appear.
bool readyForWrite();
void clearTx();  // drop frames still waiting in the TX queue

}  // namespace canbus
