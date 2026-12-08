#include "store.h"

#include <Arduino.h>

#include <algorithm>
#include <cstring>

#include "../wp_core/mapper.h"
#include "../wp_core/type.h"

namespace thz {

Store& Store::get() {
    static Store s;
    return s;
}

void Store::setModel(const ModelDef* m) {
    model_ = m;
    clear();
}

void Store::clear() {
    states_.assign(entityCount(), EntityState{});
    byProp_.clear();
    for (size_t i = 0; i < entityCount(); i++) {
        byProp_.emplace(def(i).prop, i);
        if (def(i).prop2) byProp_.emplace(def(i).prop2, i);
    }
    raw_.clear();
    ring_.assign(kRing, Event{});
    ringHead_ = 0;
    memset(counts, 0, sizeof(counts));
    frames = invalid = unknownProps = 0;
}

const PropDef* Store::prop(uint16_t id) const {
    if (!model_) return nullptr;
    const PropDef* b = model_->props;
    const PropDef* e = b + model_->prop_count;
    const PropDef* it = std::lower_bound(b, e, id, [](const PropDef& p, uint16_t v) { return p.id < v; });
    return (it != e && it->id == id) ? it : nullptr;
}

const PropDef* Store::propByName(const char* name) const {
    if (!model_) return nullptr;
    for (size_t i = 0; i < model_->prop_count; i++)
        if (strcasecmp(model_->props[i].name, name) == 0) return &model_->props[i];
    return nullptr;
}

static std::string variantText(const SimpleVariant& v) {
    if (v.holds_alternative<float>()) {
        char b[24];
        snprintf(b, sizeof(b), "%g", v.get<float>());
        return b;
    }
    if (v.holds_alternative<bool>()) return v.get<bool>() ? "on" : "off";
    if (v.holds_alternative<std::string>()) return v.get<std::string>();
    return "";
}

std::string Store::valueText(uint16_t propId, uint16_t raw) const {
    const PropDef* p = prop(propId);
    return variantText(GetValueByType(raw, p ? p->type : Type::et_default));
}

int Store::findEntity(const char* id) const {
    for (size_t i = 0; i < entityCount(); i++)
        if (strcasecmp(def(i).id, id) == 0) return static_cast<int>(i);
    return -1;
}

float Store::value(const char* id) const {
    const int i = findEntity(id);
    return (i >= 0 && states_[i].has) ? states_[i].f : NAN;
}

bool Store::lastRaw(uint16_t sender, uint16_t prop, RawSeen& out) const {
    auto it = raw_.find(rawKey(sender, prop));
    if (it == raw_.end()) return false;
    out = it->second;
    return true;
}

FrameResult Store::onFrame(const canbus::Frame& f) {
    FrameResult r;
    r.d = decode(f.id, f.data, f.len);
    frames++;

    Event& ev = ring_[ringHead_];
    ringHead_ = (ringHead_ + 1) % kRing;
    ev = Event{};
    ev.t_us = f.t_us;
    ev.tx = f.tx;
    ev.len = f.len;
    memcpy(ev.data, f.data, f.len);
    ev.sender = static_cast<uint16_t>(f.id);
    ev.valid = r.d.valid;
    if (!r.d.valid) {
        invalid++;
        return r;
    }
    ev.target = r.d.target;
    ev.prop = r.d.prop;
    ev.raw = r.d.raw;
    ev.type = static_cast<uint8_t>(r.d.type);

    const int nodeIdx = r.d.node >= 0 ? r.d.node : static_cast<int>(Node::Count);
    counts[nodeIdx][static_cast<int>(r.d.type)]++;
    r.prop = prop(r.d.prop);
    if (!r.prop) unknownProps++;

    // Requests carry no value (upstream drops them as well).
    if (r.d.type == MsgType::Read) return r;

    const uint32_t now = millis();
    RawSeen& seen = raw_[rawKey(r.d.sender, r.d.prop)];
    r.changed = seen.count == 0 || seen.raw != r.d.raw;
    seen.raw = r.d.raw;
    seen.ts = now;
    seen.count++;
    seen.type = static_cast<uint8_t>(r.d.type);

    const SimpleVariant v = GetValueByType(r.d.raw, r.prop ? r.prop->type : Type::et_default);
    r.valueText = variantText(v);

    if (f.tx) return r;  // our own requests/writes: the read-back confirms them
    const bool isWrite = r.d.type == MsgType::Write;
    const int targetNode = isWrite ? nodeFromCanId(r.d.target) : -1;
    if (r.d.node < 0 && targetNode < 0) return r;
    auto range = byProp_.equal_range(r.d.prop);
    for (auto it = range.first; it != range.second; ++it) {
        const EntityDef& e = def(it->second);
        const bool fromOwner = r.d.node == static_cast<int>(e.node);
        // Writes from the Heizmodul (display/FES) carry new settings, as in upstream.
        const bool fromPanel = e.writable && r.d.node == static_cast<int>(Node::Heizmodul);
        // A write by another client (e.g. esp32-can for Home Assistant) to the owner.
        const bool writeToOwner = e.writable && isWrite && targetNode == static_cast<int>(e.node);
        if (!fromOwner && !fromPanel && !writeToOwner) continue;
        applyEntity(it->second, r.d, v, now);
        if ((fromPanel || writeToOwner) && isWrite && e.prop == r.d.prop) {
            // The owner holds the new value now: keep its raw value (used to compare
            // presets and to skip fresh polls) in step with the entity.
            RawSeen& owner = raw_[rawKey(nodeCanId(e.node), e.prop)];
            owner.raw = r.d.raw;
            owner.ts = now;
            if (!owner.count) owner.count = 1;
        }
    }
    return r;
}

void Store::applyEntity(size_t i, const Decoded& d, const SimpleVariant& v, uint32_t now) {
    const EntityDef& e = def(i);
    EntityState& s = states_[i];
    switch (e.kind) {
        case Kind::Sensor:
        case Kind::Number:
            if (!v.holds_alternative<float>()) return;
            s.f = v.get<float>() * e.scaler;
            break;
        case Kind::Combined:
            if (!v.holds_alternative<float>()) return;
            if (d.prop == e.prop2) s.aux = v.get<float>() * e.scaler;
            if (d.prop == e.prop) s.main = v.get<float>();
            if (std::isnan(s.main)) return;  // total needs the main part
            s.f = s.main + (std::isnan(s.aux) ? 0.0f : s.aux);
            break;
        case Kind::Select:
        case Kind::Text:
            s.f = d.raw;  // keep the code itself (FEHLERMELDUNG: unknown codes decode to "Unknown")
            if (v.holds_alternative<std::string>()) s.s = v.get<std::string>();
            else if (v.holds_alternative<float>()) s.s = std::to_string(static_cast<int>(v.get<float>()));
            else return;
            break;
        case Kind::Switch:
            if (v.holds_alternative<bool>()) s.f = v.get<bool>() ? 1 : 0;
            else if (v.holds_alternative<float>()) s.f = v.get<float>() != 0 ? 1 : 0;
            else return;
            break;
        case Kind::Bit: {
            if (!v.holds_alternative<float>()) return;
            const auto word = static_cast<uint16_t>(v.get<float>());
            s.f = e.bit < 0 ? (word > 0 ? 1 : 0) : ((word >> e.bit) & 1);
            break;
        }
    }
    s.has = true;
    s.ts = now;
}

std::string Store::format(size_t i) const {
    const EntityDef& e = def(i);
    const EntityState& s = states_[i];
    if (!s.has) return "--";
    char b[32];
    switch (e.kind) {
        case Kind::Select:
        case Kind::Text: return s.s;
        case Kind::Switch:
        case Kind::Bit: return s.f > 0.5f ? "on" : "off";
        default: snprintf(b, sizeof(b), "%.*f", e.decimals, s.f); return b;
    }
}

std::vector<DerivedValue> Store::derived() const {
    std::vector<DerivedValue> out;
    auto ratio = [&](const char* id, const char* outId, const char* inId) {
        const float o = value(outId), in = value(inId);
        if (!std::isnan(o) && !std::isnan(in) && in > 0.5f && o > 0.0f) out.push_back({id, o / in, "", 2});
    };
    ratio("COP_WW_TAG", "WAERMEERTRAG_WW_TAG_SUMME_KWH", "EL_ENERGIEAUFNAHME_WW_SUMME_KWH");
    ratio("COP_HEIZ_TAG", "WAERMEERTRAG_HEIZ_TAG_SUMME_KWH", "EL_ENERGIEAUFNAHME_HEIZ_SUMME_KWH");

    // Fan power estimate from upstream yaml/thz_base.yaml.
    const float zu = value("ZULUFT_SOLL"), ab = value("ABLUFT_SOLL");
    if (!std::isnan(zu) && !std::isnan(ab)) {
        auto p = [](float a) { return a < 0.1f ? 0.0f : 0.00005f * std::pow(a, 2.5f) + 3.0f; };
        out.push_back({"FAN_POWER", p(zu) + p(ab), "W", 0});
    }
    const float nhz = nhzPowerW();
    if (!std::isnan(nhz)) out.push_back({"ELECTRIC_HEATING_POWER", nhz, "W", 0});
    return out;
}

float Store::nhzPowerW() const {
    const float on = value("ELEKTRISCHE_NACHERWAERMUNG");
    if (std::isnan(on)) return NAN;
    if (on < 0.5f) return 0;
    const float s = value("NE_STUFE_WW");
    return (std::isnan(s) || s <= 0 ? 2.0f : s) * 230.0f * 12.6f;
}

// Resolution of the scaled value types. Upstream's GetRawByType truncates
// (static_cast) after scaling, so 0.29f * 100 = 28.99 would become raw 28.
static float resolution(Type t) {
    switch (t) {
        case Type::et_dec_val: return 10.0f;
        case Type::et_cent_val: return 100.0f;
        case Type::et_mil_val: return 1000.0f;
        default: return 1.0f;
    }
}

bool Store::encode(size_t i, const std::string& text, uint16_t& raw, std::string& err) const {
    const EntityDef& e = def(i);
    const PropDef* p = prop(e.prop);
    if (!e.writable || !p) {
        err = "entity is read-only";
        return false;
    }
    std::optional<std::uint16_t> r;
    switch (e.kind) {
        case Kind::Number: {
            char* end = nullptr;
            const float x = strtof(text.c_str(), &end);
            if (end == text.c_str() || std::isnan(x)) {
                err = "not a number";
                return false;
            }
            if (x < e.min - 1e-4f || x > e.max + 1e-4f) {
                err = "out of range";
                return false;
            }
            // The THZ panel and HA only send values on the entity's step.
            if (std::isfinite(e.step) && e.step > 0) {
                const float base = std::isfinite(e.min) ? e.min : 0.0f;
                const float k = (x - base) / e.step;
                if (std::fabs(k - std::round(k)) > 0.01f) {
                    char b[48];
                    snprintf(b, sizeof(b), "not on the step of %g", e.step);
                    err = b;
                    return false;
                }
            }
            // Snap to the nearest step and nudge a quarter step away from zero
            // so the truncation in GetRawByType lands on the intended raw value.
            const float res = resolution(p->type);
            const float snapped = (std::round(x * res) + (x >= 0 ? 0.25f : -0.25f)) / res;
            r = GetRawByType(SimpleVariant(snapped), p->type);
            break;
        }
        case Kind::Switch: {
            const bool on = text == "on" || text == "1" || text == "true";
            const bool off = text == "off" || text == "0" || text == "false";
            if (!on && !off) {
                err = "expected on/off";
                return false;
            }
            r = GetRawByType(SimpleVariant(on), p->type);
            if (!r) r = on ? 1 : 0;  // upstream wp_switch sends 1/0
            break;
        }
        case Kind::Select:
            switch (e.map) {
                case ValueMap::Betriebsart: r = Mapper::getBetriebsartId(text); break;
                case ValueMap::Passivkuehlung: r = Mapper::getPassivkuehlungId(text); break;
                case ValueMap::Kuehlmodus: r = Mapper::getKuehlmodusId(text); break;
                default: break;
            }
            break;
        default: break;
    }
    if (!r) {
        err = "value cannot be encoded";
        return false;
    }
    raw = *r;
    return true;
}

bool Store::decodeNumber(size_t i, uint16_t raw, float& out) const {
    const EntityDef& e = def(i);
    const PropDef* p = prop(e.prop);
    if (e.kind != Kind::Number || !p) return false;
    const SimpleVariant v = GetValueByType(raw, p->type);
    if (!v.holds_alternative<float>()) return false;
    out = v.get<float>() * e.scaler;
    return true;
}

void Store::recent(std::vector<Event>& out, size_t n) const {
    out.clear();
    n = std::min(n, kRing);
    for (size_t k = 0; k < n; k++) {
        const Event& ev = ring_[(ringHead_ + kRing - n + k) % kRing];
        if (ev.t_us != 0) out.push_back(ev);
    }
}


}  // namespace thz
