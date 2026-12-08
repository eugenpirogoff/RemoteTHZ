#include "presets.h"

#include <SD.h>
#include <sys/time.h>

#include <algorithm>
#include <cmath>
#include <iterator>

#include "../hw/sdlog.h"
#include "../thz/poller.h"
#include "../thz/presets_builtin.h"
#include "../thz/protocol.h"
#include "../thz/store.h"
#include "core.h"

namespace presets {

static constexpr const char* kDir = "/presets";

bool validName(const String& n) {
    if (n.isEmpty() || n.length() > 40 || n[0] == '.') return false;
    for (size_t i = 0; i < n.length(); i++) {
        const char c = n[i];
        if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-' && c != '.') return false;
    }
    return true;
}

static String filePath(const String& name) { return String(kDir) + "/" + name + ".json"; }

static const thz::gen::BuiltinPreset* builtin(const String& name) {
    for (const auto& b : thz::gen::kBuiltinPresets)
        if (b.name && name == b.name) return &b;
    return nullptr;
}

static bool sdReady() {
    if (!sdlog::mount()) return false;
    if (!SD.exists(kDir)) SD.mkdir(kDir);
    return true;
}

static void meta(JsonObject o, JsonDocument& d, bool isBuiltin) {
    o["name"] = d["name"];
    o["builtin"] = isBuiltin;
    o["model"] = d["model"];
    o["created"] = d["created"];
    o["source"] = d["source"];
    o["note"] = d["note"];
    o["settings"] = d["settings"].size();
    o["values"] = d["values"].size();
}

// Metadata of all presets, built once: parsing every preset file on each
// poll took ~1.7 s under the shared lock. Cleared on save and delete.
static JsonDocument s_listCache;
static bool s_listValid = false;

static void scan(JsonArray out);

void list(JsonArray out) {
    if (!s_listValid) {
        s_listCache.clear();
        scan(s_listCache.to<JsonArray>());
        s_listValid = sdReady();  // without a card: ask again next time
    }
    for (JsonVariantConst v : s_listCache.as<JsonArrayConst>()) out.add(v);
}

static void scan(JsonArray out) {
    for (const auto& b : thz::gen::kBuiltinPresets) {
        if (!b.name) continue;
        JsonDocument d;
        if (deserializeJson(d, b.json)) continue;
        meta(out.add<JsonObject>(), d, true);
    }
    if (!sdReady()) return;
    File dir = SD.open(kDir);
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        String n = f.name();
        if (f.isDirectory() || !n.endsWith(".json")) continue;
        n.remove(n.length() - 5);
        if (builtin(n)) continue;
        JsonDocument d;
        if (deserializeJson(d, f)) continue;
        d["name"] = n;  // the file name is authoritative
        meta(out.add<JsonObject>(), d, false);
    }
}

bool get(const String& name, JsonDocument& doc, String& err) {
    if (const auto* b = builtin(name)) {
        if (deserializeJson(doc, b->json)) {
            err = "built-in preset is corrupt";
            return false;
        }
        return true;
    }
    if (!validName(name)) {
        err = "invalid preset name";
        return false;
    }
    if (!sdReady()) {
        err = "no SD card";
        return false;
    }
    File f = SD.open(filePath(name), FILE_READ);
    if (!f) {
        err = "preset not found";
        return false;
    }
    const DeserializationError e = deserializeJson(doc, f);
    f.close();
    if (e) {
        err = String("preset file: ") + e.c_str();
        return false;
    }
    doc["name"] = name;
    return true;
}

static bool save(const String& name, JsonDocument& doc, String& err) {
    s_listValid = false;
    if (!sdReady()) {
        err = "no SD card";
        return false;
    }
    SD.remove(filePath(name));
    File f = SD.open(filePath(name), FILE_WRITE);
    if (!f) {
        err = "cannot write preset file";
        return false;
    }
    serializeJsonPretty(doc, f);
    f.close();
    return true;
}

bool remove(const String& name, String& err) {
    if (builtin(name)) {
        err = "built-in presets cannot be deleted";
        return false;
    }
    if (!validName(name) || !sdReady() || !SD.remove(filePath(name))) {
        err = "preset not found";
        return false;
    }
    s_listValid = false;
    return true;
}

// Raw value of an entity as last seen on the bus.
static bool currentRaw(size_t i, uint16_t& raw) {
    const auto& st = thz::Store::get();
    const auto& e = st.def(i);
    thz::RawSeen s;
    if (!st.lastRaw(thz::nodeCanId(e.node), e.prop, s)) return false;
    raw = s.raw;
    return true;
}

// Raw value to write for one setting. Normally the text is encoded (with range
// and step checks). A captured preset also stores the exact raw bus value: if
// the pump held a number off the step (e.g. 44.3 where the panel uses 0.5
// steps), that raw value is restored as long as it decodes to the stored text
// and lies inside the entity's range.
static bool resolve(JsonDocument& p, const char* id, const String& val, int i, uint16_t& want, std::string& e,
                    bool& exact) {
    const auto& st = thz::Store::get();
    exact = false;
    if (i < 0) {
        e = "not an entity of this model";
        return false;
    }
    if (st.encode(i, val.c_str(), want, e)) return true;
    if (e.empty()) e = "cannot be encoded";
    JsonVariantConst rawv = p["raw"][id];
    const auto& d = st.def(i);
    float x = NAN, back = NAN;
    if (!rawv.is<unsigned>() || d.kind != thz::Kind::Number) return false;
    const uint16_t raw = rawv.as<unsigned>();
    char* end = nullptr;
    x = strtof(val.c_str(), &end);
    if (end == val.c_str() || !st.decodeNumber(i, raw, back)) return false;
    if (std::fabs(back - x) > 1e-3f * std::max(1.0f, std::fabs(x))) return false;  // raw does not match the text
    if (x < d.min - 1e-4f || x > d.max + 1e-4f) return false;                     // never outside the limits
    want = raw;
    exact = true;
    e.clear();
    return true;
}

// Owner value older than this is not trusted to skip a write as "unchanged".
static constexpr uint32_t kFreshMs = 30UL * 60UL * 1000UL;

struct Check {
    int same = 0, differs = 0, unknown = 0, invalid = 0;
};

// Encodes every setting; fills rows (if given) and the counters.
static Check check(JsonDocument& p, JsonArray rows, String& firstErr) {
    Check c;
    const auto& st = thz::Store::get();
    for (JsonPairConst kv : p["settings"].as<JsonObjectConst>()) {
        const char* id = kv.key().c_str();
        const String val = kv.value().as<String>();
        JsonObject r;
        if (!rows.isNull()) {
            r = rows.add<JsonObject>();
            r["id"] = id;
            r["preset"] = val;
        }
        const int i = st.findEntity(id);
        std::string e;
        uint16_t want = 0, cur = 0;
        bool exact = false;
        if (!resolve(p, id, val, i, want, e, exact)) {
            c.invalid++;
            if (firstErr.isEmpty()) firstErr = String(id) + ": " + e.c_str();
            if (!r.isNull()) {
                r["status"] = "invalid";
                r["error"] = e.c_str();
            }
            continue;
        }
        if (!r.isNull()) {
            if (st.state(i).has) r["current"] = st.format(i);
            r["raw"] = want;
            if (exact) r["exact_raw"] = true;  // off-step value restored as captured
        }
        const char* status;
        if (!currentRaw(i, cur)) status = "unknown", c.unknown++;
        else if (cur == want) status = "same", c.same++;
        else status = "differs", c.differs++;
        if (!r.isNull()) r["status"] = status;
    }
    return c;
}

static bool modelMatches(JsonDocument& p, String& err) {
    const auto* m = thz::Store::get().model();
    const char* pm = p["model"] | "";
    if (!m || strcmp(pm, m->key) != 0) {
        err = String("preset is for model ") + pm + ", probe is set to " + (m ? m->key : "?");
        return false;
    }
    return true;
}

bool diff(const String& name, JsonObject out, String& err) {
    JsonDocument p;
    if (!get(name, p, err)) return false;
    String modelErr, firstErr;
    out["name"] = name;
    out["model"] = p["model"];
    out["model_match"] = modelMatches(p, modelErr);
    if (modelErr.length()) out["model_error"] = modelErr;
    const Check c = check(p, out["settings"].to<JsonArray>(), firstErr);
    out["same"] = c.same;
    out["differs"] = c.differs;
    out["unknown"] = c.unknown;
    out["invalid"] = c.invalid;
    // Reference values with the current reading next to them.
    JsonArray vals = out["values"].to<JsonArray>();
    const auto& st = thz::Store::get();
    for (JsonPairConst kv : p["values"].as<JsonObjectConst>()) {
        JsonObject r = vals.add<JsonObject>();
        r["id"] = kv.key().c_str();
        r["preset"] = kv.value().as<String>();
        const int i = st.findEntity(kv.key().c_str());
        if (i >= 0 && st.state(i).has) r["current"] = st.format(i);
    }
    return true;
}

// ---- apply progress ----------------------------------------------------------

struct ApplyItem {
    size_t i;
    uint16_t want;
};
static String s_applyName;
static std::vector<ApplyItem> s_applyItems;
static uint32_t s_applyStart = 0, s_sentBase = 0, s_failBase = 0;
static bool s_applyLogged = true;

struct ApplyCount {
    int total, sent, confirmed, failed;
    bool writing, timedOut;
};

static bool confirmedItem(const ApplyItem& a) {
    const auto& st = thz::Store::get();
    thz::RawSeen seen;
    return st.lastRaw(thz::nodeCanId(st.def(a.i).node), st.def(a.i).prop, seen) && seen.raw == a.want &&
           static_cast<int32_t>(seen.ts - s_applyStart) >= 0;
}

static ApplyCount applyCount() {
    ApplyCount c{};
    c.total = s_applyItems.size();
    c.sent = std::min<int>(c.total, poller::sentWrites() - s_sentBase);
    c.failed = std::min<int>(c.total, poller::failedWrites() - s_failBase);
    for (const auto& a : s_applyItems) c.confirmed += confirmedItem(a);
    c.writing = c.sent + c.failed < c.total;
    // Writes go out every 50 ms (2 s retry on errors) and are read back 10 s later.
    c.timedOut = millis() - s_applyStart > uint32_t(c.total) * 200 + 60000;
    return c;
}

void applyStatus(JsonObject o) {
    if (s_applyName.isEmpty()) {
        o["state"] = "idle";
        return;
    }
    const ApplyCount c = applyCount();
    const bool finished = c.confirmed + c.failed >= c.total;
    o["state"] = finished ? "done" : c.timedOut ? "timeout" : c.writing ? "writing" : "confirming";
    o["name"] = s_applyName;
    o["total"] = c.total;
    o["sent"] = c.sent;
    o["confirmed"] = c.confirmed;
    o["failed"] = c.failed;
    o["percent"] = c.total ? (c.sent + c.confirmed) * 50 / c.total : 100;
    o["elapsed_s"] = (millis() - s_applyStart) / 1000;
    JsonArray open = o["unconfirmed"].to<JsonArray>();
    const auto& st = thz::Store::get();
    for (const auto& a : s_applyItems)
        if (!confirmedItem(a)) open.add(st.def(a.i).id);
}

static void applyTick() {
    if (s_applyLogged || s_applyName.isEmpty()) return;
    const ApplyCount c = applyCount();
    if (c.confirmed + c.failed < c.total && !c.timedOut) return;
    s_applyLogged = true;
    sdlog::event("preset_apply_done", s_applyName + " confirmed=" + c.confirmed + "/" + c.total +
                                          " failed=" + c.failed + (c.timedOut ? " timeout" : ""));
}


bool apply(const String& name, bool onlyChanged, JsonObject out, String& err) {
    if (!poller::writesAllowed()) {
        err = "writes are locked: unlock them first (READ ONLY pill in the web header, or key w on the Cardputer)";
        return false;
    }
    JsonDocument p;
    if (!get(name, p, err) || !modelMatches(p, err)) return false;
    String firstErr;
    const Check c = check(p, JsonArray(), firstErr);
    if (c.invalid) {
        err = String(c.invalid) + " invalid setting(s), nothing written. First: " + firstErr;
        return false;
    }
    auto& st = thz::Store::get();
    JsonArray written = out["written"].to<JsonArray>();
    int skipped = 0;
    std::vector<ApplyItem> items;
    const uint32_t sentBase = poller::sentWrites() + poller::pendingWrites(), failBase = poller::failedWrites();
    for (JsonPairConst kv : p["settings"].as<JsonObjectConst>()) {
        const int i = st.findEntity(kv.key().c_str());
        uint16_t want = 0, cur = 0;
        std::string e;
        bool exact = false;
        resolve(p, kv.key().c_str(), kv.value().as<String>(), i, want, e, exact);  // checked above
        // Skip only values confirmed recently: panel and other clients' writes are
        // tracked, but a reading from hours ago is not proof enough.
        thz::RawSeen seen;
        if (onlyChanged && currentRaw(i, cur) && cur == want &&
            st.lastRaw(thz::nodeCanId(st.def(i).node), st.def(i).prop, seen) && millis() - seen.ts < kFreshMs) {
            skipped++;
            continue;
        }
        JsonObject w = written.add<JsonObject>();
        w["id"] = kv.key().c_str();
        w["from"] = st.state(i).has ? st.format(i) : std::string("?");
        w["to"] = kv.value().as<String>();
        if (!poller::queueWrite(st.def(i).node, st.def(i).prop, want)) {
            err = "writes were locked while applying";
            return false;
        }
        items.push_back({size_t(i), want});
        sdlog::event("preset_write", String(kv.key().c_str()) + "=" + kv.value().as<String>() + " was=" +
                                         (st.state(i).has ? st.format(i).c_str() : "?"));
    }
    out["name"] = name;
    out["queued"] = written.size();
    out["unchanged"] = skipped;
    out["note"] = "writes go out every 50 ms; each value is read back 10 s later (progress: list_presets / Presets tab)";
    // Track progress: sent counts from the writes queued before this apply on.
    s_applyName = name;
    s_applyItems = std::move(items);
    s_applyStart = millis();
    s_sentBase = sentBase;
    s_failBase = failBase;
    s_applyLogged = false;
    sdlog::event("preset_apply", name + " queued=" + written.size() + " unchanged=" + skipped);
    return true;
}

bool importJson(const String& json, String& err) {
    JsonDocument p;
    const DeserializationError e = deserializeJson(p, json);
    if (e) {
        err = String("invalid JSON: ") + e.c_str();
        return false;
    }
    const String name = p["name"] | "";
    if (!validName(name)) {
        err = "\"name\" missing or invalid (letters, digits, . _ -, max 40)";
        return false;
    }
    if (builtin(name)) {
        err = "a built-in preset has this name";
        return false;
    }
    if (!p["settings"].is<JsonObject>()) {
        err = "\"settings\" object missing";
        return false;
    }
    // Same checks as apply, so a stored preset is always applicable.
    if (!modelMatches(p, err)) return false;
    String firstErr;
    const Check c = check(p, JsonArray(), firstErr);
    if (c.invalid) {
        err = "invalid setting: " + firstErr;
        return false;
    }
    return save(name, p, err);
}

// ---- capture ---------------------------------------------------------------

enum class Phase { Idle, Reading, Done, Failed };
static Phase s_phase = Phase::Idle;
static String s_name, s_note, s_msg;
static uint32_t s_start = 0, s_quietSince = 0;
static int s_round = 0;
static constexpr uint32_t kSettleMs = 4000, kTimeoutMs = 300000;
static constexpr int kRounds = 3;  // initial sweep + 2 re-requests of missing entities

// Only values read since the capture started count: older readings (from
// before, or from a bus that went away) would make a stale preset look complete.
static bool fresh(size_t i) {
    const auto& v = thz::Store::get().state(i);
    return v.has && static_cast<int32_t>(v.ts - s_start) >= 0;
}

static int missingCount() {
    const auto& st = thz::Store::get();
    int n = 0;
    for (size_t i = 0; i < st.entityCount(); i++)
        if (!fresh(i)) n++;
    return n;
}

static String isoNow() {
    const time_t t = time(nullptr);
    if (t < 1700000000) return String("uptime ") + (millis() / 1000) + " s";
    char b[32];
    strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%S%z", localtime(&t));
    return b;
}

// Full-precision text for a numeric entity (the display format rounds to the
// entity's decimals, e.g. STEIGUNG 0.27 -> "0.3").
static String exactText(size_t i) {
    const auto& st = thz::Store::get();
    const auto& e = st.def(i);
    if (e.kind == thz::Kind::Number || e.kind == thz::Kind::Sensor || e.kind == thz::Kind::Combined) {
        char b[24];
        snprintf(b, sizeof(b), "%.6g", st.state(i).f);
        return b;
    }
    return st.format(i).c_str();
}

static void finishCapture() {
    const auto& st = thz::Store::get();
    JsonDocument d;
    d["name"] = s_name;
    d["model"] = st.model() ? st.model()->key : "?";
    d["created"] = isoNow();
    d["source"] = String("captured by RemoteTHZ ") + core::kVersion + " from the heat pump";
    if (s_note.length()) d["note"] = s_note;
    JsonObject settings = d["settings"].to<JsonObject>();
    JsonObject values = d["values"].to<JsonObject>();
    JsonObject raw = d["raw"].to<JsonObject>();
    JsonArray missing = d["missing"].to<JsonArray>();
    JsonArray notRestorable = d["not_restorable"].to<JsonArray>();  // writable, but kept as reference
    for (size_t i = 0; i < st.entityCount(); i++) {
        const auto& e = st.def(i);
        if (!fresh(i)) {
            missing.add(e.id);
            continue;
        }
        const String text = exactText(i);
        uint16_t r = 0;
        const bool haveRaw = currentRaw(i, r);
        if (!e.writable) {
            values[e.id] = text;
            continue;
        }
        if (haveRaw) raw[e.id] = r;
        // Keep as a setting only what apply can write back: encodable text, or
        // an off-step number restored from its exact raw value. The rest (e.g. a
        // mode that decodes as "Unknown") is kept for reference only.
        uint16_t want;
        std::string err;
        bool exact;
        settings[e.id] = text;
        if (!resolve(d, e.id, text, i, want, err, exact)) {
            settings.remove(e.id);
            raw.remove(e.id);
            values[e.id] = text;
            notRestorable.add(e.id);
        }
    }
    String err;
    if (save(s_name, d, err)) {
        s_phase = Phase::Done;
        s_msg = String(settings.size()) + " settings, " + values.size() + " values saved" +
                (missing.size() ? String(", ") + missing.size() + " without answer" : String()) +
                (notRestorable.size() ? String(", ") + notRestorable.size() + " kept as reference only" : String());
        sdlog::event("preset_capture", s_name + " " + s_msg);
    } else {
        s_phase = Phase::Failed;
        s_msg = err;
    }
}

bool startCapture(const String& name, const String& note, String& err) {
    if (!poller::active()) {
        err = "capturing needs WiFi (Interface) mode: Logging mode is listen-only";
        return false;
    }
    if (s_phase == Phase::Reading) {
        err = "a capture is already running";
        return false;
    }
    if (!validName(name) || builtin(name)) {
        err = "invalid name (letters, digits, . _ -, max 40, not a built-in name)";
        return false;
    }
    if (!sdReady()) {
        err = "no SD card";
        return false;
    }
    s_name = name;
    s_note = note;
    s_phase = Phase::Reading;
    s_round = 1;
    s_start = millis();
    s_quietSince = 0;
    s_msg = "reading all entities";
    poller::refreshAll();
    return true;
}

bool capturing() { return s_phase == Phase::Reading; }

void tick() {
    applyTick();
    if (s_phase != Phase::Reading) return;
    const uint32_t now = millis();
    if (now - s_start > kTimeoutMs) {
        finishCapture();  // save what we have; missing entities are listed
        return;
    }
    if (poller::pendingReads() > 0) {
        s_quietSince = 0;
        return;
    }
    if (!s_quietSince) s_quietSince = now;
    if (now - s_quietSince < kSettleMs) return;  // let the last answers arrive

    if (missingCount() == 0 || s_round >= kRounds) {
        finishCapture();
        return;
    }
    // Ask again for entities that did not answer.
    s_round++;
    s_quietSince = 0;
    const auto& st = thz::Store::get();
    for (size_t i = 0; i < st.entityCount(); i++) {
        if (fresh(i)) continue;
        poller::queueRead(st.def(i).node, st.def(i).prop);
        if (st.def(i).prop2) poller::queueRead(st.def(i).node, st.def(i).prop2);
    }
}

void captureStatus(JsonObject o) {
    static const char* kNames[] = {"idle", "reading", "done", "failed"};
    o["state"] = kNames[static_cast<int>(s_phase)];
    if (s_phase == Phase::Idle) return;
    o["name"] = s_name;
    o["message"] = s_msg;
    o["round"] = s_round;
    o["elapsed_s"] = (millis() - s_start) / 1000;
    if (s_phase == Phase::Reading) {
        const auto& st = thz::Store::get();
        o["pending_reads"] = poller::pendingReads();
        o["with_value"] = int(st.entityCount()) - missingCount();
        o["total"] = st.entityCount();
        o["percent"] = st.entityCount() ? (int(st.entityCount()) - missingCount()) * 100 / int(st.entityCount()) : 0;
    }
}

String progressLine() {
    if (s_phase == Phase::Reading) {
        const auto& st = thz::Store::get();
        const int total = st.entityCount(), have = total - missingCount();
        return "Capture " + String(have) + "/" + total + " " + String(total ? have * 100 / total : 0) + "%";
    }
    if (!s_applyName.isEmpty() && !s_applyLogged) {
        const ApplyCount c = applyCount();
        return "Apply " + String(c.confirmed) + "/" + c.total + " " +
               String(c.total ? (c.sent + c.confirmed) * 50 / c.total : 100) + "%";
    }
    return String();
}

}  // namespace presets
