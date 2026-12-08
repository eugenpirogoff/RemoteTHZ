#include "views.h"

#include <ArduinoJson.h>
#include <time.h>

#include "../thz/faults.h"
#include "../thz/poller.h"

#include <algorithm>
#include <vector>
#include <vector>

#include "../hw/can_bus.h"
#include "../thz/protocol.h"
#include "../thz/store.h"
#include "ui.h"

namespace views {

using thz::Store;

static float s_rate = 0;
static uint32_t s_lastFrames = 0, s_lastT = 0, s_lastFrameMs = 0, s_answers = 0, s_lastAnswerMs = 0;

void tickRate() {
    const uint32_t now = millis();
    const uint32_t frames = canbus::stats().rx;  // received only: our own requests do not prove a bus
    if (frames != s_lastFrames) s_lastFrameMs = now;
    // Answers from the heat pump's nodes (not from unknown senders, not our own requests)
    uint32_t answers = 0;
    for (int n = 0; n < static_cast<int>(thz::Node::Count); n++)
        answers += Store::get().counts[n][static_cast<int>(thz::MsgType::Response)];
    if (answers != s_answers) s_answers = answers, s_lastAnswerMs = now;
    if (now - s_lastT >= 2000) {
        s_rate = (frames - s_lastFrames) * 1000.0f / (now - s_lastT);
        s_lastFrames = frames;
        s_lastT = now;
    }
}

float frameRate() { return s_rate; }

String busBadge(uint16_t& color) {
    const auto st = canbus::stats();
    const uint32_t idle = s_lastFrameMs ? (millis() - s_lastFrameMs) / 1000 : 9999;
    if (strcmp(st.state, "running") != 0) {
        color = ui::kErr;
        return st.state;
    }
    color = idle < 10 ? ui::kOk : (idle < 120 ? ui::kWarn : ui::kErr);
    if (idle >= 10) return idle >= 9999 ? String("no traffic") : String(idle) + "s idle";
    return String(s_rate, 1) + " f/s";
}

void row(const char* label, const String& value, uint16_t color, int y) {
    auto& c = ui::canvas();
    c.setTextColor(ui::kDim);
    c.drawString(label, 4, y);
    c.setTextColor(color);
    ui::drawScrolling(value, 52, y, c.width() - 52 - 3);
}

String heatPumpStatus(uint16_t& color) {
    const auto st = canbus::stats();
    const uint32_t now = millis();
    if (strcmp(st.state, "running") != 0) {
        color = ui::kErr;
        return String("CAN ") + st.state;
    }
    if (poller::clientConflict()) {
        color = ui::kWarn;
        char b[40];
        snprintf(b, sizeof(b), "0x%03X in use by other", poller::clientCanId());
        return b;
    }
    if (s_lastAnswerMs) {
        const uint32_t age = (now - s_lastAnswerMs) / 1000;
        color = age < 120 ? ui::kOk : ui::kWarn;
        return age < 10 ? String("answering") : "last answer " + String(age) + " s ago";
    }
    if (s_lastFrameMs && now - s_lastFrameMs < 10000) {
        color = ui::kWarn;
        return "traffic, no answer yet";
    }
    color = ui::kErr;
    return "no traffic, check cable";
}

static String nodeLabel(uint16_t canId) {
    const int n = thz::nodeFromCanId(canId);
    if (n >= 0) return thz::nodeName(static_cast<thz::Node>(n));
    char b[8];
    snprintf(b, sizeof(b), "%03X", canId);
    return b;
}

void summary() {
    auto& c = ui::canvas();
    const auto& st = Store::get();
    const auto bus = canbus::stats();
    c.setTextColor(ui::kDim);
    c.drawString("Node         RESP  WRITE  READ", 4, 22);
    int y = 37;
    for (int n = 0; n <= static_cast<int>(thz::Node::Count) && y < 105; n++) {
        const uint32_t resp = st.counts[n][2], wr = st.counts[n][0], rd = st.counts[n][1];
        if (!resp && !wr && !rd) continue;
        const char* name = n < static_cast<int>(thz::Node::Count) ? thz::nodeName(static_cast<thz::Node>(n)) : "other";
        char line[48];
        snprintf(line, sizeof(line), "%-10s %6lu %6lu %5lu", name, (unsigned long)resp, (unsigned long)wr,
                 (unsigned long)rd);
        c.setTextColor(ui::kFg);
        c.drawString(line, 4, y);
        y += 14;
    }
    char line[64];
    snprintf(line, sizeof(line), "Props %u  unknown %lu  invalid %lu", (unsigned)st.rawSeen().size(),
             (unsigned long)st.unknownProps, (unsigned long)st.invalid);
    c.setTextColor(ui::kDim);
    c.drawString(line, 4, 105);
    snprintf(line, sizeof(line), "err %lu  lost %lu  tec %lu rec %lu", (unsigned long)bus.bus_errors,
             (unsigned long)(bus.rx_missed + bus.rx_overrun), (unsigned long)bus.tec, (unsigned long)bus.rec);
    c.drawString(line, 4, 119);
}

void values() {
    auto& c = ui::canvas();
    const auto& st = Store::get();
    struct Row {
        const char* label;
        const char* id;
        const char* unit;
    };
    static const Row rows[] = {
        {"Outdoor", "AUSSENTEMP", "C"},       {"Flow temp", "VORLAUFISTTEMP", "C"},
        {"Return temp", "RUECKLAUFISTTEMP", "C"}, {"Hot water", "SPEICHERISTTEMP", "C"},
        {"Compressor", "VERDICHTERDREHZAHL", "Hz"}, {"Heat out", "HEIZ_KUEHL_LEISTUNG", "kW"},
    };
    int y = 22;
    for (const auto& r : rows) {
        const int i = st.findEntity(r.id);
        c.setTextColor(ui::kDim);
        c.drawString(r.label, 4, y);
        c.setTextColor(ui::kFg);
        c.setTextDatum(textdatum_t::top_right);
        String v = i >= 0 ? String(st.format(i).c_str()) : String("n/a");
        if (i >= 0 && st.state(i).has) v += String(" ") + r.unit;
        c.drawString(v, 116, y);
        c.setTextDatum(textdatum_t::top_left);
        y += 15;
    }
    // Right column: program, error, status bits
    auto text = [&](const char* id) {
        const int i = st.findEntity(id);
        return i >= 0 ? String(st.format(i).c_str()) : String("--");
    };
    c.setTextColor(ui::kAccent);
    c.drawString(text("PROGRAMMSCHALTER"), 124, 22);
    const String err = faults::shortLabel();
    c.setTextColor(faults::active() ? ui::kErr : ui::kDim);
    c.drawString(("Fault " + err).substring(0, 18), 124, 37);
    // What is running right now, in words (only the active ones).
    static const struct {
        const char* label;
        const char* id;
    } bits[] = {{"Compressor", "VERDICHTER"},       {"Heating", "HEIZEN"},
                {"Hot water", "WARMWASSERBEREITUNG"}, {"Backup heater", "ELEKTRISCHE_NACHERWAERMUNG"},
                {"Defrosting", "ABTAUEN_VERDAMPFER"}, {"Utility block", "EVU_SPERRE"},
                {"Heating pump", "HEIZKREISPUMPE"},  {"Summer mode", "SOMMERBETRIEB_AKTIV"}};
    std::vector<const char*> on;
    bool known = false;
    for (const auto& b : bits) {
        const int i = st.findEntity(b.id);
        if (i < 0 || !st.state(i).has) continue;
        known = true;
        if (st.state(i).f > 0.5f) on.push_back(b.label);
    }
    y = 56;
    c.setTextColor(known ? ui::kOk : ui::kDim);
    if (!known) c.drawString("status not read", 124, y);
    else if (on.empty()) c.drawString("idle", 124, y);
    for (size_t k = 0; k < on.size() && k < 4; k++, y += 15) {
        if (k == 3 && on.size() > 4) {
            c.drawString("+" + String(int(on.size() - 3)) + " more", 124, y);
            break;
        }
        c.drawString(on[k], 124, y);
    }
}

struct PropRow {
    uint32_t key;
    thz::RawSeen seen;
};

static std::vector<PropRow> sortedProps() {
    std::vector<PropRow> rows;
    for (const auto& kv : Store::get().rawSeen()) rows.push_back({kv.first, kv.second});
    std::sort(rows.begin(), rows.end(), [](const PropRow& a, const PropRow& b) { return a.seen.count > b.seen.count; });
    return rows;
}

int propsCount() { return Store::get().rawSeen().size(); }

void props(int scroll) {
    auto& c = ui::canvas();
    const auto rows = sortedProps();
    int y = 22;
    for (int i = scroll; i < int(rows.size()) && y < 112; i++, y += 15) {
        const uint16_t sender = rows[i].key >> 16, prop = rows[i].key & 0xffff;
        const auto* p = Store::get().prop(prop);
        String line = nodeLabel(sender) + " " + (p ? String(p->name) : "0x" + String(prop, HEX));
        c.setTextColor(p ? ui::kFg : ui::kWarn);
        c.drawString(line.substring(0, 24), 4, y);
        c.setTextDatum(textdatum_t::top_right);
        c.setTextColor(ui::kDim);
        c.drawString(String(Store::get().valueText(prop, rows[i].seen.raw).c_str()) + " x" + rows[i].seen.count,
                     c.width() - 4, y);
        c.setTextDatum(textdatum_t::top_left);
    }
    if (rows.empty()) {
        c.setTextColor(ui::kDim);
        c.drawString("No values received yet", 4, 40);
    }
}

// Word-wrapped text in the current font; returns the next y.
static int wrap(M5Canvas& c, const String& text, int x, int y, int w, int lineH, int maxY) {
    int from = 0;
    while (from < int(text.length()) && y <= maxY) {
        int end = text.length(), lastSpace = -1;
        for (int k = from; k < int(text.length()); k++) {
            if (text[k] == ' ') lastSpace = k;
            if (c.textWidth(text.substring(from, k + 1)) > w) {
                end = lastSpace > from ? lastSpace : k;
                break;
            }
        }
        c.drawString(text.substring(from, end), x, y);
        y += lineH;
        from = end;
        while (from < int(text.length()) && text[from] == ' ') from++;
    }
    return y;
}

void faultsPage(int scroll) {
    auto& c = ui::canvas();
    JsonDocument d;
    faults::toJson(d.to<JsonObject>(), 6);
    JsonObject cur = d["current"];
    const int maxY = c.height() - 24;
    int y = 21;
    c.setTextColor(faults::active() ? ui::kErr : cur["known"] ? ui::kOk : ui::kDim);
    c.drawString(faults::shortLabel() == "--" ? String("Fault: not read yet") : "Fault: " + faults::shortLabel(), 4, y);
    y += 15;
    c.setFont(&fonts::DejaVu9);
    // Lines are built first so scroll can move through them.
    std::vector<std::pair<String, uint16_t>> lines;
    if (faults::active()) {
        lines.push_back({String(cur["meaning"] | ""), ui::kFg});
        if (cur["check"].is<const char*>()) lines.push_back({String("Check: ") + (cur["check"] | ""), ui::kWarn});
    } else if (!cur["known"]) {
        lines.push_back({d["polling"] ? "Asking the heat pump (every 60 s)" : "Listen-only: shown once another device reads it", ui::kDim});
    }
    for (JsonVariant w : d["warnings"].as<JsonArray>()) lines.push_back({String("! ") + w.as<const char*>(), ui::kWarn});
    for (JsonObject h : d["history"].as<JsonArray>()) {
        char when[20] = "";
        const time_t t = h["epoch"] | 0;
        if (t) {
            struct tm tmv;
            localtime_r(&t, &tmv);
            strftime(when, sizeof(when), "%d.%m %H:%M", &tmv);
        } else {
            snprintf(when, sizeof(when), "up %lus", (unsigned long)(h["uptime_s"] | 0));
        }
        const String ev = h["event"] | "";
        const String n = ev == "fault" ? "E" + String(int(h["code"] | 0)) + " " + (h["name"] | "")
                         : ev == "cleared" ? String("cleared") : (ev == "warning" ? "! " : "cleared: ") + String(h["name"] | "");
        lines.push_back({String(when) + "  " + n, ev == "fault" ? ui::kErr : ui::kDim});
    }
    if (lines.empty()) lines.push_back({"No faults recorded", ui::kDim});
    for (size_t k = std::min<size_t>(scroll, lines.size() - 1); k < lines.size() && y <= maxY; k++) {
        c.setTextColor(lines[k].second);
        y = wrap(c, lines[k].first, 4, y, c.width() - 8, 11, maxY);
    }
    c.setFont(&fonts::DejaVu12);
}

}  // namespace views

