// setup()/loop() live here, not in the .ino: arduino-cli's prototype
// generation is skipped when the sketch file has no functions.
#include <Arduino.h>

#include "app/core.h"
#include "hw/rtclock.h"
#include "modes/modes.h"
#include "thz/store.h"
#include "ui/ui.h"

void setup() {
    Serial.begin(115200);  // USB CDC: logs and the SHOT screenshot command
    ui::begin();
    rtclock::begin();  // after M5 init: reads the RTC if the board has one
    core::loadSettings();
    core::applyModel();
}

void loop() {
    auto& s = core::settings();
    String apInfo;
    // lastMode != 0 only after a power cut in a mode: resume it on its own.
    const modes::Start choice = modes::chooseStart(s.lastMode != 0, apInfo);

    if (choice == modes::Start::Model) {
        const auto* model = thz::Store::get().model();
        std::vector<String> models;
        int cur = 0;
        for (size_t i = 0; i < std::size(thz::gen::kModels); i++) {
            const auto& m = thz::gen::kModels[i];
            models.push_back(String(m.label) + "  (" + m.entity_count + ")");
            if (model == &m) cur = i;
        }
        const int m = ui::menu("Heat pump model", models, cur);
        if (m >= 0) {
            s.model = thz::gen::kModels[m].key;
            core::saveSettings();
            core::applyModel();
        }
        return;
    }

    const bool logging = choice == modes::Start::Logging;
    s.lastMode = logging ? 1 : 2;
    core::saveSettings();
    if (logging) modes::runLogging();
    else modes::runInterface(apInfo);
    // Leaving a mode on purpose disables the automatic restart.
    s.lastMode = 0;
    core::saveSettings();
}
