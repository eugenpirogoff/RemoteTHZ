// Cardputer ADV battery (ADC on GPIO10 via M5Unified), smoothed.
#pragma once
#include <cstdint>

namespace battery {

void tick();          // samples every 5 s; called from ui::poll()
int percent();        // 0-100, -1 if unknown
int millivolts();     // smoothed, 0 if unknown
bool charging();      // voltage rising / on USB (best effort, no charger status pin)

}  // namespace battery
