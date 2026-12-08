// Heat-pump faults: the current error code (FEHLERMELDUNG, Kessel 0x0001),
// what it means, what to check, plus service/filter warnings from the status
// word and a fault history recorded by the probe.
//
// The THZ reports only its *current* fault over CAN (error number N is sent
// as N * 256); its internal fault memory is not in the known CAN tables. So
// the probe keeps its own history: every change of the code is appended to
// /faults.csv on the SD card (epoch, uptime, site, event, raw, code, name).
//
// Code names follow the Tecalor THZ commissioning manual (Meldungsliste, as
// used by upstream wp_core). The explanations are general guidance, not the
// manufacturer's text: refrigerant work needs a certified technician.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

namespace faults {

struct Info {
    uint8_t code;
    const char* name;     // German name as shown by the heat pump / upstream
    const char* area;     // sensor, refrigerant, water, air, dhw, electronics
    const char* meaning;  // what it means
    const char* check;    // what to check first
};

const Info* lookup(uint8_t code);
const Info* table(size_t& count);

// Current state. has=false until the heat pump answered once.
struct Current {
    bool has = false;
    uint16_t raw = 0;
    uint8_t code = 0;     // raw >> 8
    uint32_t sinceMs = 0;
    int64_t sinceEpoch = 0;  // 0 if the clock was not set
};
Current current();
bool active();             // a fault code other than 0 is present
String shortLabel();       // "OK", "E13 Kaeltemittelmangel", "--"

void reset();  // at each mode start: history is reloaded from the card, current fault unknown
void setSite(const String& site);  // tagged into history rows
// Watches the store, requests FEHLERMELDUNG every 60 s when the poller runs
// (never in listen-only Logging mode), records changes. Call from the mode loops.
void tick();
void readNow();            // request the code now (Interface mode only)

void toJson(JsonObject o, size_t historyRows = 50);  // current, warnings, history
void tableJson(JsonArray a);                          // full code reference
void tableJson(Print& out);  // same, streamed one code at a time
void clearHistory();

}  // namespace faults
