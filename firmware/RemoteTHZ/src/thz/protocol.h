// Stiebel Eltron / Tecalor CAN framing, ported from wp_core/communication.cpp
// (OneESP32ToRuleThemAll). Pure functions, no bus access.
#pragma once
#include <cstdint>

#include "entity.h"

namespace thz {

enum class MsgType : uint8_t { Write, Read, Response };

struct Decoded {
    bool valid = false;
    MsgType type = MsgType::Write;
    uint16_t sender = 0;  // CAN id of the frame
    int node = -1;        // index into Node, -1 if sender is no known node
    uint16_t target = 0;  // CAN id addressed in data[0..1]
    uint16_t prop = 0;
    uint16_t raw = 0;
};

uint16_t nodeCanId(Node n);
const char* nodeName(Node n);
int nodeFromCanId(uint16_t canId);           // -1 if unknown
int nodeFromName(const char* name);          // -1 if unknown
const char* msgTypeName(MsgType t);

// Frame layout (7 bytes): [id_hi, id_lo, 0xfa, prop_hi, prop_lo, val_hi, val_lo]
// id = node write id (| 0x100 read, | 0x200 response)
Decoded decode(uint32_t canId, const uint8_t* data, uint8_t len);
void buildRequest(Node n, uint16_t prop, uint8_t out[7]);
void buildWrite(Node n, uint16_t prop, uint16_t value, uint8_t out[7]);

}  // namespace thz
