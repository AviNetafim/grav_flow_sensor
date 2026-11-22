/* WS2812 RGB LED on the ESP32-C6-DevKitM-1 board (GPIO8), driven by the RMT peripheral.
 * The LED keeps a random color from power up until it is written once, begin() turns it off.
 */

#pragma once

#include <cstdint>
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_err.h"

class StatusLed {
public:
    explicit StatusLed(gpio_num_t gpio) : _gpio(gpio) {}

    esp_err_t begin();
    esp_err_t set(uint8_t red, uint8_t green, uint8_t blue);       // waits until the color is sent, approx 30 us

private:
    gpio_num_t _gpio;
    rmt_channel_handle_t _channel = nullptr;
    rmt_encoder_handle_t _encoder = nullptr;
};
