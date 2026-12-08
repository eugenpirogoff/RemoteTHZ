// Interface mode: WiFi (scan + password on the keyboard, or own hotspot),
// active CAN polling with client id 0x6a2, web UI.
#include <ESPmDNS.h>
#include <WiFi.h>
#include <esp_random.h>

#include <algorithm>

#include "../app/core.h"
#include "../app/metrics.h"
#include "../thz/faults.h"
#include "../web/api.h"
#include "../app/presets.h"
#include "../hw/can_bus.h"
#include "../hw/rtclock.h"
#include "../hw/sdlog.h"
#include "../thz/poller.h"
#include "../thz/store.h"
#include "../ui/ui.h"
#include "../ui/views.h"
#include "../web/web.h"
#include "modes.h"

namespace modes {

static String randomString(size_t n, const char* alphabet) {
    String s;
    const size_t len = strlen(alphabet);
    for (size_t i = 0; i < n; i++) s += alphabet[esp_random() % len];
    return s;
}

static bool connectSta(const String& ssid, const String& pass) {
    WiFi.mode(WIFI_STA);
    WiFi.setHostname("remotethz");
    WiFi.begin(ssid.c_str(), pass.c_str());
    const uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
        ui::message("WiFi", String("Connecting to\n") + ssid + "\n" + String((millis() - start) / 1000) + " s");
        ui::Key k = ui::poll();
        if (k.ch == '`' || k.esc) break;
        delay(200);
    }
    if (WiFi.status() == WL_CONNECTED) return true;
    WiFi.disconnect(true);
    return false;
}

static String startHotspot() {
    const String ssid = "RemoteTHZ-" + randomString(4, "ABCDEFGHJKLMNPQRSTUVWXYZ23456789");
    const String pass = randomString(10, "abcdefghijkmnpqrstuvwxyz23456789");
    WiFi.mode(WIFI_AP);
    WiFi.softAP(ssid.c_str(), pass.c_str());
    return ssid + "\n" + pass;
}

struct Net {
    String ssid;
    int rssi;
    bool open;
};

static std::vector<Net> scan() {
    ui::message("RemoteTHZ", "Scanning WiFi ...");
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    std::vector<Net> nets;
    const int n = WiFi.scanNetworks();
    for (int i = 0; i < n; i++) {
        const String s = WiFi.SSID(i);
        if (s.isEmpty()) continue;
        auto it = std::find_if(nets.begin(), nets.end(), [&](const Net& x) { return x.ssid == s; });
        if (it == nets.end()) nets.push_back({s, WiFi.RSSI(i), WiFi.encryptionType(i) == WIFI_AUTH_OPEN});
        else it->rssi = std::max(it->rssi, int(WiFi.RSSI(i)));
    }
    WiFi.scanDelete();
    std::sort(nets.begin(), nets.end(), [](const Net& a, const Net& b) { return a.rssi > b.rssi; });
    return nets;
}

Start chooseStart(bool autoResume, String& apInfo) {
    auto& st = core::settings();
    // After a power cut the router may still be booting: retry the saved
    // network a few times, then fall back to logging so no data is lost.
    int resumeTries = autoResume && st.lastMode == 2 && st.ssid.length() ? 4 : 0;
    while (true) {
        const std::vector<Net> nets = scan();
        std::vector<String> items;
        int savedIdx = -1;
        for (size_t i = 0; i < nets.size(); i++) {
            String dummy;
            const bool saved = core::wifiPassword(nets[i].ssid, dummy);
            if (nets[i].ssid == st.ssid) savedIdx = i;
            items.push_back(nets[i].ssid + "\t" + (saved ? "saved  " : "") + nets[i].rssi + (nets[i].open ? "" : " *"));
        }
        const int iRescan = items.size();
        items.push_back("Rescan");
        const int iLog = items.size();
        items.push_back("No WiFi: only log to SD");
        const int iAp = items.size();
        items.push_back("Own hotspot");
        const int iModel = items.size();
        const auto* model = thz::Store::get().model();
        items.push_back(String("Model: ") + (model ? model->label : "?"));

        int pre = savedIdx >= 0 ? savedIdx : 0;
        int countdown = 0;
        if (autoResume) {
            countdown = 10;
            if (st.lastMode == 1) pre = iLog;
            else if (savedIdx >= 0) pre = savedIdx;
            else if (resumeTries-- > 0) pre = iRescan;
            else pre = iLog;
        }
        const int sel = ui::menu("Choose WiFi", items, pre, countdown, "; . select  Enter ok  ` log only");
        const bool automatic = autoResume && sel == pre;
        if (sel != pre) autoResume = false;

        if (sel < 0 || sel == iLog) {
            WiFi.mode(WIFI_OFF);
            return Start::Logging;
        }
        if (sel == iRescan) continue;
        if (sel == iModel) {
            WiFi.mode(WIFI_OFF);
            return Start::Model;
        }
        if (sel == iAp) {
            apInfo = startHotspot();
            return Start::Interface;
        }

        const Net& net = nets[sel];
        String pass;
        if (!net.open) {
            const bool known = core::wifiPassword(net.ssid, pass);
            // Resuming on its own uses the saved password without asking.
            if (known && !automatic) {
                const int c = ui::menu(net.ssid.c_str(), {"Use saved password", "Re-enter password", "Forget password"});
                if (c < 0) continue;
                if (c == 2) {
                    core::forgetWifiPassword(net.ssid);
                    continue;
                }
                if (c == 1) pass = "";
            }
            if (!known || pass.isEmpty()) {
                if (automatic) {  // nothing saved: wait for the user
                    autoResume = false;
                    continue;
                }
                // Shown in clear text: easier to type on the small keyboard.
                if (!ui::textInput("WiFi password", net.ssid.c_str(), pass, false)) continue;
            }
        }
        if (connectSta(net.ssid, pass)) {
            st.ssid = net.ssid;
            st.pass = pass;
            core::saveSettings();
            if (!net.open) core::saveWifiPassword(net.ssid, pass);
            apInfo = "";
            return Start::Interface;
        }
        ui::message("WiFi", "Connection failed\n" + net.ssid, ui::kErr);
        delay(1500);
        if (automatic && resumeTries-- <= 0) {
            WiFi.mode(WIFI_OFF);
            return Start::Logging;
        }
    }
}

void runInterface(const String& apInfo) {
    WiFi.setSleep(false);  // no modem power save: every request answered at once (runs on USB)
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.cloudflare.com");
    MDNS.begin("remotethz");
    MDNS.addService("http", "tcp", 80);
    const String token = "123456";  // fixed by the owner's choice (was random per start)
    sdlog::mount();
    thz::Store::get().clear();
    // Reads every decodable value periodically (own CAN id 0x6a2). Writes stay
    // locked until unlocked explicitly (web header or key w).
    poller::allowWrites(false);
    poller::setClientCanId(core::settings().canId);  // web Device tab, default 0x6a2
    if (!canbus::begin(false)) {
        ui::message("Interface", "CAN driver failed to start\n(Port A, 20 kbit/s)", ui::kErr);
        delay(3000);
    }
    // Wait briefly for NTP so the log files carry wall-clock time.
    if (apInfo.isEmpty()) {
        const uint32_t t0 = millis();
        while (time(nullptr) < 1700000000 && millis() - t0 < 6000) {
            ui::message("Interface", "Getting time (NTP) ...");
            delay(200);
        }
    }
    // Always record in Interface mode: raw + decoded + values, nothing filtered.
    if (sdlog::mount()) {
        if (!sdlog::start(sdlog::Mode::Both, sdlog::Filter{}, core::header() + " mode=interface polling writes_locked")) {
            ui::message("SD card", "Cannot create log files", ui::kErr);
            delay(2000);
        }
    } else {
        ui::message("SD card", "No SD card found:\nweb only, nothing recorded", ui::kWarn);
        delay(2000);
    }
    const String netInfo = apInfo.length() ? "hotspot " + apInfo.substring(0, apInfo.indexOf('\n')) + " ip=" +
                                                 WiFi.softAPIP().toString()
                                           : "ssid=" + core::settings().ssid + " ip=" + WiFi.localIP().toString() +
                                                 " rssi=" + WiFi.RSSI();
    sdlog::event("wifi", netInfo);
    metrics::setSite(core::settings().site.length() ? core::settings().site
                     : apInfo.length()                ? String("hotspot")
                                                      : core::settings().ssid);
    faults::reset();
    faults::setSite(metrics::site());
    poller::start();
    web::begin(token);
    Serial.printf("web http://%s token %s\n", WiFi.localIP().toString().c_str(), token.c_str());
    wl_status_t lastWifi = WiFi.status();
    uint32_t lastWifiCheck = 0;

    const String ip = apInfo.length() ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
    static const char* kPages[] = {"Status", "Values", "Faults", "Summary"};
    int page = 0, scroll = 0;
    uint32_t lastDraw = 0;
    while (true) {
        delay(1);  // give WiFi and the web server task room; the loop itself never sleeps longer
        core::lock();  // shared state; released below for keys, dialogs and the SPI push
        poller::tick();
        core::pump(64);
        presets::tick();
        metrics::tick();
        faults::tick();
        rtclock::tick();  // keep a valid NTP/browser time in the RTC for Logging mode
        views::tickRate();
        static uint32_t lastHeapLog = 0;
        if (millis() - lastHeapLog > 10000) {  // serial diagnostics (USB): heap state
            lastHeapLog = millis();
            Serial.printf("heap free %u largest %u min %u\n", unsigned(ESP.getFreeHeap()), unsigned(ESP.getMaxAllocHeap()),
                          unsigned(ESP.getMinFreeHeap()));
        }

        if (apInfo.isEmpty() && millis() - lastWifiCheck > 1000) {
            lastWifiCheck = millis();
            const wl_status_t w = WiFi.status();
            if (w != lastWifi)
                sdlog::event("wifi", w == WL_CONNECTED ? "reconnected ip=" + WiFi.localIP().toString() +
                                                             " rssi=" + WiFi.RSSI()
                                                       : String("lost status=") + int(w));
            lastWifi = w;
        }
        core::unlock();  // the web server may work now (re-taken for drawing)

        ui::Key k = ui::poll();
        if (k.ch == '`' || k.esc) {
            if (ui::confirm("Stop interface", "Stop web server, polling\nand logging?")) break;
            lastDraw = 0;
        }
        if (k.ch == 'w') {  // lock / unlock writes
            const bool unlock = !api::writesUnlocked();
            if (ui::confirm(unlock ? "Unlock writes" : "Lock writes",
                            unlock ? "Allow writes to the\nheat pump (web UI)?" : "Lock writes again?\nReading continues")) {
                String err;
                bool ok;
                {
                    core::Lock lock;
                    ok = api::setWritesUnlocked(unlock, err);
                }
                if (!ok) {
                    ui::message("Writes", err, ui::kErr);
                    delay(2500);
                }
            }
            lastDraw = 0;
        }
        if (k.tab || k.right || k.ch == '/') page = (page + 1) % 4, scroll = 0;
        if (k.left || k.ch == ',') page = (page + 3) % 4, scroll = 0;
        if (k.ch == ';' && scroll > 0) scroll--;  // up arrow
        if (k.ch == '.') scroll++;                // down arrow

        if (millis() - lastDraw < (page == 0 ? 60u : 300u)) continue;  // status page: smooth scrolling
        lastDraw = millis();
        core::lock();  // drawing reads the store
        auto& c = ui::canvas();
        c.fillScreen(ui::kBg);
        // Header: may the probe write? (it always reads); the traffic itself is on the status page.
        const bool unlocked = api::writesUnlocked();
        ui::header("RemoteTHZ", unlocked ? "WRITES ON" : "READ ONLY", unlocked ? ui::kWarn : ui::kOk, sdlog::active());
        switch (page) {
            case 0: {  // status: what you need to connect, and whether things work
                using views::row;
                if (apInfo.length()) {  // own hotspot: name and its password
                    const int nl = apInfo.indexOf('\n');
                    row("WiFi", apInfo.substring(0, nl) + "  pw " + apInfo.substring(nl + 1), ui::kOk, 22);
                } else if (WiFi.status() == WL_CONNECTED) {
                    row("WiFi", core::settings().ssid + "  " + WiFi.RSSI(), ui::kOk, 22);
                } else {
                    row("WiFi", "lost, reconnecting..", ui::kErr, 22);
                }
                row("Open", "http://" + ip, ui::kAccent, 37);
                c.setTextColor(ui::kDim);
                c.drawString("Token", 4, 55);
                c.setFont(&fonts::DejaVu18);
                c.setTextColor(ui::kWarn);
                c.drawString(token, 52, 52);
                c.setFont(&fonts::DejaVu12);
                uint16_t hpColor;
                const String hp = views::heatPumpStatus(hpColor);
                row("THZ", hp, hpColor, 72);
                if (!sdlog::mounted()) {
                    row("SD", "no card, not recording", ui::kWarn, 87);
                } else if (sdlog::active()) {
                    row("SD", "recording  " + String(sdlog::bytesWritten() / 1024) + " kB", ui::kOk, 87);
                    row("File", sdlog::currentName(), ui::kFg, 102);
                } else {
                    row("SD", "not recording", ui::kDim, 87);
                }
                break;
            }
            case 1: views::values(); break;
            case 2: views::faultsPage(scroll); break;
            case 3: views::summary(); break;
        }
        if (page != 3)  // the summary uses the full height
        {
            const String job = presets::progressLine();  // preset capture / apply in progress
            if (job.length()) {
                c.setTextColor(ui::kWarn);
                c.setTextDatum(textdatum_t::bottom_left);
                c.drawString(job, 4, c.height() - 1);
                c.setTextDatum(textdatum_t::top_left);
            } else {
                ui::footer((String(page + 1) + "/4 " + kPages[page] + (page == 0 ? (api::writesUnlocked() ? "  w lock  Tab  ` stop" : "  w unlock  Tab  ` stop")
                                          : page == 2 ? "  ; . scroll  Tab" : "   Tab  ` stop")).c_str());
            }
        }
        core::unlock();
        ui::push();  // SPI transfer of the frame without holding the lock
    }

    web::end();  // first: no handler may run while the rest shuts down
    metrics::flush();
    poller::stop();
    sdlog::stop();
    canbus::end();
    MDNS.end();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

}  // namespace modes
