// Glue shared by both modes: settings, model selection and the frame pump
// (CAN queue -> Store -> SD log).
#pragma once
#include <Arduino.h>

#include "../thz/entity.h"
#include "../thz/models_gen.h"

namespace core {

struct Settings {
    String model = "thz5_5_eco";
    String ssid;
    String pass;
    uint8_t lastMode = 0;  // 0 none, 1 logging, 2 interface
    String site;           // dashboard history/daily files; "" = WiFi name
    uint16_t canId = 0x6a2;  // the probe's own CAN id in WiFi mode (web Device tab)
};

Settings& settings();
void loadSettings();
void saveSettings();

// Passwords of every WiFi network joined, persisted in flash.
bool wifiPassword(const String& ssid, String& pass);  // false if none saved
void saveWifiPassword(const String& ssid, const String& pass);
void forgetWifiPassword(const String& ssid);

const thz::ModelDef* modelByKey(const String& key);
void applyModel();  // sets the store's model from settings().model

// Drain received frames into the store and the SD log. Returns frames handled.
size_t pump(size_t maxFrames = 64);

// One lock for the shared state (store, poller, logs, presets, metrics): the
// main loop holds it while it works, web handlers (own task) while they build
// their answer. Recursive, so nested API calls are fine.
void lock();
void unlock();
struct Lock {
    Lock() { lock(); }
    ~Lock() { unlock(); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

// Pump until a value for (node, prop) newer than `since` arrives or timeout.
bool waitForValue(thz::Node node, uint16_t prop, uint32_t since, uint32_t timeoutMs);

String header();  // log/session header: model, firmware, bitrate
extern const char* kVersion;

}  // namespace core
