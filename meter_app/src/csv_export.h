#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

class MeasurementModel;

struct CsvExportSummary {
    size_t sampleCount = 0;
    double firstGraphTimeSeconds = 0.0;
    double lastGraphTimeSeconds = 0.0;
};

bool ExportCsvFile(const std::filesystem::path& path,
                   const MeasurementModel& model, double startGraphTimeSeconds,
                   double endGraphTimeSeconds, CsvExportSummary& summary,
                   std::string& error);
