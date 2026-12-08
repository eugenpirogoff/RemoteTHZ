#include "api.h"

#include <SD.h>
#include <WiFi.h>
#include <esp_system.h>

#include "../app/core.h"
#include "../app/presets.h"
#include "../hw/can_bus.h"
#include "../hw/battery.h"
#include "../hw/sdlog.h"
#include "../thz/faults.h"
#include "../thz/poller.h"
#include "../thz/protocol.h"
#include "../thz/store.h"

namespace api {

static const char* kNeedPolling = "reads need WiFi (Interface) mode: Logging mode is listen-only";
static const char* kLocked = "writes are locked: unlock them first (READ ONLY pill in the web header, or key w on the Cardputer)";

using thz::Store;

static const char* kindName(thz::Kind k) {
    switch (k) {
        case thz::Kind::Sensor: return "sensor";
        case thz::Kind::Number: return "number";
        case thz::Kind::Select: return "select";
        case thz::Kind::Switch: return "switch";
        case thz::Kind::Text: return "text";
        case thz::Kind::Bit: return "binary";
        case thz::Kind::Combined: return "sensor";
    }
    return "?";
}

static String hexId(uint32_t v, int digits) {
    char b[12];
    snprintf(b, sizeof(b), "0x%0*lX", digits, (unsigned long)v);
    return b;
}

int parseNode(const String& s) {
    int n = thz::nodeFromName(s.c_str());
    if (n >= 0) return n;
    if (s.startsWith("0x") || s.startsWith("0X")) return thz::nodeFromCanId(strtol(s.c_str(), nullptr, 16));
    return -1;
}

int parseProp(const String& s) {
    if (s.startsWith("0x") || s.startsWith("0X")) return strtol(s.c_str(), nullptr, 16) & 0xffff;
    if (s.length() && isdigit(static_cast<unsigned char>(s[0]))) return s.toInt() & 0xffff;
    const auto* p = Store::get().propByName(s.c_str());
    return p ? p->id : -1;
}

static void putValue(JsonObject o, size_t i) {
    const auto& st = Store::get();
    const auto& e = st.def(i);
    const auto& s = st.state(i);
    if (!s.has) {
        o["value"] = nullptr;
        return;
    }
    switch (e.kind) {
        case thz::Kind::Select:
        case thz::Kind::Text: o["value"] = s.s; break;
        case thz::Kind::Switch:
        case thz::Kind::Bit: o["value"] = s.f > 0.5f; break;
        default: o["value"] = serialized(String(st.format(i).c_str()));
    }
    o["age_s"] = (millis() - s.ts) / 1000;
}

static void putEntity(JsonObject o, size_t i) {
    const auto& e = Store::get().def(i);
    o["id"] = e.id;
    o["kind"] = kindName(e.kind);
    o["node"] = thz::nodeName(e.node);
    o["prop"] = hexId(e.prop, 4);
    if (e.unit[0]) o["unit"] = e.unit;
    putValue(o, i);
    if (e.writable) {
        o["writable"] = true;
        if (e.kind == thz::Kind::Number) {
            o["min"] = e.min;
            o["max"] = e.max;
            o["step"] = e.step;
        }
        if (e.options) {
            JsonArray opts = o["options"].to<JsonArray>();
            String all(e.options);
            int from = 0;
            while (from <= int(all.length())) {
                int bar = all.indexOf('|', from);
                if (bar < 0) bar = all.length();
                opts.add(all.substring(from, bar));
                from = bar + 1;
            }
        }
    }
}

void bus(JsonObject o) {
    const auto s = canbus::stats();
    o["state"] = s.state;
    o["mode"] = s.listen_only ? "listen-only" : "normal";
    o["polling"] = poller::active();
    o["poll_items"] = poller::pollItems();
    o["writes"] = poller::writesAllowed() ? "unlocked" : "locked";
    o["bitrate"] = 20000;
    o["client_can_id"] = hexId(poller::clientCanId(), 3);
    o["client_conflict"] = poller::clientConflict();
    o["rx"] = s.rx;
    o["tx"] = s.tx;
    o["tx_failed"] = s.tx_failed;
    o["rx_lost"] = s.rx_missed + s.rx_overrun;
    o["bus_errors"] = s.bus_errors;
    o["arbitration_lost"] = s.arb_lost;
    o["tec"] = s.tec;
    o["rec"] = s.rec;
    const auto& st = Store::get();
    o["frames"] = st.frames;
    o["invalid_frames"] = st.invalid;
    o["unknown_property_frames"] = st.unknownProps;
    o["properties_seen"] = st.rawSeen().size();
    JsonObject nodes = o["by_sender"].to<JsonObject>();
    for (int n = 0; n <= static_cast<int>(thz::Node::Count); n++) {
        const auto* c = st.counts[n];
        if (!c[0] && !c[1] && !c[2]) continue;
        JsonObject x = nodes[n < static_cast<int>(thz::Node::Count) ? thz::nodeName(static_cast<thz::Node>(n)) : "other"]
                           .to<JsonObject>();
        x["response"] = c[2];
        x["write"] = c[0];
        x["read"] = c[1];
    }
    o["poll_queue"] = poller::pendingReads();
    o["write_queue"] = poller::pendingWrites();
    o["requests_sent"] = poller::sentReads();
    o["writes_sent"] = poller::sentWrites();
    o["requests_skipped_fresh"] = poller::skippedReads();
    o["requests_retried"] = poller::retriedReads();
    o["writes_failed"] = poller::failedWrites();
}

void logStatus(JsonObject o) {
    o["sd"] = sdlog::mounted();
    if (sdlog::mounted()) {
        o["sd_total_mb"] = uint32_t(sdlog::totalBytes() >> 20);
        o["sd_used_mb"] = uint32_t(sdlog::usedBytes() >> 20);
    }
    o["mode"] = sdlog::modeName(sdlog::mode());
    if (sdlog::active()) {
        o["session"] = sdlog::currentName();
        o["bytes"] = sdlog::bytesWritten();
        o["lines"] = sdlog::linesWritten();
        o["dropped"] = sdlog::dropped();
        const auto& f = sdlog::filter();
        if (f.node >= 0) o["filter_node"] = thz::nodeName(static_cast<thz::Node>(f.node));
        if (f.prop) o["filter_prop"] = hexId(f.prop, 4);
        o["changes_only"] = f.changesOnly;
    }
}

void overview(JsonObject o) {
    const auto& st = Store::get();
    o["device"] = "RemoteTHZ";
    o["firmware"] = core::kVersion;
    o["model"] = st.model() ? st.model()->label : "?";
    o["model_key"] = st.model() ? st.model()->key : "";
    o["uptime_s"] = millis() / 1000;
    o["heap_free"] = ESP.getFreeHeap();
    o["heap_largest"] = ESP.getMaxAllocHeap();
    o["heap_min"] = ESP.getMinFreeHeap();
    o["reset_reason"] = int(esp_reset_reason());
    time_t now = time(nullptr);
    if (now > 1700000000) {
        char b[32];
        strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%S%z", localtime(&now));
        o["time"] = b;
    }
    o["ip"] = WiFi.getMode() == WIFI_AP ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
    if (WiFi.getMode() != WIFI_AP) o["rssi"] = WiFi.RSSI();
    JsonObject bat = o["battery"].to<JsonObject>();
    if (battery::percent() >= 0) {
        bat["percent"] = battery::percent();
        bat["mv"] = battery::millivolts();
        bat["charging"] = battery::charging();
    }
    bus(o["bus"].to<JsonObject>());
    logStatus(o["log"].to<JsonObject>());

    // Key values for a quick diagnosis
    static const char* keys[] = {"AUSSENTEMP",         "VORLAUFISTTEMP", "VORLAUFSOLLTEMP",  "RUECKLAUFISTTEMP",
                                 "SPEICHERISTTEMP",    "SPEICHERSOLLTEMP", "RAUMISTTEMP",    "VERDICHTERDREHZAHL",
                                 "HEIZ_KUEHL_LEISTUNG", "DRUCK_HEIZKREIS", "PROGRAMMSCHALTER", "FEHLERMELDUNG"};
    JsonObject kv = o["key_values"].to<JsonObject>();
    for (const char* k : keys) {
        const int i = st.findEntity(k);
        if (i < 0) continue;
        JsonObject x = kv[k].to<JsonObject>();
        putValue(x, i);
        if (st.def(i).unit[0]) x["unit"] = st.def(i).unit;
    }
    JsonObject fo = o["fault"].to<JsonObject>();
    fo["label"] = faults::shortLabel();
    fo["active"] = faults::active();
    JsonObject status = o["status"].to<JsonObject>();
    for (size_t i = 0; i < st.entityCount(); i++)
        if (st.def(i).kind == thz::Kind::Bit && st.state(i).has) status[st.def(i).id] = st.state(i).f > 0.5f;
    JsonObject der = o["derived"].to<JsonObject>();
    for (const auto& d : st.derived()) der[d.id] = serialized(String(d.v, int(d.decimals)));
    size_t have = 0;
    for (size_t i = 0; i < st.entityCount(); i++) have += st.state(i).has;
    o["entities_total"] = st.entityCount();
    o["entities_with_value"] = have;
}

void entities(JsonArray a, const String& query, bool writableOnly) {
    const auto& st = Store::get();
    String q = query;
    q.toUpperCase();
    for (size_t i = 0; i < st.entityCount(); i++) {
        if (writableOnly && !st.def(i).writable) continue;
        if (q.length() && String(st.def(i).id).indexOf(q) < 0) continue;
        putEntity(a.add<JsonObject>(), i);
    }
    if (!writableOnly && (!q.length() || String("DERIVED").indexOf(q) >= 0 || q == "COP")) {
        for (const auto& d : st.derived()) {
            JsonObject o = a.add<JsonObject>();
            o["id"] = d.id;
            o["kind"] = "derived";
            o["value"] = serialized(String(d.v, int(d.decimals)));
            if (d.unit[0]) o["unit"] = d.unit;
        }
    }
}

void entities(Print& out, const String& query, bool writableOnly) {
    const auto& st = Store::get();
    String q = query;
    q.toUpperCase();
    out.print("{\"entities\":[");
    bool first = true;
    auto emit = [&](JsonDocument& d) {
        if (!first) out.print(',');
        first = false;
        serializeJson(d, out);
    };
    for (size_t i = 0; i < st.entityCount(); i++) {
        if (writableOnly && !st.def(i).writable) continue;
        if (q.length() && String(st.def(i).id).indexOf(q) < 0) continue;
        JsonDocument d;  // one small document per entity, never the whole list
        putEntity(d.to<JsonObject>(), i);
        emit(d);
    }
    if (!writableOnly && (!q.length() || String("DERIVED").indexOf(q) >= 0 || q == "COP")) {
        for (const auto& dv : st.derived()) {
            JsonDocument d;
            d["id"] = dv.id;
            d["kind"] = "derived";
            d["value"] = serialized(String(dv.v, int(dv.decimals)));
            if (dv.unit[0]) d["unit"] = dv.unit;
            emit(d);
        }
    }
    out.print("]}");
}

bool entity(JsonObject o, const String& id, String& err) {
    const auto& st = Store::get();
    const int i = st.findEntity(id.c_str());
    if (i < 0) {
        err = "unknown entity " + id;
        return false;
    }
    putEntity(o, i);
    return true;
}

bool setEntity(const String& id, const String& value, String& err) {
    if (!poller::writesAllowed()) {
        err = kLocked;
        return false;
    }
    const auto& st = Store::get();
    const int i = st.findEntity(id.c_str());
    if (i < 0) {
        err = "unknown entity " + id;
        return false;
    }
    uint16_t raw;
    std::string e;
    if (!st.encode(i, value.c_str(), raw, e)) {
        err = e.c_str();
        return false;
    }
    if (!poller::queueWrite(st.def(i).node, st.def(i).prop, raw)) {
        err = kLocked;
        return false;
    }
    char b[24];
    snprintf(b, sizeof(b), " raw=0x%04X", raw);
    sdlog::event("write", id + "=" + value + " was=" + st.format(i).c_str() + b);
    return true;
}

bool readProperty(const String& node, const String& prop, uint32_t timeoutMs, JsonObject out, String& err) {
    timeoutMs = std::min<uint32_t>(std::max<uint32_t>(timeoutMs, 100), 5000);  // the web server waits meanwhile
    const int n = parseNode(node.length() ? node : String("Kessel"));
    const int p = parseProp(prop);
    if (n < 0 || p < 0) {
        err = n < 0 ? "unknown node" : "unknown property";
        return false;
    }
    if (!poller::active()) {
        err = kNeedPolling;
        return false;
    }
    const uint32_t since = millis();
    if (!poller::requestNow(static_cast<thz::Node>(n), p)) {
        err = "transmit failed";
        return false;
    }
    out["node"] = thz::nodeName(static_cast<thz::Node>(n));
    out["prop"] = hexId(p, 4);
    const auto* pd = Store::get().prop(p);
    out["name"] = pd ? pd->name : "UNKNOWN";
    if (!core::waitForValue(static_cast<thz::Node>(n), p, since, timeoutMs)) {
        out["answered"] = false;
        return true;
    }
    thz::RawSeen seen;
    Store::get().lastRaw(thz::nodeCanId(static_cast<thz::Node>(n)), p, seen);
    out["answered"] = true;
    out["raw"] = seen.raw;
    out["raw_hex"] = hexId(seen.raw, 4);
    out["value"] = Store::get().valueText(p, seen.raw);
    return true;
}

void frames(JsonArray a, int n, const String& node, const String& prop) {
    std::vector<thz::Event> ev;
    Store::get().recent(ev, 200);
    const int fn = node.length() ? parseNode(node) : -1;
    const int fp = prop.length() ? parseProp(prop) : -1;
    const uint16_t fid = fn >= 0 ? thz::nodeCanId(static_cast<thz::Node>(fn)) : 0;
    const int64_t now = esp_timer_get_time();
    std::vector<const thz::Event*> sel;
    for (const auto& e : ev) {
        if (fn >= 0 && e.sender != fid && e.target != fid) continue;
        if (fp >= 0 && e.prop != fp) continue;
        sel.push_back(&e);
    }
    const size_t start = sel.size() > size_t(n) ? sel.size() - n : 0;
    for (size_t k = start; k < sel.size(); k++) {
        const auto& e = *sel[k];
        JsonObject o = a.add<JsonObject>();
        o["t_ms"] = -int32_t((now - e.t_us) / 1000);
        o["dir"] = e.tx ? "TX" : "RX";
        o["can_id"] = hexId(e.sender, 3);
        char hex[25] = {0};
        for (int b = 0; b < e.len; b++) snprintf(hex + 3 * b, 4, "%02X ", e.data[b]);
        o["data"] = String(hex).substring(0, e.len * 3 - 1);
        if (!e.valid) continue;
        const int sn = thz::nodeFromCanId(e.sender), tn = thz::nodeFromCanId(e.target);
        if (sn >= 0) o["sender"] = thz::nodeName(static_cast<thz::Node>(sn));
        o["target"] = tn >= 0 ? String(thz::nodeName(static_cast<thz::Node>(tn))) : hexId(e.target, 3);
        o["type"] = thz::msgTypeName(static_cast<thz::MsgType>(e.type));
        const auto* p = Store::get().prop(e.prop);
        o["prop"] = hexId(e.prop, 4);
        o["name"] = p ? p->name : "UNKNOWN";
        if (static_cast<thz::MsgType>(e.type) != thz::MsgType::Read) {
            o["raw"] = e.raw;
            o["value"] = Store::get().valueText(e.prop, e.raw);
        }
    }
}

void properties(JsonArray a, bool seenOnly, const String& query) {
    const auto& st = Store::get();
    if (!st.model()) return;
    String q = query;
    q.toUpperCase();
    const uint32_t now = millis();
    if (seenOnly) {
        // Everything seen on the bus, including properties the model does not know.
        for (const auto& kv : st.rawSeen()) {
            const uint16_t sender = kv.first >> 16, prop = kv.first & 0xffff;
            const auto* p = st.prop(prop);
            if (q.length() && (!p || String(p->name).indexOf(q) < 0)) continue;
            JsonObject o = a.add<JsonObject>();
            const int sn = thz::nodeFromCanId(sender);
            o["sender"] = sn >= 0 ? String(thz::nodeName(static_cast<thz::Node>(sn))) : hexId(sender, 3);
            o["prop"] = hexId(prop, 4);
            o["name"] = p ? p->name : "UNKNOWN";
            o["raw"] = kv.second.raw;
            o["value"] = st.valueText(prop, kv.second.raw);
            o["count"] = kv.second.count;
            o["age_s"] = (now - kv.second.ts) / 1000;
        }
        return;
    }
    for (size_t i = 0; i < st.model()->prop_count; i++) {
        const auto& p = st.model()->props[i];
        if (q.length() && String(p.name).indexOf(q) < 0) continue;
        JsonObject o = a.add<JsonObject>();
        o["prop"] = hexId(p.id, 4);
        o["name"] = p.name;
        o["type"] = int(p.type);
    }
}

bool logStart(const String& mode, const String& node, const String& prop, bool changesOnly, String& err) {
    sdlog::Filter f;
    f.changesOnly = changesOnly;
    if (node.length()) {
        f.node = parseNode(node);
        if (f.node < 0) {
            err = "unknown node";
            return false;
        }
    }
    if (prop.length()) {
        const int p = parseProp(prop);
        if (p < 0) {
            err = "unknown property";
            return false;
        }
        f.prop = p;
    }
    const auto m = sdlog::modeFromName(mode.c_str());
    if (m == sdlog::Mode::Off) {
        err = "mode must be raw, decoded or both";
        return false;
    }
    if (!sdlog::start(m, f, core::header())) {
        err = "SD card not available";
        return false;
    }
    return true;
}

void logStop() { sdlog::stop(); }

// Called without the shared lock (streamed to the socket while it is listed):
// only the active name and the mount are read under it. FatFs locks the card.
void files(Print& out) {
    String cur;
    bool ok;
    {
        core::Lock lock;
        cur = sdlog::active() ? sdlog::currentName() : String();
        ok = sdlog::mount();
    }
    out.print("{\"files\":[");
    bool first = true;
    if (ok) sdlog::forEachFile([&](const char* name, uint32_t size) {
        out.printf("%s{\"name\":\"%s\",\"size\":%u,\"active\":%s}", first ? "" : ",", name, unsigned(size),
                   cur.length() && strncmp(name, cur.c_str(), cur.length()) == 0 ? "true" : "false");
        first = false;
    });
    out.print("]}");
}

bool readFile(const String& name, uint32_t offset, uint32_t length, JsonObject out, String& err) {
    const String p = sdlog::path(name);
    if (p.isEmpty() || !sdlog::mounted()) {
        err = "invalid file";
        return false;
    }
    File f = SD.open(p, FILE_READ);
    if (!f) {
        err = "not found";
        return false;
    }
    const uint32_t size = f.size();
    length = std::min<uint32_t>(length ? length : 4096, 16384);
    if (offset > size) offset = size;
    f.seek(offset);
    String text;
    text.reserve(length);
    while (text.length() < length && f.available()) text += char(f.read());
    f.close();
    out["name"] = name;
    out["size"] = size;
    out["offset"] = offset;
    out["length"] = text.length();
    out["eof"] = offset + text.length() >= size;
    out["text"] = text;
    return true;
}

int deleteAllLogs(uint64_t& bytes) {
    const int n = sdlog::removeAll(&bytes);
    sdlog::event("logs_deleted", String(n) + " files, " + String(uint32_t(bytes >> 10)) + " kB");
    return n;
}

bool deleteFile(const String& name, String& err) {
    if (!sdlog::remove(name)) {
        err = "cannot delete (missing or in use)";
        return false;
    }
    return true;
}

bool sendRaw(const String& hex, String& err) {
    // A raw frame can be anything, including a write: locked like writes.
    if (!poller::active() || !poller::writesAllowed()) {
        err = kLocked;
        return false;
    }
    uint8_t d[8];
    int n = 0;
    String h = hex;
    h.replace(" ", "");
    h.replace(",", "");
    h.replace("0x", "");
    if (h.length() != 14) {
        err = "expected 7 bytes of hex";
        return false;
    }
    for (size_t i = 0; i < h.length(); i++)
        if (!isxdigit(static_cast<unsigned char>(h[i]))) {
            err = "not a hex digit: " + String(h[i]);
            return false;
        }
    for (; n < 7; n++) d[n] = strtol(h.substring(2 * n, 2 * n + 2).c_str(), nullptr, 16);
    if (!poller::sendRaw(d)) {
        err = poller::clientConflict() ? "another device sends with the probe's CAN id; the probe stays silent"
                                       : "transmit failed";
        return false;
    }
    sdlog::event("raw_frame", h);
    return true;
}

void models(JsonArray a) {
    for (const auto& m : thz::gen::kModels) {
        JsonObject o = a.add<JsonObject>();
        o["key"] = m.key;
        o["label"] = m.label;
        o["entities"] = m.entity_count;
        o["properties"] = m.prop_count;
        o["selected"] = Store::get().model() == &m;
    }
}

bool setModel(const String& key, String& err) {
    if (!core::modelByKey(key)) {
        err = "unknown model";
        return false;
    }
    // Queued writes were encoded for the current model and a capture reads its
    // entities: switching now would drop or mix them. Refuse instead.
    if (poller::pendingWrites()) {
        err = String(poller::pendingWrites()) + " write(s) still being sent; try again in a few seconds";
        return false;
    }
    if (presets::capturing()) {
        err = "a preset capture is running; wait until it has finished";
        return false;
    }
    core::settings().model = key;
    core::saveSettings();
    core::applyModel();
    if (poller::active()) poller::start();
    sdlog::event("model", key);
    // values.csv has one column per entity of the model: start a new session.
    if (sdlog::active()) sdlog::start(sdlog::mode(), sdlog::filter(), core::header() + " mode=interface polling");
    return true;
}

bool refreshAll(String& err) {
    if (!poller::active()) {
        err = kNeedPolling;
        return false;
    }
    poller::refreshAll();
    return true;
}

bool writesUnlocked() { return poller::writesAllowed(); }

bool setWritesUnlocked(bool unlocked, String& err) {
    if (unlocked && !poller::active()) {
        err = kNeedPolling;
        return false;
    }
    if (unlocked == poller::writesAllowed()) return true;
    // Locking always succeeds; writes not sent yet are dropped (poller::allowWrites).
    poller::allowWrites(unlocked);
    sdlog::event("writes", unlocked ? "unlocked" : "locked");
    return true;
}

}  // namespace api
