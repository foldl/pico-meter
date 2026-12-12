#pragma once

#include <filesystem>
#include <string>

class MeasurementModel;

bool SaveCaptureFile(const std::filesystem::path& path,
                     const MeasurementModel& model, std::string& error);

bool LoadCaptureFile(const std::filesystem::path& path,
                     MeasurementModel& model, std::string& error);
