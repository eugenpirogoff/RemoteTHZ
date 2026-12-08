// Standalone replacement for what Home Assistant adds on top of the THZ
// values on the home dashboard: derived values (total power, NHZ power,
// modulation, COP, legionella run), energy integrals (ventilation, NHZ),
// 24 h history in 5-minute averages and one row per day (energy, heat, COP,
// degree days, kWh per degree day).
//
// Files (per site, so houses do not mix): /sites/<site>/history.csv and
// /sites/<site>/daily.csv. The site defaults to the WiFi name.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

namespace metrics {

void setSite(const String& site);  // switches files, reloads history/daily
String site();
void tick();   // sample, integrate, roll buckets and days; call from the mode loops
void flush();  // persist the day in progress (call when leaving the mode)

void dashboard(JsonObject o);                // live, today, totals, derived flags
// JSON text, built directly (thousands of numbers would not fit a JsonDocument):
//   {"bucket_s":300,"clock":"epoch","t":[...],"series":{"KEY":[...]}}
// keys: comma list of series ("" = all); step: average n buckets per point.
String historyJson(uint32_t hours, const String& keys, uint32_t step);
void historyJson(Print& out, uint32_t hours, const String& keys, uint32_t step);
//   {"cols":["date","partial",...],"rows":[["2026-12-08",0,...],...],"today":"2026-12-08"}
// Finished days plus today; days = how many rows at most (0 = all).
String dailyJson(uint32_t days);
void dailyJson(Print& out, uint32_t days);

}  // namespace metrics
