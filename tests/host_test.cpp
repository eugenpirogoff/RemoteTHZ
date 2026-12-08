// Host-side checks of the protocol port and the generated model tables.
// Build/run: make test
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>

#include "../firmware/RemoteTHZ/src/thz/models_gen.h"
#include "../firmware/RemoteTHZ/src/thz/protocol.h"
#include "../firmware/RemoteTHZ/src/wp_core/mapper.h"
#include "../firmware/RemoteTHZ/src/wp_core/type.h"

using namespace thz;
static int failures = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c);     \
            failures++;                                             \
        }                                                           \
    } while (0)

static const PropDef* findProp(const ModelDef& m, uint16_t id) {
    for (size_t i = 0; i < m.prop_count; i++)
        if (m.props[i].id == id) return &m.props[i];
    return nullptr;
}

int main() {
    // Request from the probe to Kessel for AUSSENTEMP (0x000c): 31 00 FA 00 0C 00 00
    uint8_t d[7];
    buildRequest(Node::Kessel, 0x000c, d);
    const uint8_t req[7] = {0x31, 0x00, 0xfa, 0x00, 0x0c, 0x00, 0x00};
    CHECK(memcmp(d, req, 7) == 0);

    // Kessel answers esp32-can (0x6a2): D2 22 FA 00 0C 00 21 => 3.3 C
    const uint8_t resp[7] = {0xd2, 0x22, 0xfa, 0x00, 0x0c, 0x00, 0x21};
    Decoded r = decode(0x180, resp, 7);
    CHECK(r.valid && r.type == MsgType::Response);
    CHECK(r.node == int(Node::Kessel));
    CHECK(r.target == 0x6a2);
    CHECK(r.prop == 0x000c && r.raw == 0x21);
    const auto v = GetValueByType(r.raw, Type::et_dec_val);
    CHECK(v.holds_alternative<float>() && v.get<float>() > 3.29f && v.get<float>() < 3.31f);

    // Negative temperature (-5.0 C = 0xFFCE)
    CHECK(GetValueByType(0xffce, Type::et_dec_val).get<float>() < -4.99f);

    // Short-form frame (property in byte 2)
    const uint8_t shortf[7] = {0xd2, 0x22, 0x0c, 0x00, 0x21, 0x00, 0x00};
    r = decode(0x180, shortf, 7);
    CHECK(r.prop == 0x0c && r.raw == 0x21);

    // Read request from esp32-can is recognised as READ
    const uint8_t rd[7] = {0x31, 0x00, 0xfa, 0x00, 0x0c, 0x00, 0x00};
    r = decode(0x6a2, rd, 7);
    CHECK(r.type == MsgType::Read && r.target == 0x180 && r.node == -1);

    // Write from the probe to HK1 (0x301): 60 01 FA ...
    buildWrite(Node::HK1, 0x0005, 215, d);
    CHECK(d[0] == 0x60 && d[1] == 0x01 && d[5] == 0x00 && d[6] == 215);
    r = decode(0x6a3, d, 7);
    CHECK(r.type == MsgType::Write && r.target == 0x301);

    // Frames shorter than 7 bytes are rejected like upstream
    CHECK(!decode(0x180, resp, 5).valid);

    // Program switch round trip through upstream's mapper
    const auto id = Mapper::getBetriebsartId("Automatik");
    CHECK(id.has_value());
    if (id) {
        const auto back = GetValueByType(*id, Type::et_betriebsart);
        CHECK(back.holds_alternative<std::string>() && back.get<std::string>() == "Automatik");
    }

    // Generated tables: sorted unique property ids, every entity resolvable,
    // number ranges encodable.
    for (const auto& m : gen::kModels) {
        for (size_t i = 1; i < m.prop_count; i++) CHECK(m.props[i - 1].id < m.props[i].id);
        std::set<std::string> ids;
        for (size_t i = 0; i < m.entity_count; i++) {
            const auto& e = m.entities[i];
            CHECK(ids.insert(e.id).second);
            const PropDef* p = findProp(m, e.prop);
            if (!p) printf("  %s: %s has no property 0x%04x\n", m.key, e.id, e.prop);
            CHECK(p != nullptr);
            if (e.prop2) CHECK(findProp(m, e.prop2) != nullptr);
            if (p && e.kind == Kind::Number) {
                CHECK(e.min <= e.max);
                CHECK(GetRawByType(SimpleVariant(e.min), p->type).has_value());
                CHECK(GetRawByType(SimpleVariant(e.max), p->type).has_value());
            }
        }
        // Every offered select option must be writable (the mapper tables are
        // compiled for THZ_5_5_ECO, so check that model).
        if (strcmp(m.key, "thz5_5_eco") == 0)
            for (size_t i = 0; i < m.entity_count; i++) {
                const auto& e = m.entities[i];
                if (e.kind != Kind::Select || !e.options) continue;
                std::string opts = e.options;
                size_t from = 0;
                while (from <= opts.size()) {
                    size_t bar = opts.find('|', from);
                    if (bar == std::string::npos) bar = opts.size();
                    const std::string o = opts.substr(from, bar - from);
                    std::optional<uint16_t> id;
                    if (e.map == ValueMap::Betriebsart) id = Mapper::getBetriebsartId(o);
                    if (e.map == ValueMap::Passivkuehlung) id = Mapper::getPassivkuehlungId(o);
                    if (e.map == ValueMap::Kuehlmodus) id = Mapper::getKuehlmodusId(o);
                    if (!id) printf("  %s: option %s of %s cannot be encoded\n", m.key, o.c_str(), e.id);
                    CHECK(id.has_value());
                    from = bar + 1;
                }
            }
        printf("%-12s %3zu properties  %3zu entities  ok\n", m.label, m.prop_count, m.entity_count);
    }

    printf(failures ? "%d FAILED\n" : "all host tests passed\n", failures);
    return failures ? 1 : 0;
}
