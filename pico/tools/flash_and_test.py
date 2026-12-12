#!/usr/bin/env python3
"""Flash an RP2040/RP2350 Pico and verify ADS1256 data."""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import sys
import time
from pathlib import Path

import serial
from serial.tools import list_ports


PROTOCOL_VERSION = 5
SAMPLE = struct.Struct("<HBBIiI")
SAMPLE_MAGIC = 0xA55A
SAMPLE_MAGIC_BYTES = struct.pack("<H", SAMPLE_MAGIC)
STATUS = struct.Struct("<HBBIBBBBBB2sI")
STATUS_MAGIC = 0x5354
STATUS_MAGIC_BYTES = struct.pack("<H", STATUS_MAGIC)
COMMAND = struct.Struct("<HBBIBBBB")
COMMAND_MAGIC = 0x434D
COMMAND_CONFIGURE = 1
COMMAND_TYPES = range(1, 5)
VALID_STATES = range(4)
VALID_ERRORS = range(4)
DEFAULT_UF2 = Path(__file__).resolve().parents[1] / "build" / "ads1256_ch0.uf2"
GAIN_CODES = {1: 0, 2: 1, 4: 2, 8: 3, 16: 4, 32: 5, 64: 6}
GAIN_PROFILE_CODES = {"conservative": 0, "balanced": 1, "aggressive": 2}
STATUS_FLAG_PICO_AUTO_GAIN = 0x01
RASPBERRY_PI_VID = 0x2E8A
PICO_SDK_CDC_PID = 0x000A


def available_ports() -> str:
    ports = [
        f"{port.device}: {port.description} [{port.hwid}]"
        for port in list_ports.comports()
    ]
    return ", ".join(ports) if ports else "none"


def pico_serial_ports() -> list[list_ports.ListPortInfo]:
    matches = []
    for port in list_ports.comports():
        hardware_id = (port.hwid or "").upper()
        if port.vid == RASPBERRY_PI_VID or "VID_2E8A" in hardware_id:
            matches.append(port)
    return matches


def resolve_pico_port(explicit_port: str | None) -> str:
    if explicit_port:
        return explicit_port

    matches = pico_serial_ports()
    preferred = [port for port in matches if port.pid == PICO_SDK_CDC_PID]
    if len(preferred) == 1:
        return preferred[0].device
    if len(matches) == 1:
        return matches[0].device
    if not matches:
        raise RuntimeError(
            "No Raspberry Pi Pico (RP2040/RP2350) USB serial port found; "
            f"available ports: {available_ports()}"
        )

    devices = ", ".join(port.device for port in matches)
    raise RuntimeError(
        "Multiple Raspberry Pi Pico (RP2040/RP2350) USB serial ports "
        f"found ({devices}); use --port"
    )


def trigger_bootloader(port: str) -> None:
    print(f"Opening {port} at 1200 baud to request BOOTSEL mode...")
    try:
        serial_port = serial.Serial(port=port, baudrate=1200, timeout=0.2)
        try:
            serial_port.dtr = True
            serial_port.rts = False
            time.sleep(0.35)
        finally:
            serial_port.close()
    except serial.SerialException as error:
        # A successful reset can invalidate the handle before close completes.
        print(f"Serial handle closed during reset: {error}")


def candidate_roots() -> list[Path]:
    roots: list[Path] = []
    if os.name == "nt":
        roots.extend(Path(f"{letter}:/") for letter in "ABCDEFGHIJKLMNOPQRSTUVWXYZ")
    else:
        home = Path.home()
        roots.extend(
            [
                home / "media",
                home / "mnt",
                Path("/media"),
                Path("/mnt"),
                Path("/run/media"),
            ]
        )
    return roots


def find_bootloader_drive() -> Path | None:
    for root in candidate_roots():
        if not root.exists():
            continue
        info_files = [root / "INFO_UF2.TXT", *root.glob("*/INFO_UF2.TXT")]
        for info_file in info_files:
            if not info_file.is_file():
                continue
            try:
                text = info_file.read_text(errors="ignore")
            except OSError:
                continue
            drive_name = info_file.parent.name.upper()
            if "RP2" in text or drive_name.startswith("RPI-RP2"):
                return info_file.parent
    return None


def wait_for_bootloader_drive(timeout_s: float) -> Path:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        drive = find_bootloader_drive()
        if drive is not None:
            return drive
        time.sleep(0.25)
    raise TimeoutError(
        "The Pico bootloader drive did not appear. Confirm the serial port "
        "was idle and the installed "
        "firmware supports the Pico SDK 1200-baud BOOTSEL reset."
    )


def wait_for_drive_removal(drive: Path, timeout_s: float) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if not drive.exists():
            return
        time.sleep(0.2)


def wait_for_serial_port(
    explicit_port: str | None, timeout_s: float
) -> str:
    deadline = time.monotonic() + timeout_s
    last_error: Exception | None = None
    while time.monotonic() < deadline:
        try:
            port = resolve_pico_port(explicit_port)
        except RuntimeError as error:
            last_error = error
            time.sleep(0.25)
            continue
        try:
            test_port = serial.Serial(port=port, baudrate=115200, timeout=0.1)
            test_port.close()
            return port
        except serial.SerialException as error:
            last_error = error
            time.sleep(0.25)
    raise TimeoutError(f"Pico serial port did not enumerate again: {last_error}")


def flash_uf2(port: str, uf2_path: Path, timeout_s: float) -> None:
    if not uf2_path.is_file():
        raise FileNotFoundError(f"UF2 file not found: {uf2_path}")

    drive = find_bootloader_drive()
    if drive is None:
        trigger_bootloader(port)
        drive = wait_for_bootloader_drive(timeout_s)
    else:
        print(f"Pico bootloader is already mounted at {drive}.")

    destination = drive / uf2_path.name
    print(f"Copying {uf2_path.name} to {drive}...")
    try:
        shutil.copy2(uf2_path, destination)
    except OSError as error:
        # Windows commonly reports a transient error when the target reboots.
        if drive.exists():
            raise error
    wait_for_drive_removal(drive, timeout_s)
    print("UF2 transfer completed; waiting for the application to restart...")


def reset_capture(statistics: dict[str, object], generation: int) -> None:
    statistics["active_generation"] = generation
    statistics["configured"] = True
    statistics["expected_sequence"] = None
    statistics["raw_codes"] = []
    statistics["first_time"] = None
    statistics["last_time"] = None
    statistics["sequence_gaps"] = 0
    statistics["first_sequence"] = None
    statistics["sequence_unwrapped"] = 0


def parse_frames(buffer: bytearray, statistics: dict[str, object]) -> None:
    while len(buffer) >= 2:
        sample_offset = buffer.find(SAMPLE_MAGIC_BYTES)
        status_offset = buffer.find(STATUS_MAGIC_BYTES)
        offsets = [
            offset
            for offset in (sample_offset, status_offset)
            if offset >= 0
        ]
        if not offsets:
            del buffer[:-1]
            return
        offset = min(offsets)
        if offset:
            del buffer[:offset]

        magic = struct.unpack_from("<H", buffer)[0]
        if magic == STATUS_MAGIC:
            if len(buffer) < STATUS.size:
                return
            (
                _,
                version,
                command_type,
                request_id,
                state,
                mode,
                gain_code,
                buffer_enabled,
                error,
                channel,
                reserved,
                config_generation,
            ) = STATUS.unpack_from(buffer)
            if (
                version != PROTOCOL_VERSION
                or command_type not in COMMAND_TYPES
                or state not in VALID_STATES
                or mode > 3
                or gain_code > 6
                or buffer_enabled > 1
                or channel >= (8 if mode in (0, 3) else 4)
                or error not in VALID_ERRORS
                or reserved[0] & ~STATUS_FLAG_PICO_AUTO_GAIN
                or reserved[1] > GAIN_PROFILE_CODES["aggressive"]
            ):
                del buffer[0]
                continue

            statistics["statuses"].append(
                {
                    "command_type": command_type,
                    "request_id": request_id,
                    "state": state,
                    "mode": mode,
                    "gain_code": gain_code,
                    "buffer": buffer_enabled,
                    "error": error,
                    "channel": channel,
                    "pico_auto_gain": bool(
                        reserved[0] & STATUS_FLAG_PICO_AUTO_GAIN
                    ),
                    "gain_profile": reserved[1],
                    "generation": config_generation,
                }
            )
            reset_for_configuration = (
                command_type == COMMAND_CONFIGURE
                and request_id == int(statistics["request_id"])
            )
            reset_for_pico_auto_gain = (
                reserved[0] & STATUS_FLAG_PICO_AUTO_GAIN
                and request_id == 0
            )
            if (
                (reset_for_configuration or reset_for_pico_auto_gain)
                and state == 1
                and error == 0
            ):
                reset_capture(statistics, config_generation)
            del buffer[: STATUS.size]
            continue

        if magic != SAMPLE_MAGIC or len(buffer) < SAMPLE.size:
            return

        _, version, flags, sequence, raw_code, generation = (
            SAMPLE.unpack_from(buffer)
        )
        if version != PROTOCOL_VERSION or flags != 0:
            del buffer[0]
            continue

        generation_counts = statistics["generation_counts"]
        generation_counts[generation] = (
            int(generation_counts.get(generation, 0)) + 1
        )

        active_generation = statistics["active_generation"]
        if active_generation is None or generation != int(active_generation):
            del buffer[: SAMPLE.size]
            continue

        expected = statistics["expected_sequence"]
        if expected is not None:
            delta = (sequence - int(expected)) & 0xFFFFFFFF
            if delta > 1000:
                statistics["sequence_resyncs"] = (
                    int(statistics["sequence_resyncs"]) + 1
                )
                statistics["expected_sequence"] = None
                del buffer[: SAMPLE.size]
                continue
            statistics["sequence_gaps"] = (
                int(statistics["sequence_gaps"]) + delta
            )
            statistics["sequence_unwrapped"] = (
                int(statistics["sequence_unwrapped"]) + delta + 1
            )
        else:
            statistics["first_sequence"] = sequence
            statistics["sequence_unwrapped"] = 0

        now = time.monotonic()
        if statistics["first_time"] is None:
            statistics["first_time"] = now
        statistics["last_time"] = now
        statistics["expected_sequence"] = (sequence + 1) & 0xFFFFFFFF
        statistics["raw_codes"].append(raw_code)  # type: ignore[union-attr]
        del buffer[: SAMPLE.size]


def read_and_check(
    port: str,
    duration_s: float,
    vref: float,
    pga: float,
    mode: str,
    invert: bool,
    channel: int,
    gain: int,
    gain_control: str,
    gain_profile: str,
    buffer_enabled: bool,
    expected_voltage: float | None,
    voltage_tolerance: float,
    minimum_rate: float,
    maximum_rate: float,
    request_id: int,
) -> None:
    statistics: dict[str, object] = {
        "request_id": request_id,
        "active_generation": None,
        "configured": False,
        "expected_sequence": None,
        "raw_codes": [],
        "first_time": None,
        "last_time": None,
        "sequence_gaps": 0,
        "first_sequence": None,
        "sequence_unwrapped": 0,
        "sequence_resyncs": 0,
        "statuses": [],
        "generation_counts": {},
    }
    buffer = bytearray()

    with serial.Serial(port=port, baudrate=115200, timeout=0.05) as serial_port:
        serial_port.dtr = True
        serial_port.rts = True
        time.sleep(0.2)
        serial_port.reset_input_buffer()
        protocol_mode = (
            2
            if mode == "differential" and invert
            else 1
            if mode == "differential"
            else 3
            if invert
            else 0
        )
        gain_byte = GAIN_CODES[gain]
        gain_byte |= GAIN_PROFILE_CODES[gain_profile] << 4
        if gain_control == "pico":
            gain_byte |= 0x80
        command = COMMAND.pack(
            COMMAND_MAGIC,
            PROTOCOL_VERSION,
            COMMAND_CONFIGURE,
            request_id,
            protocol_mode,
            gain_byte,
            1 if buffer_enabled else 0,
            channel,
        )
        serial_port.write(command)
        serial_port.flush()

        started = time.monotonic()
        while time.monotonic() - started < duration_s:
            chunk = serial_port.read(16384)
            if chunk:
                buffer.extend(chunk)
                parse_frames(buffer, statistics)

    raw_codes: list[int] = statistics["raw_codes"]  # type: ignore[assignment]
    if len(raw_codes) < 100:
        raise RuntimeError(
            f"Only received {len(raw_codes)} ADS1256 frames; available ports: "
            f"{available_ports()}"
        )

    first_time = float(statistics["first_time"])
    last_time = float(statistics["last_time"])
    elapsed = max(last_time - first_time, 1e-9)
    measured_rate = (len(raw_codes) - 1) / elapsed
    sequence_rate = (
        int(statistics["sequence_unwrapped"])
    ) / elapsed
    average_raw = sum(raw_codes) / len(raw_codes)
    average_voltage = average_raw / 8388607.0 * (2.0 * vref / pga)
    minimum_voltage = min(raw_codes) / 8388607.0 * (2.0 * vref / pga)
    maximum_voltage = max(raw_codes) / 8388607.0 * (2.0 * vref / pga)

    print(
        f"Frames={len(raw_codes)}, measured rate={measured_rate:.1f} SPS, "
        f"sequence rate={sequence_rate:.1f} SPS, "
        f"sequence gaps={statistics['sequence_gaps']}"
    )
    print(
        "Generation counts="
        + ", ".join(
            f"{generation}:{count}"
            for generation, count in sorted(
                statistics["generation_counts"].items()
            )
        )
    )
    print(
        f"Raw average={average_raw:.1f}, voltage average={average_voltage:.6f} V, "
        f"range={minimum_voltage:.6f}..{maximum_voltage:.6f} V"
    )
    statuses: list[dict[str, int]] = statistics["statuses"]  # type: ignore[assignment]
    if statuses:
        latest_status = statuses[-1]
        print(
            f"Device state={latest_status['state']}, mode={latest_status['mode']}, "
            f"channel={latest_status['channel']}, "
            f"gain_code={latest_status['gain_code']}, buffer={latest_status['buffer']}, "
            f"pico_auto_gain={latest_status['pico_auto_gain']}, "
            f"gain_profile={latest_status['gain_profile']}, "
            f"generation={latest_status['generation']}"
        )

    failures: list[str] = []
    if not minimum_rate <= measured_rate <= maximum_rate:
        failures.append(
            f"sample rate {measured_rate:.1f} outside {minimum_rate:.1f}..{maximum_rate:.1f}"
        )
    if not minimum_rate <= sequence_rate <= maximum_rate:
        failures.append(
            f"sequence rate {sequence_rate:.1f} outside {minimum_rate:.1f}..{maximum_rate:.1f}"
        )
    if expected_voltage is not None:
        voltage_error = abs(average_voltage - expected_voltage)
        if voltage_error > voltage_tolerance:
            failures.append(
                f"voltage error {voltage_error:.6f} V exceeds {voltage_tolerance:.6f} V"
            )
    if int(statistics["sequence_gaps"]) != 0:
        failures.append(f"USB sequence gaps={statistics['sequence_gaps']}")
    if int(statistics["sequence_resyncs"]) != 0:
        failures.append(
            f"USB sequence resynchronizations={statistics['sequence_resyncs']}"
        )
    if not statistics["configured"]:
        failures.append("configuration status was not received")
    elif statuses:
        latest_status = statuses[-1]
        if latest_status["error"] != 0:
            failures.append(f"Pico status error={latest_status['error']}")
        if latest_status["state"] != 1:
            failures.append(f"Pico state={latest_status['state']}, expected streaming")
        if latest_status["mode"] != protocol_mode:
            failures.append(f"Pico mode={latest_status['mode']} does not match command")
        if latest_status["channel"] != channel:
            failures.append(
                f"Pico channel={latest_status['channel']} does not match command"
            )
        if (
            gain_control == "manual"
            and latest_status["gain_code"] != GAIN_CODES[gain]
        ):
            failures.append(
                f"Pico gain_code={latest_status['gain_code']} does not match command"
            )
        if latest_status["pico_auto_gain"] != (gain_control == "pico"):
            failures.append("Pico auto-gain policy does not match command")
        if latest_status["gain_profile"] != GAIN_PROFILE_CODES[gain_profile]:
            failures.append("Pico gain profile does not match command")
        if bool(latest_status["buffer"]) != buffer_enabled:
            failures.append("Pico buffer state does not match command")

    if failures:
        raise RuntimeError("; ".join(failures))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--port",
        default=None,
        help="Pico USB CDC port; omitted to auto-detect by VID/PID",
    )
    parser.add_argument("--uf2", type=Path, default=DEFAULT_UF2)
    parser.add_argument("--skip-flash", action="store_true", help="test the running image")
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--vref", type=float, default=2.5)
    parser.add_argument(
        "--pga",
        type=float,
        default=None,
        help="conversion gain override; defaults to --gain",
    )
    parser.add_argument(
        "--mode",
        choices=("single", "differential"),
        default="single",
        help="ADS1256 input mode",
    )
    parser.add_argument(
        "--channel",
        type=int,
        default=0,
        help="single-ended channel 0..7 or differential pair 0..3",
    )
    parser.add_argument(
        "--invert",
        "--invert-differential",
        dest="invert",
        action="store_true",
        help="reverse the ADS1256 MUX input order",
    )
    parser.add_argument("--gain", type=int, choices=tuple(GAIN_CODES), default=1)
    parser.add_argument(
        "--gain-control",
        choices=("manual", "pico"),
        default="manual",
        help="manual gain or firmware-managed auto gain",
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
    parser.add_argument("--expected-voltage", type=float, default=1.6)
    parser.add_argument("--voltage-tolerance", type=float, default=0.15)
    parser.add_argument("--minimum-rate", type=float, default=28500.0)
    parser.add_argument("--maximum-rate", type=float, default=31500.0)
    parser.add_argument("--boot-timeout", type=float, default=20.0)
    args = parser.parse_args()
    pga = float(args.gain) if args.pga is None else args.pga
    if pga <= 0.0:
        parser.error("--pga must be positive")
    channel_limit = 7 if args.mode == "single" else 3
    if not 0 <= args.channel <= channel_limit:
        parser.error(f"--channel must be 0..{channel_limit} for {args.mode} mode")
    try:
        port = resolve_pico_port(args.port)
        if not args.skip_flash:
            flash_uf2(port, args.uf2.resolve(), args.boot_timeout)
        port = wait_for_serial_port(args.port, args.boot_timeout)
        read_and_check(
            port,
            args.seconds,
            args.vref,
            pga,
            args.mode,
            args.invert,
            args.channel,
            args.gain,
            args.gain_control,
            args.gain_profile,
            not args.no_buffer,
            args.expected_voltage,
            args.voltage_tolerance,
            args.minimum_rate,
            args.maximum_rate,
            1,
        )
    except (OSError, RuntimeError, TimeoutError, serial.SerialException) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        print(f"Available serial ports: {available_ports()}", file=sys.stderr)
        return 1

    print("PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

