// Decoded heat-pump state: entity values of the selected model, every raw
// (node, property) value seen on the bus, recent frames and short histories.
// Single-threaded: only touched from the Arduino loop task.
#pragma once
#include <map>
#include <string>
#include <vector>

#include "../hw/can_bus.h"
#include "entity.h"
#include "protocol.h"

namespace thz {

struct EntityState {
    float f = NAN;    // numeric value (Sensor, Number, Combined, Bit/Switch as 0/1)
    float main = NAN; // Combined: prop part
    float aux = NAN;  // Combined: scaled prop2 part
    std::string s;    // Select / Text
    bool has = false;
    uint32_t ts = 0;  // millis() of last update
};

struct RawSeen {
    uint16_t raw = 0;
    uint32_t ts = 0;
    uint32_t count = 0;
    uint8_t type = 0;  // MsgType of last frame
};

struct Event {
    int64_t t_us;
    uint16_t sender;
    uint16_t target;
    uint16_t prop;
    uint16_t raw;
    uint8_t type;   // MsgType
    bool tx;
    bool valid;
    uint8_t len;
    uint8_t data[8];
};

struct FrameResult {
    Decoded d;
    bool changed = false;    // raw value differs from the last one seen for (sender, prop)
    const PropDef* prop = nullptr;
    std::string valueText;   // decoded value of this frame ("" for READ requests)
};

struct DerivedValue {
    const char* id;
    float v;
    const char* unit;
    uint8_t decimals;
};

class Store {
   public:
    static Store& get();

    void setModel(const ModelDef* m);
    const ModelDef* model() const { return model_; }
    void clear();

    const PropDef* prop(uint16_t id) const;
    const PropDef* propByName(const char* name) const;
    std::string valueText(uint16_t prop, uint16_t raw) const;

    FrameResult onFrame(const canbus::Frame& f);

    size_t entityCount() const { return model_ ? model_->entity_count : 0; }
    const EntityDef& def(size_t i) const { return model_->entities[i]; }
    const EntityState& state(size_t i) const { return states_[i]; }
    int findEntity(const char* id) const;
    std::string format(size_t i) const;  // "--" if no value
    float value(const char* id) const;   // NAN if unknown

    std::vector<DerivedValue> derived() const;
    // Electric booster (NHZ) power in W, as the Home Assistant helper computes it:
    // stage * 230 V * 12.6 A while ELEKTRISCHE_NACHERWAERMUNG is on; stage 0 or
    // unknown counts as 2 (legionella reheat with NE_STUFE_WW = 0). NAN if unknown.
    float nhzPowerW() const;

    // Raw payload for an entity write; false if the value cannot be encoded.
    bool encode(size_t i, const std::string& text, uint16_t& raw, std::string& err) const;
    // Number entity: value of a raw bus value (scaled like a received one).
    bool decodeNumber(size_t i, uint16_t raw, float& out) const;

    const std::map<uint32_t, RawSeen>& rawSeen() const { return raw_; }
    static uint32_t rawKey(uint16_t sender, uint16_t prop) { return (uint32_t(sender) << 16) | prop; }
    bool lastRaw(uint16_t sender, uint16_t prop, RawSeen& out) const;

    void recent(std::vector<Event>& out, size_t n) const;  // newest last

    // Counters: [node index or 6 = other][MsgType]
    uint32_t counts[static_cast<int>(Node::Count) + 1][3] = {};
    uint32_t frames = 0, invalid = 0, unknownProps = 0;

   private:
    void applyEntity(size_t i, const Decoded& d, const SimpleVariant& v, uint32_t now);

    const ModelDef* model_ = nullptr;
    std::vector<EntityState> states_;
    std::multimap<uint16_t, size_t> byProp_;  // prop -> entity indices (prop and prop2)
    std::map<uint32_t, RawSeen> raw_;
    static constexpr size_t kRing = 200;
    std::vector<Event> ring_;
    size_t ringHead_ = 0;
};

}  // namespace thz
