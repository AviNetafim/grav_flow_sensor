/* class handling serial (UART, 3.3 V TTL) with write to multiple register values in segments
 *
* command structure
* general    |             header                                                 |         cmd payload         | CRC                | total length
* write:     |RTU | CMD | address | index low | index high | size low | size high | size X (val_low + val_high) | CRC low | CRC high |9 + size X 2
* read:      |RTU | CMD | address | index low | index high | size low | size high |                             | CRC low | CRC high |9
*
* response  structure
* general    |                     header                                         |   resp payload                            |  CRC               | total length
* write:     |RTU | CMD | address | index low | index high | size low | size high | compeltion code                           | CRC low | CRC high |10
* read:      |RTU | CMD | address | index low | index high | size low | size high | completion code | size X low_val+high_val | CRC low | CRC high |10 + size X 2
*
* A command is framed by its header: the size field gives its total length. A pause longer
* than FRAME_GAP_MS inside a command discards the bytes received so far, so a lost byte
* never shifts the following commands.
*/


#ifndef SERIALSERVER_h
#define SERIALSERVER_h

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define MAX_BUF  128
#define CONFIG 7                                                        // config register
#define COM_PRT 6                                                       // config register com_prt switch

static constexpr uint8_t REG_MAP_SIZE = 8;                              // number of registers
static constexpr uint8_t REG_SAMPLES = 32;                              // weight samples size

#define myRTU 0x01                                                      // RTU ID
#define RTU 0                                                           // command index of RTU
#define FUN 1                                                           // command index of command write (6) or read (4) or discover (2)
#define ADD 2                                                           // command index of register number
#define IXL 3                                                           // command index of register start element low byte
#define IXH 4                                                           // command index of register start element high byte
#define SZL 5                                                           // command index of number of register # of elements low byte
#define SZH 6                                                           // command index of number of register # of elements high byte
#define CODE 7                                                          // command index of completion code

typedef struct {                                                        // register list metadata structure
  int dim;                                                              // register array size
  uint16_t *point;                                                      // pointer to 1st register array element
  }registers;

struct regs_action {
    uint8_t func;
    uint8_t address;
    uint16_t mode[1] = {0x01};                                          // measurement mode : [0]weight2time, [1]weight2inc, [2]volume, [3]calibrate
    uint16_t target[1] = {0x02};                                        // in 10mg units for weight2inc and loop count for weight2time
    uint16_t test[1] = {0x03};                                          // start test (mode dependent)
    uint16_t vol_stat[2] = {0x04,0x05};                                 // [test_state, time2fill_ds]
    uint16_t weight_stat[6] = {0x06,0x07,0x08,0,0,0};                   // [test_state, raw_weight, sample_counts, samples available to read, dt_ms low, dt_ms high]
    uint16_t samples[REG_SAMPLES] = {0};                                // weight samples buffer
    uint16_t pointer[1] = {0x09};                                       // pointer to samlpes buffer
    // int16 words: vol_timeout_low [0], vol_timeout_high [1], inc_timeout [2], stable_time [3],
    // cal_div [4], cal_offset [5] (two's complement), reserved [6..7].
    uint16_t config[10] = {200, 600, 900, 100, 12060, static_cast<uint16_t>(-4265), 0, 0};
    uint8_t  ret_code;
};

class SerialServer{
    public:
        SerialServer (QueueHandle_t rxQueue, QueueHandle_t txQueue,
                      uart_port_t uart, gpio_num_t tx_gpio, gpio_num_t rx_gpio, int baudrate);
        esp_err_t begin();                                              // configure the UART, call before start_task
        void start_task();
    private:
        static void serial_task_entry(void *arg);                       // wrapper for serial task
        void serial_task();
        int frame_length() const;                                       // 0: header incomplete, -1: too long for buffers
        void process_frame();
        int parse_cmd();                                                // protocol implementation
        uint16_t crc16_ccitt_false(const uint8_t *data, size_t len);
        int resp_crc(const char* when, int arg_resp_size);              // crc calculation of protocol response
        void prt_msg(const char* when, uint8_t arg_msg[], int arg_msg_size);   // print message to serial monitor
        QueueHandle_t _q_from_main;                                     // queues handles, created and pass to class by main
        QueueHandle_t _q_to_main;
        uart_port_t _uart;
        gpio_num_t _tx_gpio;
        gpio_num_t _rx_gpio;
        int _baudrate;
        uint8_t _rx_buf[MAX_BUF];                                       // serial receive buffer
        int _rx_len = 0;
        uint8_t _tx_buf[MAX_BUF];                                       // serial transmit buffer
        int _tx_len;                                                    // transmit buffer length
        int _index;                                                     // command register index
        uint8_t _payload_size;                                          // received command payload size
        struct regs_action _reg_act;
        registers _regs[REG_MAP_SIZE] = {                               // register list metadata for protocol processing
            {1,&_reg_act.mode[0]},
            {1,&_reg_act.target[0]},
            {1,&_reg_act.test[0]},
            {2,&_reg_act.vol_stat[0]},
            {6,&_reg_act.weight_stat[0]},
            {REG_SAMPLES,&_reg_act.samples[0]},
            {1,&_reg_act.pointer[0]},
            {10,&_reg_act.config[0]}
        };
};

#endif
