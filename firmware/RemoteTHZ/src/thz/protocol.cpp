#include "protocol.h"

#include <cstring>

namespace thz {

// Same IDs as the wp_can_id packages in upstream yaml/core.yaml.
static constexpr uint16_t kNodeCanIds[] = {0x180, 0x301, 0x302, 0x6a1, 0x402, 0x700};
static constexpr const char* kNodeNames[] = {"Kessel", "HK1", "HK2", "Heizmodul", "FET", "MFG"};

uint16_t nodeCanId(Node n) { return kNodeCanIds[static_cast<int>(n)]; }
const char* nodeName(Node n) { return kNodeNames[static_cast<int>(n)]; }

int nodeFromCanId(uint16_t canId) {
    for (int i = 0; i < static_cast<int>(Node::Count); i++)
        if (kNodeCanIds[i] == canId) return i;
    return -1;
}

int nodeFromName(const char* name) {
    for (int i = 0; i < static_cast<int>(Node::Count); i++)
        if (strcasecmp(kNodeNames[i], name) == 0) return i;
    return -1;
}

const char* msgTypeName(MsgType t) {
    switch (t) {
        case MsgType::Read: return "READ";
        case MsgType::Response: return "RESP";
        default: return "WRITE";
    }
}

static uint16_t writeId(uint16_t canId) { return ((canId & 0x7c0) << 5U) + (canId & 0x3f); }

Decoded decode(uint32_t canId, const uint8_t* d, uint8_t len) {
    Decoded r;
    if (len < 7) return r;  // upstream drops frames shorter than 7 bytes
    r.valid = true;
    r.sender = static_cast<uint16_t>(canId);
    r.node = nodeFromCanId(r.sender);

    uint16_t id = static_cast<uint16_t>((d[0] << 8) | d[1]);
    if (id & 0x200) {
        r.type = MsgType::Response;
        id &= ~0x200;
    } else if (id & 0x100) {
        r.type = MsgType::Read;
        id &= ~0x100;
    } else {
        r.type = MsgType::Write;
    }
    r.target = static_cast<uint16_t>(((id >> 5) & 0x7c0) | (id & 0x3f));

    if (d[2] == 0xfa) {
        r.prop = static_cast<uint16_t>((d[3] << 8) | d[4]);
        r.raw = static_cast<uint16_t>((d[5] << 8) | d[6]);
    } else {
        r.prop = d[2];
        r.raw = static_cast<uint16_t>((d[3] << 8) | d[4]);
    }
    return r;
}

void buildRequest(Node n, uint16_t prop, uint8_t out[7]) {
    const uint16_t id = writeId(nodeCanId(n)) | 0x100;
    out[0] = id >> 8;
    out[1] = id & 0xff;
    out[2] = 0xfa;
    out[3] = prop >> 8;
    out[4] = prop & 0xff;
    out[5] = 0;
    out[6] = 0;
}

void buildWrite(Node n, uint16_t prop, uint16_t value, uint8_t out[7]) {
    const uint16_t id = writeId(nodeCanId(n));
    out[0] = id >> 8;
    out[1] = id & 0xff;
    out[2] = 0xfa;
    out[3] = prop >> 8;
    out[4] = prop & 0xff;
    out[5] = value >> 8;
    out[6] = value & 0xff;
}

}  // namespace thz
