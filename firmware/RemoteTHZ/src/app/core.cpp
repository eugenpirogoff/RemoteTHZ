#include "core.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <Preferences.h>

#include "../hw/can_bus.h"
#include "../hw/sdlog.h"
#include "../thz/poller.h"
#include "../thz/protocol.h"
#include "../thz/store.h"

namespace core {

const char* kVersion = "0.1.0";

static Settings s_settings;

Settings& settings() { return s_settings; }

void loadSettings() {
    Preferences p;
    p.begin("rthz", true);
    s_settings.model = p.getString("model", s_settings.model);
    s_settings.ssid = p.getString("ssid", "");
    s_settings.pass = p.getString("pass", "");
    s_settings.lastMode = p.getUChar("mode", 0);
    s_settings.site = p.getString("site", "");
    s_settings.canId = p.getUShort("canid", s_settings.canId);
    p.end();
}

void saveSettings() {
    Preferences p;
    p.begin("rthz", false);
    p.putString("model", s_settings.model);
    p.putString("ssid", s_settings.ssid);
    p.putString("pass", s_settings.pass);
    p.putUChar("mode", s_settings.lastMode);
    p.putString("site", s_settings.site);
    p.putUShort("canid", s_settings.canId);
    p.end();
}

// NVS keys are limited to 15 characters, so the key is a hash of the SSID
// and the value stores the SSID as well to rule out collisions.
static String wifiKey(const String& ssid) {
    uint32_t h = 2166136261u;  // FNV-1a
    for (size_t i = 0; i < ssid.length(); i++) h = (h ^ uint8_t(ssid[i])) * 16777619u;
    char k[12];
    snprintf(k, sizeof(k), "w%08lx", (unsigned long)h);
    return k;
}

bool wifiPassword(const String& ssid, String& pass) {
    Preferences p;
    if (!p.begin("rthzwifi", true)) return false;
    const String v = p.getString(wifiKey(ssid).c_str(), "");
    p.end();
    const int sep = v.indexOf('\x1f');
    if (sep < 0 || v.substring(0, sep) != ssid) {
        // Networks saved before per-network storage existed.
        if (ssid.length() && ssid == s_settings.ssid && s_settings.pass.length()) {
            pass = s_settings.pass;
            return true;
        }
        return false;
    }
    pass = v.substring(sep + 1);
    return true;
}

void saveWifiPassword(const String& ssid, const String& pass) {
    Preferences p;
    p.begin("rthzwifi", false);
    p.putString(wifiKey(ssid).c_str(), ssid + '\x1f' + pass);
    p.end();
}

void forgetWifiPassword(const String& ssid) {
    Preferences p;
    p.begin("rthzwifi", false);
    p.remove(wifiKey(ssid).c_str());
    p.end();
    if (ssid == s_settings.ssid) {
        s_settings.pass = "";
        saveSettings();
    }
}

const thz::ModelDef* modelByKey(const String& key) {
    for (const auto& m : thz::gen::kModels)
        if (key == m.key) return &m;
    return nullptr;
}

void applyModel() {
    const thz::ModelDef* m = modelByKey(s_settings.model);
    if (!m) m = &thz::gen::kModels[0];
    s_settings.model = m->key;
    thz::Store::get().setModel(m);
}

size_t pump(size_t maxFrames) {
    size_t n = 0;
    canbus::Frame f;
    while (n < maxFrames && canbus::pop(f, 0)) {
        if (!f.tx && f.id == poller::clientCanId()) poller::noteForeignClient();  // our id, but not us
        const thz::FrameResult r = thz::Store::get().onFrame(f);
        sdlog::log(f, r);
        n++;
    }
    canbus::tick();
    sdlog::tick();
    return n;
}

static SemaphoreHandle_t mutex() {
    static SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutex();  // thread-safe static init
    return m;
}
void lock() { xSemaphoreTakeRecursive(mutex(), portMAX_DELAY); }
void unlock() { xSemaphoreGiveRecursive(mutex()); }

bool waitForValue(thz::Node node, uint16_t prop, uint32_t since, uint32_t timeoutMs) {
    const uint32_t start = millis();
    const uint16_t sender = thz::nodeCanId(node);
    while (millis() - start < timeoutMs) {
        poller::tick();
        pump();
        thz::RawSeen seen;
        if (thz::Store::get().lastRaw(sender, prop, seen) && static_cast<int32_t>(seen.ts - since) >= 0) return true;
        // Called from a web handler holding the lock once: let the main loop
        // (display, other work) run while we wait for the answer.
        unlock();
        delay(5);
        lock();
    }
    return false;
}

String header() {
    const auto* m = thz::Store::get().model();
    return String("model=") + (m ? m->label : "?") + " firmware=RemoteTHZ " + kVersion + " bitrate=20000";
}

}  // namespace core
