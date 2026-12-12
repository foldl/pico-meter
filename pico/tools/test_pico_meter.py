from __future__ import annotations

import struct
import tempfile
import unittest
from pathlib import Path

import pico_meter
from pico_meter import MeterConfig, _FrameDecoder


def sample_frame(
    sequence: int,
    raw_code: int,
    generation: int,
) -> bytes:
    return pico_meter.SAMPLE.pack(
        pico_meter.SAMPLE_MAGIC,
        pico_meter.PROTOCOL_VERSION,
        0,
        sequence,
        raw_code,
        generation,
    )


def status_frame(
    request_id: int,
    state: int,
    generation: int,
    gain_code: int = 0,
) -> bytes:
    return pico_meter.STATUS.pack(
        pico_meter.STATUS_MAGIC,
        pico_meter.PROTOCOL_VERSION,
        pico_meter.COMMAND_CONFIGURE,
        request_id,
        state,
        0,
        gain_code,
        1,
        0,
        0,
        b"\x00\x01",
        generation,
    )


class FakeSerial:
    def __init__(self, chunks: list[bytes]) -> None:
        self.chunks = chunks
        self.is_open = True

    @property
    def in_waiting(self) -> int:
        return len(self.chunks[0]) if self.chunks else 0

    def read(self, _size: int) -> bytes:
        return self.chunks.pop(0) if self.chunks else b""

    def close(self) -> None:
        self.is_open = False


class FrameDecoderTests(unittest.TestCase):
    def test_decodes_fragmented_sample_and_status(self) -> None:
        decoder = _FrameDecoder()
        payload = status_frame(1, 1, 2) + sample_frame(10, 1234, 2)

        frames = []
        for index in range(0, len(payload), 5):
            frames.extend(decoder.feed(payload[index : index + 5]))

        self.assertEqual([kind for kind, _ in frames], ["status", "sample"])
        self.assertEqual(frames[1][1][3], 10)
        self.assertEqual(frames[1][1][4], 1234)

    def test_skips_leading_noise(self) -> None:
        decoder = _FrameDecoder()
        payload = b"noise" + sample_frame(1, -10, 3)
        frames = decoder.feed(payload)
        self.assertEqual(len(frames), 1)
        self.assertEqual(frames[0][0], "sample")


class ConversionTests(unittest.TestCase):
    def test_voltage_conversion_and_timestamps(self) -> None:
        config = MeterConfig(quantity="voltage", gain=2)
        fake = FakeSerial(
            [
                status_frame(1, 1, 2, pico_meter.GAIN_CODES[2]),
                sample_frame(100, 8388607, 2),
                sample_frame(101, -8388607, 2),
            ]
        )
        meter = pico_meter.PicoMeter(fake, config, "FAKE")
        status = meter._decode_status(
            _FrameDecoder().feed(fake.chunks[0])[0][1]
        )
        meter._set_active_status(status)
        fake.chunks.pop(0)

        readings = meter.readings()
        first = next(readings)
        second = next(readings)
        self.assertAlmostEqual(first.voltage, 2.5)
        self.assertAlmostEqual(second.voltage, -2.5)
        self.assertEqual(first.raw_code, 8388607)
        self.assertGreater(
            second.timestamp_unix_ns,
            first.timestamp_unix_ns,
        )
        self.assertAlmostEqual(
            second.timestamp_unix_ns - first.timestamp_unix_ns,
            1_000_000_000 / config.sample_rate_hz,
            delta=1000,
        )

    def test_current_conversion_uses_shunt(self) -> None:
        config = MeterConfig(
            quantity="current",
            gain=1,
            shunt_resistance_ohms=5.0,
        )
        fake = FakeSerial([sample_frame(1, 8388607, 1)])
        meter = pico_meter.PicoMeter(fake, config, "FAKE")
        reading = next(meter.readings())
        self.assertAlmostEqual(reading.voltage, 5.0)
        self.assertAlmostEqual(reading.value, 1.0)
        self.assertEqual(reading.unit, "A")

    def test_reverse_modes_select_expected_mux_mode(self) -> None:
        self.assertEqual(
            MeterConfig(mode="single", reverse=True).mode_code,
            3,
        )
        self.assertEqual(
            MeterConfig(mode="differential", reverse=True).mode_code,
            2,
        )

    def test_invalid_channel_is_rejected(self) -> None:
        with self.assertRaises(ValueError):
            MeterConfig(mode="differential", channel=4)


if __name__ == "__main__":
    unittest.main()
