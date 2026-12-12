# Pico Meter

Voltage and current meter built around a pico (RP2040 or RP2350) and ADS1256, with a
native desktop application and a Python API for automated acquisition.

The Windows application includes live statistics, live and fixed graph modes,
raw sample retention and browsing for one hour, adjustable moving-average
display smoothing, manual or automatic Y scaling, range selection, wall-clock
time labels with zoom-aware precision, recommended gain, and optional auto
gain. Captures can be saved and reopened in Review mode, and raw samples can
be exported to CSV for the full data, the visible plot window, or the current
selection.

![](images/main.png)

## Applications

- `pico`: RP2040/RP2350 firmware for SPI acquisition at 30 kSPS.
- `pico/tools/pico_meter.py`: Python configuration, streaming API, and CSV
  logger.
- `meter_app`: native Windows Dear ImGui application.
- `shared`: binary protocol shared by firmware and host.
- `imgui`: upstream Dear ImGui source.

## Wiring

| PICO | ADS1256 |
| --- | --- |
| GP18 | SCLK |
| GP19 | DIN/MOSI |
| GP20 | DOUT/MISO |
| GP21 | CS_n |
| GND | GND |
| 3V3 | DVDD |

Connect ADS1256 `RESET` and `SYNC/PDWN` to 3V3. `DRDY` is not needed.
The ADS1256 must use a 7.68 MHz clock. The firmware defaults to a 2.5 V
reference and configures the data rate for the maximum 30 kSPS.

The input channel is configurable in software. Single-ended voltage uses
`AIN0 - AINCOM` through `AIN7 - AINCOM`; differential voltage/current uses one
of `AIN0 - AIN1`, `AIN2 - AIN3`, `AIN4 - AIN5`, or `AIN6 - AIN7`.
Polarity is reversed by swapping the ADS1256 MUX inputs.

## Measurement modes

- Single-ended voltage: `AIN0 - AINCOM` through `AIN7 - AINCOM`, optionally
  reversed in the ADS1256 MUX.
- Differential voltage/current: `AIN0 - AIN1`, `AIN2 - AIN3`,
  `AIN4 - AIN5`, or `AIN6 - AIN7`, optionally reversed in the ADS1256 MUX.
- PGA gain: `x1`, `x2`, `x4`, `x8`, `x16`, `x32`, or `x64`.
- Gain control: fixed, host-managed, or pico-managed auto gain.
- Pico auto-gain profiles: Conservative, Balanced, or Aggressive.
- Analog input buffer: enabled or disabled.

Voltage conversion is:

```text
voltage = raw / 8388607 * (2 * VREF / PGA)
```

Current conversion is `voltage / shunt_resistance`. Reversed polarity is done
by the ADS1256 input MUX, not by negating samples in host software.

## Build firmware

From the repository:

```sh
cd pico
export PICO_SDK_PATH=/path/to/pico-sdk
cmake -S . -B build -G "Unix Makefiles" -DPICO_BOARD=pico
cmake --build build -j8
```

The UF2 is `pico/build/ads1256_ch0.uf2`.

For an RP2350/Pico 2 board, use `-DPICO_BOARD=pico2` and a separate build
directory such as `build-rp2350`.

## Build and run the Windows app

```powershell
cmake -S meter_app -B meter_app/build -G Ninja
cmake --build meter_app/build
ctest --test-dir meter_app/build
.\meter_app\build\pico_meter.exe
```

The app detects Pico devices by their `VID_2E8A` hardware ID and connects
automatically. If multiple Pico serial ports are present, choose the intended
port manually in the application.

Use the top `DATA` bar to switch between live and review data. `Save capture...`
writes a versioned `.pmcap` file with the current raw samples, wall-clock
anchor, and measurement settings. `Load capture...` opens that file in Review
mode while live acquisition continues in the background. `Export CSV...`
writes raw samples as `timestamp_utc,measurement_V` or
`timestamp_utc,measurement_A`; choose full data, the current plot window, or
the current selection. CSV export does not apply graph smoothing.

## Python API and logging

`pico/tools/pico_meter.py` configures the ADC and exposes converted readings
through a small Python API. Each reading contains a timezone-aware UTC
timestamp, elapsed time, voltage or current value, unit, gain, raw ADC code,
sequence number, and configuration generation.

Install the serial dependency:

```sh
python -m pip install pyserial
```

List detected Raspberry Pi serial ports:

```sh
python pico/tools/pico_meter.py --list-ports
```

Log single-ended voltage on channel 0:

```sh
python pico/tools/pico_meter.py \
  --quantity voltage --mode single --channel 0 --gain 1 \
  --duration 60 --output voltage.csv
```

Log current using a 5 ohm shunt with firmware-managed gain:

```sh
python pico/tools/pico_meter.py \
  --quantity current --mode single --channel 0 \
  --shunt 5 --gain-control pico --gain-profile balanced \
  --output current.csv
```

The logger writes a CSV file and a matching `.csv.json` metadata file. CSV
columns are:

```text
sequence,timestamp_utc,elapsed_seconds,value,unit,voltage_V,raw_code,gain,config_generation
```

Ports are detected by Raspberry Pi USB VID/PID. When more than one Raspberry
Pi serial device is connected, pass the intended port explicitly with
`--port`.

The same acquisition stream can be consumed directly for online processing:

```python
from pico.tools.pico_meter import MeterConfig, PicoMeter

config = MeterConfig(
    quantity="voltage",
    mode="single",
    channel=0,
    gain=1,
    reference_voltage=2.5,
)

with PicoMeter.open(port=None, config=config) as meter:
    for reading in meter.readings():
        print(reading.timestamp_utc, reading.value, reading.unit)
```

`PicoMeter.open(..., port=None)` auto-detects one Pico and raises an error when
multiple devices are present. Use the CSV logger or the Python `csv` module for
offline processing.

Run the Python tests with:

```sh
cd pico/tools
python -m unittest -v test_pico_meter.py
```

## Flash and test

The firmware supports the Pico SDK magic 1200-baud BOOTSEL reset. The test
script detects the Pico USB serial port by VID/PID, opens it at 1200 baud,
copies the UF2 to the bootloader drive, re-detects the application port, checks
the sample rate and frame sequence, and validates the configured ADC mode.

```powershell
python pico/tools/flash_and_test.py
```

When multiple Raspberry Pi serial devices are connected, pass the intended
port:

```powershell
python pico/tools/flash_and_test.py --port COMx
```

Test the running firmware without flashing:

```powershell
python pico/tools/flash_and_test.py --skip-flash
```

Common options include `--mode single|differential`, `--channel`,
`--invert`, `--gain`, `--gain-control manual|pico`, `--gain-profile`,
`--no-buffer`, `--vref`, `--expected-voltage`, and `--voltage-tolerance`.

The wire protocol is versioned in `shared/meter_protocol.h`. The device streams
16-byte sample frames containing sequence, signed 24-bit ADC code, and
configuration generation. The host sends 12-byte configuration commands and
receives 20-byte status frames when settings or Pico auto-gain change.
