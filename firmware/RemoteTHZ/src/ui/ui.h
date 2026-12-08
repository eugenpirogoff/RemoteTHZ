// Cardputer ADV screen (240x135) and keyboard helpers.
// Keys: ';' up, '.' down, ',' left, '/' right (the arrow keys), Enter select,
// '`' (esc) back, Tab next page.
#pragma once
#include <M5Cardputer.h>

#include <vector>

namespace ui {

struct Key {
    bool any = false;
    bool up = false, down = false, left = false, right = false;
    bool enter = false, esc = false, tab = false, del = false;
    char ch = 0;  // printable character (text input)
};

void begin();
M5Canvas& canvas();
void push();
Key poll();  // non-blocking; one key event per call

// Colors (RGB565)
constexpr uint16_t kBg = 0x0000;
constexpr uint16_t kFg = 0xFFFF;
constexpr uint16_t kDim = 0x8C51;
constexpr uint16_t kAccent = 0x5D7F;  // light blue
constexpr uint16_t kOk = 0x4EEC;
constexpr uint16_t kWarn = 0xFE60;
constexpr uint16_t kErr = 0xF9C6;
constexpr uint16_t kSel = 0x2A69;

// Title left; right side: recording dot (rec), `right` (e.g. bus state), battery.
void header(const char* title, const char* right = nullptr, uint16_t rightColor = kDim, bool rec = false);
// Text at (x, y) within avail px: drawn as is if it fits, otherwise it scrolls
// through (marquee, 1.5 s pause at the start). Redraw often for a smooth scroll.
void drawScrolling(const String& text, int x, int y, int avail);
void footer(const char* text);

// Returns the selected index, or -1 on esc. With countdownSec > 0 the
// preselected entry is chosen automatically unless a key is pressed.
int menu(const char* title, const std::vector<String>& items, int selected = 0, int countdownSec = 0,
         const char* footerText = nullptr);

// Single-line text entry. Returns false on esc.
bool textInput(const char* title, const char* prompt, String& value, bool mask);

void message(const char* title, const String& text, uint16_t color = kFg);
bool confirm(const char* title, const String& text);

}  // namespace ui
