#include "sdlog.h"

#include <SD.h>
#include <ff.h>

#include <functional>
#include <SPI.h>
#include <sys/time.h>

#include "../thz/protocol.h"

namespace sdlog {

static constexpr int kSck = 40, kMiso = 39, kMosi = 14, kCs = 12;
static constexpr const char* kDir = "/thz";

// The ADV display owns SPI3 (HSPI), so the SD card goes on SPI2 (FSPI).
static SPIClass s_spi(FSPI);
static bool s_mounted = false;
static Mode s_mode = Mode::Off;
static Filter s_filter;
static File s_raw, s_csv, s_vals;
static String s_name;
static uint32_t s_bytes = 0, s_lines = 0, s_dropped = 0, s_lastFlush = 0;
static bool s_wallClock = false;
static uint32_t s_lastSnap = 0, s_lastStats = 0, s_lastHealth = 0;
static canbus::Stats s_prevStats;
static uint32_t s_prevFrames = 0;
static bool s_clockNoted = false;

static constexpr uint32_t kSnapMs = 10000, kStatsMs = 60000;

static void timestamp(int64_t t_us, char* out, size_t n);

const char* modeName(Mode m) {
    switch (m) {
        case Mode::Raw: return "raw";
        case Mode::Decoded: return "decoded";
        case Mode::Both: return "both";
        default: return "off";
    }
}

Mode modeFromName(const char* s) {
    if (!strcmp(s, "raw")) return Mode::Raw;
    if (!strcmp(s, "decoded")) return Mode::Decoded;
    if (!strcmp(s, "both")) return Mode::Both;
    return Mode::Off;
}

bool mount() {
    if (s_mounted) return true;
    // Without a card SD.begin takes a few hundred ms (under the shared lock):
    // try at most every 30 s.
    static uint32_t lastTry = 0;
    if (lastTry && millis() - lastTry < 30000) return false;
    lastTry = millis();
    s_spi.begin(kSck, kMiso, kMosi, kCs);
    s_mounted = SD.begin(kCs, s_spi, 25000000, "/sd", 8);
    if (s_mounted && !SD.exists(kDir)) SD.mkdir(kDir);
    return s_mounted;
}

bool mounted() { return s_mounted; }
uint64_t totalBytes() { return s_mounted ? SD.totalBytes() : 0; }
uint64_t usedBytes() { return s_mounted ? SD.usedBytes() : 0; }

// Every start gets new files: running number + local date and time of the
// start, e.g. 0019_2026-12-08_21-15. Without a clock just the number,
// e.g. 0019 (it keeps the files in order and unique either way).
static int s_maxIdx = -1;  // highest number used; the directory is scanned once
static String nextName() {
    if (s_maxIdx < 0) {
        s_maxIdx = 0;
        File dir = SD.open(kDir);
        bool isDir = false;
        for (String n = dir.getNextFileName(&isDir); n.length(); n = dir.getNextFileName(&isDir)) {
            const int slash = n.lastIndexOf('/');
            const int idx = atoi(n.c_str() + slash + 1);
            if (idx > s_maxIdx) s_maxIdx = idx;
        }
    }
    const int maxIdx = s_maxIdx++;
    char b[40];
    const time_t now = time(nullptr);
    if (now > 1700000000) {
        tm lt;
        localtime_r(&now, &lt);
        char when[24];
        strftime(when, sizeof(when), "%Y-%m-%d_%H-%M", &lt);
        snprintf(b, sizeof(b), "%04d_%s", maxIdx + 1, when);
    } else {
        snprintf(b, sizeof(b), "%04d", maxIdx + 1);  // no clock: the sequence number alone
    }
    return b;
}

static bool wallClockValid() {
    time_t now = time(nullptr);
    return now > 1700000000;  // set via NTP in Interface mode
}

bool start(Mode mode, const Filter& filter, const String& header) {
    stop();
    if (mode == Mode::Off || !mount()) return false;
    s_name = nextName();
    s_wallClock = wallClockValid();
    const String clock = s_wallClock ? "epoch" : "uptime";
    if (mode == Mode::Raw || mode == Mode::Both) {
        s_raw = SD.open(String(kDir) + "/" + s_name + ".log", FILE_WRITE);
        if (!s_raw) return false;
        s_raw.printf("# RemoteTHZ raw CAN log, candump format, clock=%s\n# %s\n", clock.c_str(), header.c_str());
    }
    if (mode == Mode::Decoded || mode == Mode::Both) {
        s_csv = SD.open(String(kDir) + "/" + s_name + ".csv", FILE_WRITE);
        if (!s_csv) {
            s_raw.close();
            return false;
        }
        s_csv.printf("# RemoteTHZ decoded CAN log, clock=%s\n# %s\n", clock.c_str(), header.c_str());
        s_csv.print("time,dir,can_id,sender,type,target,prop,name,raw,value\n");

        // Wide snapshot of the model's entities, one row every kSnapMs.
        s_vals = SD.open(String(kDir) + "/" + s_name + ".values.csv", FILE_WRITE);
        if (s_vals) {
            s_vals.printf("# RemoteTHZ entity snapshot every %lu s, clock=%s\n# %s\ntime",
                          (unsigned long)(kSnapMs / 1000), clock.c_str(), header.c_str());
            const auto& st = thz::Store::get();
            for (size_t i = 0; i < st.entityCount(); i++) {
                s_vals.print(',');
                s_vals.print(st.def(i).id);
            }
            s_vals.print('\n');
        }
    }
    s_mode = mode;
    s_filter = filter;
    s_bytes = s_lines = s_dropped = 0;
    s_lastFlush = s_lastHealth = millis();
    s_lastSnap = s_lastStats = millis();
    s_prevStats = canbus::stats();
    s_prevFrames = thz::Store::get().frames;
    s_clockNoted = s_wallClock;
    event("session", String("start ") + header + " files=" + s_name + " clock=" + clock);
    return true;
}

void stop() {
    if (active()) event("session", String("stop lines=") + s_lines + " bytes=" + s_bytes + " dropped=" + s_dropped);
    if (s_raw) s_raw.close();
    if (s_csv) s_csv.close();
    if (s_vals) s_vals.close();
    s_mode = Mode::Off;
}

bool active() { return s_mode != Mode::Off; }
Mode mode() { return s_mode; }
const Filter& filter() { return s_filter; }
String currentName() { return active() ? s_name : String(); }
uint32_t bytesWritten() { return s_bytes; }
uint32_t linesWritten() { return s_lines; }
uint32_t dropped() { return s_dropped; }

static void timestamp(int64_t t_us, char* out, size_t n) {
    int64_t t = t_us;
    if (s_wallClock) {
        timeval tv;
        gettimeofday(&tv, nullptr);
        const int64_t nowWall = int64_t(tv.tv_sec) * 1000000 + tv.tv_usec;
        t = nowWall - (esp_timer_get_time() - t_us);
    }
    snprintf(out, n, "%lld.%06lld", (long long)(t / 1000000), (long long)(t % 1000000));
}

static bool passes(const canbus::Frame& f, const thz::FrameResult& r) {
    if (f.tx && !s_filter.includeTx) return false;
    if (s_filter.node >= 0) {
        const uint16_t id = thz::nodeCanId(static_cast<thz::Node>(s_filter.node));
        if (!r.d.valid || (r.d.sender != id && r.d.target != id)) return false;
    }
    if (s_filter.prop && (!r.d.valid || r.d.prop != s_filter.prop)) return false;
    return true;
}

void log(const canbus::Frame& f, const thz::FrameResult& r) {
    if (!active() || !passes(f, r)) return;
    char ts[32];
    timestamp(f.t_us, ts, sizeof(ts));
    char line[192];
    if (s_raw) {
        char hex[17] = {0};
        for (int i = 0; i < f.len; i++) snprintf(hex + 2 * i, 3, "%02X", f.data[i]);
        const int n = snprintf(line, sizeof(line), "(%s) can0 %03lX#%s%s\n", ts, (unsigned long)f.id, hex,
                               f.tx ? " ; TX" : "");
        if (s_raw.write(reinterpret_cast<const uint8_t*>(line), n) != size_t(n)) s_dropped++;
        else s_bytes += n;
    }
    if (s_csv && r.d.valid) {
        const bool isValue = r.d.type != thz::MsgType::Read;
        if (!s_filter.changesOnly || (isValue && r.changed)) {
            const int sn = r.d.node;
            const int tn = thz::nodeFromCanId(r.d.target);
            const int n = snprintf(line, sizeof(line), "%s,%s,0x%03X,%s,%s,%s,0x%04X,%s,%u,%s\n", ts,
                                   f.tx ? "TX" : "RX", r.d.sender,
                                   sn >= 0 ? thz::nodeName(static_cast<thz::Node>(sn)) : "?",
                                   thz::msgTypeName(r.d.type),
                                   tn >= 0 ? thz::nodeName(static_cast<thz::Node>(tn)) : "?", r.d.prop,
                                   r.prop ? r.prop->name : "UNKNOWN", r.d.raw, isValue ? r.valueText.c_str() : "");
            if (s_csv.write(reinterpret_cast<const uint8_t*>(line), n) != size_t(n)) s_dropped++;
            else s_bytes += n;
        }
    }
    s_lines++;
}

static void writeOut(File& f, const char* buf, int n) {
    if (n <= 0) return;
    if (f.write(reinterpret_cast<const uint8_t*>(buf), n) != size_t(n)) s_dropped++;
    else s_bytes += n;
}

// Quotes a CSV field if needed.
static String csvField(const String& v) {
    if (v.indexOf(',') < 0 && v.indexOf('"') < 0 && v.indexOf('\n') < 0) return v;
    String q = v;
    q.replace("\"", "\"\"");
    q.replace("\n", " ");
    return "\"" + q + "\"";
}

void event(const char* name, const String& text) {
    if (!s_csv) return;
    char ts[32];
    timestamp(esp_timer_get_time(), ts, sizeof(ts));
    const String line = String(ts) + ",EV,,,event,,," + name + ",," + csvField(text) + "\n";
    writeOut(s_csv, line.c_str(), line.length());
    s_lines++;
}

static String statsText(const canbus::Stats& s) {
    return String("state=") + s.state + " rx=" + s.rx + " tx=" + s.tx + " tx_failed=" + s.tx_failed +
           " rx_missed=" + s.rx_missed + " rx_overrun=" + s.rx_overrun + " bus_errors=" + s.bus_errors +
           " arb_lost=" + s.arb_lost + " tec=" + s.tec + " rec=" + s.rec + (s.listen_only ? " listen_only" : "");
}

static void snapshot() {
    if (!s_vals) return;
    char ts[32];
    timestamp(esp_timer_get_time(), ts, sizeof(ts));
    String row = ts;
    const auto& st = thz::Store::get();
    for (size_t i = 0; i < st.entityCount(); i++) {
        row += ',';
        if (st.state(i).has) row += csvField(st.format(i).c_str());
    }
    row += '\n';
    writeOut(s_vals, row.c_str(), row.length());
}

void tick() {
    if (!active()) return;
    const uint32_t now = millis();

    // Bus health: log state changes and new error counts as they happen.
    if (now - s_lastHealth >= 1000) {
        s_lastHealth = now;
        const canbus::Stats cur = canbus::stats();
        const auto& p = s_prevStats;
        if (strcmp(cur.state, p.state) != 0 || cur.bus_errors != p.bus_errors || cur.rx_missed != p.rx_missed ||
            cur.rx_overrun != p.rx_overrun || cur.tx_failed != p.tx_failed || cur.arb_lost != p.arb_lost)
            event("bus", statsText(cur));
        s_prevStats = cur;

        // The clock of a session never changes; when NTP arrives later, note
        // the uptime -> epoch mapping so the file can be converted afterwards.
        if (!s_clockNoted && wallClockValid()) {
            s_clockNoted = true;
            timeval tv;
            gettimeofday(&tv, nullptr);
            char b[96];
            snprintf(b, sizeof(b), "ntp epoch=%ld.%06ld uptime=%.6f", (long)tv.tv_sec, (long)tv.tv_usec,
                     esp_timer_get_time() / 1e6);
            event("clock", b);
        }
    }

    if (now - s_lastStats >= kStatsMs) {
        const uint32_t frames = thz::Store::get().frames;
        const float rate = (frames - s_prevFrames) * 1000.0f / (now - s_lastStats);
        s_prevFrames = frames;
        s_lastStats = now;
        event("stats", statsText(canbus::stats()) + " frames=" + frames + " fps=" + String(rate, 2) +
                           " heap=" + ESP.getFreeHeap() + " lines=" + s_lines + " dropped=" + s_dropped);
    }

    if (now - s_lastSnap >= kSnapMs) {
        s_lastSnap = now;
        snapshot();
    }

    if (now - s_lastFlush >= 1000) {
        s_lastFlush = now;
        if (s_raw) s_raw.flush();
        if (s_csv) s_csv.flush();
        if (s_vals) s_vals.flush();
    }
}

void forEachFile(const std::function<void(const char* name, uint32_t size)>& fn) {
    if (!mount()) return;
    // FatFs directly: name and size come from the directory entry. Arduino's
    // openNextFile opens every file (slow with many files, and RAM per open).
    FF_DIR d;
    FILINFO fi;
    if (f_opendir(&d, (String("0:") + kDir).c_str()) == FR_OK) {
        while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
            if (!(fi.fattrib & AM_DIR)) fn(fi.fname, static_cast<uint32_t>(fi.fsize));
        f_closedir(&d);
        return;
    }
    File dir = SD.open(kDir);
    for (File f = dir.openNextFile(); f; f = dir.openNextFile())
        if (!f.isDirectory()) fn(f.name(), static_cast<uint32_t>(f.size()));
}

std::vector<FileInfo> list() {
    std::vector<FileInfo> out;
    forEachFile([&](const char* name, uint32_t size) { out.push_back({String(name), size}); });
    std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.name > b.name; });
    return out;
}

int removeAll(uint64_t* bytes) {
    if (!mount()) return 0;
    int n = 0;
    uint64_t freed = 0;
    for (const auto& f : list()) {
        if (active() && f.name.startsWith(s_name)) continue;  // in use
        if (SD.remove(String(kDir) + "/" + f.name)) {
            n++;
            freed += f.size;
        }
    }
    if (bytes) *bytes = freed;
    return n;
}

String path(const String& name) {
    // Only plain names like 0019_2026-12-08_21-15-03.values.csv, no path traversal.
    if (name.isEmpty() || name.length() > 64 || name.indexOf('/') >= 0 || name.indexOf("..") >= 0) return "";
    return String(kDir) + "/" + name;
}

bool remove(const String& name) {
    const String p = path(name);
    if (p.isEmpty() || !mount()) return false;
    if (active() && name.startsWith(s_name)) return false;  // in use
    return SD.remove(p);
}

}  // namespace sdlog
