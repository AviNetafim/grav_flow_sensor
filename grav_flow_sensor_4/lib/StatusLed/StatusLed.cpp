#include "StatusLed.h"
#include "esp_rom_sys.h"

static constexpr uint32_t RMT_RESOLUTION_HZ = 10000000;                 // 0.1 us per RMT tick
static constexpr uint16_t BIT_SHORT_TICKS = 3;                          // WS2812 0.3 us
static constexpr uint16_t BIT_LONG_TICKS = 9;                           // WS2812 0.9 us
static constexpr int SEND_TIMEOUT_MS = 100;
static constexpr uint32_t RESET_LOW_US = 300;                          // WS2812 reset > 50 us, newer parts > 280 us

esp_err_t StatusLed::begin() {
    rmt_tx_channel_config_t channel_config = {};
    channel_config.gpio_num = _gpio;
    channel_config.clk_src = RMT_CLK_SRC_DEFAULT;
    channel_config.resolution_hz = RMT_RESOLUTION_HZ;
    channel_config.mem_block_symbols = 48;
    channel_config.trans_queue_depth = 1;
    esp_err_t err = rmt_new_tx_channel(&channel_config, &_channel);
    if (err != ESP_OK)
        return err;

    rmt_bytes_encoder_config_t encoder_config = {};
    encoder_config.bit0 = {BIT_SHORT_TICKS, 1, BIT_LONG_TICKS, 0};      // duration0, level0, duration1, level1
    encoder_config.bit1 = {BIT_LONG_TICKS, 1, BIT_SHORT_TICKS, 0};
    encoder_config.flags.msb_first = 1;
    err = rmt_new_bytes_encoder(&encoder_config, &_encoder);
    if (err != ESP_OK)
        return err;

    err = rmt_enable(_channel);
    if (err != ESP_OK)
        return err;
    // GPIO8 is a strapping pin and is high from reset until the RMT channel drives it low. Without
    // a WS2812 reset (low > 50 us) the LED reads that long high as a 1 bit, the off frame shifts by
    // one bit and green MSB is set: full green until the next write. Wait for reset, send off twice.
    esp_rom_delay_us(RESET_LOW_US);
    err = set(0, 0, 0);
    if (err != ESP_OK)
        return err;
    esp_rom_delay_us(RESET_LOW_US);
    return set(0, 0, 0);
}

esp_err_t StatusLed::set(uint8_t red, uint8_t green, uint8_t blue) {
    if (_channel == nullptr)
        return ESP_ERR_INVALID_STATE;
    const uint8_t grb[3] = {green, red, blue};                          // WS2812 color order
    rmt_transmit_config_t transmit_config = {};
    esp_err_t err = rmt_transmit(_channel, _encoder, grb, sizeof(grb), &transmit_config);
    if (err != ESP_OK)
        return err;
    return rmt_tx_wait_all_done(_channel, SEND_TIMEOUT_MS);              // grb must stay valid until sent
}
