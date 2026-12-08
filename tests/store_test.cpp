// Host tests for thz::Store (decoded state): writes by the panel or another
// client update the owner's value, and the NHZ power rule.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "../firmware/RemoteTHZ/src/thz/models_gen.h"
#include "../firmware/RemoteTHZ/src/thz/store.h"
#include "Arduino.h"

using namespace thz;

static int failures = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            failures++;                                             \
        }                                                           \
    } while (0)

static canbus::Frame frame(uint32_t id, const uint8_t d[7]) {
    canbus::Frame f{};
    f.id = id;
    f.len = 7;
    memcpy(f.data, d, 7);
    return f;
}

// Kessel (0x180) answering esp32-can (0x6a2).
static void kesselAnswers(uint16_t prop, uint16_t raw) {
    const uint8_t d[7] = {0xd2, 0x22, 0xfa, uint8_t(prop >> 8), uint8_t(prop), uint8_t(raw >> 8), uint8_t(raw)};
    Store::get().onFrame(frame(0x180, d));
}

static void writeFrom(uint32_t sender, Node target, uint16_t prop, uint16_t raw) {
    uint8_t d[7];
    buildWrite(target, prop, raw, d);
    Store::get().onFrame(frame(sender, d));
}

int main() {
    auto& st = Store::get();
    const ModelDef* m = nullptr;
    for (const auto& x : gen::kModels)
        if (!strcmp(x.key, "thz5_5_eco")) m = &x;
    CHECK(m != nullptr);
    st.setModel(m);

    // A writable number owned by Kessel.
    int idx = -1;
    for (size_t i = 0; i < st.entityCount(); i++) {
        const auto& e = st.def(i);
        if (e.writable && e.kind == Kind::Number && e.node == Node::Kessel && !e.prop2) {
            idx = int(i);
            break;
        }
    }
    CHECK(idx >= 0);
    const auto& e = st.def(idx);
    RawSeen seen;

    kesselAnswers(e.prop, 100);
    CHECK(st.lastRaw(0x180, e.prop, seen) && seen.raw == 100);

    // Panel (Heizmodul 0x6a1) writes a new value: entity and owner raw follow.
    g_hostMillis = 5000;
    writeFrom(0x6a1, Node::Kessel, e.prop, 120);
    CHECK(st.lastRaw(0x180, e.prop, seen) && seen.raw == 120 && seen.ts == 5000);

    // esp32-can (Home Assistant) writes: same.
    g_hostMillis = 9000;
    writeFrom(0x6a2, Node::Kessel, e.prop, 140);
    CHECK(st.lastRaw(0x180, e.prop, seen) && seen.raw == 140 && seen.ts == 9000);
    float v = NAN;
    CHECK(st.decodeNumber(idx, 140, v) && std::fabs(st.state(idx).f - v) < 1e-4f);

    // Our own write (tx) does not change anything until the read-back.
    canbus::Frame own{};
    own.id = 0x6a3;
    own.len = 7;
    own.tx = true;
    buildWrite(Node::Kessel, e.prop, 160, own.data);
    st.onFrame(own);
    CHECK(st.lastRaw(0x180, e.prop, seen) && seen.raw == 140);

    // NHZ power: stage 0 while the heater runs counts as stage 2.
    const int nhz = st.findEntity("ELEKTRISCHE_NACHERWAERMUNG"), stufe = st.findEntity("NE_STUFE_WW");
    CHECK(nhz >= 0 && stufe >= 0);
    const auto& en = st.def(nhz);
    kesselAnswers(en.prop, en.bit >= 0 ? uint16_t(1u << en.bit) : 1);
    kesselAnswers(st.def(stufe).prop, 0);
    CHECK(std::fabs(st.nhzPowerW() - 2 * 230.0f * 12.6f) < 0.5f);
    bool found = false;
    for (const auto& d : st.derived())
        if (!strcmp(d.id, "ELECTRIC_HEATING_POWER")) found = std::fabs(d.v - 5796.0f) < 0.5f;
    CHECK(found);

    printf(failures ? "%d store tests FAILED\n" : "store tests passed\n", failures);
    return failures ? 1 : 0;
}
