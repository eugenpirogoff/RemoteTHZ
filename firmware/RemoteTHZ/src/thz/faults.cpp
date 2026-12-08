#include "faults.h"

#include <SD.h>
#include <time.h>

#include <deque>

#include "../hw/sdlog.h"
#include "poller.h"
#include "store.h"

namespace faults {

// clang-format off
static constexpr const char* kSensorCheck =
    "Sensor open or short circuit. Check plug and cable at the sensor and the board; compare its resistance "
    "with the sensor table in the service manual. Replace the sensor if it is out of range.";
static const Info kTable[] = {
    {0,  "OK", "none", "No fault.", ""},
    {1,  "Anode", "hot water",
     "The protective anode of the hot-water tank reports a fault (anode worn, or the impressed-current anode "
     "has no contact).",
     "Tank must be full of water. Check the anode cable and the potentiostat; have the anode inspected."},
    {2,  "Sicherheitstemperaturbegrenzer", "water",
     "Safety temperature limiter (STB) tripped: the electric booster heater got too hot, usually because too "
     "little water flows through it.",
     "Check heating water pressure, air in the system, closed valves, the circulation pump and dirt filters. "
     "After fixing the cause, reset the STB by hand (button at the booster heater)."},
    {3,  "Hochdruckwaechter", "refrigerant",
     "High-pressure switch tripped: refrigerant pressure too high because the heat cannot be given off to "
     "the water.",
     "Check flow on the heating side (pump, valves, filters, air), thermostatic valves all closed, flow or "
     "hot water setpoint too high. Repeats: call service."},
    {4,  "Niederdruckwaechter", "refrigerant",
     "Low-pressure switch tripped: evaporator pressure too low (too little air through the evaporator, "
     "icing, or refrigerant shortage).",
     "Check air filters, fans, air ducts and grilles, and whether the evaporator is iced. Repeats: call "
     "service (refrigerant)."},
    {5,  "Abluftluefter", "air", "Exhaust air fan fault (speed feedback missing or out of range).",
     "Check the exhaust filter, the fan for blockage and its plug. Repeats: call service."},
    {6,  "Zuluftluefter", "air", "Supply air fan fault (speed feedback missing or out of range).",
     "Check the supply filter, the fan for blockage and its plug. Repeats: call service."},
    {7,  "Fortluftluefter", "air", "Outlet (Fortluft) fan fault: the fan that moves air over the evaporator.",
     "Check the outlet duct and grille, the fan for blockage or ice, its plug. Repeats: call service."},
    {8,  "Heissgas max.", "refrigerant",
     "Compressor discharge (hot gas) temperature too high. Typical causes: refrigerant shortage, very high "
     "flow temperature, too little water flow.",
     "Check heating flow and setpoints (heating curve, hot water temperature). Repeats: call service (refrigerant)."},
    {9,  "Ueberhitzung Min", "refrigerant",
     "Suction superheat too low: liquid refrigerant may reach the compressor (expansion valve or its sensors).",
     "Call service."},
    {10, "VorlaufMax", "water", "Flow temperature exceeded its maximum.",
     "Check water flow (pump, valves, air), heating curve and maximum flow temperature settings."},
    {11, "Niederdrucksensor", "sensor", "Low-pressure sensor fault (sensor or wiring, not the pressure itself).",
     "Check the sensor plug and cable. Call service."},
    {12, "HD-Sensor", "sensor", "High-pressure sensor fault (sensor or wiring, not the pressure itself).",
     "Check the sensor plug and cable. Call service."},
    {13, "Kaeltemittelmangel", "refrigerant", "Refrigerant shortage detected: most likely a leak.",
     "Call a certified refrigeration technician (leak search, refill)."},
    {14, "exVentil schliesst nicht", "refrigerant", "The electronic expansion valve does not close.",
     "Call service (valve coil, valve, wiring)."},
    {15, "Warmwassertemperatur", "hot water", "Hot-water temperature implausible or out of range.",
     "Check the hot water sensor and the hot water setpoint; check for heat input from other sources."},
    {16, "EVG keine Leistung", "electronics",
     "The electronic power unit (EVG) delivers no output.",
     "Check fuses and supply of the power circuit and the utility lock (EVU) wiring. Call service."},
    {17, "Abtauzeit ueberschritten", "refrigerant",
     "Defrost took longer than allowed. Typical causes: little air over the evaporator, low heating water "
     "temperature or flow during defrost.",
     "Check air filters and outlet, heating water flow and return temperature, pump."},
    {18, "Drucksensor Heizkreis", "water", "Heating circuit pressure sensor fault or pressure out of range.",
     "Read the manometer; refill to the pressure in the installation manual. Check the sensor plug."},
    {19, "Abtaudauer Kreuzgegenstrom-Waermeuebertrager", "air",
     "Defrost of the ventilation heat exchanger (cross-counterflow) took too long: frost in the heat recovery.",
     "Check filters, the condensate drain and the supply air fan."},
    {20, "Solarfuehler", "sensor", "Solar collector sensor fault.", kSensorCheck},
    {21, "Aussentemperaturfuehler", "sensor",
     "Outdoor temperature sensor fault: the heating curve has no outdoor value.", kSensorCheck},
    {22, "Heissgastemperaturfuehler", "sensor", "Hot gas temperature sensor fault.", kSensorCheck},
    {23, "Verfluessigertemperaturfuehler", "sensor", "Condenser temperature sensor fault.", kSensorCheck},
    {24, "Verdampfertemperaturfuehler", "sensor", "Evaporator temperature sensor fault.", kSensorCheck},
    {25, "Verdichtereintrittstemperatur", "sensor", "Compressor inlet temperature sensor fault.", kSensorCheck},
    {26, "Ruecklauftemperaturfuehler im Heizkreis", "sensor", "Heating return temperature sensor fault.",
     kSensorCheck},
    {27, "Verdampferausgangstemperatur", "sensor", "Evaporator outlet temperature sensor fault.", kSensorCheck},
    {28, "Vorlauftemperaturfuehler im Heizkreis", "sensor", "Heating flow temperature sensor fault.",
     kSensorCheck},
    {29, "Warmwassertemperaturfuehler", "sensor", "Hot-water tank temperature sensor fault.", kSensorCheck},
    {30, "Softwareversion", "electronics", "Software versions of the control boards do not match.",
     "Call service (firmware update of the boards)."},
    {31, "RAM", "electronics", "Memory fault of the controller.",
     "Switch the unit off and on. Repeats: call service (control board)."},
    {32, "EEProm", "electronics", "Parameter memory fault: settings may be lost or corrupt.",
     "Switch off and on, then check the settings (compare with a preset). Repeats: call service."},
    {33, "Abluftfeuchtesensor", "sensor", "Exhaust air humidity sensor fault.",
     "Check the sensor plug and cable. Call service."},
    {35, "min. Vorlauf Kuehlen", "water",
     "Flow temperature in cooling fell below its minimum (condensation protection).",
     "Check the cooling flow setpoint and the dew point settings."},
    {37, "min. Wasserdruck", "water", "Heating water pressure too low.",
     "Refill the heating system to the pressure in the installation manual; if it drops again, look for "
     "leaks and check the expansion vessel and the safety valve."},
    {40, "Schwimmerschalter Bodenblech", "water",
     "Float switch in the base tray: there is water inside the unit (blocked condensate drain or a leak).",
     "Switch off, check the condensate drain and siphon, look for leaks, dry the tray."},
    {42, "Uebertemperatur Verdichter", "refrigerant", "Compressor overtemperature.",
     "Check water flow and setpoints. Repeats: call service."},
    {43, "Niederdruck zu niedrig", "refrigerant", "Low pressure too low (see Niederdruckwaechter).",
     "Check air filters, fans, icing. Repeats: call service (refrigerant)."},
    {44, "Niederdruck zu hoch", "refrigerant", "Low pressure too high.", "Call service."},
    {45, "Niederdruck keine Zuordnung", "sensor", "Low pressure reading implausible.",
     "Check the low-pressure sensor plug. Call service."},
    {46, "Hochdruck zu niedrig", "refrigerant", "High pressure too low (possible refrigerant shortage).",
     "Call service."},
    {47, "Hochdruck zu hoch", "refrigerant", "High pressure too high (see Hochdruckwaechter).",
     "Check heating flow (pump, valves, air) and setpoints. Repeats: call service."},
    {48, "Hochdruck keine Zuordnung", "sensor", "High pressure reading implausible.",
     "Check the high-pressure sensor plug. Call service."},
    {50, "Fuehler am Waermepumpen-Ruecklauf", "sensor", "Heat pump return sensor fault.", kSensorCheck},
    {51, "Fuehler am Waermepumpen-Vorlauf", "sensor", "Heat pump flow sensor fault.", kSensorCheck},
    {52, "Fuehler am Verfluessigeraustritt", "sensor", "Condenser outlet sensor fault.", kSensorCheck},
    {53, "Ablufttemperaturfuehler", "sensor", "Exhaust air temperature sensor fault.", kSensorCheck},
    {54, "Integraltemperaturfuehler", "sensor", "Integral temperature sensor fault.", kSensorCheck},
    {55, "Domtemperaturfuehler", "sensor", "Compressor dome temperature sensor fault.", kSensorCheck},
    {56, "Fuehler im zweiten Warmwasserspeicher", "sensor", "Sensor in the second hot-water tank faulty.",
     kSensorCheck},
    {57, "Fuehler zur Messung der Oelsumpftemperatur", "sensor", "Compressor oil sump sensor fault.",
     kSensorCheck},
    {58, "Differenzdrucksensor", "sensor", "Differential pressure sensor (air flow / filter) fault.",
     "Check its hoses and plug; check the filters. Call service."},
    {60, "Inverterfehler", "electronics", "The compressor inverter reports a fault.",
     "Switch off for a few minutes and on again; check the supply. Repeats: call service."},
};
// clang-format on

const Info* table(size_t& count) {
    count = sizeof(kTable) / sizeof(kTable[0]);
    return kTable;
}

const Info* lookup(uint8_t code) {
    for (const auto& i : kTable)
        if (i.code == code) return &i;
    return nullptr;
}

// ---- state ------------------------------------------------------------------

struct Row {
    int64_t epoch;
    uint32_t up;
    String site, ev, name;
    uint16_t raw;
    uint8_t code;
};
static constexpr const char* kFile = "/faults.csv";
static constexpr size_t kKeep = 50;
static std::deque<Row> s_hist;
static bool s_loaded = false;
static String s_site = "default";
static Current s_cur;
static uint32_t s_lastRead = 0, s_lastSeenTs = 0;
static bool s_lastCodeKnown = false;  // last row of the history file
static uint8_t s_lastCode = 0;

struct Warn {
    const char* id;
    const char* text;
    int8_t state;  // -1 unknown, 0 off, 1 on
};
static Warn s_warn[] = {
    {"SERVICE", "Service due (service flag of the heat pump)", -1},
    {"FILTERWECHSEL_BEIDE", "Replace both air filters", -1},
    {"FILTERWECHSEL_ABLUFT", "Replace the exhaust air filter", -1},
    {"FILTERWECHSEL_ZULUFT", "Replace the supply air filter", -1},
};

static int64_t nowEpoch() {
    const time_t t = time(nullptr);
    return t > 1700000000 ? int64_t(t) : 0;
}

static String nameFor(uint16_t raw) {
    const Info* i = (raw & 0xff) ? nullptr : lookup(raw >> 8);
    return i ? String(i->name) : String("unknown code 0x") + String(raw, HEX);
}

static void load() {
    s_loaded = true;
    s_hist.clear();
    if (!sdlog::mounted()) return;
    File f = SD.open(kFile, FILE_READ);
    if (!f) return;
    while (f.available()) {
        const String l = f.readStringUntil('\n');
        if (!l.length() || l.startsWith("epoch")) continue;
        // epoch,uptime_s,site,event,raw,code,name
        int p[6], from = 0;
        bool ok = true;
        for (int k = 0; k < 6; k++) {
            p[k] = l.indexOf(',', from);
            if (p[k] < 0) { ok = false; break; }
            from = p[k] + 1;
        }
        if (!ok) continue;
        Row r;
        r.epoch = atoll(l.substring(0, p[0]).c_str());
        r.up = l.substring(p[0] + 1, p[1]).toInt();
        r.site = l.substring(p[1] + 1, p[2]);
        r.ev = l.substring(p[2] + 1, p[3]);
        r.raw = strtoul(l.substring(p[3] + 1, p[4]).c_str(), nullptr, 0);
        r.code = l.substring(p[4] + 1, p[5]).toInt();
        r.name = l.substring(p[5] + 1);
        r.name.trim();
        if (r.ev == "fault" || r.ev == "cleared") s_lastCodeKnown = true, s_lastCode = r.ev == "fault" ? r.code : 0;
        s_hist.push_back(r);
        if (s_hist.size() > kKeep) s_hist.pop_front();
    }
}

static void record(const char* ev, uint16_t raw, const String& name) {
    Row r{nowEpoch(), millis() / 1000, s_site, ev, name, raw, uint8_t(raw >> 8)};
    s_hist.push_back(r);
    if (s_hist.size() > kKeep) s_hist.pop_front();
    sdlog::event(ev, name + " raw=0x" + String(raw, HEX));
    if (!sdlog::mounted()) return;
    const bool fresh = !SD.exists(kFile);
    File f = SD.open(kFile, FILE_APPEND);
    if (!f) return;
    if (fresh) f.print("epoch,uptime_s,site,event,raw,code,name\n");
    String n = name;
    n.replace(",", ";");
    f.printf("%lld,%lu,%s,%s,0x%04x,%u,%s\n", (long long)r.epoch, (unsigned long)r.up, s_site.c_str(), ev, raw,
             unsigned(r.code), n.c_str());
    f.close();
}

void setSite(const String& site) { s_site = site.length() ? site : String("default"); }

void readNow() {
    if (poller::active()) poller::queueRead(thz::Node::Kessel, 0x0001);
}

void tick() {
    if (!s_loaded) load();
    const uint32_t now = millis();
    if (poller::active() && (!s_lastRead || now - s_lastRead > 60000)) {
        s_lastRead = now;
        readNow();
    }
    auto& st = thz::Store::get();
    const int i = st.findEntity("FEHLERMELDUNG");
    if (i >= 0 && st.state(i).has && st.state(i).ts != s_lastSeenTs) {
        s_lastSeenTs = st.state(i).ts;
        const uint16_t raw = uint16_t(st.state(i).f);
        if (!s_cur.has || raw != s_cur.raw) {
            const bool first = !s_cur.has;
            s_cur = {true, raw, uint8_t(raw >> 8), now, nowEpoch()};
            // First reading after start: only a row if it differs from the end of the file.
            const bool differsFromFile = !s_lastCodeKnown ? raw != 0 : (raw >> 8) != s_lastCode;
            if (!first || differsFromFile) {
                if (raw) record("fault", raw, nameFor(raw));
                else record("cleared", 0, "OK");
                s_lastCodeKnown = true;
                s_lastCode = raw >> 8;
            }
        }
    }
    for (auto& w : s_warn) {
        const int j = st.findEntity(w.id);
        if (j < 0 || !st.state(j).has) continue;
        const int8_t on = st.state(j).f > 0.5f ? 1 : 0;
        if (w.state >= 0 && on != w.state) record(on ? "warning" : "warning_cleared", 0, w.text);
        w.state = on;
    }
}

Current current() { return s_cur; }
bool active() { return s_cur.has && s_cur.raw != 0; }

String shortLabel() {
    if (!s_cur.has) return "--";
    if (!s_cur.raw) return "OK";
    return "E" + String(s_cur.code) + " " + nameFor(s_cur.raw);
}

static void infoJson(JsonObject o, uint16_t raw) {
    o["raw"] = raw;
    o["code"] = raw >> 8;
    const Info* i = (raw & 0xff) ? nullptr : lookup(raw >> 8);
    o["name"] = i ? i->name : "unknown";
    if (i) {
        o["area"] = i->area;
        o["meaning"] = i->meaning;
        o["check"] = i->check;
    } else {
        o["meaning"] = "Code not in the THZ list. Note it and look it up in the service manual.";
    }
}

void toJson(JsonObject o, size_t historyRows) {
    auto& st = thz::Store::get();
    JsonObject c = o["current"].to<JsonObject>();
    c["known"] = s_cur.has;
    if (s_cur.has) {
        infoJson(c, s_cur.raw);
        c["active"] = s_cur.raw != 0;
        c["since_s"] = (millis() - s_cur.sinceMs) / 1000;
        if (s_cur.sinceEpoch) c["since_epoch"] = s_cur.sinceEpoch;
        const int i = st.findEntity("FEHLERMELDUNG");
        if (i >= 0) c["age_s"] = (millis() - st.state(i).ts) / 1000;
    }
    JsonArray w = o["warnings"].to<JsonArray>();
    for (const auto& x : s_warn)
        if (x.state == 1) w.add(x.text);
    const float bar = st.value("DRUCK_HEIZKREIS");
    if (!isnan(bar) && bar > 0.05f && bar < 1.0f)
        w.add(String("Heating water pressure low: ") + String(bar, 1) + " bar");
    JsonArray h = o["history"].to<JsonArray>();
    const size_t n = s_hist.size(), from = historyRows && n > historyRows ? n - historyRows : 0;
    for (size_t k = n; k-- > from;) {  // newest first
        const Row& r = s_hist[k];
        JsonObject e = h.add<JsonObject>();
        if (r.epoch) e["epoch"] = r.epoch;
        e["uptime_s"] = r.up;
        e["site"] = r.site;
        e["event"] = r.ev;
        e["code"] = r.code;
        e["raw"] = r.raw;
        e["name"] = r.name;
        if (r.ev == "fault") {
            const Info* i = lookup(r.code);
            if (i) e["meaning"] = i->meaning;
        }
    }
    o["file"] = kFile;
    o["polling"] = poller::active();
}

void tableJson(JsonArray a) {
    for (const auto& i : kTable) {
        if (!i.code) continue;
        JsonObject o = a.add<JsonObject>();
        o["code"] = i.code;
        o["name"] = i.name;
        o["area"] = i.area;
        o["meaning"] = i.meaning;
        o["check"] = i.check;
    }
}

void tableJson(Print& out) {
    out.print('[');
    bool first = true;
    for (const auto& i : kTable) {
        if (!i.code) continue;
        JsonDocument d;
        d["code"] = i.code;
        d["name"] = i.name;
        d["area"] = i.area;
        d["meaning"] = i.meaning;
        d["check"] = i.check;
        if (!first) out.print(',');
        first = false;
        serializeJson(d, out);
    }
    out.print(']');
}

void reset() {
    s_hist.clear();
    s_loaded = false;
    s_cur = Current{};
    s_lastRead = 0;
    s_lastSeenTs = 0;
    s_lastCodeKnown = false;
    s_lastCode = 0;
}

void clearHistory() {
    s_hist.clear();
    s_lastCodeKnown = false;
    if (sdlog::mounted()) SD.remove(kFile);
}

}  // namespace faults
