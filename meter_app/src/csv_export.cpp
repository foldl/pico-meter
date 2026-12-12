#include "csv_export.h"

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <limits>
#include <system_error>

#include "measurement_model.h"

namespace {

struct WallTimeParts {
    int64_t seconds = 0;
    int32_t nanoseconds = 0;
};

bool SplitWallTime(double wallTimeSeconds, WallTimeParts& parts) {
    if (!std::isfinite(wallTimeSeconds)) {
        return false;
    }

    double wholeSeconds = 0.0;
    const double fraction = std::modf(wallTimeSeconds, &wholeSeconds);
    parts.seconds = (int64_t)wholeSeconds;
    int64_t nanoseconds =
        (int64_t)std::llround(fraction * 1.0e9);
    if (nanoseconds >= 1000000000ll) {
        ++parts.seconds;
        nanoseconds -= 1000000000ll;
    } else if (nanoseconds < 0ll) {
        --parts.seconds;
        nanoseconds += 1000000000ll;
    }
    parts.nanoseconds = (int32_t)nanoseconds;
    return true;
}

bool FormatSecondPrefix(int64_t seconds, char* output, size_t outputSize) {
    const time_t time = (time_t)seconds;
    std::tm utc = {};
#if defined(_WIN32)
    if (gmtime_s(&utc, &time) != 0) {
        return false;
    }
#else
    if (gmtime_r(&time, &utc) == nullptr) {
        return false;
    }
#endif

    const int written = std::snprintf(
        output, outputSize, "%04d-%02d-%02dT%02d:%02d:%02d",
        utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
        utc.tm_min, utc.tm_sec);
    return written > 0 && (size_t)written < outputSize;
}

bool FormatWallTime(double wallTimeSeconds, char* output, size_t outputSize) {
    WallTimeParts parts;
    if (!SplitWallTime(wallTimeSeconds, parts)) {
        return false;
    }
    char prefix[24] = {};
    if (!FormatSecondPrefix(parts.seconds, prefix, sizeof(prefix))) {
        return false;
    }
    const int written = std::snprintf(
        output, outputSize, "%s.%09ldZ", prefix, (long)parts.nanoseconds);
    return written > 0 && (size_t)written < outputSize;
}

size_t LowerBoundTime(const MeasurementModel& model, double timeSeconds) {
    size_t low = 0u;
    size_t high = model.GraphCount();
    while (low < high) {
        const size_t middle = low + (high - low) / 2u;
        if (model.GraphAt(middle).timeSeconds < timeSeconds) {
            low = middle + 1u;
        } else {
            high = middle;
        }
    }
    return low;
}

size_t UpperBoundTime(const MeasurementModel& model, double timeSeconds) {
    size_t low = 0u;
    size_t high = model.GraphCount();
    while (low < high) {
        const size_t middle = low + (high - low) / 2u;
        if (model.GraphAt(middle).timeSeconds <= timeSeconds) {
            low = middle + 1u;
        } else {
            high = middle;
        }
    }
    return low;
}

}  // namespace

bool ExportCsvFile(const std::filesystem::path& path,
                   const MeasurementModel& model, double startGraphTimeSeconds,
                   double endGraphTimeSeconds, CsvExportSummary& summary,
                   std::string& error) {
    summary = {};
    error.clear();

    if (model.GraphCount() == 0u) {
        error = "There is no captured data to export.";
        return false;
    }
    if (!std::isfinite(startGraphTimeSeconds) ||
        !std::isfinite(endGraphTimeSeconds)) {
        error = "The CSV export range is invalid.";
        return false;
    }
    if (startGraphTimeSeconds > endGraphTimeSeconds) {
        std::swap(startGraphTimeSeconds, endGraphTimeSeconds);
    }

    const size_t first = LowerBoundTime(model, startGraphTimeSeconds);
    const size_t lastExclusive = UpperBoundTime(model, endGraphTimeSeconds);
    if (first >= lastExclusive) {
        error = "No samples are available in the selected range.";
        return false;
    }

    const GraphPoint firstPoint = model.GraphAt(first);
    const double firstWallTime =
        model.WallTimeForGraphTime(firstPoint.timeSeconds);
    char timestamp[40] = {};
    if (!FormatWallTime(firstWallTime, timestamp, sizeof(timestamp))) {
        error = "The capture does not have a valid wall-clock timeline.";
        return false;
    }

    std::filesystem::path temporary = path;
    temporary += L".tmp";
    std::error_code removeError;
    std::filesystem::remove(temporary, removeError);

    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "Cannot create the CSV file.";
        return false;
    }

    const char* unit =
        model.Settings().quantity == MeterQuantity::Current ? "A" : "V";
    output << "timestamp_utc,measurement_" << unit << "\n";

    char row[128] = {};
    char secondPrefix[24] = {};
    int64_t lastSecond = std::numeric_limits<int64_t>::min();
    const size_t sampleCount = lastExclusive - first;
    for (size_t index = first; index < lastExclusive && output; ++index) {
        const GraphPoint point = model.GraphAt(index);
        const double wallTime =
            model.WallTimeForGraphTime(point.timeSeconds);
        WallTimeParts parts;
        if (!SplitWallTime(wallTime, parts)) {
            output.close();
            std::filesystem::remove(temporary, removeError);
            error = "The capture contains an invalid wall-clock timestamp.";
            return false;
        }
        if (parts.seconds != lastSecond) {
            if (!FormatSecondPrefix(parts.seconds, secondPrefix,
                                    sizeof(secondPrefix))) {
                output.close();
                std::filesystem::remove(temporary, removeError);
                error = "The capture contains an invalid wall-clock timestamp.";
                return false;
            }
            lastSecond = parts.seconds;
        }
        const int timestampLength = std::snprintf(
            timestamp, sizeof(timestamp), "%s.%09ldZ", secondPrefix,
            (long)parts.nanoseconds);
        if (timestampLength <= 0 ||
            (size_t)timestampLength >= sizeof(timestamp)) {
            output.close();
            std::filesystem::remove(temporary, removeError);
            error = "Cannot format a CSV timestamp.";
            return false;
        }

        char* rowEnd = row + sizeof(row);
        char* cursor =
            std::copy(timestamp, timestamp + timestampLength, row);
        if (cursor == rowEnd) {
            output.close();
            std::filesystem::remove(temporary, removeError);
            error = "Cannot format a CSV row.";
            return false;
        }
        *cursor++ = ',';
        const auto converted = std::to_chars(
            cursor, rowEnd, (double)point.value, std::chars_format::general,
            (int)std::numeric_limits<float>::max_digits10);
        if (converted.ec != std::errc()) {
            output.close();
            std::filesystem::remove(temporary, removeError);
            error = "Cannot format a CSV measurement.";
            return false;
        }
        cursor = converted.ptr;
        *cursor++ = '\n';
        output.write(row, cursor - row);
    }

    output.flush();
    const bool wroteFile = output.good();
    output.close();
    if (!wroteFile) {
        std::filesystem::remove(temporary, removeError);
        error = "Writing the CSV file failed.";
        return false;
    }

    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(temporary, removeError);
        error = "Cannot replace the destination CSV file.";
        return false;
    }

    summary.sampleCount = sampleCount;
    summary.firstGraphTimeSeconds = firstPoint.timeSeconds;
    summary.lastGraphTimeSeconds =
        model.GraphAt(lastExclusive - 1u).timeSeconds;
    return true;
}
