# Gravimetric flow sensor 4

An ESP32-C6 controller (server) measures weight with an ADS1231 load cell ADC and
fill time with two level sensors. A command line client on a Windows or Linux PC
starts tests and reads the results over a 3.3 V TTL serial line.

This version replaces the Wi-Fi link of `grav_sensor_flow_3` with a serial link. The
protocol, the registers and the tests are unchanged; all Wi-Fi code is removed.

| Part | Files |
| --- | --- |
| Server firmware (PlatformIO, ESP-IDF) | `src/main.cpp`, `lib/SerialServer`, `lib/ads1231`, `lib/StatusLed` |
| Client (Python 3, needs pyserial) | `flow_client.py`, `flow_sensor_cfg.json` |
| `w2g` recordings for regression checks | `tests/`, see `tests/README.md` |

## Hardware

Board: ESP32-C6-DevKitM-1.

| Signal | GPIO | Connect to |
| --- | --- | --- |
| Serial TX | 7 | RX of the USB serial adapter |
| Serial RX | 6 | TX of the USB serial adapter |
| GND | GND | GND of the adapter |
| ADS1231 SCLK, DOUT, PWDN | 17, 16, 18 | load cell ADC |
| Volume low level sensor | 20 | sensor output, active high (internal pull-up) |
| Volume high level sensor | 19 | sensor output, active high (internal pull-up) |
| Status LED | 8 | on board RGB LED, powered from the 5 V rail |

The adapter (CP2102, FT232, CH340 or similar) must be set to **3.3 V**. A 5 V adapter
or a real RS-232 port (±12 V) damages the ESP32; a real RS-232 port needs a MAX3232
level shifter. Do not use the pins printed TX/RX on the board (GPIO16/17), they
belong to the ADS1231.

The board's USB port is kept for firmware upload and the serial monitor (debug log).

Power the board through USB or the 5V pin. Feeding 3.3 V to the 3V3 pin runs the
ESP32 but leaves the RGB LED unpowered, so it stays off.

## Build and upload the firmware

```
pio run -t upload
pio device monitor
```

`platformio.ini` uses `/dev/ttyACM0` for upload and monitor; change it to the board's
port (on Windows, for example, `COM3`). At boot the log shows
`serial server on UART1, TX GPIO7, RX GPIO6, 115200 baud`.

### Check which firmware is on the board

Every image holds an app description: project name, version (`git describe` at build
time, `-dirty` for uncommitted changes), build date and ESP-IDF version. To read it
without changing the board (esptool resets it):

```
python ~/.platformio/packages/tool-esptoolpy/esptool.py --chip esp32c6 -p /dev/ttyACM0 read_flash 0x20000 0x200 app.bin
python -c "d=open('app.bin','rb').read()[0x20:0x120];s=lambda a,b:d[a:b].split(b'\0')[0].decode();print(s(48,80),s(16,48),s(96,112),s(80,96),'IDF',s(112,144))"
```

The output is, for example, `grav_flow_sensor_4 a32c998 Dec  8 2026 11:30:00 IDF 5.5.0`.
The version is only refreshed when CMake reconfigures; run `pio run -t clean` before a
build that should carry the current commit.

## Install the client

1. Install Python 3 and pyserial: `pip install pyserial`
2. Keep `flow_client.py` and `flow_sensor_cfg.json` in the same folder.
3. Connect the adapter and run any command. If `serial_port` in
   `flow_sensor_cfg.json` is empty or not an active port, the client lists the active
   serial ports, connects to the one you select and saves it to `serial_port`.
   - Windows: the adapter is a `COM` port, for example `COM5`
   - Linux: usually `/dev/ttyUSB0`; the user must be in the `dialout` group. Ports
     with no hardware behind them (`/dev/ttyS*`) are not listed.
   - Select the USB serial adapter, not the board's own USB port (`/dev/ttyACM0`,
     "USB JTAG/serial debug unit"), which carries only the debug log.

Optional Windows exe: `pyinstaller fs.spec` creates `dist/fs.exe`. Copy
`flow_sensor_cfg.json` next to it and run `fs <command>` instead of
`python flow_client.py <command>`.

## Commands

Weights are in 10 mg units: 1250 is 12.5 g.

| Command | Action and output |
| --- | --- |
| `python flow_client.py cal <test_weight>` | Averages 25 raw ADC readings with `test_weight` on the scale. Prints the raw weight and appends `test_weight,raw_weight` to the calibration file. |
| `python flow_client.py w2t [samples_count]` | Weight to time: averages `samples_count` (10-5000) readings, one about every 0.1 s. Prints the average weight and the loop counter. |
| `python flow_client.py w2g [weight_increment]` | Weight to increment (500-4000): waits for flow, then reads until the weight rises by `weight_increment` above the weight before the flow, or `weight_timeout` ends. Taps on the vessel are ignored, see [w2g flow detection](#w2g-flow-detection). Prints the result, the samples counted from flow start, dt (time from flow start to the stop, timed by the board) and the flow, `weight_increment` / dt, in mg/s and g/h. |
| `python flow_client.py vol` | Volume test: waits for the low sensor, then for the high sensor. Prints the result and the fill time in 0.1 s units. |
| `python flow_client.py get` | Saves the samples of the last `w2t` or `w2g` to the samples file, one weight in 10 mg per line. Not available after `cal`. |

An omitted `w2t` or `w2g` argument is taken from `samples_counts` or `target` in the
configuration. A result is `done`, `timeout` or `error`; the exit code is 0 only for
`done`. The CSV files are written next to the client, and the samples file is
overwritten by every `get`.

The board LED is dim green while a test runs and off otherwise (only when powered
through USB or the 5V pin). Only one test runs at a time; a second start is refused
until the first ends.

## w2g flow detection

The sensor measures flows of 200-8000 g/h (55-2222 mg/s). Samples come every 0.1 s and
the load cell noise at rest is about 8 mg (standard deviation). `run_weight2inc` in
`src/main.cpp` works in these steps:

1. **Tracked weight.** Flow adds at most 22 x 10 mg per sample. A sample that differs from
   the last accepted one by more than `TRACK_NOISE_10MG` + `TRACK_STEP_10MG` per sample
   since then is a disturbance (vessel tapped or pressed) and the last accepted weight
   is kept. Steps 2-5 use the tracked weight; `get` returns the raw samples.
2. **Filter.** A 5 sample median (`FLOW_MEDIAN_SAMPLES`) removes spikes up to 0.2 s.
3. **Rise.** The filtered weight is more than 40 mg (`FLOW_SENSE_10MG`) above the baseline,
   the highest filtered weight of the window before the last second. Recovery from a dip
   only gets back to the baseline, so it is no rise.
4. **Confirm.** The rise holds for 1 s (`FLOW_CONFIRM_SAMPLES`) and grows by 40 mg
   (`FLOW_GROWTH_10MG`). A bump ends before that, a step does not keep growing.
5. **Tare and start.** The baseline (weight before the rise) is the tare. Flow start is
   dated back to the first rise sample less the filter delay, so the confirmation does
   not change the stop weight or the reported fill time.
6. **Stop.** The test is done when the tracked weight is above tare + `weight_increment`.
7. **dt.** The time from the flow start sample (step 5) to the stop sample, from the
   board's clock at each conversion, in ms. It covers the same samples as `stat_2`, so it
   is about `stat_2` x 100 ms, but it stays right if the ADC rate is not exactly 10
   samples per second. Flow = `weight_increment` / dt. On a timeout dt runs to the last
   sample, and it is 0 if no flow was sensed.

Limits:

- No flow is detected in the first 2.4 s of a test (filter and baseline windows).
- Pouring within 0.5 s after tapping the vessel gives a tare 40-90 mg too high; wait 1 s.
- Taps near the target are not handled: a tap tail can be accepted for one sample and
  stop the test up to about 0.4 g early. At 2222 mg/s, tapping while the target is
  reached can stop it up to 0.9 g late.
- A press held for 2 s or longer is accepted as weight.
- Typical overshoot past the target is 10-20 mg at 150-300 mg/s.

After changing any of these constants, check the result against the recordings in
`tests/` (see `tests/README.md`).

## Configuration: flow_sensor_cfg.json

| Key | Default | Meaning |
| --- | --- | --- |
| `serial_port` | `/dev/ttyUSB0` | Adapter port |
| `baudrate` | `115200` | Must equal `SERIAL_BAUDRATE` in `src/main.cpp` |
| `samples_file` | `weight_samples` | File for `get`, `.csv` is added |
| `calibration_file` | `calibrate` | File for `cal`, `.csv` is added |
| `weight_timeout` | `480` | `w2g` timeout in s, at most 500 (5000 samples) |
| `cal_div`, `cal_offset` | `14171`, `-1970` | Calibration: `weight_10mg = cal_offset + raw * 100 / cal_div` |
| `target` | `1000` | Default `w2g` increment, 10 mg units |
| `samples_counts` | `500` | Default `w2t` sample count |
| `stable_time` | `100` | Level sensor must stay high this long, ms |
| `vol_timeout_low`, `vol_timeout_high` | `200`, `600` | Volume test timeouts, s |
| `volume_0`, `volume` | `3.0`, `12.2` | Not used yet |

Every test command sends the configuration to the server before starting.

## Changing the baud rate

Set the same value in both places:

1. `SERIAL_BAUDRATE` in `src/main.cpp`, then build and upload.
2. `baudrate` in `flow_sensor_cfg.json`.

A mismatch shows as `no response from server`.

## Protocol

Same frames as the Wi-Fi versions: little-endian words, CRC-16/CCITT-FALSE, RTU ID 1,
read function 4 and write function 6. Serial settings are 8 data bits, no parity, 1
stop bit, no flow control. The server takes a command's length from its header and
drops a command that stops arriving for more than 50 ms. The client resends a command
that gets no valid response up to 3 times, except the test start, which is never sent
twice.

| Address | Register | Words |
| --- | --- | --- |
| 0 | mode: 0 weight to time, 1 weight to increment, 2 volume, 3 calibrate | 1 |
| 1 | target: increment in 10 mg, or sample count | 1 |
| 2 | test: write 1 to start | 1 |
| 3 | vol_stat: state, fill time in 0.1 s | 2 |
| 4 | weight_stat: state, value, count, samples available, dt in ms (low word, high word) | 6 |
| 5 | samples: 32 signed weights in 10 mg | 32 |
| 6 | pointer: write an index to copy 32 samples from it into register 5 | 1 |
| 7 | config: low, high and weight timeouts, stable time, cal_div, cal_offset, 2 reserved, 2 unused | 10 |

States: 0 pending, 1 done, 2 timeout, 3 error.

Completion codes of a valid command: 0 ok, 1 busy (test running), 2 pointer out of
range, 3 invalid value or command. A command the frame checks reject gets 1 wrong
register address, 2 range beyond the register, 3 payload too big, 4 payload too short
or 5 unknown function. A command with a CRC error or another RTU ID gets no response.

## Troubleshooting

| Message | Check |
| --- | --- |
| `cannot open <port>` | The port exists but another program (terminal, monitor) has it open. A port that does not exist brings up the port list instead |
| `No serial ports found` | USB serial adapter not connected |
| `w2g` never finds flow | Flow below 55 mg/s, or the weight did not keep rising for 1 s |
| `no response from server` | Wiring: TX to RX crossed, GND connected; adapter at 3.3 V; same baud rate on both sides; firmware running (boot log) |
| `Settings refused` or `Start refused: server completion code 1` | A test is still running, wait for it to end |
| `Start refused: server completion code 3` | Invalid setting: `cal_div` 0, or argument out of range |
| `Server has no samples to read` | Last test was `cal`, or no `w2t` or `w2g` ran since power up |
