// Wall clock for file names and log time stamps. Interface mode sets it from
// NTP (or the browser); if the board has a battery-backed RTC, the time is
// kept there (UTC) so Logging mode without WiFi still knows the date.
#pragma once
#include <Arduino.h>

namespace rtclock {

void begin();       // time zone (CET/CEST) + system time from the RTC if it holds a sane date
bool valid();       // system time is a real date (not 1970)
bool hasRtc();
const char* source();  // "rtc", "ntp/browser" or "none"
void tick();        // copies a valid system time to the RTC (once, then hourly)

}  // namespace rtclock
