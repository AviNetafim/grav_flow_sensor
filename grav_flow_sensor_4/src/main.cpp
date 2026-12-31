#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "ads1231.h"
#include "SerialServer.h"
#include "StatusLed.h"

static const char *TAG = "MAIN";

static constexpr bool ADC_READ_CRITICAL = true;                             // true: read ADC inside portENTER_CRITICAL
static constexpr uint32_t WEIGHT_TEST_CYCLE_MS = 10;                        // ADC poll period, a conversion completes approx every 100 ms
static constexpr size_t WEIGHT_TEST_MAX_SAMPLES = 5000;                     // samples array size
static constexpr size_t CALIBRATE_SAMPLES = 25;
static constexpr uint16_t WEIGHT2TIME_MIN_SAMPLES = 10;
static constexpr int64_t CAL_MUL = 100;
static constexpr size_t SAMPLES_PER_S = 10;                                 // inc_timeout in s to samples
// Flow sense, see run_weight2inc. Flow range 55-2222 mg/s, rest noise approx 8 mg standard deviation.
static constexpr size_t FLOW_MEDIAN_SAMPLES = 5;                            // median filter, removes spikes up to 0.2 s
static constexpr size_t FLOW_SENSE_SAMPLES = 10;                            // baseline window and rise period (1 s)
static constexpr int32_t FLOW_SENSE_10MG = 4;                               // rise above baseline that may be flow (> 40 mg)
static constexpr size_t FLOW_CONFIRM_SAMPLES = 10;                          // rise must hold this long (1 s), rejects bumps
static constexpr int32_t FLOW_GROWTH_10MG = 4;                              // and keep growing by this much, rejects steps
static constexpr int32_t TRACK_STEP_10MG = 25;                              // weight change per sample flow can make (> 2222 mg/s)
static constexpr int32_t TRACK_NOISE_10MG = 10;                             // plus noise, larger change is a disturbance

static constexpr int64_t ADC_NOT_READY_TIMEOUT_US = 2000000;                // abort test if no conversion completes for 2 s

static constexpr gpio_num_t VOLUME_LOW_GPIO = GPIO_NUM_20;
static constexpr gpio_num_t VOLUME_HIGH_GPIO = GPIO_NUM_19;
static constexpr uint32_t VOLUME_GPIO_SAMPLE_PERIOD_MS = 25;                // 25 ms sample period for volume test task

static constexpr uart_port_t SERIAL_UART = UART_NUM_1;                      // UART0 is the console
static constexpr gpio_num_t SERIAL_TX_GPIO = GPIO_NUM_7;
static constexpr gpio_num_t SERIAL_RX_GPIO = GPIO_NUM_6;
static constexpr int SERIAL_BAUDRATE = 115200;                              // must match baudrate in the client's flow_sensor_cfg.json

static constexpr gpio_num_t STATUS_LED_GPIO = GPIO_NUM_8;                   // board RGB LED
static constexpr uint8_t TEST_LED_GREEN = 16;                               // dimmed green while a test runs, 255 = full

enum class TestMode : uint16_t {
    weight2time = 0,
    weight2inc = 1,
    volume = 2,
    calibrate = 3,
};

enum class TestState : uint16_t {                                           // weight_stat[0] and vol_stat[0]
    pending = 0,                                                            // no result yet
    done = 1,
    timeout = 2,
    error = 3,
};

static constexpr uint16_t TEST_START = 1;

struct WeightTestData {
    TestState test_state;
    TestMode mode;
    uint16_t target;
    uint16_t inc_timeout_s;
    int16_t cal_div;
    int16_t cal_offset;
    uint16_t stat_1;                                                        // weight_stat[1]
    uint16_t stat_2;                                                        // weight_stat[2]
    uint32_t dt_ms;                                                         // weight_stat[4] low, [5] high word
    size_t sample_count;
    int32_t samples[WEIGHT_TEST_MAX_SAMPLES];                               // raw for calibrate, 10 mg units otherwise
};

struct VolumeTestData {
    TestState test_state;
    uint16_t time2fill_ds;
    uint16_t timeout_low_s;
    uint16_t timeout_high_s;
    uint16_t stable_time_ms;
};

static ADS1231 adc(GPIO_NUM_17, GPIO_NUM_16, GPIO_NUM_18);
static portMUX_TYPE adc_spinlock = portMUX_INITIALIZER_UNLOCKED;
static StatusLed status_led(STATUS_LED_GPIO);
static SemaphoreHandle_t test_mutex;                                        // protects test_running, the LED and the stat values
static TaskHandle_t weight_test_task_handle;
static TaskHandle_t volume_test_task_handle;
static bool test_running = false;                                           // one test at a time, weight or volume
// While test_running the weight task writes samples without the mutex, nothing reads them until it clears.
static WeightTestData weight_test_data = {TestState::pending, TestMode::weight2time, 0, 0, 1, 0, 0, 0, 0, 0, {}};
static VolumeTestData volume_test_data = {TestState::pending, 0, 0, 0, 0};

static void set_test_running(bool running) {                                // call with test_mutex taken
    test_running = running;
    const esp_err_t err = status_led.set(0, running ? TEST_LED_GREEN : 0, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Status LED not set: %s", esp_err_to_name(err));
    }
}

static uint16_t to_register(int64_t value) {                                // signed int16 in two's complement
    return static_cast<uint16_t>(static_cast<int16_t>(std::clamp<int64_t>(value, INT16_MIN, INT16_MAX)));
}

static esp_err_t poll_adc(ADS1231::Sample &sample) {
    if (!ADC_READ_CRITICAL) {
        return adc.poll(sample);
    }
    portENTER_CRITICAL(&adc_spinlock);                                      // interrupts cannot stretch the serial clock
    const esp_err_t err = adc.poll(sample);
    portEXIT_CRITICAL(&adc_spinlock);
    return err;
}

class AdcReader {
public:
    AdcReader() : _next_wake(xTaskGetTickCount()), _last_ready_us(esp_timer_get_time()) {}

    esp_err_t next(int32_t &raw) {                                          // wait for the next conversion
        while (true) {
            vTaskDelayUntil(&_next_wake, pdMS_TO_TICKS(WEIGHT_TEST_CYCLE_MS));
            ADS1231::Sample sample;
            const esp_err_t err = poll_adc(sample);
            const int64_t now_us = esp_timer_get_time();
            if (err == ESP_ERR_NOT_FINISHED) {
                if (now_us - _last_ready_us >= ADC_NOT_READY_TIMEOUT_US) {
                    return ESP_ERR_TIMEOUT;
                }
                continue;
            }
            if (err != ESP_OK) {
                return err;
            }
            _last_ready_us = now_us;
            raw = sample.raw;
            return ESP_OK;
        }
    }

    int64_t last_ready_us() const {                                         // time of the conversion next() returned
        return _last_ready_us;
    }

private:
    TickType_t _next_wake;
    int64_t _last_ready_us;
};

struct WeightResult {
    TestState state;
    uint16_t stat_1;
    uint16_t stat_2;
    uint32_t dt_ms;                                                         // weight2inc: flow start to stop, 0 otherwise
};

static int32_t to_10mg(int32_t raw, int16_t cal_div, int16_t cal_offset) {
    return static_cast<int32_t>(cal_offset + static_cast<int64_t>(raw) * CAL_MUL / cal_div);
}

// calibrate: average raw weight, split to stat_1 (lower 16 bits) and stat_2 (higher 16 bits).
// weight2time: average weight in 10 mg units to stat_1, loop counter to stat_2.
static WeightResult run_average(AdcReader &reader, TestMode mode, size_t loops, int16_t cal_div, int16_t cal_offset) {
    int64_t sum = 0;
    for (size_t i = 0; i < loops; i++) {
        int32_t raw;
        const esp_err_t err = reader.next(raw);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ADC read failed: %s", esp_err_to_name(err));
            return {TestState::error, 0, 0, 0};
        }
        const int32_t sample = mode == TestMode::calibrate ? raw : to_10mg(raw, cal_div, cal_offset);
        weight_test_data.samples[i] = sample;
        weight_test_data.sample_count = i + 1;
        sum += sample;
    }
    const int64_t average = sum / static_cast<int64_t>(loops);
    if (mode == TestMode::calibrate) {
        const uint32_t raw_average = static_cast<uint32_t>(static_cast<int32_t>(average));
        return {TestState::done, static_cast<uint16_t>(raw_average & 0xFFFF), static_cast<uint16_t>(raw_average >> 16), 0};
    }
    return {TestState::done, to_register(average), static_cast<uint16_t>(loops), 0};
}

static int32_t median_at(const int32_t *samples, size_t k) {                // median of samples k-4 .. k
    int32_t window[FLOW_MEDIAN_SAMPLES];
    std::copy(samples + k + 1 - FLOW_MEDIAN_SAMPLES, samples + k + 1, window);
    std::nth_element(window, window + FLOW_MEDIAN_SAMPLES / 2, window + FLOW_MEDIAN_SAMPLES);
    return window[FLOW_MEDIAN_SAMPLES / 2];
}

static int32_t tracked[WEIGHT_TEST_MAX_SAMPLES];                           // samples with disturbances removed
static uint32_t sample_ms[WEIGHT_TEST_MAX_SAMPLES];                         // conversion time of each sample from the first

// Sense flow, then read weight until target increment from the tare at flow start, or timeout.
// Timeout also covers the flow sense stage. stat_1: last tracked weight, stat_2: samples from flow start to stop,
// dt_ms: time from flow start to stop, timed by the conversions, 0 if no flow was sensed. Flow = target / dt_ms.
//
// Tracked weight: flow adds at most 22 x 10 mg per sample (2222 mg/s), so a sample that differs from the last
// accepted one by more than TRACK_NOISE_10MG + TRACK_STEP_10MG per sample since then is a disturbance (vessel
// tapped or pressed) and the last accepted weight is kept. Flow sense and stop use tracked weight, samples
// keeps the raw weight for the client.
//
// Flow sense works on median filtered tracked weight f, so spikes up to 0.2 s are ignored:
// 1. Rise: f is more than FLOW_SENSE_10MG above the baseline, the highest f of the window before the
//    last second (samples i-19 .. i-10). Recovery from a dip only gets back to the baseline, so it is no rise.
// 2. Confirm: the rise holds for FLOW_CONFIRM_SAMPLES and f grows by FLOW_GROWTH_10MG since the rise
//    started. A bump shorter than 1 s ends before that, a longer bump or a step does not keep growing.
// Flow start is dated back to the first rise sample less the filter delay, its baseline (weight before
// the rise) is the tare.
static WeightResult run_weight2inc(AdcReader &reader, uint16_t target, size_t max_samples, int16_t cal_div, int16_t cal_offset) {
    int32_t *samples = weight_test_data.samples;
    constexpr size_t first_sense_sample = FLOW_MEDIAN_SAMPLES - 1 + 2 * FLOW_SENSE_SAMPLES - 1;
    bool sense_flow = false;
    int32_t tare = 0;
    uint16_t cnt2inc = 0;
    size_t rise_samples = 0;                                                // consecutive samples above baseline
    size_t rise_start = 0;
    int32_t rise_baseline = 0;
    int32_t rise_filtered = 0;                                              // f at rise start
    int32_t accepted = 0;                                                   // last sample accepted as weight
    int32_t since_accepted = 0;                                             // samples since then
    int64_t first_us = 0;
    uint32_t flow_start_ms = 0;
    for (size_t i = 0;; i++) {
        int32_t raw;
        const esp_err_t err = reader.next(raw);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ADC read failed: %s", esp_err_to_name(err));
            return {TestState::error, 0, 0, 0};
        }
        samples[i] = to_10mg(raw, cal_div, cal_offset);
        weight_test_data.sample_count = i + 1;
        if (i == 0) {
            first_us = reader.last_ready_us();
        }
        sample_ms[i] = static_cast<uint32_t>((reader.last_ready_us() - first_us) / 1000);

        since_accepted++;
        if (i == 0 || std::abs(samples[i] - accepted) <= TRACK_NOISE_10MG + TRACK_STEP_10MG * since_accepted) {
            accepted = samples[i];
            since_accepted = 0;
        }
        tracked[i] = accepted;

        if (!sense_flow) {
            if (i >= first_sense_sample) {                                  // enough samples for filter and baseline
                const int32_t filtered = median_at(tracked, i);
                int32_t baseline = INT32_MIN;
                for (size_t k = i + 1 - 2 * FLOW_SENSE_SAMPLES; k <= i - FLOW_SENSE_SAMPLES; k++) {
                    baseline = std::max(baseline, median_at(tracked, k));
                }
                if (filtered - baseline > FLOW_SENSE_10MG) {
                    if (rise_samples == 0) {
                        rise_start = i;
                        rise_baseline = baseline;
                        rise_filtered = filtered;
                    }
                    rise_samples++;
                    if (rise_samples >= FLOW_CONFIRM_SAMPLES && filtered - rise_filtered >= FLOW_GROWTH_10MG) {
                        sense_flow = true;
                        tare = rise_baseline;
                        // median filter delays a rise by half its length, flow started that much earlier
                        cnt2inc = static_cast<uint16_t>(i - rise_start + FLOW_MEDIAN_SAMPLES / 2);
                        flow_start_ms = sample_ms[rise_start - FLOW_MEDIAN_SAMPLES / 2];  // same start as cnt2inc
                        ESP_LOGI(TAG, "Flow sensed: sample %u, confirmed at %u, tare=%ld",
                                 static_cast<unsigned>(rise_start), static_cast<unsigned>(i), static_cast<long>(tare));
                    }
                } else {
                    rise_samples = 0;
                }
            }
        } else {
            cnt2inc++;
        }
        const uint32_t dt_ms = sense_flow ? sample_ms[i] - flow_start_ms : 0;
        if (sense_flow && tracked[i] > target + tare) {                     // also on the confirming sample
            return {TestState::done, to_register(tracked[i]), cnt2inc, dt_ms};
        }
        if (i + 1 >= max_samples) {
            return {TestState::timeout, to_register(tracked[i]), cnt2inc, dt_ms};
        }
    }
}

static void weight_test_task(void *arg) {
    (void)arg;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);                            // wait for reg_action signal

        // test parameters are only written by reg_action while no test is running
        const TestMode mode = weight_test_data.mode;
        const uint16_t target = weight_test_data.target;
        const int16_t cal_div = weight_test_data.cal_div;
        const int16_t cal_offset = weight_test_data.cal_offset;
        const size_t inc_max_samples =
            std::min<size_t>(weight_test_data.inc_timeout_s * SAMPLES_PER_S, WEIGHT_TEST_MAX_SAMPLES);

        WeightResult result = {TestState::error, 0, 0, 0};
        ESP_LOGI(TAG, "Weight test started: mode=%u, target=%u, cal_div=%d, cal_offset=%d",
                 static_cast<unsigned>(mode), target, cal_div, cal_offset);
        const int64_t started_us = esp_timer_get_time();
        AdcReader reader;
        int32_t stale_raw;                                              // conversion already waiting at start has unknown age
        const esp_err_t err = reader.next(stale_raw);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ADC read failed: %s", esp_err_to_name(err));
        } else if (mode == TestMode::calibrate) {
            result = run_average(reader, mode, CALIBRATE_SAMPLES, cal_div, cal_offset);
        } else if (mode == TestMode::weight2time) {
            result = run_average(reader, mode, target, cal_div, cal_offset);
        } else {
            result = run_weight2inc(reader, target, inc_max_samples, cal_div, cal_offset);
        }
        ESP_LOGI(TAG, "Weight test stopped: state=%u, stat=%u,%u, dt=%lu ms, samples=%u, %" PRId64 " ms",
                 static_cast<unsigned>(result.state), result.stat_1, result.stat_2,
                 static_cast<unsigned long>(result.dt_ms),
                 static_cast<unsigned>(weight_test_data.sample_count),
                 (esp_timer_get_time() - started_us) / 1000);

        xSemaphoreTake(test_mutex, portMAX_DELAY);
        weight_test_data.stat_1 = result.stat_1;
        weight_test_data.stat_2 = result.stat_2;
        weight_test_data.dt_ms = result.dt_ms;
        weight_test_data.test_state = result.state;
        set_test_running(false);
        xSemaphoreGive(test_mutex);
    }
}

static void stop_volume_test(TestState state, uint16_t time2fill_ds) {      // stop volume test task and update time2fill_ds
    xSemaphoreTake(test_mutex, portMAX_DELAY);
    volume_test_data.test_state = state;
    volume_test_data.time2fill_ds = time2fill_ds;
    set_test_running(false);
    xSemaphoreGive(test_mutex);
}

static bool wait_for_stable_high(gpio_num_t gpio, uint16_t timeout_s,
                                 int64_t timeout_started_us,
                                 int64_t &high_started_us,
                                 uint16_t stable_time_ms,
                                 int64_t fill_started_us = 0)
{                                                                           // wait for a stable low-to-high transition
    const int64_t timeout_us = static_cast<int64_t>(timeout_s) * 1000000;
    bool low_seen = gpio_get_level(gpio) == 0;
    int64_t candidate_high_us = 0;
    TickType_t next_sample = xTaskGetTickCount();

    while (true) {
        vTaskDelayUntil(&next_sample, pdMS_TO_TICKS(VOLUME_GPIO_SAMPLE_PERIOD_MS));
        const int64_t now_us = esp_timer_get_time();
        const bool is_high = gpio_get_level(gpio) != 0;

        if (fill_started_us != 0) {                                         // client sees fill time while the test runs
            const uint16_t elapsed_ds = static_cast<uint16_t>(
                std::min<int64_t>((now_us - fill_started_us) / 100000, UINT16_MAX));
            xSemaphoreTake(test_mutex, portMAX_DELAY);
            volume_test_data.time2fill_ds = elapsed_ds;
            xSemaphoreGive(test_mutex);
        }

        if (!is_high) {
            low_seen = true;
            candidate_high_us = 0;
        } else if (low_seen) {
            if (candidate_high_us == 0) {
                candidate_high_us = now_us;
            } else if (now_us - candidate_high_us >= static_cast<int64_t>(stable_time_ms) * 1000) {
                high_started_us = candidate_high_us;
                return true;
            }
        }

        if (now_us - timeout_started_us >= timeout_us) {
            return false;
        }
    }
}

static void volume_test_task(void *arg) {
    (void)arg;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);                            // wait for reg_action signal

        xSemaphoreTake(test_mutex, portMAX_DELAY);
        const uint16_t timeout_low_s = volume_test_data.timeout_low_s;
        const uint16_t timeout_high_s = volume_test_data.timeout_high_s;
        const uint16_t stable_time_ms = volume_test_data.stable_time_ms;
        xSemaphoreGive(test_mutex);

        ESP_LOGI(TAG, "Volume test started: low timeout=%u s, high timeout=%u s", timeout_low_s, timeout_high_s);

        const int64_t low_wait_started_us = esp_timer_get_time();
        int64_t low_edge_us = 0;
        if (!wait_for_stable_high(VOLUME_LOW_GPIO, timeout_low_s, low_wait_started_us, low_edge_us, stable_time_ms)) {
            stop_volume_test(TestState::timeout, 0);
            ESP_LOGI(TAG, "Volume test stopped: GPIO20 timeout");
            continue;
        }

        int64_t high_edge_us = 0;
        const bool high_edge_reached = wait_for_stable_high(
            VOLUME_HIGH_GPIO, timeout_high_s, low_edge_us, high_edge_us, stable_time_ms, low_edge_us);
        const int64_t stopped_us = high_edge_reached ? high_edge_us : esp_timer_get_time();
        const uint16_t elapsed_ds = static_cast<uint16_t>(
            std::min<int64_t>((stopped_us - low_edge_us) / 100000, UINT16_MAX));

        stop_volume_test(high_edge_reached ? TestState::done : TestState::timeout, elapsed_ds);
        ESP_LOGI(TAG, "Volume test stopped: %s after %u ds",
                 high_edge_reached ? "GPIO19 edge reached" : "GPIO19 timeout", elapsed_ds);
    }
}

static size_t readable_samples() {                                          // calibrate holds raw values, samples register words cannot carry them
    return weight_test_data.mode == TestMode::calibrate ? 0 : weight_test_data.sample_count;
}

static void copy_samples_segment(regs_action &areg_act) {
    const size_t first = areg_act.pointer[0];
    const size_t last = std::min<size_t>(first + REG_SAMPLES, readable_samples());
    memset(areg_act.samples, 0, sizeof(areg_act.samples));
    for (size_t i = first; i < last; i++) {
        areg_act.samples[i - first] = to_register(weight_test_data.samples[i]);
    }
}

static uint8_t start_test(const regs_action &areg_act) {                    // returns completion code, call with test_mutex taken
    if (areg_act.test[0] != TEST_START) {
        return 3;
    }
    if (test_running) {
        return 1;
    }
    const TestMode mode = static_cast<TestMode>(areg_act.mode[0]);
    const int16_t cal_div = static_cast<int16_t>(areg_act.config[4]);
    switch (mode) {
        case TestMode::weight2time:
            if (areg_act.target[0] < WEIGHT2TIME_MIN_SAMPLES || areg_act.target[0] > WEIGHT_TEST_MAX_SAMPLES || cal_div <= 0) {
                return 3;
            }
            break;
        case TestMode::weight2inc:
            if (areg_act.target[0] == 0 || cal_div <= 0) {
                return 3;
            }
            break;
        case TestMode::calibrate:
            break;
        case TestMode::volume:
            volume_test_data.test_state = TestState::pending;
            volume_test_data.time2fill_ds = 0;
            volume_test_data.timeout_low_s = areg_act.config[0];
            volume_test_data.timeout_high_s = areg_act.config[1];
            volume_test_data.stable_time_ms = areg_act.config[3];
            set_test_running(true);
            xTaskNotifyGive(volume_test_task_handle);
            return 0;
        default:
            return 3;
    }
    weight_test_data.test_state = TestState::pending;
    weight_test_data.mode = mode;
    weight_test_data.target = areg_act.target[0];
    weight_test_data.inc_timeout_s = areg_act.config[2];
    weight_test_data.cal_div = cal_div;
    weight_test_data.cal_offset = static_cast<int16_t>(areg_act.config[5]);
    weight_test_data.stat_1 = 0;
    weight_test_data.stat_2 = 0;
    weight_test_data.dt_ms = 0;
    weight_test_data.sample_count = 0;
    set_test_running(true);
    xTaskNotifyGive(weight_test_task_handle);
    return 0;
}

static void reg_action(regs_action &areg_act) {
    const int action_code = 16 * areg_act.func + areg_act.address;
    areg_act.ret_code = 0;
    xSemaphoreTake(test_mutex, portMAX_DELAY);
    switch (action_code) {
        case 0x60:                                                          // set mode
        case 0x61:                                                          // set target
        case 0x67:                                                          // set config
            if (test_running) {                                             // test uses its own copies, refused so the client knows
                areg_act.ret_code = 1;
            }
            break;

        case 0x62:                                                          // start test
            areg_act.ret_code = start_test(areg_act);
            break;

        case 0x43:                                                          // client polls the volume test state
            areg_act.vol_stat[0] = static_cast<uint16_t>(volume_test_data.test_state);
            areg_act.vol_stat[1] = volume_test_data.time2fill_ds;
            break;

        case 0x44:                                                          // client reads the weight test state
            areg_act.weight_stat[0] = static_cast<uint16_t>(weight_test_data.test_state);
            areg_act.weight_stat[1] = weight_test_data.stat_1;
            areg_act.weight_stat[2] = weight_test_data.stat_2;
            areg_act.weight_stat[3] = static_cast<uint16_t>(readable_samples());
            areg_act.weight_stat[4] = static_cast<uint16_t>(weight_test_data.dt_ms & 0xFFFF);
            areg_act.weight_stat[5] = static_cast<uint16_t>(weight_test_data.dt_ms >> 16);
            break;

        case 0x66:                                                          // pointer update, copy samples segment to samples register
            if (test_running) {
                areg_act.ret_code = 1;
            } else if (areg_act.pointer[0] >= readable_samples()) {
                areg_act.ret_code = 2;
            } else {
                copy_samples_segment(areg_act);
            }
            break;

        case 0x45:                                                          // client reads the segment copied by the pointer update
            break;

        default:
            areg_act.ret_code = 3;
            break;
    }
    xSemaphoreGive(test_mutex);
}

extern "C" void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(2000));

    test_mutex = xSemaphoreCreateMutex();
    configASSERT(test_mutex != nullptr);

    const esp_err_t led_err = status_led.begin();                           // LED off, test runs still work without it
    if (led_err != ESP_OK) {
        ESP_LOGE(TAG, "Status LED init failed: %s", esp_err_to_name(led_err));
    }

    gpio_config_t volume_input_config = {};
    volume_input_config.pin_bit_mask = (1ULL << VOLUME_LOW_GPIO) | (1ULL << VOLUME_HIGH_GPIO);
    volume_input_config.mode = GPIO_MODE_INPUT;
    volume_input_config.pull_up_en = GPIO_PULLUP_ENABLE;
    volume_input_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    volume_input_config.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&volume_input_config));

    QueueHandle_t q_protocol_to_main = xQueueCreate(10, sizeof(regs_action));
    QueueHandle_t q_main_to_protocol = xQueueCreate(10, sizeof(regs_action));
    configASSERT(q_protocol_to_main != nullptr);
    configASSERT(q_main_to_protocol != nullptr);
    static SerialServer ss(q_main_to_protocol, q_protocol_to_main,
                           SERIAL_UART, SERIAL_TX_GPIO, SERIAL_RX_GPIO, SERIAL_BAUDRATE);
    ESP_ERROR_CHECK(ss.begin());

    const esp_err_t err = adc.begin();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADS1231 init failed: %s", esp_err_to_name(err));
        return;
    }

    const BaseType_t task_created =
        xTaskCreate(weight_test_task, "weight_test_task", 4096, nullptr, 5, &weight_test_task_handle);
    configASSERT(task_created == pdPASS);
    const BaseType_t volume_task_created =
        xTaskCreate(volume_test_task, "volume_test_task", 4096, nullptr, 5, &volume_test_task_handle);
    configASSERT(volume_task_created == pdPASS);

    ss.start_task();

    static regs_action main_reg_act;
    while (true) {
        xQueueReceive(q_protocol_to_main, &main_reg_act, portMAX_DELAY);
        reg_action(main_reg_act);
        xQueueSend(q_main_to_protocol, &main_reg_act, portMAX_DELAY);
    }
}
