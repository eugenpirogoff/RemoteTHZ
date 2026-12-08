// Types shared by the generated model tables (models_gen.h) and the firmware.
#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>

#include "../wp_core/type.h"

namespace thz {

enum class Kind : uint8_t {
    Sensor,    // read-only value (wp_generic / wp_temperature)
    Number,    // writable value (wp_number, writable wp_temperature, ventilation level)
    Select,    // enumerated value (wp_select)
    Switch,    // bool (wp_switch)
    Text,      // string (wp_text, e.g. FEHLERMELDUNG)
    Bit,       // one bit of a status word (wp_binary); bit -1 => value > 0
    Combined,  // prop + prop2 * scaler (wp_generic_combined, wp_daily_energy_combined)
};

// Order matches kNodeCanIds in protocol.cpp.
enum class Node : uint8_t { Kessel, HK1, HK2, Heizmodul, FET, MFG, Count };

// Which wp_core Mapper decodes/encodes a Select.
enum class ValueMap : uint8_t { None, Betriebsart, Passivkuehlung, Kuehlmodus };

struct PropDef {
    uint16_t id;
    Type type;
    const char* name;
};

struct EntityDef {
    const char* id;
    Kind kind;
    Node node;          // node that answers for this property
    uint16_t prop;
    uint16_t prop2;     // Combined only, 0 otherwise
    float scaler;       // Sensor: value * scaler; Combined: prop2 * scaler
    const char* unit;
    uint8_t decimals;
    uint32_t interval_s;  // poll interval, 0 = once
    float min, max, step;
    bool writable;
    const char* options;  // Select: "A|B|C"
    ValueMap map;
    int8_t bit;
};

struct ModelDef {
    const char* label;
    const char* key;
    const PropDef* props;
    size_t prop_count;
    const EntityDef* entities;
    size_t entity_count;
};

}  // namespace thz
