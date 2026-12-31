"""Command line client for the grav_flow_sensor_4 server. Runs on Linux and Windows.

python flow_client.py cal <test_weight>        calibrate, append [test_weight, raw_weight] to calibration file
python flow_client.py w2t [samples_count]      weight to time, 10-5000 samples
python flow_client.py w2g [weight_increment]   weight to increment, 500-4000 x 10 mg
python flow_client.py vol                      volume test
python flow_client.py get                      save samples of last weight test to csv file

test_weight and weight_increment are in 10 mg units (1250 = 12.5 g). An omitted w2t or
w2g argument comes from samples_counts or target in flow_sensor_cfg.json, which is read
from the folder of this script (or of the exe built by PyInstaller). The csv files are written there too.

The server is connected by a 3.3 V TTL serial line (USB serial adapter set to 3.3 V).
serial_port and baudrate in flow_sensor_cfg.json select the adapter, for example
/dev/ttyUSB0 on Linux or COM5 on Windows; baudrate must match SERIAL_BAUDRATE in the
server's main.cpp. If serial_port is not available (or empty), the active serial ports are
listed and the one you select is saved to flow_sensor_cfg.json. Needs pyserial: pip install pyserial

A command that gets no valid response is sent again, up to RETRIES times. Starting a test
is never sent twice.
"""

import argparse
import csv
import json
import pathlib
import re
import sys
import time

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    sys.exit("pyserial is missing, install it with: pip install pyserial")


RTU = 1
RESPONSE_TIMEOUT_S = 1                      # largest response is 74 bytes, approx 6 ms at 115200 baud
RETRIES = 3                                 # a command that can be sent again is sent at most this many times

# Folder of the script, or of the exe when built by PyInstaller: a one-file exe runs from a
# temporary folder, so __file__ is not where the exe and its json file are.
APPLICATION_DIR = pathlib.Path(sys.executable if getattr(sys, "frozen", False) else __file__).resolve().parent
CONFIG_FILE = APPLICATION_DIR / "flow_sensor_cfg.json"

MODE_ADDRESS = 0
TARGET_ADDRESS = 1
TEST_ADDRESS = 2
VOL_STAT_ADDRESS = 3
VOL_STAT_SIZE = 2
WEIGHT_STAT_ADDRESS = 4
WEIGHT_STAT_SIZE = 6                        # [test_state, value, count, samples available to read, dt_ms low, dt_ms high]
SAMPLES_ADDRESS = 5
SAMPLES_POINTER_ADDRESS = 6
CONFIG_ADDRESS = 7
REG_SAMPLES = 32                            # samples register size in words

MODE_WEIGHT2TIME = 0
MODE_WEIGHT2INC = 1
MODE_VOLUME = 2
MODE_CALIBRATE = 3
TEST_START = 1

STATE_PENDING = 0
STATE_NAMES = {1: "done", 2: "timeout", 3: "error"}

MAX_SAMPLES = 5000                          # server samples array size
SAMPLES_PER_S = 10
MIN_SAMPLES_COUNT = 10
MIN_INCREMENT = 500
MAX_INCREMENT = 4000

CAL_TIMEOUT_S = 15                          # server needs approx 3 s for 25 samples
TIMEOUT_MARGIN_S = 10                       # client timeout > server timeout
POLL_PERIOD_S = 1                           # time between test state reads

FUNC_READ = 0x04
FUNC_WRITE = 0x06
HEADER_SIZE = 7
CODE_INDEX = 7                              # completion code follows the header


class ComError(Exception):
    """Serial port failed or the server did not answer correctly."""


class ServerError(Exception):
    """Server answered with a non zero completion code."""


class ConfigError(Exception):
    """flow_sensor_cfg.json is missing or holds a bad value."""


def crc16_ccitt_false(data):
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def build_command(func, address, size, payload=()):
    """Build a command, index is always 0. Words and CRC are little-endian."""
    cmd = bytearray([RTU, func, address, 0, 0, size & 0xFF, size >> 8])
    for word in payload:
        cmd.extend([word & 0xFF, (word >> 8) & 0xFF])
    crc = crc16_ccitt_false(cmd)
    cmd.extend([crc & 0xFF, crc >> 8])
    return bytes(cmd)


class ServerConnection:
    """The serial port to the server. Sends every command once, never retries."""

    def __init__(self, config):
        self.port_name = str(config["serial_port"])
        self.baudrate = int(config["baudrate"])
        self.port = None

    def __enter__(self):
        try:
            self.port = serial.Serial(self.port_name, self.baudrate, timeout=RESPONSE_TIMEOUT_S)
        except (serial.SerialException, ValueError) as exc:
            raise ComError(f"cannot open {self.port_name}: {exc}") from exc
        return self

    def __exit__(self, exc_type, exc, traceback):
        self.port.close()

    def _receive(self, size, received=b""):
        received = bytes(received)
        try:
            received += self.port.read(size - len(received))
        except serial.SerialException as exc:
            raise ComError(f"serial read failed: {exc}") from exc
        if len(received) < size:
            raise ComError(f"no response from server, got {len(received)} of {size} bytes")
        return received

    def _transact(self, cmd, payload_size):
        """Send cmd, check the response and return its payload bytes."""
        try:
            self.port.reset_input_buffer()                      # drop late bytes of an earlier response
            self.port.write(cmd)
        except serial.SerialException as exc:
            raise ComError(f"serial write failed: {exc}") from exc

        resp = self._receive(CODE_INDEX + 1)
        if resp[:3] != cmd[:3]:
            raise ComError(f"response does not match command: {resp.hex(' ')}")
        if resp[CODE_INDEX] != 0:                               # error response length depends on the error
            raise ServerError(f"server completion code {resp[CODE_INDEX]}")

        resp = self._receive(CODE_INDEX + 1 + payload_size + 2, resp)
        crc = crc16_ccitt_false(resp[:-2])
        if resp[-2] != crc & 0xFF or resp[-1] != crc >> 8:
            raise ComError(f"response CRC error: {resp.hex(' ')}")
        return resp[CODE_INDEX + 1:-2]

    def write_words(self, address, values):
        self._transact(build_command(FUNC_WRITE, address, len(values), values), 0)

    def write_word(self, address, value):
        self.write_words(address, [value])

    def read_words(self, address, size):
        data = self._transact(build_command(FUNC_READ, address, size), size * 2)
        return [data[i] + 256 * data[i + 1] for i in range(0, len(data), 2)]

    def run(self, operation):
        """Return operation(self), repeated on ComError up to RETRIES times. ServerError is not repeated."""
        for attempt in range(RETRIES):
            try:
                return operation(self)
            except ComError:
                if attempt == RETRIES - 1:
                    raise


def to_signed16(word):
    return word - 65536 if word >= 32768 else word


def load_config():
    try:
        with CONFIG_FILE.open(encoding="utf-8") as config_file:
            config = json.load(config_file)
        for name in ("vol_timeout_low", "vol_timeout_high", "weight_timeout", "stable_time"):
            if not 0 <= int(config[name]) <= 32767:
                raise ValueError(f"{name} must fit int16 and not be negative")
        if not 0 < int(config["cal_div"]) <= 32767:
            raise ValueError("cal_div must fit int16 and be positive")
        if not -32768 <= int(config["cal_offset"]) <= 32767:
            raise ValueError("cal_offset must fit int16")
        if int(config["weight_timeout"]) * SAMPLES_PER_S > MAX_SAMPLES:
            raise ValueError(f"weight_timeout must be at most {MAX_SAMPLES // SAMPLES_PER_S} s, samples array size is {MAX_SAMPLES}")
        for name in ("samples_file", "calibration_file"):
            if not str(config[name]).strip():
                raise ValueError(f"{name} is empty")
        config["serial_port"] = str(config.get("serial_port", "")).strip()
        if int(config["baudrate"]) <= 0:
            raise ValueError("baudrate must be positive")
        int(config["target"])
        int(config["samples_counts"])
    except (OSError, KeyError, TypeError, ValueError) as exc:
        raise ConfigError(f"{CONFIG_FILE.name}: {exc!r}") from exc
    return config


def save_config(config):
    try:
        with CONFIG_FILE.open("w", encoding="utf-8") as config_file:
            json.dump(config, config_file, indent=2)
            config_file.write("\n")
    except OSError as exc:
        raise ConfigError(f"cannot save {CONFIG_FILE.name}: {exc}") from exc


def same_port(name_a, name_b):
    # Windows port names are not case sensitive (com5 == COM5)
    if sys.platform.startswith("win"):
        return name_a.upper() == name_b.upper()
    return name_a == name_b


def select_serial_port(config):
    """Keep the configured serial_port if it is available, otherwise let the user pick one and save it."""
    # Linux lists many /dev/ttyS* ports with no hardware behind them (hwid "n/a"); hide those
    ports = [port for port in list_ports.comports() if port.hwid and port.hwid != "n/a"] or list(list_ports.comports())
    ports.sort(key=lambda port: [int(part) if part.isdigit() else part
                                 for part in re.split(r"(\d+)", port.device)])   # COM2 before COM10
    configured = config["serial_port"]
    if configured and any(same_port(port.device, configured) for port in ports):
        return
    print(f"Serial port '{configured}' is not available." if configured else "No serial port configured.")
    if not ports:
        raise ComError("No serial ports found, connect the USB serial adapter and try again")
    print("Active serial ports:")
    for number, port in enumerate(ports, 1):
        details = port.description if port.description and port.description != "n/a" else ""
        print(f"  {number}: {port.device}  {details}".rstrip())
    while True:
        try:
            answer = input(f"Select port 1-{len(ports)} (Enter to quit): ").strip()
        except EOFError:
            answer = ""
        if not answer:
            raise ComError("No serial port selected")
        if answer.isdigit() and 1 <= int(answer) <= len(ports):
            break
        print("Invalid selection")
    config["serial_port"] = ports[int(answer) - 1].device
    save_config(config)
    print(f"Using {config['serial_port']}, saved to {CONFIG_FILE.name}")


def config_words(config):
    return [int(config["vol_timeout_low"]), int(config["vol_timeout_high"]), int(config["weight_timeout"]),
            int(config["stable_time"]), int(config["cal_div"]), int(config["cal_offset"]) & 0xFFFF, 0, 0]


def start_test(server, config, mode, target=None):
    """Write config, mode, target and test registers. Return True if the server acknowledged the start."""
    def write_settings(connection):
        connection.write_words(CONFIG_ADDRESS, config_words(config))
        connection.write_word(MODE_ADDRESS, mode)
        if target is not None:
            connection.write_word(TARGET_ADDRESS, target)

    try:
        server.run(write_settings)                              # settings can be written again
    except ComError as exc:
        print(f"Server not reached, test not started: {exc}")
        return False
    except ServerError as exc:
        print(f"Settings refused: {exc}")
        return False
    try:
        server.write_word(TEST_ADDRESS, TEST_START)             # never twice
    except ComError as exc:
        print(f"Start not acknowledged, the test may be running, let it end before the next command: {exc}")
        return False
    except ServerError as exc:
        print(f"Start refused: {exc}")
        return False
    return True


def wait_for_result(server, address, size, timeout_s):
    """Read the stat register until its test state is not pending. Return its words, None on failure."""
    started = time.monotonic()
    last_error = None

    def show_elapsed():
        print(f"\rWaiting for result: {time.monotonic() - started:5.0f} s / {timeout_s} s", end="", flush=True)

    while True:
        show_elapsed()
        try:
            stat = server.run(lambda connection: connection.read_words(address, size))
        except ComError as exc:                                 # keep waiting, the line may recover
            if str(exc) != last_error:
                print(f"\n{exc}")
            last_error = str(exc)
        except ServerError as exc:
            print(f"\nCould not read test state: {exc}")
            return None
        else:
            if stat[0] != STATE_PENDING:
                show_elapsed()
                print()
                return stat
        if time.monotonic() - started >= timeout_s:
            print("\nTimeout: server did not report a result")
            return None
        time.sleep(POLL_PERIOD_S)


def state_name(state):
    return STATE_NAMES.get(state, f"unknown ({state})")


def cmd_cal(args, config, server):
    if args.test_weight < 0:
        print("test_weight must not be negative")
        return 1
    if not start_test(server, config, MODE_CALIBRATE):
        return 1
    print("Calibration started")
    stat = wait_for_result(server, WEIGHT_STAT_ADDRESS, WEIGHT_STAT_SIZE, CAL_TIMEOUT_S)
    if stat is None:
        return 1
    if stat[0] != 1:
        print(f"Calibration failed: {state_name(stat[0])}")
        return 1
    raw_weight = stat[1] + (stat[2] << 16)
    if raw_weight >= 1 << 31:                                   # signed 32 bits
        raw_weight -= 1 << 32
    calibration_file = APPLICATION_DIR / f"{str(config['calibration_file']).strip()}.csv"
    print(f"test_weight = {args.test_weight}, raw_weight = {raw_weight}")
    try:
        with calibration_file.open("a", newline="", encoding="utf-8") as csv_file:
            csv.writer(csv_file).writerow([args.test_weight, raw_weight])
    except OSError as exc:
        print(f"Not saved to {calibration_file.name}: {exc}")
        return 1
    return 0


def cmd_w2t(args, config, server):
    samples_count = int(config["samples_counts"]) if args.samples_count is None else args.samples_count
    if not MIN_SAMPLES_COUNT <= samples_count <= MAX_SAMPLES:
        print(f"samples_count must be {MIN_SAMPLES_COUNT}-{MAX_SAMPLES}, got {samples_count}")
        return 1
    if not start_test(server, config, MODE_WEIGHT2TIME, samples_count):
        return 1
    print(f"Weight to time started: {samples_count} samples")
    stat = wait_for_result(server, WEIGHT_STAT_ADDRESS, WEIGHT_STAT_SIZE,
                           samples_count // SAMPLES_PER_S + TIMEOUT_MARGIN_S)
    if stat is None:
        return 1
    print(f"Result: {state_name(stat[0])}")
    print(f"Average weight = {to_signed16(stat[1])} x 10 mg")
    print(f"Loop counter   = {stat[2]}")
    return 0 if stat[0] == 1 else 1


def cmd_w2g(args, config, server):
    increment = int(config["target"]) if args.weight_increment is None else args.weight_increment
    if not MIN_INCREMENT <= increment <= MAX_INCREMENT:
        print(f"weight_increment must be {MIN_INCREMENT}-{MAX_INCREMENT}, got {increment}")
        return 1
    if not start_test(server, config, MODE_WEIGHT2INC, increment):
        return 1
    print(f"Weight to increment started: {increment} x 10 mg")
    stat = wait_for_result(server, WEIGHT_STAT_ADDRESS, WEIGHT_STAT_SIZE,
                           int(config["weight_timeout"]) + TIMEOUT_MARGIN_S)
    if stat is None:
        return 1
    print(f"Result: {state_name(stat[0])}")
    print(f"Samples from flow start to stop = {stat[2]}")
    dt_ms = stat[4] + (stat[5] << 16)                           # flow start (tare) to stop
    if stat[0] == 1 and dt_ms > 0:
        print(f"dt = {dt_ms / 1000:.3f} s")
        print(f"Flow = target / dt = {increment * 10 * 1000 / dt_ms:.1f} mg/s = {increment * 36000 / dt_ms:.1f} g/h")
    elif dt_ms > 0:
        print(f"dt = {dt_ms / 1000:.3f} s from flow start to timeout, target not reached")
    return 0 if stat[0] == 1 else 1


def cmd_vol(args, config, server):
    if not start_test(server, config, MODE_VOLUME):
        return 1
    print("Volume test started")
    # the server waits for the low level, then for the high level, each with its own timeout
    timeout_s = int(config["vol_timeout_low"]) + int(config["vol_timeout_high"]) + TIMEOUT_MARGIN_S
    stat = wait_for_result(server, VOL_STAT_ADDRESS, VOL_STAT_SIZE, timeout_s)
    if stat is None:
        return 1
    print(f"Result: {state_name(stat[0])}")
    print(f"Time to fill = {stat[1]} ds")
    return 0 if stat[0] == 1 else 1


def cmd_get(args, config, server):
    samples_file = APPLICATION_DIR / f"{str(config['samples_file']).strip()}.csv"
    saved = 0

    def read_segment(connection, pointer):
        connection.write_word(SAMPLES_POINTER_ADDRESS, pointer)
        return connection.read_words(SAMPLES_ADDRESS, REG_SAMPLES)

    try:
        state, _, _, count, _, _ = server.run(lambda connection: connection.read_words(WEIGHT_STAT_ADDRESS, WEIGHT_STAT_SIZE))
        if state == STATE_PENDING:                              # existing file is kept in these two cases
            print("No completed weight test, samples are read after it completes")
            return 1
        if not 0 < count <= MAX_SAMPLES:                        # calibrate samples are raw and cannot be read
            print(f"Server has no samples to read (count = {count})")
            return 1
        with samples_file.open("w", newline="", encoding="utf-8") as csv_file:
            writer = csv.writer(csv_file)
            for pointer in range(0, count, REG_SAMPLES):
                words = server.run(lambda connection: read_segment(connection, pointer))
                for word in words[:count - pointer]:
                    writer.writerow([to_signed16(word)])        # signed int16 weight in 10 mg
                    saved += 1
                print(f"\rReading samples: {saved} / {count}", end="", flush=True)
    except (ComError, ServerError, OSError) as exc:
        print(f"\nSamples not read: {exc}")
        if saved > 0:
            print(f"{samples_file.name} is incomplete, it holds {saved} samples")
        return 1
    print(f"\nSaved {saved} samples to {samples_file.name}")
    return 0


def main():
    parser = argparse.ArgumentParser(description="grav_flow_sensor_4 client")
    commands = parser.add_subparsers(dest="command", required=True)
    cal = commands.add_parser("cal", help="calibrate with a known weight")
    cal.add_argument("test_weight", type=int, help="test weight in 10 mg units, 1250 = 12.5 g")
    cal.set_defaults(func=cmd_cal)
    w2t = commands.add_parser("w2t", help="weight to time")
    w2t.add_argument("samples_count", type=int, nargs="?", help=f"{MIN_SAMPLES_COUNT}-{MAX_SAMPLES}, default samples_counts in config")
    w2t.set_defaults(func=cmd_w2t)
    w2g = commands.add_parser("w2g", help="weight to increment")
    w2g.add_argument("weight_increment", type=int, nargs="?", help=f"{MIN_INCREMENT}-{MAX_INCREMENT} x 10 mg, default target in config")
    w2g.set_defaults(func=cmd_w2g)
    commands.add_parser("vol", help="volume test").set_defaults(func=cmd_vol)
    commands.add_parser("get", help="save samples of last weight test to csv file").set_defaults(func=cmd_get)
    args = parser.parse_args()
    try:
        config = load_config()
        select_serial_port(config)
        with ServerConnection(config) as server:
            return args.func(args, config, server)
    except ConfigError as exc:
        print(f"Configuration error: {exc}")
    except ComError as exc:
        print(exc)
    except KeyboardInterrupt:
        print("\nInterrupted")
        return 130
    return 1


if __name__ == "__main__":
    sys.exit(main())
