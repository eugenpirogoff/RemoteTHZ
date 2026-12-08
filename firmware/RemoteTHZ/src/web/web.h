#pragma once
#include <Arduino.h>

namespace web {
void begin(const String& token);
void end();
uint32_t requests();
}  // namespace web
