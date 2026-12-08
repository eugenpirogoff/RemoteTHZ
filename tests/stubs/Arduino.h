// Host stub: the only Arduino API the store uses.
#pragma once
#include <cstdint>
inline uint32_t g_hostMillis = 1000;
inline uint32_t millis() { return g_hostMillis; }
