#!/usr/bin/env python3
"""Configure and log an RP2040/ADS1256 meter over its USB CDC protocol.

The importable API yields converted readings with UTC wall-clock timestamps:

    from pico_meter import MeterConfig, PicoMeter

    config = MeterConfig(quantity="voltage", channel=0, gain=1)
    with PicoMeter.open("/dev/ttyACM0", config) as meter:
        for reading in meter.readings():
            process(reading.timestamp_utc, reading.value, reading.unit)

Run this file with --help for the command-line logger.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import struct
import sys
import time
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Iterator, Literal

import serial
from serial.tools import list_ports


PROTOCOL_VERSION = 5
USB_BAUD_RATE = 115200
SAMPLE_RATE_HZ = 30000.0
FULL_SCALE_CODE = 8388607.0

SAMPLE = struct.Struct("<HBBIiI")
STATUS = struct.Struct("<HBBIBBBBBB2sI")
COMMAND = struct.Struct("<HBBIBBBB")

SAMPLE_MAGIC = 0xA55A
STATUS_MAGIC = 0x5354
COMMAND_MAGIC = 0x434D

COMMAND_CONFIGURE = 1
COMMAND_STOP = 3

GAIN_CODES = {1: 0, 2: 1, 4: 2, 8: 3, 16: 4, 32: 5, 64: 6}
GAIN_VALUES = {code: gain for gain, code in GAIN_CODES.items()}
GAIN_PROFILE_CODES = {
    "conservative": 0,
    "balanced": 1,
    "aggressive": 2,
}
GAIN_PROFILE_NAMES = {
    code: name for name, code in GAIN_PROFILE_CODES.items()
}
MODE_CODES = {
    ("single", False): 0,
    ("differential", False): 1,
    ("differential", True): 2,
    ("single", True): 3,
}

STATE_NAMES = {
    0: "stopped",
    1: "streaming",
    2: "configuring",
    3: "error",
}
ERROR_NAMES = {
    0: "none",
    1: "invalid configuration",
    2: "ADS1256 configuration failed",
    3: "ADS1256 read failed",
}

RASPBERRY_PI_VID = 0x2E8A
PICO_SDK_CDC_PID = 0x000A

CSV_FIELDS = (
    "sequence",
    "timestamp_utc",
    "elapsed_seconds",
    "value",
    "unit",
    "voltage_V",
    "raw_code",
    "gain",
    "config_generation",
)


class MeterError(RuntimeError):
    """Base error for connection, configuration, or protocol failures."""


class ProtocolError(MeterError):
    """The device sent an invalid frame or rejected a configuration."""


@dataclass(frozen=True)
class SerialPort:
    device: str
    description: str
    serial_number: str | None
    vid: int | None
    pid: int | None


@dataclass(frozen=True)
class MeterConfig:
    """Measurement parameters sent to the firmware."""

    quantity: Literal["voltage", "current"] = "voltage"
    mode: Literal["single", "differential"] = "single"
    channel: int = 0
    reverse: bool = False
    gain: int = 1
    gain_control: Literal["manual", "pico"] = "manual"
    gain_profile: Literal["conservative", "balanced", "aggressive"] = (
        "balanced"
    )
    buffer_enabled: bool = True
    reference_voltage: float = 2.5
    shunt_resistance_ohms: float = 5.0
    sample_rate_hz: float = SAMPLE_RATE_HZ

    def __post_init__(self) -> None:
        if self.quantity not in ("voltage", "current"):
            raise ValueError("quantity must be 'voltage' or 'current'")
        if self.mode not in ("single", "differential"):
            raise ValueError("mode must be 'single' or 'differential'")
        channel_limit = 7 if self.mode == "single" else 3
        if not 0 <= self.channel <= channel_limit:
            raise ValueError(
                f"channel must be 0..{channel_limit} for {self.mode} mode"
            )
        if self.gain not in GAIN_CODES:
            raise ValueError(f"gain must be one of {tuple(GAIN_CODES)}")
        if self.gain_control not in ("manual", "pico"):
            raise ValueError("gain_control must be 'manual' or 'pico'")
        if self.gain_profile not in GAIN_PROFILE_CODES:
            raise ValueError(
                f"gain_profile must be one of {tuple(GAIN_PROFILE_CODES)}"
            )
        if not math.isfinite(self.reference_voltage) or (
            self.reference_voltage <= 0.0
        ):
            raise ValueError("reference_voltage must be positive")
        if not math.isfinite(self.shunt_resistance_ohms) or (
            self.shunt_resistance_ohms <= 0.0
        ):
            raise ValueError("shunt_resistance_ohms must be positive")
        if not math.isfinite(self.sample_rate_hz) or self.sample_rate_hz <= 0.0:
            raise ValueError("sample_rate_hz must be positive")

    @property
    def unit(self) -> str:
        return "A" if self.quantity == "current" else "V"

    @property
    def mode_code(self) -> int:
        return MODE_CODES[(self.mode, self.reverse)]

    @property
    def gain_byte(self) -> int:
        value = GAIN_CODES[self.gain]
        value |= GAIN_PROFILE_CODES[self.gain_profile] << 4
        if self.gain_control == "pico":
            value |= 0x80
        return value


@dataclass(frozen=True)
class DeviceStatus:
    command_type: int
    request_id: int
    state: int
    mode: int
    gain: int
    buffer_enabled: bool
    error: int
    channel: int
    pico_auto_gain: bool
    gain_profile: str
    config_generation: int

    @property
    def state_name(self) -> str:
        return STATE_NAMES.get(self.state, f"unknown({self.state})")

    @property
    def error_name(self) -> str:
        return ERROR_NAMES.get(self.error, f"unknown({self.error})")


@dataclass(frozen=True)
class Reading:
    """One converted sample ready for online or offline processing."""

    sequence: int
    timestamp_utc: datetime
    timestamp_unix_ns: int
    elapsed_seconds: float
    value: float
    unit: Literal["V", "A"]
    voltage: float
    raw_code: int
    gain: int
    config_generation: int


def pico_serial_ports() -> list[SerialPort]:
    """Return connected serial ports whose USB vendor ID is Raspberry Pi."""

    ports: list[SerialPort] = []
    for port in list_ports.comports():
        hardware_id = (port.hwid or "").upper()
        if port.vid == RASPBERRY_PI_VID or "VID_2E8A" in hardware_id:
            ports.append(
                SerialPort(
                    device=port.device,
                    description=port.description or "",
                    serial_number=port.serial_number,
                    vid=port.vid,
                    pid=port.pid,
                )
            )
    return sorted(ports, key=lambda item: item.device)


def resolve_pico_port(port: str | None = None) -> str:
    """Use an explicit port or detect one unambiguous Raspberry Pi CDC port."""

    if port:
        return port

    ports = pico_serial_ports()
    preferred = [item for item in ports if item.pid == PICO_SDK_CDC_PID]
    if len(preferred) == 1:
        return preferred[0].device
    if len(ports) == 1:
        return ports[0].device
    if not ports:
        raise MeterError(
            "No Raspberry Pi USB serial port found. "
            "Connect the meter or pass --port."
        )

    devices = ", ".join(item.device for item in ports)
    raise MeterError(
        f"Multiple Raspberry Pi USB serial ports found ({devices}). "
        "Pass the intended --port explicitly."
    )


def _format_wall_time(timestamp_ns: int) -> datetime:
    seconds, nanoseconds = divmod(timestamp_ns, 1_000_000_000)
    return datetime.fromtimestamp(seconds, timezone.utc).replace(
        microsecond=nanoseconds // 1000
    )


def _format_wall_text(timestamp_ns: int) -> str:
    seconds, nanoseconds = divmod(timestamp_ns, 1_000_000_000)
    prefix = datetime.fromtimestamp(seconds, timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%S"
    )
    return f"{prefix}.{nanoseconds:09d}Z"


class _FrameDecoder:
    def __init__(self) -> None:
        self.buffer = bytearray()

    def feed(
        self, data: bytes
    ) -> list[tuple[str, tuple[object, ...]]]:
        self.buffer.extend(data)
        frames: list[tuple[str, tuple[object, ...]]] = []
        sample_magic = struct.pack("<H", SAMPLE_MAGIC)
        status_magic = struct.pack("<H", STATUS_MAGIC)

        while len(self.buffer) >= 2:
            sample_offset = self.buffer.find(sample_magic)
            status_offset = self.buffer.find(status_magic)
            offsets = [
                offset
                for offset in (sample_offset, status_offset)
                if offset >= 0
            ]
            if not offsets:
                del self.buffer[:-1]
                break

            offset = min(offsets)
            if offset:
                del self.buffer[:offset]

            magic = struct.unpack_from("<H", self.buffer)[0]
            if magic == STATUS_MAGIC:
                if len(self.buffer) < STATUS.size:
                    break
                fields = STATUS.unpack_from(self.buffer)
                if not self._valid_status(fields):
                    del self.buffer[0]
                    continue
                frames.append(("status", fields))
                del self.buffer[: STATUS.size]
            elif magic == SAMPLE_MAGIC:
                if len(self.buffer) < SAMPLE.size:
                    break
                fields = SAMPLE.unpack_from(self.buffer)
                if not self._valid_sample(fields):
                    del self.buffer[0]
                    continue
                frames.append(("sample", fields))
                del self.buffer[: SAMPLE.size]
            else:
                del self.buffer[0]

        return frames

    @staticmethod
    def _valid_status(fields: tuple[object, ...]) -> bool:
        (
            magic,
            version,
            command_type,
            _request_id,
            state,
            mode,
            gain_code,
            buffer_enabled,
            error,
            channel,
            reserved,
            _generation,
        ) = fields
        single_ended = mode in (0, 3)
        channel_limit = 8 if single_ended else 4
        return (
            magic == STATUS_MAGIC
            and version == PROTOCOL_VERSION
            and 1 <= command_type <= 4
            and state in STATE_NAMES
            and mode in MODE_CODES.values()
            and gain_code in GAIN_VALUES
            and buffer_enabled in (0, 1)
            and channel < channel_limit
            and error in ERROR_NAMES
            and not (reserved[0] & ~0x01)
            and reserved[1] in GAIN_PROFILE_NAMES
        )

    @staticmethod
    def _valid_sample(fields: tuple[object, ...]) -> bool:
        magic, version, flags, _sequence, _raw_code, _generation = fields
        return (
            magic == SAMPLE_MAGIC
            and version == PROTOCOL_VERSION
            and flags == 0
        )


class PicoMeter:
    """Configured ADS1256 stream with converted Python readings."""

    def __init__(
        self,
        serial_port: serial.Serial,
        config: MeterConfig,
        port_name: str,
    ) -> None:
        self._serial = serial_port
        self.config = config
        self.port_name = port_name
        self._decoder = _FrameDecoder()
        self._closed = False
        self._request_id = 1
        self._generation_gain: dict[int, int] = {}
        self._current_gain = config.gain
        self._config_generation = 0
        self._sequence_anchor: int | None = None
        self._previous_sequence: int | None = None
        self._unwrapped_sequence = 0
        self._monotonic_anchor_ns: int | None = None
        self._wall_anchor_ns: int | None = None
        self._first_timestamp_ns: int | None = None
        self._last_timestamp_ns: int | None = None
        self._samples = 0
        self._sequence_gaps = 0

    @classmethod
    def open(
        cls,
        port: str | None,
        config: MeterConfig,
        *,
        configure_timeout_s: float = 3.0,
    ) -> "PicoMeter":
        resolved_port = resolve_pico_port(port)
        try:
            serial_port = serial.Serial(
                resolved_port,
                baudrate=USB_BAUD_RATE,
                timeout=0.1,
                write_timeout=0.5,
            )
        except serial.SerialException as error:
            raise MeterError(f"Cannot open {resolved_port}: {error}") from error

        meter = cls(serial_port, config, resolved_port)
        try:
            serial_port.dtr = True
            serial_port.rts = True
            time.sleep(0.1)
            serial_port.reset_input_buffer()
            meter.configure(timeout_s=configure_timeout_s)
        except Exception:
            meter.close(send_stop=False)
            raise
        return meter

    def __enter__(self) -> "PicoMeter":
        return self

    def __exit__(self, *_exc_info: object) -> None:
        self.close()

    def __iter__(self) -> Iterator[Reading]:
        return self.readings()

    def configure(self, *, timeout_s: float = 3.0) -> DeviceStatus:
        """Send the measurement settings and wait for matching device status."""

        self._ensure_open()
        request_id = self._next_request_id()
        command = COMMAND.pack(
            COMMAND_MAGIC,
            PROTOCOL_VERSION,
            COMMAND_CONFIGURE,
            request_id,
            self.config.mode_code,
            self.config.gain_byte,
            1 if self.config.buffer_enabled else 0,
            self.config.channel,
        )
        self._serial.write(command)
        self._serial.flush()

        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            for kind, fields in self._read_frames(0.1):
                if kind != "status":
                    continue
                status = self._decode_status(fields)
                if status.request_id != request_id:
                    continue
                if status.state == 3 or status.error != 0:
                    raise ProtocolError(
                        "Device rejected configuration: "
                        f"{status.error_name} ({status.state_name})"
                    )
                if status.state != 1:
                    raise ProtocolError(
                        f"Unexpected device state after configure: "
                        f"{status.state_name}"
                    )
                self._set_active_status(status)
                return status

        raise MeterError(
            f"Timed out waiting for configuration response on {self.port_name}"
        )

    def readings(self) -> Iterator[Reading]:
        """Yield converted readings until the connection closes or stop() is called."""

        self._ensure_open()
        while True:
            if not self._serial.is_open:
                return
            frames = self._read_frames(0.1)
            if not frames:
                continue
            for kind, fields in frames:
                if kind == "status":
                    self._apply_status(self._decode_status(fields))
                    continue

                _, _, _, sequence, raw_code, generation = fields
                yield self._make_reading(
                    int(sequence),
                    int(raw_code),
                    int(generation),
                )

    def stop(self) -> None:
        """Ask the firmware to stop acquisition without closing the serial port."""

        if self._closed or not self._serial.is_open:
            return
        request_id = self._next_request_id()
        self._serial.write(
            COMMAND.pack(
                COMMAND_MAGIC,
                PROTOCOL_VERSION,
                COMMAND_STOP,
                request_id,
                self.config.mode_code,
                self.config.gain_byte,
                1 if self.config.buffer_enabled else 0,
                self.config.channel,
            )
        )
        self._serial.flush()

    def close(self, *, send_stop: bool = True) -> None:
        if self._closed:
            return
        try:
            if send_stop:
                self.stop()
        finally:
            self._closed = True
            self._serial.close()

    @property
    def samples_received(self) -> int:
        return self._samples

    @property
    def sequence_gaps(self) -> int:
        return self._sequence_gaps

    def _next_request_id(self) -> int:
        request_id = self._request_id
        self._request_id = (self._request_id + 1) & 0xFFFFFFFF
        if self._request_id == 0:
            self._request_id = 1
        return request_id

    def _ensure_open(self) -> None:
        if self._closed or not self._serial.is_open:
            raise MeterError("The Pico meter connection is closed")

    def _read_frames(
        self, timeout_s: float
    ) -> list[tuple[str, tuple[object, ...]]]:
        deadline = time.monotonic() + timeout_s
        frames: list[tuple[str, tuple[object, ...]]] = []
        while time.monotonic() < deadline:
            chunk = self._serial.read(
                max(self._serial.in_waiting, 4096)
            )
            if not chunk:
                continue
            frames.extend(self._decoder.feed(chunk))
            if frames:
                break
        return frames

    @staticmethod
    def _decode_status(fields: tuple[object, ...]) -> DeviceStatus:
        (
            _magic,
            _version,
            command_type,
            request_id,
            state,
            _mode,
            gain_code,
            buffer_enabled,
            error,
            channel,
            reserved,
            generation,
        ) = fields
        return DeviceStatus(
            command_type=int(command_type),
            request_id=int(request_id),
            state=int(state),
            mode=int(_mode),
            gain=GAIN_VALUES[int(gain_code)],
            buffer_enabled=bool(buffer_enabled),
            error=int(error),
            channel=int(channel),
            pico_auto_gain=bool(reserved[0] & 0x01),
            gain_profile=GAIN_PROFILE_NAMES[int(reserved[1])],
            config_generation=int(generation),
        )

    def _set_active_status(self, status: DeviceStatus) -> None:
        self._current_gain = status.gain
        self._config_generation = status.config_generation
        self._generation_gain[status.config_generation] = status.gain

    def _apply_status(self, status: DeviceStatus) -> None:
        if status.config_generation >= self._config_generation:
            self._current_gain = status.gain
            self._config_generation = status.config_generation
        self._generation_gain[status.config_generation] = status.gain

    def _make_reading(
        self, sequence: int, raw_code: int, generation: int
    ) -> Reading:
        gain = self._generation_gain.get(generation, self._current_gain)
        if self._sequence_anchor is None:
            self._sequence_anchor = sequence
            self._unwrapped_sequence = 0
            self._monotonic_anchor_ns = time.monotonic_ns()
            self._wall_anchor_ns = time.time_ns()
        else:
            assert self._previous_sequence is not None
            delta = (sequence - self._previous_sequence) & 0xFFFFFFFF
            if delta > 1000:
                raise ProtocolError(
                    "Sample sequence jumped unexpectedly "
                    f"from {self._previous_sequence} to {sequence}"
                )
            self._sequence_gaps += max(0, delta - 1)
            self._unwrapped_sequence += delta
        self._previous_sequence = sequence
        self._samples += 1

        assert self._wall_anchor_ns is not None
        elapsed_ns = round(
            self._unwrapped_sequence * 1_000_000_000
            / self.config.sample_rate_hz
        )
        timestamp_ns = self._wall_anchor_ns + elapsed_ns
        if self._first_timestamp_ns is None:
            self._first_timestamp_ns = timestamp_ns
        self._last_timestamp_ns = timestamp_ns

        voltage = (
            raw_code
            / FULL_SCALE_CODE
            * (2.0 * self.config.reference_voltage / gain)
        )
        value = (
            voltage / self.config.shunt_resistance_ohms
            if self.config.quantity == "current"
            else voltage
        )
        return Reading(
            sequence=sequence,
            timestamp_utc=_format_wall_time(timestamp_ns),
            timestamp_unix_ns=timestamp_ns,
            elapsed_seconds=elapsed_ns / 1_000_000_000,
            value=value,
            unit=self.config.unit,
            voltage=voltage,
            raw_code=raw_code,
            gain=gain,
            config_generation=generation,
        )


def _write_metadata(
    path: Path,
    config: MeterConfig,
    port_name: str,
    started_utc: datetime,
) -> Path:
    metadata_path = path.with_suffix(path.suffix + ".json")
    metadata = {
        "schema": "pico-meter-log/v1",
        "created_utc": started_utc.isoformat(),
        "port": port_name,
        "csv": path.name,
        "protocol_version": PROTOCOL_VERSION,
        "config": asdict(config),
        "timestamp_source": (
            "Host UTC anchor advanced by firmware sequence at "
            f"{config.sample_rate_hz:g} samples/s"
        ),
    }
    metadata_path.write_text(
        json.dumps(metadata, indent=2) + "\n",
        encoding="utf-8",
    )
    return metadata_path


def _log_csv(
    meter: PicoMeter,
    output: Path,
    duration_s: float | None,
    print_every: int,
    quiet: bool,
) -> int:
    started_utc = datetime.now(timezone.utc)
    metadata_path = _write_metadata(
        output, meter.config, meter.port_name, started_utc
    )
    last_report = time.monotonic()
    count = 0

    if not quiet:
        print(
            f"Logging {meter.config.quantity} from {meter.port_name} to "
            f"{output}",
            flush=True,
        )
        print(f"Metadata: {metadata_path}", flush=True)
        print("Press Ctrl+C to stop.", flush=True)

    with output.open("w", newline="", encoding="utf-8") as csv_file:
        writer = csv.DictWriter(csv_file, fieldnames=CSV_FIELDS)
        writer.writeheader()
        for reading in meter.readings():
            writer.writerow(
                {
                    "sequence": reading.sequence,
                    "timestamp_utc": _format_wall_text(
                        reading.timestamp_unix_ns
                    ),
                    "elapsed_seconds": f"{reading.elapsed_seconds:.9f}",
                    "value": f"{reading.value:.12g}",
                    "unit": reading.unit,
                    "voltage_V": f"{reading.voltage:.12g}",
                    "raw_code": reading.raw_code,
                    "gain": reading.gain,
                    "config_generation": reading.config_generation,
                }
            )
            count += 1

            if print_every and count % print_every == 0:
                print(
                    f"{_format_wall_text(reading.timestamp_unix_ns)} "
                    f"{reading.value:.9g} {reading.unit}",
                    flush=True,
                )
            if not quiet and time.monotonic() - last_report >= 5.0:
                print(
                    f"Samples: {count}, latest: {reading.value:.9g} "
                    f"{reading.unit}, gain: x{reading.gain}",
                    flush=True,
                )
                last_report = time.monotonic()
            if duration_s is not None and (
                reading.elapsed_seconds >= duration_s
            ):
                break

    return count


def _duration_value(text: str) -> float | None:
    value = float(text)
    if value == 0.0:
        return None
    if value < 0.0:
        raise argparse.ArgumentTypeError("duration must be >= 0")
    return value


def _positive_float(text: str) -> float:
    value = float(text)
    if not math.isfinite(value) or value <= 0.0:
        raise argparse.ArgumentTypeError("value must be positive")
    return value


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Configure an RP2040/ADS1256 meter and log converted "
            "voltage or current readings to CSV."
        )
    )
    parser.add_argument(
        "--port",
        help="USB CDC port such as COMx or /dev/ttyACM0; required for multiple Picos",
    )
    parser.add_argument(
        "--list-ports",
        action="store_true",
        help="list detected Raspberry Pi serial ports and exit",
    )
    parser.add_argument(
        "--quantity",
        choices=("voltage", "current"),
        default="voltage",
        help="converted reading to log (default: voltage)",
    )
    parser.add_argument(
        "--mode",
        choices=("single", "differential"),
        default="single",
        help="ADS1256 input mode (default: single)",
    )
    parser.add_argument(
        "--channel",
        type=int,
        default=0,
        help="single-ended channel 0..7 or differential pair 0..3",
    )
    parser.add_argument(
        "--reverse",
        action="store_true",
        help="reverse the ADS1256 MUX input order",
    )
    parser.add_argument(
        "--gain",
        type=int,
        choices=tuple(GAIN_CODES),
        default=1,
        help="manual or initial PGA gain (default: 1)",
    )
    parser.add_argument(
        "--gain-control",
        choices=("manual", "pico"),
        default="manual",
        help="manual gain or firmware-managed automatic gain",
    )
    parser.add_argument(
        "--gain-profile",
        choices=tuple(GAIN_PROFILE_CODES),
        default="balanced",
        help="Pico auto-gain response profile",
    )
    parser.add_argument(
        "--no-buffer",
        action="store_true",
        help="disable the ADS1256 analog input buffer",
    )
    parser.add_argument(
        "--vref",
        type=_positive_float,
        default=2.5,
        help="ADS1256 reference voltage in volts (default: 2.5)",
    )
    parser.add_argument(
        "--shunt",
        type=_positive_float,
        default=5.0,
        help="current-mode shunt resistance in ohms (default: 5)",
    )
    parser.add_argument(
        "--sample-rate",
        type=_positive_float,
        default=SAMPLE_RATE_HZ,
        help="timeline clock rate in samples/s (default: 30000)",
    )
    parser.add_argument(
        "--duration",
        type=_duration_value,
        default=None,
        metavar="SECONDS",
        help="stop after this many elapsed seconds; 0 or omitted runs until Ctrl+C",
    )
    parser.add_argument(
        "--output",
        type=Path,
        help="CSV path; defaults to meter_<timestamp>.csv in the current folder",
    )
    parser.add_argument(
        "--print-every",
        type=int,
        default=0,
        metavar="N",
        help="print every Nth reading (default: only periodic summaries)",
    )
    parser.add_argument(
        "--quiet",
        action="store_true",
        help="suppress progress output",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    if args.list_ports:
        ports = pico_serial_ports()
        if not ports:
            print("No Raspberry Pi USB serial ports found.")
            return 0
        for port in ports:
            identity = f" PID={port.pid:04X}" if port.pid is not None else ""
            serial_number = (
                f" serial={port.serial_number}" if port.serial_number else ""
            )
            print(
                f"{port.device}: {port.description} "
                f"VID={port.vid:04X}{identity}{serial_number}"
            )
        return 0

    if args.print_every < 0:
        parser.error("--print-every must be >= 0")

    try:
        config = MeterConfig(
            quantity=args.quantity,
            mode=args.mode,
            channel=args.channel,
            reverse=args.reverse,
            gain=args.gain,
            gain_control=args.gain_control,
            gain_profile=args.gain_profile,
            buffer_enabled=not args.no_buffer,
            reference_voltage=args.vref,
            shunt_resistance_ohms=args.shunt,
            sample_rate_hz=args.sample_rate,
        )
    except ValueError as error:
        parser.error(str(error))

    output = args.output
    if output is None:
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        output = Path(f"meter_{stamp}.csv")
    output = output.resolve()
    if output.parent and not output.parent.exists():
        print(f"ERROR: output folder does not exist: {output.parent}", file=sys.stderr)
        return 1

    meter: PicoMeter | None = None
    started = time.monotonic()
    try:
        meter = PicoMeter.open(args.port, config)
        count = _log_csv(
            meter,
            output,
            args.duration,
            args.print_every,
            args.quiet,
        )
        elapsed = max(time.monotonic() - started, 1e-9)
        if not args.quiet:
            print(
                f"Stopped after {count} samples, "
                f"{count / elapsed:.1f} samples/s; "
                f"sequence gaps: {meter.sequence_gaps}"
            )
        return 0
    except KeyboardInterrupt:
        if not args.quiet and meter is not None:
            print(
                f"\nStopped by user after {meter.samples_received} samples; "
                f"sequence gaps: {meter.sequence_gaps}"
            )
        return 0
    except (MeterError, OSError, serial.SerialException) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    finally:
        if meter is not None:
            meter.close()


if __name__ == "__main__":
    raise SystemExit(main())
