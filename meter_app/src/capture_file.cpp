#include "capture_file.h"

#include <windows.h>

#include <bit>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <new>
#include <system_error>
#include <utility>
#include <vector>

#include "measurement_model.h"

namespace {

constexpr char kCaptureMagic[8] = {'P', 'I', 'C', 'O', 'M', 'T', 'R', '1'};
constexpr uint32_t kCaptureVersion = 1u;

#pragma pack(push, 1)
struct CaptureHeader {
    char magic[8];
    uint32_t version;
    uint32_t headerSize;
    uint64_t sampleCount;
    double firstWallTimeSeconds;
    double firstGraphTimeSeconds;
    double sampleRate;
    uint8_t quantity;
    uint8_t mode;
    uint8_t channel;
    uint8_t gainCode;
    uint8_t bufferEnabled;
    uint8_t reserved[3];
    double referenceVoltage;
    double shuntResistanceOhms;
};

struct CapturePointRecord {
    double timeSeconds;
    float value;
};
#pragma pack(pop)

static_assert(sizeof(CaptureHeader) == 72u,
              "capture header layout changed");
static_assert(sizeof(CapturePointRecord) == 12u,
              "capture point layout changed");

bool ValidSettings(const MeterSettings& settings) {
    const bool singleEnded =
        settings.mode == METER_MODE_SINGLE ||
        settings.mode == METER_MODE_SINGLE_REVERSED;
    const bool channelValid =
        singleEnded
            ? settings.channel < METER_SINGLE_CHANNEL_COUNT
            : settings.channel < METER_DIFFERENTIAL_CHANNEL_COUNT;
    return settings.quantity <= MeterQuantity::Current &&
           settings.mode <= METER_MODE_SINGLE_REVERSED &&
           channelValid &&
           settings.gainCode <= METER_GAIN_CODE_64 &&
           std::isfinite(settings.referenceVoltage) &&
           settings.referenceVoltage > 0.0 &&
           std::isfinite(settings.shuntResistanceOhms) &&
           settings.shuntResistanceOhms > 0.0;
}

MeterSettings SettingsFromHeader(const CaptureHeader& header) {
    MeterSettings settings;
    settings.quantity = (MeterQuantity)header.quantity;
    settings.mode = (meter_mode_t)header.mode;
    settings.channel = header.channel;
    settings.gainCode = header.gainCode;
    settings.bufferEnabled = header.bufferEnabled != 0u;
    settings.referenceVoltage = header.referenceVoltage;
    settings.shuntResistanceOhms = header.shuntResistanceOhms;
    settings.picoAutoGain = (header.reserved[0] & 0x01u) != 0u;
    settings.gainProfile =
        header.reserved[1] <= METER_GAIN_PROFILE_AGGRESSIVE
            ? (meter_gain_profile_t)header.reserved[1]
            : METER_GAIN_PROFILE_BALANCED;
    return settings;
}

}  // namespace

bool SaveCaptureFile(const std::filesystem::path& path,
                     const MeasurementModel& model, std::string& error) {
    static_assert(std::endian::native == std::endian::little,
                  "capture format requires a little-endian host");
    error.clear();

    const size_t count = model.GraphCount();
    if (count == 0u) {
        error = "There is no captured data to save.";
        return false;
    }

    const GraphPoint first = model.GraphAt(0);
    const GraphPoint last = model.GraphAt(count - 1u);
    const double duration = std::max(0.0, last.timeSeconds - first.timeSeconds);
    double sampleRate = model.Metrics().sampleRate;
    if (!std::isfinite(sampleRate) || sampleRate <= 0.0) {
        sampleRate =
            count > 1u && duration > 0.0
                ? (double)(count - 1u) / duration
                : MeasurementModel::kGraphSampleRate;
    }

    CaptureHeader header = {};
    std::memcpy(header.magic, kCaptureMagic, sizeof(header.magic));
    header.version = kCaptureVersion;
    header.headerSize = sizeof(CaptureHeader);
    header.sampleCount = count;
    header.firstWallTimeSeconds =
        model.WallTimeForGraphTime(first.timeSeconds);
    header.firstGraphTimeSeconds = first.timeSeconds;
    header.sampleRate = sampleRate;
    header.quantity = (uint8_t)model.Settings().quantity;
    header.mode = (uint8_t)model.Settings().mode;
    header.channel = model.Settings().channel;
    header.gainCode = model.Settings().gainCode;
    header.bufferEnabled = model.Settings().bufferEnabled ? 1u : 0u;
    header.reserved[0] =
        model.Settings().picoAutoGain ? 0x01u : 0u;
    header.reserved[1] = (uint8_t)model.Settings().gainProfile;
    header.referenceVoltage = model.Settings().referenceVoltage;
    header.shuntResistanceOhms = model.Settings().shuntResistanceOhms;

    std::filesystem::path temporary = path;
    temporary += L".tmp";
    std::error_code removeError;
    std::filesystem::remove(temporary, removeError);

    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "Cannot create the capture file.";
        return false;
    }

    output.write(reinterpret_cast<const char*>(&header), sizeof(header));
    for (size_t index = 0; index < count && output; ++index) {
        const GraphPoint point = model.GraphAt(index);
        const CapturePointRecord record = {
            point.timeSeconds,
            point.value,
        };
        output.write(reinterpret_cast<const char*>(&record), sizeof(record));
    }
    output.flush();
    const bool wroteFile = output.good();
    output.close();
    if (!wroteFile) {
        std::filesystem::remove(temporary, removeError);
        error = "Writing the capture file failed.";
        return false;
    }

    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(temporary, removeError);
        error = "Cannot replace the destination capture file.";
        return false;
    }
    return true;
}

bool LoadCaptureFile(const std::filesystem::path& path,
                     MeasurementModel& model, std::string& error) {
    static_assert(std::endian::native == std::endian::little,
                  "capture format requires a little-endian host");
    error.clear();

    std::error_code sizeError;
    const uint64_t fileSize = std::filesystem::file_size(path, sizeError);
    if (sizeError) {
        error = "Cannot open the capture file.";
        return false;
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "Cannot open the capture file.";
        return false;
    }

    CaptureHeader header = {};
    input.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!input ||
        std::memcmp(header.magic, kCaptureMagic, sizeof(header.magic)) != 0) {
        error = "This is not a Pico Meter capture file.";
        return false;
    }
    if (header.version != kCaptureVersion ||
        header.headerSize != sizeof(CaptureHeader)) {
        error = "Unsupported capture file version.";
        return false;
    }
    if (header.sampleCount == 0u ||
        header.sampleCount >
            (std::numeric_limits<size_t>::max)() ||
        header.sampleCount >
            ((std::numeric_limits<uint64_t>::max)() - sizeof(header)) /
                sizeof(CapturePointRecord)) {
        error = "The capture file has an invalid sample count.";
        return false;
    }

    const uint64_t expectedSize =
        sizeof(header) + header.sampleCount * sizeof(CapturePointRecord);
    if (fileSize != expectedSize) {
        error = "The capture file is truncated or has trailing data.";
        return false;
    }

    const MeterSettings settings = SettingsFromHeader(header);
    if (!ValidSettings(settings) ||
        !std::isfinite(header.firstWallTimeSeconds) ||
        !std::isfinite(header.firstGraphTimeSeconds) ||
        !std::isfinite(header.sampleRate) ||
        header.sampleRate <= 0.0) {
        error = "The capture metadata is invalid.";
        return false;
    }

    std::vector<double> times;
    std::vector<float> values;
    try {
        times.resize((size_t)header.sampleCount);
        values.resize((size_t)header.sampleCount);
    } catch (const std::bad_alloc&) {
        error = "Not enough memory to load this capture.";
        return false;
    }

    double previousTime = -std::numeric_limits<double>::infinity();
    for (size_t index = 0; index < times.size(); ++index) {
        CapturePointRecord record = {};
        input.read(reinterpret_cast<char*>(&record), sizeof(record));
        if (!input || !std::isfinite(record.timeSeconds) ||
            !std::isfinite(record.value) ||
            record.timeSeconds < previousTime) {
            error = "The capture contains an invalid sample.";
            return false;
        }
        previousTime = record.timeSeconds;
        times[index] = record.timeSeconds;
        values[index] = record.value;
    }
    if (std::abs(times.front() - header.firstGraphTimeSeconds) > 1.0e-6) {
        error = "The capture timeline metadata does not match its samples.";
        return false;
    }

    model.LoadGraphPoints(std::move(times), std::move(values), settings,
                          header.firstWallTimeSeconds);
    return true;
}
