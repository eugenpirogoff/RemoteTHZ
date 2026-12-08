// Polling and writes (Interface mode), modelled on upstream core.yaml: one
// read request every 250 ms, one write every 50 ms, re-read 10 s after a
// write. Every decodable value is read periodically; writes are locked until
// explicitly allowed. Sends with its own client id so it can share the bus with esp32-can.
#pragma once
#include <cstdint>

#include "entity.h"

namespace poller {

constexpr uint16_t kClientCanId = 0x6a3;  // esp32-can uses upstream's default 0x6a2

void start();  // builds the poll list from the store's model, queues a full sweep
void stop();
bool active();
void tick();

// delayMs > 0 marks a read-back after a write: kept apart from ordinary reads.
void queueRead(thz::Node n, uint16_t prop, uint32_t delayMs = 0);
// false (nothing queued) while writes are locked. Locked at every start.
bool queueWrite(thz::Node n, uint16_t prop, uint16_t raw);
void allowWrites(bool allowed);
bool writesAllowed();
size_t pollItems();  // values read periodically
// Sends a read request right away (manual reads), bypassing the queue.
bool requestNow(thz::Node n, uint16_t prop);
void refreshAll();

size_t pendingReads();
size_t pendingWrites();
uint32_t sentReads();
uint32_t sentWrites();
uint32_t skippedReads();  // due reads skipped because the value was fresh on the bus
uint32_t retriedReads();  // re-requests for settings that never answered
uint32_t failedWrites();  // writes dropped after 5 failed transmit attempts

}  // namespace poller
