#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "csv_export.h"
#include "measurement_model.h"

namespace {

bool NearlyEqual(double actual, double expected, double tolerance) {
    return std::abs(actual - expected) <= tolerance;
}

}  // namespace

int main() {
    MeterSettings settings;
    settings.quantity = MeterQuantity::Voltage;
    settings.referenceVoltage = 2.5;

    MeasurementModel source;
    source.LoadGraphPoints({300.0, 300.001, 300.002, 300.003},
                           {-0.2f, -0.1f, 0.0f, 0.1f}, settings,
                           1700000000.123456);

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        "pico_meter_csv_export_smoke.csv";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    CsvExportSummary summary;
    std::string error;
    if (!ExportCsvFile(path, source, 300.001, 300.002, summary, error)) {
        std::cerr << "CSV export failed: " << error << "\n";
        return 1;
    }
    if (summary.sampleCount != 2u ||
        !NearlyEqual(summary.firstGraphTimeSeconds, 300.001, 1.0e-12) ||
        !NearlyEqual(summary.lastGraphTimeSeconds, 300.002, 1.0e-12)) {
        std::cerr << "CSV export range selection failed\n";
        std::filesystem::remove(path, ignored);
        return 1;
    }

    std::ifstream input(path);
    std::vector<std::string> lines;
    for (std::string line; std::getline(input, line);) {
        lines.push_back(std::move(line));
    }
    std::filesystem::remove(path, ignored);

    if (lines.size() != 3u ||
        lines[0] != "timestamp_utc,measurement_V") {
        std::cerr << "CSV header or row count failed\n";
        return 1;
    }
    const auto timestampAndValue = [](const std::string& line,
                                      const std::string& expectedPrefix,
                                      const std::string& expectedValue) {
        const size_t separator = line.find(',');
        return separator == 30u && line.size() > 31u && line[29] == 'Z' &&
               line.rfind(expectedPrefix, 0u) == 0u &&
               line.substr(separator + 1u) == expectedValue;
    };
    if (!timestampAndValue(lines[1], "2023-11-14T22:13:20.1244",
                           "-0.100000001") ||
        !timestampAndValue(lines[2], "2023-11-14T22:13:20.1254", "0")) {
        std::cerr << "CSV timestamp or measurement formatting failed: "
                  << lines[1] << " | " << lines[2] << "\n";
        return 1;
    }

    if (ExportCsvFile(path, source, 400.0, 401.0, summary, error) ||
        error != "No samples are available in the selected range.") {
        std::cerr << "CSV empty-range validation failed\n";
        return 1;
    }

    std::cout << "CSV export smoke test passed\n";
    return 0;
}
