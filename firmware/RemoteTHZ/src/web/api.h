// Operations behind the web UI (/api/*).
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

#include <vector>

namespace api {

void overview(JsonObject o);
void entities(JsonArray a, const String& query, bool writableOnly);
void entities(Print& out, const String& query, bool writableOnly);  // {"entities":[...]} streamed
bool entity(JsonObject o, const String& id, String& err);  // includes history
bool setEntity(const String& id, const String& value, String& err);
// Sends a read request and waits up to timeoutMs for the answer.
bool readProperty(const String& node, const String& prop, uint32_t timeoutMs, JsonObject out, String& err);
void frames(JsonArray a, int n, const String& node, const String& prop);
void properties(JsonArray a, bool seenOnly, const String& query);
void bus(JsonObject o);
void logStatus(JsonObject o);
bool logStart(const String& mode, const String& node, const String& prop, bool changesOnly, String& err);
void logStop();
void files(JsonArray a);
void files(Print& out);  // {"files":[...]} streamed, unsorted
bool readFile(const String& name, uint32_t offset, uint32_t length, JsonObject out, String& err);
bool deleteFile(const String& name, String& err);
int deleteAllLogs(uint64_t& bytes);  // all log files except the running session
bool sendRaw(const String& hex, String& err);  // 7 bytes, like upstream's can_send_raw_data
void models(JsonArray a);
bool setModel(const String& key, String& err);
bool refreshAll(String& err);
// Writes to the heat pump. Interface mode always reads (polls every value);
// writes (set_entity, apply_preset, raw frames) are locked at every start and
// only unlocked on explicit request.
bool writesUnlocked();
bool setWritesUnlocked(bool unlocked, String& err);

// Helpers: node by name ("Kessel") or CAN id ("0x180"); property by name or id.
int parseNode(const String& s);
int parseProp(const String& s);  // -1 if invalid

}  // namespace api
