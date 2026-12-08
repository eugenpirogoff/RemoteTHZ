#include "metrics.h"

#include <SD.h>
#include <sys/time.h>

#include <cmath>
#include <vector>

#include "../hw/sdlog.h"
#include "core.h"
#include "../thz/poller.h"
#include "../thz/store.h"

namespace metrics {

// ---- definitions -----------------------------------------------------------

// History series: the lines of the home dashboard's "Verlauf" charts.
static const char* const kSeries[] = {
    "GESAMTLEISTUNG_W", "MOTORLEISTUNG",   "NHZ_LEISTUNG_W",     "HEIZ_KUEHL_LEISTUNG", "VERDICHTERDREHZAHL",
    "SPEICHERISTTEMP",  "SPEICHERSOLLTEMP", "VORLAUFISTTEMP",    "VORLAUFSOLLTEMP",     "RUECKLAUFISTTEMP",
    "AUSSENTEMP",       "VERDAMPFERTEMP",  "HEISSGAS_TEMP",      "VERFLUESSIGER_TEMP",  "SAMMLERISTTEMP",
    "INVERTERTEMPERATUR", "OLSUMPFTEMPERATUR", "DRUCK_HOCHDRUCK", "DRUCK_NIEDERDRUCK",  "ZULUFT_IST",
    "ABLUFT_IST",       "ABLUFTTEMP",      "ABLUFTFEUCHTE",      "FAN_POWER_W",
};
static constexpr size_t kN = std::size(kSeries);
static constexpr uint32_t kSampleMs = 10000, kBucketS = 300, kBuckets = 288;  // 24 h

// THZ day counters (reset by the heat pump at midnight).
struct Counter {
    const char* key;  // daily.csv column
    const char* entity;
};
static const Counter kCounters[] = {
    {"el_ww", "EL_ENERGIEAUFNAHME_WW_SUMME_KWH"},       {"el_heiz", "EL_ENERGIEAUFNAHME_HEIZ_SUMME_KWH"},
    {"q_ww", "WAERMEERTRAG_WW_TAG_SUMME_KWH"},          {"q_heiz", "WAERMEERTRAG_HEIZ_TAG_SUMME_KWH"},
    {"q_rueckge", "WAERMEERTRAG_RUECKGE_TAG_SUMME_KWH"}, {"q2_ww", "WAERMEERTRAG_2WE_WW_TAG_SUMME_KWH"},
    {"q2_heiz", "WAERMEERTRAG_2WE_HEIZ_TAG_SUMME_KWH"},
};
static constexpr size_t kC = std::size(kCounters);

static const char* const kDailyCols[] = {"date",       "partial",   "el_ww",   "el_heiz", "lueftung",
                                          "nhz",        "strom_gesamt", "q_ww", "q_heiz",  "q_rueckge",
                                          "q2_ww",      "q2_heiz",   "cop_ww",  "cop_heiz", "aussen_avg",
                                          "kd",         "kwh_pro_kd"};
static constexpr size_t kDC = std::size(kDailyCols);

// ---- state -------------------------------------------------------------------

struct Bucket {
    uint32_t t;  // start, epoch seconds (or uptime seconds before the clock is set)
    float v[kN];
};

struct Day {
    String date;  // YYYY-MM-DD
    float counterMax[kC];
    double lueftungWh = 0, nhzWh = 0;
    double aussenSum = 0;
    uint32_t aussenN = 0;
    double kdSeconds = 0;  // integral of max(20 - AUSSENTEMP, 0) dt, in K*s
    double coveredS = 0;   // seconds the probe recorded this day (all sessions)
    uint32_t firstSec = 0;  // first record, seconds since local midnight
    Day() {
        for (auto& c : counterMax) c = NAN;
    }
};

static String s_site = "default";
static Bucket s_cur;
static double s_sum[kN];
static uint16_t s_cnt[kN];
static bool s_curOpen = false;
static Day s_today;
// Finished days live only in daily.csv on the card (streamed on request):
// a year of rows as Strings would need over 100 KB of RAM.
static uint32_t s_lastSample = 0, s_lastIntegrate = 0;
static bool s_clockSeen = false, s_loaded = false;
// Day counters are accepted only if read after this point (millis), so a
// value polled before midnight never counts for the new day.
static uint32_t s_dayStartMs = 0;

static bool clockValid() { return time(nullptr) > 1700000000; }
static uint32_t nowSec() { return clockValid() ? uint32_t(time(nullptr)) : millis() / 1000; }

static String dir() { return "/sites/" + s_site; }

static float val(const char* id) { return thz::Store::get().value(id); }

// Streams into any Print (the web answer is a chain of small blocks), so no
// large contiguous String or copy of the ring is needed on a heap without PSRAM.
struct Out {
    Print& p;
    Out& operator+=(const char* s) { p.print(s); return *this; }
    Out& operator+=(const String& s) { p.print(s); return *this; }
    Out& operator+=(char c) { p.write(uint8_t(c)); return *this; }
    Out& operator+=(uint32_t v) { p.print(v); return *this; }
    Out& operator+=(int v) { p.print(v); return *this; }
};

static void appendNum(Out& out, float v) {
    if (std::isnan(v)) out += "null";
    else out.p.print(v, 2);
}

// Streams the last `hours` (max 24) of 5-min buckets straight from
// <site>/history.csv plus the running bucket: nothing is kept in RAM.
// {"bucket_s":300,"clock":"epoch","cols":["time",series...],"rows":[[t,v...],...]}

static float fanPower() {
    for (const auto& d : thz::Store::get().derived())
        if (!strcmp(d.id, "FAN_POWER")) return d.v;
    return NAN;
}

// Same rule as the home "THZ NHZ Leistung" helper: when the NHZ runs with
// NE stage 0 the THZ reheats on its own (legionella), assume stage 2.
static float nhzPower() { return thz::Store::get().nhzPowerW(); }  // shared with get_overview

static float seriesValue(size_t i) {
    const char* k = kSeries[i];
    if (!strcmp(k, "GESAMTLEISTUNG_W")) {
        const float m = val("MOTORLEISTUNG"), f = fanPower(), n = nhzPower();
        if (std::isnan(m) && std::isnan(f) && std::isnan(n)) return NAN;
        return (std::isnan(m) ? 0 : m * 1000) + (std::isnan(f) ? 0 : f) + (std::isnan(n) ? 0 : n);
    }
    if (!strcmp(k, "NHZ_LEISTUNG_W")) return nhzPower();
    if (!strcmp(k, "FAN_POWER_W")) return fanPower();
    return val(k);
}

// ---- files -------------------------------------------------------------------

static bool sdDir() {
    if (!sdlog::mount()) return false;
    if (!SD.exists("/sites")) SD.mkdir("/sites");
    if (!SD.exists(dir())) SD.mkdir(dir());
    return true;
}

static std::vector<String> splitCsv(const String& line) {
    std::vector<String> out;
    int start = 0;
    for (int i = 0; i <= int(line.length()); i++)
        if (i == int(line.length()) || line[i] == ',') {
            out.push_back(line.substring(start, i));
            start = i + 1;
        }
    return out;
}

static void appendHistory(const Bucket& b) {
    if (!clockValid() || !sdDir()) return;
    const String p = dir() + "/history.csv";
    const bool fresh = !SD.exists(p);
    File f = SD.open(p, FILE_APPEND);
    if (!f) return;
    if (fresh) {
        f.print("time");
        for (const char* k : kSeries) {
            f.print(',');
            f.print(k);
        }
        f.print('\n');
    }
    String row(b.t);
    for (size_t i = 0; i < kN; i++) {
        row += ',';
        if (!std::isnan(b.v[i])) row += String(b.v[i], 2);
    }
    row += '\n';
    f.print(row);
    f.close();
}


// ---- day rollup ----------------------------------------------------------------

static String localDate(time_t t) {
    char b[12];
    strftime(b, sizeof(b), "%Y-%m-%d", localtime(&t));
    return b;
}

static uint32_t secOfDay(time_t t) {
    struct tm lt;
    localtime_r(&t, &lt);
    return lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
}

static float counter(const Day& d, const char* key) {
    for (size_t i = 0; i < kC; i++)
        if (!strcmp(kCounters[i].key, key)) return d.counterMax[i];
    return NAN;
}

static float ratio(float a, float b, float minB) { return (std::isnan(a) || std::isnan(b) || b < minB) ? NAN : a / b; }

// Row in kDailyCols order. Integrals and averages only cover the time the
// probe was attached; "partial" says so.
static std::vector<String> dayRow(const Day& d) {
    auto f = [](float x, int dec) { return std::isnan(x) ? String() : String(x, dec); };
    const float elWw = counter(d, "el_ww"), elHz = counter(d, "el_heiz"), qWw = counter(d, "q_ww"),
                qHz = counter(d, "q_heiz"), q2Hz = counter(d, "q2_heiz");
    const float lueft = d.lueftungWh / 1000.0, nhz = d.nhzWh / 1000.0;
    float strom = NAN;
    if (!std::isnan(elWw) || !std::isnan(elHz))
        strom = (std::isnan(elWw) ? 0 : elWw) + (std::isnan(elHz) ? 0 : elHz) + lueft + nhz;
    const float elHeizGes = std::isnan(elHz) ? NAN : elHz + (std::isnan(q2Hz) ? 0 : q2Hz);
    const float qHeizGes = std::isnan(qHz) ? NAN : qHz + (std::isnan(q2Hz) ? 0 : q2Hz);
    const float kd = d.kdSeconds / 86400.0;
    const bool partial = d.coveredS < 86400 - 1200;
    std::vector<String> r = {d.date, partial ? "1" : "0", f(elWw, 3), f(elHz, 3), f(lueft, 3), f(nhz, 3),
                             f(strom, 3), f(qWw, 3), f(qHz, 3), f(counter(d, "q_rueckge"), 3), f(counter(d, "q2_ww"), 3),
                             f(q2Hz, 3), f(ratio(qWw, elWw, 0.3f), 2), f(ratio(qHeizGes, elHeizGes, 0.3f), 2),
                             f(d.aussenN ? float(d.aussenSum / d.aussenN) : NAN, 1), f(kd, 2),
                             f(ratio(elHeizGes, kd, 5.0f), 3)};
    return r;
}

static void closeDay() {
    if (s_today.date.isEmpty()) return;
    const std::vector<String> r = dayRow(s_today);
    if (!sdDir()) return;
    const String p = dir() + "/daily.csv";
    const bool fresh = !SD.exists(p);
    File f = SD.open(p, FILE_APPEND);
    if (!f) return;
    if (fresh) {
        for (size_t i = 0; i < kDC; i++) {
            if (i) f.print(',');
            f.print(kDailyCols[i]);
        }
        f.print('\n');
    }
    for (size_t i = 0; i < r.size(); i++) {
        if (i) f.print(',');
        f.print(r[i]);
    }
    f.print('\n');
    f.close();
    sdlog::event("day", s_today.date + " strom=" + r[6] + " cop_heiz=" + r[13] + " kd=" + r[15]);
    SD.remove(dir() + "/today.csv");
}

// The day in progress survives unplugging and reboots: today.csv holds the
// raw accumulators (rewritten every 5 min and when leaving the mode).
static void saveToday() {
    if (s_today.date.isEmpty() || !clockValid() || !sdDir()) return;
    String line = s_today.date;
    for (float c : s_today.counterMax) line += "," + (std::isnan(c) ? String() : String(c, 3));
    line += "," + String(s_today.lueftungWh, 3) + "," + String(s_today.nhzWh, 3) + "," +
            String(s_today.aussenSum, 2) + "," + String(s_today.aussenN) + "," + String(s_today.kdSeconds, 1) +
            "," + String(s_today.coveredS, 0) + "," + String(s_today.firstSec) + "\n";
    File f = SD.open(dir() + "/today.csv", FILE_WRITE);
    if (!f) return;
    f.print(line);
    f.close();
}

static void loadToday() {
    File f = SD.open(dir() + "/today.csv", FILE_READ);
    if (!f) return;
    String line = f.readStringUntil('\n');
    f.close();
    line.trim();
    const std::vector<String> v = splitCsv(line);
    if (v.size() < 1 + kC + 7) return;
    Day d;
    d.date = v[0];
    for (size_t i = 0; i < kC; i++) d.counterMax[i] = v[1 + i].length() ? v[1 + i].toFloat() : NAN;
    size_t k = 1 + kC;
    d.lueftungWh = v[k++].toDouble();
    d.nhzWh = v[k++].toDouble();
    d.aussenSum = v[k++].toDouble();
    d.aussenN = v[k++].toInt();
    d.kdSeconds = v[k++].toDouble();
    d.coveredS = v[k++].toDouble();
    d.firstSec = v[k++].toInt();
    s_today = d;
    if (d.date != localDate(time(nullptr))) {
        closeDay();  // an earlier day that was never closed: store it (partial)
        s_today = Day();
    }
}

// ---- tick ----------------------------------------------------------------------

static void closeBucket() {
    for (size_t i = 0; i < kN; i++) s_cur.v[i] = s_cnt[i] ? float(s_sum[i] / s_cnt[i]) : NAN;
    appendHistory(s_cur);
    s_curOpen = false;
    saveToday();
}

static void sample(uint32_t now) {
    const uint32_t start = now - now % kBucketS;
    if (s_curOpen && start != s_cur.t) closeBucket();
    if (!s_curOpen) {
        s_cur.t = start;
        for (size_t i = 0; i < kN; i++) s_sum[i] = 0, s_cnt[i] = 0;
        s_curOpen = true;
    }
    for (size_t i = 0; i < kN; i++) {
        const float v = seriesValue(i);
        if (!std::isnan(v)) s_sum[i] += v, s_cnt[i]++;
    }
}

static void integrate(uint32_t ms) {
    // Left Riemann sum, gaps longer than 2 min are not bridged (as the HA
    // integration helpers with max_sub_interval 2 min).
    const uint32_t dtMs = s_lastIntegrate ? ms - s_lastIntegrate : 0;
    s_lastIntegrate = ms;
    if (!dtMs || dtMs > 120000) return;
    const double h = dtMs / 3600000.0;
    const float fan = fanPower(), nhz = nhzPower(), t = val("AUSSENTEMP");
    if (!std::isnan(fan)) s_today.lueftungWh += fan * h;
    if (!std::isnan(nhz)) s_today.nhzWh += nhz * h;
    if (!s_today.date.isEmpty()) s_today.coveredS += dtMs / 1000.0;
    if (!std::isnan(t)) {
        s_today.kdSeconds += std::max(20.0f - t, 0.0f) * (dtMs / 1000.0);
        s_today.aussenSum += t;
        s_today.aussenN++;
    }
}

static void resetStates();

void setSite(const String& site) {
    String s;
    for (size_t i = 0; i < site.length() && s.length() < 32; i++) {
        const char c = site[i];
        s += isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ? c : '_';
    }
    if (s.isEmpty()) s = "default";
    if (s == s_site && s_loaded) return;
    if (s_loaded) saveToday();  // keep the old site's day
    s_site = s;
    resetStates();  // the new site gets its starting states recorded
    s_curOpen = false;
    s_today = Day();
    s_loaded = false;
}

String site() { return s_site; }

void flush() { saveToday(); }

// ---- operating state changes --------------------------------------------------
// Every change of what the heat pump does (compressor, heating, hot water,
// heating rod, defrost, utility block, summer mode, cooling, program) is
// appended to /sites/<site>/states.csv with the likely reason, inferred from
// the values at that moment. Nothing stays in RAM but the last state.

struct Tracked {
    const char* key;   // entity id
    String last;       // "" = unknown yet
};
static Tracked s_tracked[] = {
    {"VERDICHTER", ""},       {"HEIZEN", ""},          {"WARMWASSERBEREITUNG", ""}, {"ELEKTRISCHE_NACHERWAERMUNG", ""},
    {"ABTAUEN_VERDAMPFER", ""}, {"EVU_SPERRE", ""},     {"SOMMERBETRIEB_AKTIV", ""}, {"KUEHLEN", ""},
    {"PROGRAMMSCHALTER", ""},
};
static uint32_t s_lastStateCheck = 0;
static void resetStates() {
    for (auto& tr : s_tracked) tr.last = "";
}

static String stateOf(const char* id) {
    const auto& st = thz::Store::get();
    const int i = st.findEntity(id);
    if (i < 0 || !st.state(i).has) return String();
    if (!strcmp(id, "PROGRAMMSCHALTER")) return String(st.format(i).c_str());
    return st.state(i).f > 0.5f ? "1" : "0";
}
static bool on(const char* id) { return stateOf(id) == "1"; }
static String num(const char* id, int dec = 1) {
    const float v = val(id);
    return std::isnan(v) ? String("?") : String(v, dec);
}

// Likely reason for a change, from the values right now (German, like the dashboard).
static String reasonFor(const char* key, bool nowOn, const String& from, const String& to) {
    const String k = key;
    const String aussen = "Außen " + num("AUSSENTEMP") + " °C";
    if (k == "WARMWASSERBEREITUNG") {
        const float soll = val("SPEICHERSOLLTEMP"), leg = val("WW_TEMP_LEGIONELLEN");
        if (nowOn) {
            if (!std::isnan(soll) && !std::isnan(leg) && soll >= leg - 0.5f)
                return "Legionellenschutz: Speicher " + num("SPEICHERISTTEMP") + " °C, Soll " + num("SPEICHERSOLLTEMP") + " °C";
            return "Warmwasser angefordert: Speicher " + num("SPEICHERISTTEMP") + " °C unter Soll " + num("SPEICHERSOLLTEMP") +
                   " °C − Hysterese " + num("HYSTERESE_WW") + " K";
        }
        return "Warmwasser fertig: Speicher " + num("SPEICHERISTTEMP") + " °C, Soll " + num("SPEICHERSOLLTEMP") + " °C";
    }
    if (k == "HEIZEN") {
        if (nowOn) return "Heizbedarf: Vorlauf " + num("VORLAUFISTTEMP") + " °C, Soll " + num("VORLAUFSOLLTEMP") + " °C, " + aussen;
        if (on("WARMWASSERBEREITUNG")) return "Vorrang Warmwasser (Heizen pausiert)";
        if (on("ABTAUEN_VERDAMPFER")) return "Abtauen (Heizen pausiert)";
        if (on("EVU_SPERRE")) return "EVU-Sperre durch den Netzbetreiber";
        if (on("SOMMERBETRIEB_AKTIV")) return "Sommerbetrieb: " + aussen + ", Grenze " + num("SOMMERBETRIEB_TEMP") + " °C";
        const String prog = stateOf("PROGRAMMSCHALTER");
        if (prog.length() && prog != "Automatik" && prog != "Tagbetrieb" && prog != "Absenkbetrieb" && prog != "Komfortbetrieb")
            return "Programm " + prog;
        return "Heizbedarf gedeckt: Vorlauf " + num("VORLAUFISTTEMP") + " °C, Soll " + num("VORLAUFSOLLTEMP") + " °C";
    }
    if (k == "VERDICHTER") {
        if (nowOn) {
            if (on("ABTAUEN_VERDAMPFER")) return "Abtauen";
            if (on("WARMWASSERBEREITUNG")) return "für Warmwasser";
            if (on("HEIZEN")) return "für Heizen";
            if (on("KUEHLEN")) return "für Kühlen";
            return "Anforderung (" + aussen + ")";
        }
        if (on("EVU_SPERRE")) return "EVU-Sperre";
        if (!on("HEIZEN") && !on("WARMWASSERBEREITUNG")) return "keine Anforderung (Heizen und Warmwasser aus)";
        return "Takt-Pause / Mindeststillstand";
    }
    if (k == "ELEKTRISCHE_NACHERWAERMUNG") {
        if (!nowOn) return "Heizstab aus";
        const String why = on("WARMWASSERBEREITUNG") ? "für Warmwasser" : on("ABTAUEN_VERDAMPFER") ? "beim Abtauen" : "für Heizen";
        return "Heizstab zugeschaltet " + why + ": " + aussen + ", Freigabe unter " + num("TEMP_FREIGABE_NE") + " °C";
    }
    if (k == "ABTAUEN_VERDAMPFER") return nowOn ? "Verdampfer vereist, Abtauen: " + aussen : "Abtauen beendet";
    if (k == "EVU_SPERRE") return nowOn ? "Netzbetreiber sperrt (EVU-Signal)" : "EVU-Sperre aufgehoben";
    if (k == "SOMMERBETRIEB_AKTIV")
        return (nowOn ? "über" : "unter") + String(" Sommergrenze ") + num("SOMMERBETRIEB_TEMP") + " °C: " + aussen;
    if (k == "KUEHLEN") return nowOn ? "Kühlen an: " + aussen : "Kühlen aus";
    if (k == "PROGRAMMSCHALTER") return "Programm " + from + " → " + to + " (Bedienteil, Web oder Zeitprogramm)";
    return String();
}

static void appendState(uint32_t t, const char* key, const String& value, String reason) {
    if (!clockValid() || !sdDir()) return;
    const String p = dir() + "/states.csv";
    const bool fresh = !SD.exists(p);
    File f = SD.open(p, FILE_APPEND);
    if (!f) return;
    if (fresh) f.print("time,key,value,reason\n");
    reason.replace(",", ";");
    reason.replace("\n", " ");
    f.printf("%lu,%s,%s,%s\n", (unsigned long)t, key, value.c_str(), reason.c_str());
    f.close();
}

static void checkStates() {
    const uint32_t ms = millis();
    if (ms - s_lastStateCheck < 2000) return;
    s_lastStateCheck = ms;
    if (!clockValid()) return;
    const uint32_t t = nowSec();
    // All new states first, then the reasons: they look at each other
    // (heating off while hot water came on = hot water priority).
    String now[std::size(s_tracked)];
    for (size_t i = 0; i < std::size(s_tracked); i++) now[i] = stateOf(s_tracked[i].key);
    for (size_t i = 0; i < std::size(s_tracked); i++) {
        auto& tr = s_tracked[i];
        if (now[i].isEmpty() || now[i] == tr.last) continue;
        const String reason = tr.last.isEmpty() ? String("Stand bei Start der Aufzeichnung")
                                                : reasonFor(tr.key, now[i] == "1", tr.last, now[i]);
        appendState(t, tr.key, now[i], reason);
        tr.last = now[i];
    }
}

// Called without the shared lock: the answer goes out over WiFi while it is
// written. The lock is held only to open the file and copy the running bucket.
static File openShared(const char* name, bool needClock) {
    core::Lock lock;
    return (!needClock || clockValid()) && sdDir() ? SD.open(dir() + name, FILE_READ) : File();
}

void statesJson(Print& sink, uint32_t hours) {
    const uint32_t span = std::min<uint32_t>(hours ? hours : 24, 24 * 7) * 3600, now = nowSec();
    const uint32_t from = now > span ? now - span : 0;
    Out out{sink};
    out += "{\"from\":";
    out += from;
    out += ",\"now\":";
    out += now;
    out += ",\"rows\":[";
    bool first = true;
    auto emit = [&](uint32_t t, const String& key, const String& value, const String& reason) {
        if (!first) out += ',';
        first = false;
        out += '[';
        out += t;
        out += ",\"";
        out += key;
        out += "\",\"";
        out += value;
        out += "\",\"";
        String r = reason;
        r.replace("\\", "/");
        r.replace("\"", "'");
        out += r;
        out += "\"]";
    };
    File f = openShared("/states.csv", true);
    if (f) {
        // The state each key had when the window opens, then every change inside it.
        String before[std::size(s_tracked)];
        f.readStringUntil('\n');  // header
        const size_t tail = 200000;
        if (f.size() > tail) {
            f.seek(f.size() - tail);
            f.readStringUntil('\n');
        }
        bool opened = false;
        while (f.available()) {
            String line = f.readStringUntil('\n');
            line.trim();
            if (line.isEmpty()) continue;
            const std::vector<String> v = splitCsv(line);
            if (v.size() < 3) continue;
            const uint32_t t = strtoul(v[0].c_str(), nullptr, 10);
            if (t < from) {
                for (size_t i = 0; i < std::size(s_tracked); i++)
                    if (v[1] == s_tracked[i].key) before[i] = v[2];
                continue;
            }
            if (!opened) {
                opened = true;
                for (size_t i = 0; i < std::size(s_tracked); i++)
                    if (before[i].length()) emit(from, s_tracked[i].key, before[i], "");
            }
            emit(t, v[1], v[2], v.size() > 3 ? v[3] : String());
        }
        if (!opened)
            for (size_t i = 0; i < std::size(s_tracked); i++)
                if (before[i].length()) emit(from, s_tracked[i].key, before[i], "");
        f.close();
    }
    out += "]}";
}

void tick() {
    checkStates();
    const uint32_t ms = millis();
    if (ms - s_lastSample < kSampleMs) return;
    s_lastSample = ms;

    // First time the clock is valid: move uptime stamps to epoch, load files.
    if (clockValid() && !s_clockSeen) {
        s_clockSeen = true;
        const uint32_t offset = uint32_t(time(nullptr)) - ms / 1000;
        if (s_curOpen) s_curOpen = false;  // restart the bucket on the epoch grid
    }
    if (clockValid() && !s_loaded && sdDir()) {
        s_loaded = true;
        loadToday();
        s_dayStartMs = ms;
    }

    const uint32_t now = nowSec();
    sample(now);
    if (clockValid()) {
        const time_t t = time(nullptr);
        const String d = localDate(t);
        auto& st = thz::Store::get();
        if (s_today.date != d) {
            const bool midnight = !s_today.date.isEmpty();
            closeDay();
            s_today = Day();
            s_today.date = d;
            s_today.firstSec = secOfDay(t);
            if (midnight) {
                // The THZ just reset its day counters: ignore what we hold and
                // ask for the new values instead of waiting for the next poll.
                s_dayStartMs = ms;
                for (const auto& c : kCounters) {
                    const int i = st.findEntity(c.entity);
                    if (i < 0 || !poller::active()) continue;
                    poller::queueRead(st.def(i).node, st.def(i).prop);
                    if (st.def(i).prop2) poller::queueRead(st.def(i).node, st.def(i).prop2);
                }
            }
        }
        for (size_t c = 0; c < kC; c++) {
            const int i = st.findEntity(kCounters[c].entity);
            if (i < 0 || !st.state(i).has || static_cast<int32_t>(st.state(i).ts - s_dayStartMs) < 0) continue;
            const float v = st.state(i).f;
            if (!std::isnan(v) && (std::isnan(s_today.counterMax[c]) || v > s_today.counterMax[c]))
                s_today.counterMax[c] = v;
        }
    }
    integrate(ms);
}

// ---- output --------------------------------------------------------------------

static void put(JsonObject o, const char* k, float v, int dec) {
    if (!std::isnan(v)) o[k] = serialized(String(v, dec));
}

void dashboard(JsonObject o) {
    o["site"] = s_site;
    o["clock_valid"] = clockValid();
    JsonObject live = o["live"].to<JsonObject>();
    for (const char* k : {"GESAMTLEISTUNG_W", "NHZ_LEISTUNG_W", "FAN_POWER_W"})
        for (size_t i = 0; i < kN; i++)
            if (!strcmp(kSeries[i], k)) put(live, k, seriesValue(i), 0);
    const float hz = val("VERDICHTERDREHZAHL");
    put(live, "MODULATION_PCT", std::isnan(hz) ? NAN : hz / 90.0f * 100.0f, 0);  // as the home helper

    // Legionella run: hot water target raised to the legionella temperature.
    const float soll = val("SPEICHERSOLLTEMP"), leg = val("WW_TEMP_LEGIONELLEN");
    if (!std::isnan(soll) && !std::isnan(leg)) o["legionellenschutz"] = soll >= leg - 0.5f;

    JsonObject today = o["today"].to<JsonObject>();
    const std::vector<String> r = dayRow(s_today);
    for (size_t i = 0; i < kDC; i++)
        if (i == 0) today["date"] = r[0];
        else if (i == 1) today["partial"] = r[1] == "1";
        else if (r[i].length()) today[kDailyCols[i]] = serialized(r[i]);
    if (s_today.firstSec) {
        char b[8];
        snprintf(b, sizeof(b), "%02lu:%02lu", (unsigned long)(s_today.firstSec / 3600),
                 (unsigned long)(s_today.firstSec / 60 % 60));
        today["since"] = b;
    }

    // Totals and lifetime COP (THZ counters, MWh).
    JsonObject tot = o["totals"].to<JsonObject>();
    const float qWw = val("WAERMEERTRAG_WW_SUMME_MWH"), elWw = val("EL_ENERGIEAUFNAHME_WW_SUMME_MWH"),
                qHz = val("WAERMEERTRAG_HEIZ_SUMME_MWH"), elHz = val("EL_ENERGIEAUFNAHME_HEIZ_SUMME_MWH");
    put(tot, "cop_ww_gesamt", ratio(qWw, elWw, 0.001f), 2);
    put(tot, "cop_heiz_gesamt", ratio(qHz, elHz, 0.001f), 2);
    put(tot, "lueftung_kwh_heute", s_today.lueftungWh / 1000.0, 3);
    put(tot, "nhz_kwh_heute", s_today.nhzWh / 1000.0, 3);
}

void historyJson(Print& sink, uint32_t hours) {
    const uint32_t span = std::min<uint32_t>(hours ? hours : 24, 24) * 3600, now = nowSec();
    const uint32_t from = now > span ? now - span : 0;
    bool curOpen;
    uint32_t curT;
    float cur[kN];
    {
        core::Lock lock;
        curOpen = s_curOpen && s_cur.t >= from;
        curT = s_cur.t;
        for (size_t i = 0; i < kN; i++) cur[i] = s_cnt[i] ? float(s_sum[i] / s_cnt[i]) : NAN;
    }
    Out out{sink};
    out += "{\"bucket_s\":";
    out += kBucketS;
    out += ",\"clock\":\"";
    out += clockValid() ? "epoch" : "uptime";
    out += "\",\"cols\":[\"time\"";
    for (const char* k : kSeries) {
        out += ",\"";
        out += k;
        out += '"';
    }
    out += "],\"rows\":[";
    bool first = true;
    File f = openShared("/history.csv", true);
    if (f) {
        const String header = f.readStringUntil('\n');
        const std::vector<String> cols = splitCsv(header);
        std::vector<int> map(cols.size(), -1);  // file column -> series index (files may predate a series)
        for (size_t c = 1; c < cols.size(); c++) {
            String name = cols[c];
            name.trim();
            for (size_t i = 0; i < kN; i++)
                if (name == kSeries[i]) map[c] = i;
        }
        const size_t tail = 300 * 300;  // ~24 h of rows; older ones are skipped without parsing
        if (f.size() > tail) {
            f.seek(f.size() - tail);
            f.readStringUntil('\n');  // partial row
        }
        String vals[kN];
        while (f.available()) {
            String line = f.readStringUntil('\n');
            line.trim();
            if (line.isEmpty()) continue;
            const uint32_t t = strtoul(line.c_str(), nullptr, 10);
            if (t < from) continue;
            const std::vector<String> v = splitCsv(line);
            for (auto& x : vals) x = "";
            for (size_t c = 1; c < v.size() && c < map.size(); c++)
                if (map[c] >= 0) vals[map[c]] = v[c];
            if (!first) out += ',';
            first = false;
            out += '[';
            out += t;
            for (size_t i = 0; i < kN; i++) {
                out += ',';
                out += vals[i].length() ? vals[i].c_str() : "null";
            }
            out += ']';
        }
        f.close();
    }
    if (curOpen) {  // the running bucket
        if (!first) out += ',';
        out += '[';
        out += curT;
        for (size_t i = 0; i < kN; i++) {
            out += ',';
            appendNum(out, cur[i]);
        }
        out += ']';
    }
    out += "]}";
}

void dailyJson(Print& sink, uint32_t days) {
    String todayDate;
    std::vector<String> todayRow;
    {
        core::Lock lock;
        todayDate = s_today.date;
        if (todayDate.length()) todayRow = dayRow(s_today);
    }
    Out out{sink};
    out += "{\"cols\":[";
    for (size_t i = 0; i < kDC; i++) {
        if (i) out += ',';
        out += '"';
        out += kDailyCols[i];
        out += '"';
    }
    out += "],\"rows\":[";
    bool first = true;
    auto emit = [&](const std::vector<String>& r) {
        if (!first) out += ',';
        first = false;
        out += '[';
        for (size_t i = 0; i < kDC; i++) {
            if (i) out += ',';
            const String empty;
            const String& v = i < r.size() ? r[i] : empty;
            if (i == 0) {
                out += '"';
                out += v;
                out += '"';
            } else {
                out += v.length() ? v.c_str() : "null";
            }
        }
        out += ']';
    };
    // Finished days straight from the card: count, skip the older ones, stream the rest.
    File f = openShared("/daily.csv", false);
    if (f) {
        size_t n = 0;
        f.readStringUntil('\n');  // header
        while (f.available())
            if (f.readStringUntil('\n').length() > 1) n++;
        const size_t start = days && n + 1 > days ? n + 1 - days : 0;
        f.seek(0);
        f.readStringUntil('\n');
        for (size_t i = 0; f.available();) {
            String line = f.readStringUntil('\n');
            line.trim();
            if (line.isEmpty()) continue;
            if (i++ >= start) emit(splitCsv(line));
        }
        f.close();
    }
    if (todayDate.length()) emit(todayRow);
    out += "],\"today\":\"";
    out += todayDate;
    out += "\"}";
}

}  // namespace metrics
