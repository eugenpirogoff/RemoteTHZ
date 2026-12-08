// Presets: a named set of heat-pump settings that can be applied as a whole.
//
// JSON format (built-in from presets/*.json, or /presets/<name>.json on SD):
//   {"name", "model", "created", "source", "note",
//    "settings": {"STEIGUNG_HK1": "0.3", ...},   writable entities, applied
//    "values":   {"AUSSENTEMP": "8.5", ...},     read-only, reference only
//    "raw":      {"STEIGUNG_HK1": 30, ...},      raw bus values (captures only)
//    "missing", "not_restorable": [...]}          no answer / writable but kept as reference
//
// Capture reads every entity of the model and stores all of them; apply
// writes only settings, never values. A setting off the entity's step (set by
// a service tool, e.g. 44.3 with 0.5 steps) is restored from its exact raw
// value if that raw value decodes to the stored text and lies within the
// limits. A setting that cannot be written back (e.g. a mode decoded as
// "Unknown") goes to "values" and is listed in "not_restorable".
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

namespace presets {

bool validName(const String& name);  // letters, digits, . _ -, max 40

void list(JsonArray out);
bool get(const String& name, JsonDocument& doc, String& err);
bool remove(const String& name, String& err);           // SD presets only
bool importJson(const String& json, String& err);        // validates, stores on SD

// Compares a preset with the heat pump's current values (raw, exact).
bool diff(const String& name, JsonObject out, String& err);

// Validates every setting first; writes nothing if one is invalid or the
// model differs. onlyChanged skips settings that already match.
bool apply(const String& name, bool onlyChanged, JsonObject out, String& err);

// Reads all entities (Interface mode), then saves them as preset `name`.
bool startCapture(const String& name, const String& note, String& err);
void captureStatus(JsonObject o);
bool capturing();  // a capture is reading the heat pump
// Progress of the last apply: state idle|writing|confirming|done|timeout,
// total, sent, confirmed (read back with the new value), failed, percent,
// and the settings still unconfirmed.
void applyStatus(JsonObject o);
// One short line for the device screen while a capture or an apply runs
// ("Capture 87/139 63%", "Apply 12/46 26%"); empty otherwise.
String progressLine();
void tick();  // drives a running capture; call from the Interface loop

}  // namespace presets
