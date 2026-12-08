// Logging mode: listen-only CAN, every frame to microSD (raw + decoded),
// summaries on screen. No WiFi, no transmissions.
#include "modes.h"

#include <WiFi.h>

#include "../app/core.h"
#include "../hw/can_bus.h"
#include "../hw/sdlog.h"
#include "../thz/faults.h"
#include "../thz/store.h"
#include "../ui/ui.h"
#include "../ui/views.h"

namespace modes {

void runLogging() {
    WiFi.mode(WIFI_OFF);
    thz::Store::get().clear();

    if (!sdlog::mount()) {
        if (!ui::confirm("Logging", "No SD card found.\nContinue without recording?")) return;
    }
    if (!canbus::begin(true)) {
        ui::message("Logging", "CAN driver failed to start\n(Port A, 20 kbit/s)", ui::kErr);
        delay(3000);
        return;
    }
    faults::reset();
    faults::setSite(core::settings().site.length() ? core::settings().site : String("logging"));
    bool recording = sdlog::mounted() && sdlog::start(sdlog::Mode::Both, sdlog::Filter{}, core::header() + " mode=logging listen_only");

    static const char* kPages[] = {"Status", "Values", "Faults", "Summary", "Properties"};
    int page = 0, scroll = 0;
    uint32_t lastDraw = 0;
    while (true) {
        core::pump(128);
        faults::tick();  // listen-only: records codes other devices ask for
        views::tickRate();

        ui::Key k = ui::poll();
        if (k.ch == ';') k.up = true;
        if (k.ch == '.') k.down = true;
        if (k.ch == '`' || k.esc) {
            if (ui::confirm("Stop logging", recording ? "Stop recording\nand close the files?" : "Back to the menu?"))
                break;
            lastDraw = 0;
        }
        if (k.tab || k.right || k.ch == '/') {
            page = (page + 1) % 5;
            scroll = 0;
        }
        if (k.left || k.ch == ',') {
            page = (page + 4) % 5;
            scroll = 0;
        }
        if (k.up && scroll > 0) scroll--;
        if (k.down) scroll++;
        if (k.ch == 'r' && sdlog::mounted()) {  // start a new file
            recording = sdlog::start(sdlog::Mode::Both, sdlog::Filter{}, core::header() + " mode=logging listen_only");
        }

        if (millis() - lastDraw < (page == 0 ? 60u : 250u)) continue;  // status page: smooth scrolling
        lastDraw = millis();
        auto& c = ui::canvas();
        c.fillScreen(ui::kBg);
        uint16_t badgeColor;
        const String badge = views::busBadge(badgeColor);
        ui::header("RemoteTHZ", badge.c_str(), badgeColor, recording);
        switch (page) {
            case 0: {  // status instead of every single message
                using views::row;
                row("Mode", "logging only, no WiFi", ui::kFg, 22);
                uint16_t hpColor;
                const String hp = views::heatPumpStatus(hpColor);
                row("THZ", hp, hpColor, 37);
                const auto bus = canbus::stats();
                row("CAN", String(views::frameRate(), 1) + " f/s  " + thz::Store::get().frames + " frames", ui::kFg, 52);
                if (recording) {
                    row("SD", "recording  " + String(sdlog::bytesWritten() / 1024) + " kB  " +
                                  String(uint32_t((sdlog::totalBytes() - sdlog::usedBytes()) >> 20)) + " MB free",
                        ui::kOk, 67);
                    row("File", sdlog::currentName(), ui::kFg, 82);
                } else {
                    row("SD", sdlog::mounted() ? "not recording (r = start)" : "no card, not recording", ui::kWarn, 67);
                }
                c.setTextColor(bus.bus_errors ? ui::kWarn : ui::kDim);
                c.setFont(&fonts::DejaVu9);
                c.drawString("bus errors " + String(bus.bus_errors) + "   listen-only, never transmits", 4, 106);
                c.setFont(&fonts::DejaVu12);
                break;
            }
            case 1: views::values(); break;
            case 2: views::faultsPage(scroll); break;
            case 3: views::summary(); break;
            case 4: views::props(scroll); break;
        }
        char foot[64];
        snprintf(foot, sizeof(foot), "%d/5 %s  %s", page + 1, kPages[page],
                 page == 0 ? "r new file  Tab  ` stop" : (page == 2 || page == 4) ? "; . scroll  Tab" : " Tab  ` stop");
        if (page != 3) ui::footer(foot);  // the summary uses the full height
        ui::push();
    }
    sdlog::stop();
    canbus::end();
}

}  // namespace modes
