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
// These three read the SD card without the shared lock (they take it briefly
// themselves), so the web server streams them straight to the socket.
// Last `hours` (max 24) of 5-min buckets:
//   {"bucket_s":300,"clock":"epoch","cols":["time",...],"rows":[[t,v...],...]}
void historyJson(Print& out, uint32_t hours);
//   {"cols":["date","partial",...],"rows":[["2026-12-08",0,...],...],"today":"2026-12-08"}
// Finished days plus today; days = how many rows at most (0 = all).
void dailyJson(Print& out, uint32_t days);
// Operating state changes with their likely reason, from states.csv:
//   {"from":t0,"now":t1,"rows":[[t,"HEIZEN","0","Vorrang Warmwasser ..."],...]}
// The first rows (t = from, no reason) give each state when the window opens.
void statesJson(Print& out, uint32_t hours);

}  // namespace metrics
