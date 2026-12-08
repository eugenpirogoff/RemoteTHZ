#include "battery.h"

#include <M5Cardputer.h>

namespace battery {

static float s_mv = 0;
static int s_lastMv = 0;
static uint32_t s_last = 0, s_lastTrend = 0;
static bool s_rising = false;

// Li-ion open-circuit curve, 1S (mV -> %).
static int toPercent(float mv) {
    static const int kMv[] = {3300, 3500, 3600, 3700, 3750, 3800, 3850, 3900, 4000, 4100, 4180};
    static const int kPct[] = {0, 5, 10, 20, 30, 40, 50, 60, 75, 90, 100};
    if (mv <= kMv[0]) return 0;
    for (size_t i = 1; i < std::size(kMv); i++)
        if (mv <= kMv[i]) return kPct[i - 1] + int((mv - kMv[i - 1]) * (kPct[i] - kPct[i - 1]) / (kMv[i] - kMv[i - 1]));
    return 100;
}

void tick() {
    const uint32_t now = millis();
    if (s_last && now - s_last < 5000) return;
    s_last = now;
    const int mv = M5.Power.getBatteryVoltage();
    if (mv <= 0) return;
    s_mv = s_mv <= 0 ? mv : s_mv * 0.8f + mv * 0.2f;  // the ADC is noisy
    if (now - s_lastTrend >= 60000) {
        s_rising = s_lastMv && int(s_mv) > s_lastMv + 5;
        s_lastMv = int(s_mv);
        s_lastTrend = now;
    }
}

int percent() { return s_mv > 0 ? toPercent(s_mv) : -1; }
int millivolts() { return int(s_mv); }
bool charging() { return s_rising || s_mv > 4200; }

}  // namespace battery
