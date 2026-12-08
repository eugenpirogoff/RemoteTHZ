#include "ui.h"

#include "../hw/battery.h"

namespace ui {

static M5Canvas* s_canvas = nullptr;

void begin() {
    auto cfg = M5.config();
    M5Cardputer.begin(cfg, true);
    // M5GFX >= 0.3 configures the Cardputer (ADV) panel as 240x135 landscape
    // at rotation 0; older versions start portrait and need rotation 1.
    if (M5Cardputer.Display.width() < M5Cardputer.Display.height()) M5Cardputer.Display.setRotation(1);
    Serial.printf("display %dx%d rotation %d board %d\n", M5Cardputer.Display.width(),
                  M5Cardputer.Display.height(), M5Cardputer.Display.getRotation(), int(M5.getBoard()));
    M5Cardputer.Display.setBrightness(160);
    s_canvas = new M5Canvas(&M5Cardputer.Display);
    s_canvas->setColorDepth(8);  // RGB332: 32 KB instead of 64 KB (no PSRAM on this board)
    s_canvas->createSprite(M5Cardputer.Display.width(), M5Cardputer.Display.height());
    s_canvas->setFont(&fonts::DejaVu12);
    s_canvas->setTextWrap(false);
}

M5Canvas& canvas() { return *s_canvas; }
// Serial test hooks (checking layouts without touching the device):
//   "SHOT\n"     -> "SHOT <w> <h>\n" + w*h*2 bytes RGB565 (big-endian) + "\nEND\n"
//   "KEY <k>\n"  -> one simulated key press: tab, enter, esc, up, down, left, right or a character
static String s_injected;

static void serveScreenshot() {
    static String line;
    while (Serial.available()) {
        const char ch = Serial.read();
        if (ch != '\n') {
            if (line.length() < 16) line += ch;
            continue;
        }
        line.trim();
        if (line == "SHOT") {
            const int w = s_canvas->width(), h = s_canvas->height();
            Serial.printf("SHOT %d %d\n", w, h);
            // Sent as RGB565 big-endian, one row at a time (the canvas is RGB332).
            uint8_t row[240 * 2];
            for (int y = 0; y < h; y++) {
                int n = 0;
                for (int x = 0; x < w && x < 240; x++) {
                    const uint16_t c = s_canvas->readPixel(x, y);  // RGB565
                    row[n++] = c >> 8;
                    row[n++] = c & 0xFF;
                }
                Serial.write(row, n);
            }
            Serial.print("\nEND\n");
        } else if (line.startsWith("KEY ")) {
            s_injected = line.substring(4);
        }
        line = "";
    }
}

void push() {
    s_canvas->pushSprite(0, 0);
    serveScreenshot();
}

Key poll() {
    Key k;
    M5Cardputer.update();
    battery::tick();
    if (Serial.available()) serveScreenshot();  // also outside push(): menus waiting for input
    if (s_injected.length()) {
        const String in = s_injected;
        s_injected = "";
        k.any = true;
        if (in == "tab") k.tab = true;
        else if (in == "enter") k.enter = true;
        else if (in == "esc") k.esc = true;
        else if (in == "up") k.up = true;
        else if (in == "down") k.down = true;
        else if (in == "left") k.left = true;
        else if (in == "right") k.right = true;
        else k.ch = in[0];
        return k;
    }
    if (M5Cardputer.BtnA.wasPressed()) {  // G0 button doubles as Enter
        k.any = k.enter = true;
        return k;
    }
    if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) return k;
    const auto& st = M5Cardputer.Keyboard.keysState();
    k.any = true;
    k.enter = st.enter;
    k.del = st.del;
    k.tab = st.tab;
    if (!st.word.empty()) {
        const char c = st.word.back();
        if (st.fn) {
            // fn + key = arrows / esc, independent of the text context
            k.up = c == ';';
            k.down = c == '.';
            k.left = c == ',';
            k.right = c == '/';
            k.esc = c == '`';
        } else {
            k.ch = c;
        }
    }
    return k;
}

// In menus the unshifted arrow keys navigate as well.
static void menuKeys(Key& k) {
    if (k.ch == ';') k.up = true;
    if (k.ch == '.') k.down = true;
    if (k.ch == ',') k.left = true;
    if (k.ch == '/') k.right = true;
    if (k.ch == '`') k.esc = true;
    if (k.del) k.esc = true;
}

// Battery icon + percentage at the right edge; returns its left x.
static int drawBattery(M5Canvas& c) {
    battery::tick();  // first draw: sample right away
    const int pct = battery::percent();
    int x = c.width() - 3;
    c.setTextDatum(textdatum_t::middle_right);
    const uint16_t col = pct < 0 ? kDim : pct <= 15 ? kErr : pct <= 30 ? kWarn : kFg;
    c.setTextColor(col);
    const String label = pct < 0 ? String("--") : String(pct) + "%";
    c.drawString(label, x, 9);
    x -= c.textWidth(label) + 3;
    const int w = 16, h = 9, y = 5;
    x -= w + 2;
    c.drawRect(x, y, w, h, col);
    c.fillRect(x + w, y + 3, 2, 3, col);  // terminal
    if (pct > 0) c.fillRect(x + 2, y + 2, std::max(1, (w - 4) * pct / 100), h - 4, col);
    if (battery::charging()) {  // small bolt
        c.drawLine(x + w / 2 + 1, y + 1, x + w / 2 - 2, y + h / 2, kAccent);
        c.drawLine(x + w / 2 - 2, y + h / 2, x + w / 2 + 2, y + h / 2, kAccent);
        c.drawLine(x + w / 2 + 2, y + h / 2, x + w / 2 - 1, y + h - 2, kAccent);
    }
    return x;
}

void header(const char* title, const char* right, uint16_t rightColor, bool rec) {
    auto& c = canvas();
    c.fillRect(0, 0, c.width(), 18, kSel);
    c.setTextColor(kFg);
    c.setTextDatum(textdatum_t::middle_left);
    // Status items use the small font so the title keeps its room.
    c.setFont(&fonts::DejaVu9);
    int x = drawBattery(c) - 6;
    if (right) {
        c.setTextColor(rightColor);
        c.setTextDatum(textdatum_t::middle_right);
        c.drawString(right, x, 9);
        x -= c.textWidth(right) + 6;
    }
    c.setFont(&fonts::DejaVu12);
    if (rec) {  // recording to SD: red dot
        c.fillCircle(x - 4, 9, 4, kErr);
        x -= 12;
    }
    // Title gets what is left; shorten it rather than overlap the right side.
    String t = title;
    const int avail = x - 4 - 6;
    if (c.textWidth(t) > avail) {
        while (t.length() > 1 && c.textWidth(t + "..") > avail) t.remove(t.length() - 1);
        t += "..";
    }
    c.setTextColor(kFg);
    c.setTextDatum(textdatum_t::middle_left);
    c.drawString(t, 4, 9);
    c.setTextDatum(textdatum_t::top_left);
}

void drawScrolling(const String& text, int x, int y, int avail) {
    auto& c = canvas();
    const int w = c.textWidth(text);
    if (w <= avail) {
        c.drawString(text, x, y);
        return;
    }
    constexpr int kGap = 30, kPxPerSec = 30;
    constexpr uint32_t kPauseMs = 1500;
    const uint32_t cycleMs = kPauseMs + uint32_t(w + kGap) * 1000 / kPxPerSec;
    const uint32_t t = millis() % cycleMs;
    const int off = t < kPauseMs ? 0 : int((t - kPauseMs) * kPxPerSec / 1000);
    c.setClipRect(x, y - 1, avail, c.fontHeight() + 2);
    c.drawString(text, x - off, y);
    c.drawString(text, x - off + w + kGap, y);  // the start follows the end
    c.clearClipRect();
}

void footer(const char* text) {
    auto& c = canvas();
    c.setTextColor(kDim);
    c.setTextDatum(textdatum_t::bottom_left);
    c.drawString(text, 4, c.height() - 1);
    c.setTextDatum(textdatum_t::top_left);
}

int menu(const char* title, const std::vector<String>& items, int selected, int countdownSec, const char* footerText) {
    const int rows = 6;
    const uint32_t start = millis();
    bool counting = countdownSec > 0;
    int top = 0;
    while (true) {
        Key k = poll();
        menuKeys(k);
        if (k.any) counting = false;
        if (k.up) selected = (selected + items.size() - 1) % items.size();
        if (k.down) selected = (selected + 1) % items.size();
        if (k.enter) return selected;
        if (k.esc) return -1;
        if (k.ch >= '1' && k.ch <= '9' && size_t(k.ch - '1') < items.size()) return k.ch - '1';
        int remaining = 0;
        if (counting) {
            remaining = countdownSec - int((millis() - start) / 1000);
            if (remaining <= 0) return selected;
        }

        if (selected < top) top = selected;
        if (selected >= top + rows) top = selected - rows + 1;
        auto& c = canvas();
        c.fillScreen(kBg);
        char right[24] = "";
        if (counting) snprintf(right, sizeof(right), "auto %ds", remaining);
        header(title, right, kWarn);
        for (int r = 0; r < rows && top + r < int(items.size()); r++) {
            const int i = top + r;
            const int y = 21 + r * 16;
            if (i == selected) c.fillRoundRect(2, y - 1, c.width() - 4, 15, 3, kSel);
            c.setTextColor(i == selected ? kFg : kDim);
            // "left\tright": right part right-aligned in the small font, left part shortened to fit
            String left = items[i], right;
            const int tab = left.indexOf('\t');
            if (tab >= 0) right = left.substring(tab + 1), left = left.substring(0, tab);
            int limit = c.width() - 8;
            if (right.length()) {
                c.setFont(&fonts::DejaVu9);
                c.setTextDatum(textdatum_t::top_right);
                c.drawString(right, c.width() - 6, y + 3);
                limit -= c.textWidth(right) + 8;
                c.setTextDatum(textdatum_t::top_left);
                c.setFont(&fonts::DejaVu12);
            }
            const String num = String(i + 1) + "  ";
            const int nameX = 8 + c.textWidth(num);
            c.drawString(num, 8, y + 1);
            if (i == selected) {  // the current line scrolls a long name through
                drawScrolling(left, nameX, y + 1, limit - nameX);
            } else {
                String label = left;
                if (nameX + c.textWidth(label) > limit) {
                    while (label.length() > 1 && nameX + c.textWidth(label + "..") > limit) label.remove(label.length() - 1);
                    label += "..";
                }
                c.drawString(label, nameX, y + 1);
            }
        }
        footer(footerText ? footerText : "; . select  Enter ok  ` back");
        push();
        delay(15);
    }
}

bool textInput(const char* title, const char* prompt, String& value, bool mask) {
    bool show = !mask;
    while (true) {
        Key k = poll();
        if (k.esc) return false;
        if (k.enter) return true;
        if (k.del && value.length()) value.remove(value.length() - 1);
        if (k.tab) show = !show;
        if (k.ch) value += k.ch;

        auto& c = canvas();
        c.fillScreen(kBg);
        header(title);
        c.setTextColor(kDim);
        c.drawString(prompt, 6, 26);
        c.drawRoundRect(4, 46, c.width() - 8, 24, 3, kAccent);
        String shown = show ? value : String();
        if (!show)
            for (size_t i = 0; i < value.length(); i++) shown += '*';
        // keep the end visible
        while (c.textWidth(shown + "_") > c.width() - 16 && shown.length()) shown.remove(0, 1);
        c.setTextColor(kFg);
        c.drawString(shown + ((millis() / 500) % 2 ? "_" : " "), 10, 52);
        c.setTextColor(kDim);
        c.drawString(mask ? "Tab: show/hide" : "", 6, 80);
        footer("Enter ok   del erase   fn+` cancel");
        push();
        delay(15);
    }
}

void message(const char* title, const String& text, uint16_t color) {
    auto& c = canvas();
    c.fillScreen(kBg);
    header(title);
    c.setTextColor(color);
    int y = 26;
    int from = 0;
    while (from <= int(text.length()) && y < c.height() - 14) {
        int nl = text.indexOf('\n', from);
        if (nl < 0) nl = text.length();
        c.drawString(text.substring(from, nl), 6, y);
        y += 16;
        from = nl + 1;
    }
    push();
}

bool confirm(const char* title, const String& text) {
    message(title, text + "\n\nEnter = yes   ` = no", kWarn);
    while (true) {
        Key k = poll();
        menuKeys(k);
        if (k.enter) return true;
        if (k.esc) return false;
        delay(15);
    }
}

}  // namespace ui
