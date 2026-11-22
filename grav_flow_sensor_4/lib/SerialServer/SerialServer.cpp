#include "SerialServer.h"

static const char *TAG = "SER";

static constexpr int UART_RX_BUF_SIZE = 256;                            // driver buffers, must exceed the UART FIFO (128)
static constexpr int UART_TX_BUF_SIZE = 256;
static constexpr uint32_t FRAME_GAP_MS = 50;                            // pause that ends an incomplete command

SerialServer::SerialServer (QueueHandle_t rxQueue, QueueHandle_t txQueue,
                            uart_port_t uart, gpio_num_t tx_gpio, gpio_num_t rx_gpio, int baudrate){
  _q_from_main = rxQueue;
  _q_to_main = txQueue;
  _uart = uart;
  _tx_gpio = tx_gpio;
  _rx_gpio = rx_gpio;
  _baudrate = baudrate;
}

esp_err_t SerialServer::begin(){
    uart_config_t uart_config = {};
    uart_config.baud_rate = _baudrate;
    uart_config.data_bits = UART_DATA_8_BITS;
    uart_config.parity = UART_PARITY_DISABLE;
    uart_config.stop_bits = UART_STOP_BITS_1;
    uart_config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_config.source_clk = UART_SCLK_DEFAULT;
    esp_err_t err = uart_driver_install(_uart, UART_RX_BUF_SIZE, UART_TX_BUF_SIZE, 0, nullptr, 0);
    if (err != ESP_OK)
        return err;
    err = uart_param_config(_uart, &uart_config);
    if (err != ESP_OK)
        return err;
    err = uart_set_pin(_uart, _tx_gpio, _rx_gpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK)
        return err;
    err = gpio_set_pull_mode(_rx_gpio, GPIO_PULLUP_ONLY);              // idle level when the cable is unplugged
    if (err != ESP_OK)
        return err;
    ESP_LOGI(TAG, "serial server on UART%d, TX GPIO%d, RX GPIO%d, %d baud",
             static_cast<int>(_uart), static_cast<int>(_tx_gpio), static_cast<int>(_rx_gpio), _baudrate);
    return ESP_OK;
}

void SerialServer::start_task(){
  xTaskCreate(serial_task_entry, "SerialTask", 4096, this, 5, NULL);  
}

void SerialServer::serial_task_entry(void *arg){
  SerialServer *server = static_cast<SerialServer*>(arg);   // Cast the parameter back to a SerialServer pointer
  server->serial_task();
  vTaskDelete(NULL);                                           
}  

int SerialServer::frame_length() const{
    if (_rx_len <= SZH)
        return 0;
    const int size = _rx_buf[SZL] + _rx_buf[SZH] * 256;
    const int length = _rx_buf[FUN] == 0x06 ? 9 + size * 2 : 9;
    return length > MAX_BUF ? -1 : length;
}

//  Serial task: collects one command, processes it and sends the response.

void SerialServer::serial_task(){
    while (1){
        const TickType_t wait = _rx_len == 0 ? portMAX_DELAY : pdMS_TO_TICKS(FRAME_GAP_MS);
        const int received = uart_read_bytes(_uart, _rx_buf + _rx_len, 1, wait);
        if (received <= 0){                                             // pause inside a command
            prt_msg("incomplete command discarded: ", _rx_buf, _rx_len);
            _rx_len = 0;
            continue;
        }
        _rx_len += received;
        const int length = frame_length();
        if (length < 0){                                                // cannot be buffered, drop it and what follows
            prt_msg("command too long, discarded: ", _rx_buf, _rx_len);
            _rx_len = 0;
            vTaskDelay(pdMS_TO_TICKS(FRAME_GAP_MS));
            uart_flush_input(_uart);
            continue;
        }
        if (length > 0 && _rx_len >= length){
            process_frame();
            _rx_len = 0;
        }
    }
}

void SerialServer::process_frame(){
  int retcode;
  bool prt_sw = false;
  if (*(_regs[CONFIG].point+COM_PRT) == 1) prt_sw = true;
  if (prt_sw){
     printf("Received %d bytes: ",_rx_len);
     for (size_t i = 0; i < _rx_len; i++)  printf("%02X ", _rx_buf[i]);
     printf("\n");
  }
  retcode = parse_cmd();
  if (prt_sw) printf("parse ret code = %d\n",retcode);
  if (retcode < 0) {                                                // error in receive message           
      if(_tx_len > 0){                                              // send reponse to error
          uart_write_bytes(_uart, _tx_buf, _tx_len);            
      }
      return;
  }
  // receive message is ok, decode opcode
  _reg_act.func = _rx_buf[FUN];
  _reg_act.address = _rx_buf[ADD];
  xQueueSend(_q_to_main, &_reg_act, portMAX_DELAY);
  if (prt_sw) printf("message sent to main\n");
  xQueueReceive(_q_from_main, &_reg_act, portMAX_DELAY);
  _tx_buf[CODE] = _reg_act.ret_code;
  if (_rx_buf[FUN] == 4) {
    for (int i = 0; i < _payload_size ; i++){                        
        _tx_buf[8+i*2] = (uint8_t)(*(_regs[_rx_buf[ADD]].point+_index+i) & 0xff );
        _tx_buf[9+i*2] = (uint8_t)((*(_regs[_rx_buf[ADD]].point+_index+i) >> 8) & 0xff);
    }
    _tx_len = resp_crc("read response: ",8 + _payload_size*2);
  }
  if ((_rx_buf[FUN] == 6)){
    _tx_len = resp_crc("write response: ",8);
  }
  if (_tx_len > 0){
      uart_write_bytes(_uart, _tx_buf, _tx_len);
  }
}

int SerialServer::parse_cmd(){
  uint16_t CRC1 = 0;                                                  // for receive message crc calcualtion
  int i;
  _tx_len = 0;

  //  receive message checks, without response 

  prt_msg("cmd: ",_rx_buf,_rx_len);            
  if (_rx_buf[RTU] != myRTU){                                          // igonre command for other RTUs, no response
    printf("cmd is not for me");
    return -1;
  }
  
  if (_rx_len < 9){                                                    // ignore too short commands - no resposne
    prt_msg("incomplete command: ",_rx_buf,_rx_len);
    return -1;
  }

  CRC1 = crc16_ccitt_false(_rx_buf,_rx_len-2);
  if (((uint8_t)(CRC1 & 0XFF)) != _rx_buf[_rx_len-2] ||  (uint8_t)((CRC1) >> 8) != _rx_buf[_rx_len-1]){
    prt_msg("CRC error: ",_rx_buf,_rx_len);                             // CRC of received message is correct - no repsonse
    return -1;
  }

  //  receive message checks, with response 

  for (i = 0; i < 7 ; i++) _tx_buf[i] = _rx_buf[i];                      // copy command header to resp header
  if (_rx_buf[ADD] >= REG_MAP_SIZE){                                    // register address is not in RTU space send response with error cpde =1
    _tx_buf[CODE] = 0x01;
    _tx_len  = resp_crc("wrong register address: ",8);
    return -1;      
  }
  _payload_size = _rx_buf[SZL] + _rx_buf[SZH] * 256;
  _index =  _rx_buf[IXL] + _rx_buf[IXH] * 256;
  if (_index + _payload_size > _regs[_rx_buf[ADD]].dim){                   // command range exceeds register array size
    _tx_buf[CODE] = 0x02;
    _tx_len  = resp_crc("range too high: ",8);
    return -1 ;
  }

  if (_payload_size > (MAX_BUF - 10)/2){                                 // command payload is too big for buffers size
    _tx_buf[CODE] = 0x03;
    _tx_len  = resp_crc("payload to big: ",8);
    return -1;
  }

  //  process receives message by cmd type (r/w)

  switch(_rx_buf[FUN]){                                                 
    case 0x06:                                                          // write command
      if (_rx_len < 9 + _payload_size*2){                               // command is too short for palyload size  
        _tx_buf[CODE] = 0x04;
        _tx_len  = resp_crc("short payload: ",8);
        return -1;
      }  
    // valid write command 
      for ( i=0; i<_payload_size; i++){                                  // copy payload to register
        *(_regs[_rx_buf[ADD]].point+_index+i) = _rx_buf[7+2*i] + _rx_buf[8+2*i]*256;  // Little-endian    
      }

    //   _tx_buf[CODE]=0;                                               // response op code will be update after command processing
    //   _tx_len = resp_crc("write response: ",8);
      return 0;
    break;

    case 0x04:                                                          // read command
    //   for (i=0; i < payload_size ; i++){                             // read register range to repsonse message
    //     _tx_buf[8+i*2] = lowByte(*(_regs[_rx_buf[ADD]].point+_index+i));
    //     _tx_buf[9+i*2] = highByte(*(_regs[_rx_buf[ADD]].point+_index+i));
    //   }
    //   _tx_buf[CODE] = 0;
    //   _tx_len = resp_crc("read response: ",8 + payload_size*2);
        return 0; 
    break;
     
    default:
      _tx_buf[CODE] = 0x05;                                             // unrecoginzed command code
      _tx_len = resp_crc("wrong command: ",8);
      return -1;
    break;
  }                                                      
}

uint16_t SerialServer::crc16_ccitt_false(const uint8_t *data, size_t len){
  uint16_t crc = 0xFFFF;
  while (len--) {
    crc ^= ((uint16_t)*data++) << 8;
    for (int i = 0; i < 8; i++) {
      if (crc & 0x8000)
        crc = (crc << 1) ^ 0x1021;
      else
        crc <<= 1;
    }
  }
  return crc;
}

int SerialServer::resp_crc(const char* when,int arg_resp_size){
  uint16_t CRC2;
  CRC2 = crc16_ccitt_false(_tx_buf, arg_resp_size);
  _tx_buf[arg_resp_size]  = (uint8_t)(CRC2 & 0xff);
  _tx_buf[arg_resp_size+1] = (uint8_t)((CRC2 >> 8) & 0xff);
  prt_msg(when,_tx_buf,arg_resp_size+2);
  return (arg_resp_size+2);
}

void SerialServer::prt_msg(const char* when, uint8_t arg_msg[], int arg_msg_size){
  bool prt_sw = false;
  if (*(_regs[CONFIG].point+COM_PRT) == 1) prt_sw = true;
  if (prt_sw){
    printf(when);
    for (int i = 0 ; i < arg_msg_size ; i++) printf("%02x,",arg_msg[i]);
    printf("\n");
  }
}
