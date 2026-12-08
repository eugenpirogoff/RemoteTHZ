#include "can_bus.h"

#include <Arduino.h>

#include <atomic>
#include <cstring>

#include "driver/twai.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace canbus {

static constexpr gpio_num_t kTx = GPIO_NUM_2;  // Port A yellow
static constexpr gpio_num_t kRx = GPIO_NUM_1;  // Port A white

static QueueHandle_t s_queue = nullptr;
static TaskHandle_t s_task = nullptr;
static std::atomic<bool> s_running{false};
static bool s_listenOnly = true;
static std::atomic<uint32_t> s_rx{0}, s_tx{0}, s_txFailed{0}, s_dropped{0};

static void rxTask(void*) {
    twai_message_t m;
    while (s_running) {
        if (twai_receive(&m, pdMS_TO_TICKS(100)) == ESP_OK) {
            Frame f{};
            f.t_us = esp_timer_get_time();
            f.id = m.identifier;
            f.len = m.data_length_code > 8 ? 8 : m.data_length_code;
            memcpy(f.data, m.data, f.len);
            f.ext = m.extd;
            f.tx = false;
            s_rx++;
            if (xQueueSend(s_queue, &f, 0) != pdTRUE) s_dropped++;
        }
    }
    s_task = nullptr;
    vTaskDelete(nullptr);
}

bool begin(bool listenOnly) {
    if (s_running) end();
    s_listenOnly = listenOnly;
    twai_general_config_t g =
        TWAI_GENERAL_CONFIG_DEFAULT(kTx, kRx, listenOnly ? TWAI_MODE_LISTEN_ONLY : TWAI_MODE_NORMAL);
    g.rx_queue_len = 64;
    g.tx_queue_len = 16;
    twai_timing_config_t t = TWAI_TIMING_CONFIG_20KBITS();
    twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
    if (twai_driver_install(&g, &t, &f) != ESP_OK) return false;
    if (twai_start() != ESP_OK) {
        twai_driver_uninstall();
        return false;
    }
    if (!s_queue) s_queue = xQueueCreate(256, sizeof(Frame));
    xQueueReset(s_queue);
    s_rx = 0;
    s_tx = 0;
    s_txFailed = 0;
    s_dropped = 0;
    s_running = true;
    xTaskCreatePinnedToCore(rxTask, "can_rx", 4096, nullptr, configMAX_PRIORITIES - 2, &s_task, 1);
    return true;
}

void end() {
    if (!s_running) return;
    s_running = false;
    while (s_task) vTaskDelay(pdMS_TO_TICKS(10));
    twai_stop();
    twai_driver_uninstall();
}

bool running() { return s_running; }

bool pop(Frame& f, uint32_t timeoutMs) {
    if (!s_queue) return false;
    return xQueueReceive(s_queue, &f, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
}

bool send(uint32_t id, const uint8_t* data, uint8_t len) {
    if (!s_running || s_listenOnly) return false;
    twai_message_t m{};
    m.identifier = id;
    m.extd = 0;
    m.data_length_code = len > 8 ? 8 : len;
    memcpy(m.data, data, m.data_length_code);
    if (twai_transmit(&m, 0) != ESP_OK) {  // never wait (the caller holds the shared lock)
        s_txFailed++;
        return false;
    }
    s_tx++;
    // Own transmissions go through the same queue so loggers/UI see them.
    Frame f{};
    f.t_us = esp_timer_get_time();
    f.id = id;
    f.len = m.data_length_code;
    memcpy(f.data, data, f.len);
    f.tx = true;
    if (xQueueSend(s_queue, &f, 0) != pdTRUE) s_dropped++;
    return true;
}

bool readyForWrite() {
    if (!s_running || s_listenOnly) return false;
    twai_status_info_t st;
    if (twai_get_status_info(&st) != ESP_OK) return false;
    return st.state == TWAI_STATE_RUNNING && st.tx_error_counter < 128 && st.msgs_to_tx == 0;
}

void clearTx() {
    if (s_running) twai_clear_transmit_queue();
}

Stats stats() {
    Stats s;
    s.rx = s_rx;
    s.tx = s_tx;
    s.tx_failed = s_txFailed;
    s.rx_overrun = s_dropped;
    s.listen_only = s_listenOnly;
    if (!s_running) return s;
    twai_status_info_t i;
    if (twai_get_status_info(&i) == ESP_OK) {
        s.rx_missed = i.rx_missed_count + i.rx_overrun_count;
        s.bus_errors = i.bus_error_count;
        s.arb_lost = i.arb_lost_count;
        s.tx_failed += i.tx_failed_count;
        s.tec = i.tx_error_counter;
        s.rec = i.rx_error_counter;
        switch (i.state) {
            case TWAI_STATE_RUNNING: s.state = "running"; break;
            case TWAI_STATE_BUS_OFF: s.state = "bus-off"; break;
            case TWAI_STATE_RECOVERING: s.state = "recovering"; break;
            default: s.state = "stopped"; break;
        }
    }
    return s;
}

void tick() {
    if (!s_running) return;
    static uint32_t last = 0;
    if (millis() - last < 500) return;
    last = millis();
    twai_status_info_t i;
    if (twai_get_status_info(&i) != ESP_OK) return;
    if (i.state == TWAI_STATE_BUS_OFF) {
        twai_initiate_recovery();
    } else if (i.state == TWAI_STATE_STOPPED) {
        twai_start();  // after recovery completed
    }
}

}  // namespace canbus
