#pragma once
#include <Arduino.h>

namespace modes {

enum class Start { Interface, Logging, Model };

// Boot screen: scans WiFi and lists the networks. Enter on a network asks
// for its password and connects; "No WiFi" (or `) means listen-only logging.
// autoResume (after a power cut) preselects the last choice with a countdown.
// apInfo is "ssid\npassword" when the own hotspot was chosen.
Start chooseStart(bool autoResume, String& apInfo);

void runLogging();                         // blocks until the user leaves the mode
void runInterface(const String& apInfo);   // network is up; blocks until the user leaves
}  // namespace modes
