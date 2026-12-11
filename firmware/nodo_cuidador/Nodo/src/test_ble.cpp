#include "test_ble.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

TestModeCtl g_testMode;

namespace {

struct RxRec {
    int64_t  t_us;
    uint16_t seq;
};

// 64 llegadas = 12,8 s a 5 Hz: la tarea que imprime pasa cada 200 ms, así que solo se llena si
// el serial se traba. Lo que no entra se cuenta y se informa (la prueba lo sabrá: "#TEST,lost").
constexpr int RX_QUEUE_LEN = 64;
QueueHandle_t s_rxQueue = nullptr;
volatile uint32_t s_lost = 0;
bool s_wasActive = false;

}  // namespace

void test_ble_init() {
    s_rxQueue = xQueueCreate(RX_QUEUE_LEN, sizeof(RxRec));
}

bool test_ble_active() {
    return g_testMode.active(millis());
}

void test_ble_on_rx(int64_t t_us, bool has_seq, uint16_t seq) {
    if (!has_seq || s_rxQueue == nullptr || !test_ble_active()) return;
    const RxRec r = {t_us, seq};
    if (xQueueSend(s_rxQueue, &r, 0) != pdTRUE) s_lost++;
}

void test_ble_flush_serial() {
    if (s_rxQueue == nullptr) return;
    const bool active = test_ble_active();
    if (active != s_wasActive) {
        Serial.println(active ? "#TEST,on" : "#TEST,off");
        s_wasActive = active;
    }
    RxRec r;
    while (xQueueReceive(s_rxQueue, &r, 0) == pdTRUE) {
        Serial.printf("R,%lld,%u\n", (long long)r.t_us, (unsigned)r.seq);
    }
    if (s_lost != 0) {
        Serial.printf("#TEST,lost,%u\n", (unsigned)s_lost);
        s_lost = 0;
    }
}
