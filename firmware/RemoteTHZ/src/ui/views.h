// Screen pages shared by Logging and Interface mode. Each draws below the
// header (y >= 20) and above the footer.
#pragma once
#include <Arduino.h>

namespace views {

void summary();             // per-node message counts, rates, unknowns
void values();              // key heat-pump values + status bits
void props(int scroll);     // properties seen on the bus, most frequent first
void faultsPage(int scroll);  // current fault with explanation, warnings, recorded history
int propsCount();

// Bus state indicator text/color for the header ("23 f/s").
String busBadge(uint16_t& color);
// Is the heat pump answering? "answering", "last answer 40 s ago", "no traffic, check cable"
String heatPumpStatus(uint16_t& color);
// "Label   value" status row (value at x 52; a value too long for the row scrolls through).
void row(const char* label, const String& value, uint16_t color, int y);
float frameRate();          // frames per second over the last few seconds
void tickRate();

}  // namespace views
