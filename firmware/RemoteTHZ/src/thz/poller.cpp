#include "poller.h"

#include <Arduino.h>

#include <algorithm>
#include <deque>
#include <vector>

#include "../hw/can_bus.h"
#include "../hw/sdlog.h"
#include "protocol.h"
#include "store.h"

namespace poller {

struct Item {
    thz::Node node;
    uint16_t prop;
    uint32_t interval_ms;  // every item is read periodically
    uint32_t next;
    bool setting = false;  // entity without own interval (settings): retried early if it never answered
    bool extra = false;    // property of the model table without an entity (decoded by its type)
    uint8_t misses = 0;    // extra: requests without any answer; dropped after kExtraMisses
};
struct Task {
    thz::Node node;
    uint16_t prop;
    uint16_t raw;
    uint32_t notBefore;
    uint8_t tries = 0;
    bool readBack = false;  // confirmation of our own write: never merged with ordinary reads
};

static bool s_active = false;
static bool s_writesAllowed = false;  // locked at every start; unlocked only on explicit request

// Every value is read periodically. Settings (no interval upstream) every 15
// min, so changes made on the panel or by other clients show up; properties
// of the table without an entity every 30 min (dropped if they never answer).
static constexpr uint32_t kSettingsS = 900, kExtraS = 1800;
static constexpr uint8_t kExtraMisses = 3;
static std::vector<Item> s_items;
static std::deque<Task> s_reads, s_writes;
static uint32_t s_lastRead = 0, s_lastWrite = 0, s_sentReads = 0, s_sentWrites = 0, s_skipped = 0, s_retried = 0;
static uint32_t s_nextRetry = 0, s_failedWrites = 0;
static constexpr uint8_t kWriteTries = 5;

// Settings (interval 0) are read once per sweep. A request the heat pump
// misses would leave them unknown for the whole session, so ask again for
// the ones still missing (same fix as the esp32-can node at home, but faster
// because probe sessions are short).
static constexpr uint32_t kFirstRetryMs = 60000, kRetryMs = 180000;

// Last value of (node, prop) seen on the bus from any source: our answers,
// answers to another client (esp32-can) or the nodes' own traffic.
static bool lastSeen(thz::Node n, uint16_t prop, uint32_t& ts) {
    thz::RawSeen seen;
    if (!thz::Store::get().lastRaw(thz::nodeCanId(n), prop, seen)) return false;
    ts = seen.ts;
    return true;
}

static void addItem(thz::Node n, uint16_t prop, uint32_t interval_s) {
    if (!prop) return;
    const bool setting = interval_s == 0;
    if (setting) interval_s = kSettingsS;
    for (auto& it : s_items) {
        if (it.node == n && it.prop == prop) {
            if (interval_s * 1000 < it.interval_ms) it.interval_ms = interval_s * 1000;
            it.setting = it.setting && setting;
            return;
        }
    }
    Item it{n, prop, interval_s * 1000, 0};
    it.setting = setting;
    s_items.push_back(it);
}

void start() {
    s_items.clear();
    s_reads.clear();
    s_writes.clear();
    auto& st = thz::Store::get();
    for (size_t i = 0; i < st.entityCount(); i++) {
        const auto& e = st.def(i);
        addItem(e.node, e.prop, e.interval_s);
        if (e.prop2) addItem(e.node, e.prop2, e.interval_s);
    }
    // The rest of the model's property table: no entity, but decodable by type.
    // Asked from Kessel (the main controller answers most of them).
    if (const auto* m = st.model())
        for (size_t k = 0; k < m->prop_count; k++) {
            const uint16_t p = m->props[k].id;
            if (!p) continue;
            const bool known = std::any_of(s_items.begin(), s_items.end(), [p](const Item& x) { return x.prop == p; });
            if (known) continue;
            Item it{thz::Node::Kessel, p, kExtraS * 1000, 0};
            it.extra = true;
            s_items.push_back(it);
        }
    const uint32_t now = millis();
    for (auto& it : s_items) it.next = now + it.interval_ms;
    s_active = true;
    s_nextRetry = now + kFirstRetryMs;
    refreshAll();
}

void stop() {
    s_active = false;
    s_reads.clear();
    s_writes.clear();
}

bool active() { return s_active; }

void queueRead(thz::Node n, uint16_t prop, uint32_t delayMs) {
    const uint32_t nb = millis() + delayMs;
    const bool readBack = delayMs > 0;
    for (auto& t : s_reads) {
        if (t.node != n || t.prop != prop || t.readBack != readBack) continue;
        if (!readBack) {  // immediate: run the pending ordinary read as early as possible
            if (static_cast<int32_t>(t.notBefore - nb) > 0) t.notBefore = nb;
        } else if (static_cast<int32_t>(nb - t.notBefore) > 0) {
            t.notBefore = nb;  // another write to the same value: confirm after the last one
        }
        return;
    }
    // An immediate read never pulls a pending read-back forward (it would answer
    // before the write lands and the confirmation would be lost): both are kept.
    Task t{n, prop, 0, nb};
    t.readBack = readBack;
    s_reads.push_back(t);
}

bool queueWrite(thz::Node n, uint16_t prop, uint16_t raw) {
    if (!s_active || !s_writesAllowed) return false;  // last line of defence: nothing is written while locked
    s_writes.push_back({n, prop, raw, millis()});
    return true;
}

void allowWrites(bool allowed) {
    s_writesAllowed = allowed;
    if (allowed || s_writes.empty()) return;
    // Locking always wins: writes not sent yet are dropped (and logged), and
    // nothing stays in the CAN TX queue to go out later.
    char b[48];
    snprintf(b, sizeof(b), "%u queued writes dropped", unsigned(s_writes.size()));
    sdlog::event("writes_locked", b);
    s_writes.clear();
    canbus::clearTx();
}
bool writesAllowed() { return s_writesAllowed; }
size_t pollItems() {
    size_t n = 0;
    for (const auto& it : s_items) n += it.interval_ms > 0;
    return n;
}

static void writeFailed(const Task& t) {
    s_failedWrites++;
    const auto* p = thz::Store::get().prop(t.prop);
    char b[80];
    snprintf(b, sizeof(b), "%s node=%s raw=0x%04X after %u tries", p ? p->name : "?", thz::nodeName(t.node), t.raw,
             unsigned(t.tries));
    sdlog::event("write_failed", b);
}

void refreshAll() {
    for (auto& it : s_items)
        if (it.interval_ms) queueRead(it.node, it.prop);  // not the extras this pump does not know
}

static uint32_t s_conflictMs = 0;
static uint16_t s_canId = kDefaultClientCanId;

uint16_t clientCanId() { return s_canId; }
// Client range of the bus; 0x6a1 is the Heizmodul.
bool validClientCanId(uint16_t id) { return id >= 0x680 && id <= 0x6ff && id != 0x6a1; }
void setClientCanId(uint16_t id) {
    if (!validClientCanId(id) || id == s_canId) return;
    s_canId = id;
    s_conflictMs = 0;
    canbus::clearTx();
    char b[32];
    snprintf(b, sizeof(b), "0x%03X", id);
    sdlog::event("client_can_id", b);
}

void noteForeignClient() {
    if (!clientConflict()) {
        char b[80];
        snprintf(b, sizeof(b), "another device sends with 0x%03X: probe stops transmitting", s_canId);
        sdlog::event("client_conflict", b);
    }
    s_conflictMs = millis();
    if (!s_conflictMs) s_conflictMs = 1;
}

bool clientConflict() { return s_conflictMs && millis() - s_conflictMs < 60000; }

// Every probe transmission goes through here (reads, writes, raw frames).
static bool sendFrame(const uint8_t d[7]) { return !clientConflict() && canbus::send(s_canId, d, 7); }

bool sendRaw(const uint8_t d[7]) { return sendFrame(d); }

bool requestNow(thz::Node n, uint16_t prop) {
    uint8_t d[7];
    thz::buildRequest(n, prop, d);
    if (!sendFrame(d)) return false;
    s_sentReads++;
    return true;
}

static bool pumpTalks() {
    static uint32_t lastRx = 0, lastChange = 0;
    const uint32_t rx = canbus::stats().rx;
    if (rx != lastRx) {
        lastRx = rx;
        lastChange = millis();
    }
    return lastChange && millis() - lastChange < 120000;
}

void tick() {
    if (!s_active) return;
    const uint32_t now = millis();

    for (auto& it : s_items) {
        if (it.interval_ms && static_cast<int32_t>(now - it.next) >= 0) {
            // Skip the request if the value went over the bus recently anyway
            // (e.g. esp32-can polled it): halves the load on a shared bus.
            uint32_t ts;
            const bool seen = lastSeen(it.node, it.prop, ts);
            // A miss counts only while the heat pump is talking (frames received in
            // the last 2 min); on a desk without bus nothing is dropped.
            if (it.extra && seen) it.misses = 0;
            if (it.extra && !seen && pumpTalks() && ++it.misses >= kExtraMisses) {
                it.interval_ms = 0;  // this heat pump does not know the property: stop asking
                continue;
            }
            if (seen && now - ts < it.interval_ms / 2) {
                it.next = ts + it.interval_ms;
                s_skipped++;
                continue;
            }
            queueRead(it.node, it.prop);
            it.next = now + it.interval_ms;
        }
    }

    if (static_cast<int32_t>(now - s_nextRetry) >= 0) {
        s_nextRetry = now + kRetryMs;
        uint32_t ts;
        for (auto& it : s_items)
            if (it.setting && !lastSeen(it.node, it.prop, ts)) {
                queueRead(it.node, it.prop);
                s_retried++;
            }
    }

    if (s_writesAllowed && !s_writes.empty() && now - s_lastWrite >= 50 &&
        static_cast<int32_t>(now - s_writes.front().notBefore) >= 0) {
        Task& t = s_writes.front();
        uint8_t d[7];
        thz::buildWrite(t.node, t.prop, t.raw, d);
        t.tries++;
        if (canbus::readyForWrite() && sendFrame(d)) {
            s_sentWrites++;
            queueRead(t.node, t.prop, 10000);  // let the heat pump apply it, then confirm
            s_writes.pop_front();
        } else if (t.tries >= kWriteTries) {
            writeFailed(t);
            s_writes.pop_front();
        } else {
            t.notBefore = now + 2000;  // bus-off recovery takes a moment; retry in 2 s
        }
        s_lastWrite = now;
    }

    if (now - s_lastRead >= 250) {
        auto due = [now](const Task& t) { return static_cast<int32_t>(now - t.notBefore) >= 0; };
        // Due confirmations (after a write) first: a sweep of hundreds of reads
        // must not delay them past the apply timeout.
        auto it = std::find_if(s_reads.begin(), s_reads.end(), [&](const Task& t) { return t.readBack && due(t); });
        if (it == s_reads.end()) it = std::find_if(s_reads.begin(), s_reads.end(), due);
        if (it != s_reads.end()) {
            uint8_t d[7];
            thz::buildRequest(it->node, it->prop, d);
            if (sendFrame(d)) {
                s_sentReads++;
                s_reads.erase(it);
            } else {
                it->notBefore = now + 1000;  // bus-off or TX queue full: keep it, try again later
            }
            s_lastRead = now;
        }
    }
}

size_t pendingReads() { return s_reads.size(); }
size_t pendingWrites() { return s_writes.size(); }
uint32_t sentReads() { return s_sentReads; }
uint32_t sentWrites() { return s_sentWrites; }
uint32_t skippedReads() { return s_skipped; }
uint32_t failedWrites() { return s_failedWrites; }
uint32_t retriedReads() { return s_retried; }

}  // namespace poller
