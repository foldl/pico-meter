#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "capture_file.h"
#include "measurement_model.h"

namespace {

bool NearlyEqual(double actual, double expected, double tolerance) {
    return std::abs(actual - expected) <= tolerance;
}

}  // namespace

int main() {
    MeterSettings settings;
    settings.quantity = MeterQuantity::Current;
    settings.mode = METER_MODE_DIFFERENTIAL_REVERSED;
    settings.channel = 2;
    settings.gainCode = METER_GAIN_CODE_8;
    settings.bufferEnabled = false;
    settings.referenceVoltage = 2.5;
    settings.shuntResistanceOhms = 5.0;
    settings.picoAutoGain = true;
    settings.gainProfile = METER_GAIN_PROFILE_AGGRESSIVE;

    MeasurementModel source;
    source.LoadGraphPoints(
        {300.0, 300.001, 300.002, 300.003},
        {-0.2f, -0.1f, 0.0f, 0.1f}, settings, 2000.0);

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        "pico_meter_capture_smoke.pmcap";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    std::string error;
    if (!SaveCaptureFile(path, source, error)) {
        std::cerr << "Capture save failed: " << error << "\n";
        return 1;
    }
    const std::uintmax_t captureSize =
        std::filesystem::file_size(path, ignored);
    const std::uintmax_t expectedCaptureSize =
        72u + source.GraphCount() * 12u;
    if (ignored || captureSize != expectedCaptureSize) {
        std::cerr << "Capture does not contain per-sample timestamps\n";
        std::filesystem::remove(path, ignored);
        return 1;
    }

    MeasurementModel loaded;
    if (!LoadCaptureFile(path, loaded, error)) {
        std::cerr << "Capture load failed: " << error << "\n";
        std::filesystem::remove(path, ignored);
        return 1;
    }
    std::filesystem::remove(path, ignored);

    if (loaded.GraphCount() != source.GraphCount() ||
        loaded.Settings().quantity != settings.quantity ||
        loaded.Settings().mode != settings.mode ||
        loaded.Settings().channel != settings.channel ||
        loaded.Settings().gainCode != settings.gainCode ||
        loaded.Settings().bufferEnabled != settings.bufferEnabled ||
        loaded.Settings().picoAutoGain != settings.picoAutoGain ||
        loaded.Settings().gainProfile != settings.gainProfile ||
        !NearlyEqual(loaded.Settings().shuntResistanceOhms, 5.0, 1.0e-12)) {
        std::cerr << "Capture metadata round trip failed\n";
        return 1;
    }

    for (size_t index = 0; index < source.GraphCount(); ++index) {
        const GraphPoint expected = source.GraphAt(index);
        const GraphPoint actual = loaded.GraphAt(index);
        if (!NearlyEqual(actual.timeSeconds, expected.timeSeconds, 1.0e-12) ||
            !NearlyEqual(actual.value, expected.value, 1.0e-7)) {
            std::cerr << "Capture sample round trip failed\n";
            return 1;
        }
    }
    if (!NearlyEqual(loaded.WallTimeForGraphTime(300.003), 2000.003,
                     1.0e-9)) {
        std::cerr << "Capture wall-time round trip failed\n";
        return 1;
    }

    std::cout << "capture file smoke test passed\n";
    return 0;
}
