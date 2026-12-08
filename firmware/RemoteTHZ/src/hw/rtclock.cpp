#include "rtclock.h"

#include <M5Unified.h>
#include <sys/time.h>
#include <time.h>

namespace rtclock {

static const char* s_source = "none";
static uint32_t s_lastSave = 0;
static bool s_saved = false;

bool valid() { return time(nullptr) > 1700000000; }
bool hasRtc() { return M5.Rtc.isEnabled(); }
const char* source() { return valid() && !strcmp(s_source, "none") ? "ntp/browser" : s_source; }

// Days since 1970-01-01 of a civil date (proleptic Gregorian), H. Hinnant's algorithm.
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return int64_t(era) * 146097 + int64_t(doe) - 719468;
}

void begin() {
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    Serial.printf("rtc %s\n", hasRtc() ? "found" : "none");
    if (!hasRtc() || valid()) return;
    m5::rtc_datetime_t dt;
    if (!M5.Rtc.getDateTime(&dt) || !dt.date.isValid() || !dt.time.isValid() || dt.date.year < 2024) return;
    const int64_t epoch = daysFromCivil(dt.date.year, dt.date.month, dt.date.date) * 86400 + dt.time.hours * 3600 +
                          dt.time.minutes * 60 + dt.time.seconds;
    timeval tv{static_cast<time_t>(epoch), 0};
    settimeofday(&tv, nullptr);
    s_source = "rtc";
    s_saved = true;  // no need to write back what we just read
    s_lastSave = millis();
}

void tick() {
    if (!hasRtc() || !valid()) return;
    if (s_saved && millis() - s_lastSave < 3600000UL) return;
    const time_t now = time(nullptr);
    tm utc;
    gmtime_r(&now, &utc);
    M5.Rtc.setDateTime(&utc);
    s_saved = true;
    s_lastSave = millis();
}

}  // namespace rtclock
