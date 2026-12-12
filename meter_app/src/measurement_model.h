#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "meter_protocol.h"
#include "pico_link.h"

enum class MeterQuantity {
    Voltage,
    Current,
};

struct MeterSettings {
    MeterQuantity quantity = MeterQuantity::Voltage;
    meter_mode_t mode = METER_MODE_SINGLE;
    uint8_t channel = 0;
    uint8_t gainCode = METER_GAIN_CODE_1;
    bool bufferEnabled = true;
    double referenceVoltage = 2.5;
    double shuntResistanceOhms = 5.0;
    bool picoAutoGain = false;
    meter_gain_profile_t gainProfile =
        METER_GAIN_PROFILE_BALANCED;
};

struct MeterMetrics {
    bool valid = false;
    size_t windowSamples = 0;
    uint64_t totalSamples = 0;
    uint64_t sequenceGaps = 0;
    double latestValue = 0.0;
    double latestVoltage = 0.0;
    double mean = 0.0;
    double rms = 0.0;
    double minimum = 0.0;
    double maximum = 0.0;
    double peakToPeak = 0.0;
    double standardDeviation = 0.0;
    double sampleRate = 0.0;
    double configGeneration = 0.0;
};

struct MeterRangeStatistics {
    bool valid = false;
    size_t samples = 0;
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    double durationSeconds = 0.0;
    double mean = 0.0;
    double rms = 0.0;
    double minimum = 0.0;
    double maximum = 0.0;
    double peakToPeak = 0.0;
    double standardDeviation = 0.0;
    double chargeCoulombs = 0.0;
};

struct GraphPoint {
    double timeSeconds = 0.0;
    float value = 0.0f;
};

struct GraphHistoryBin {
    double timeSeconds = 0.0;
    float minimum = 0.0f;
    float maximum = 0.0f;
    double sum = 0.0;
    double sumSquares = 0.0;
    double intervalSeconds = 0.0;
    uint32_t samples = 0;
};

class MeasurementModel {
public:
    static constexpr double kGraphSampleRate = 30000.0;
    static constexpr size_t kGraphRetentionSeconds = 3600;
    static constexpr size_t kGraphCapacity =
        (size_t)(kGraphSampleRate * (double)kGraphRetentionSeconds);
    static constexpr size_t kStatisticsWindow = 60000;
    static constexpr double kHistoryBinSeconds = 0.1;
    static constexpr size_t kHistoryCapacity = 36000;

    void Reset(const MeterSettings& settings);
    void SetSettings(const MeterSettings& settings);
    void SetSequenceGaps(uint64_t gaps);
    void Process(const std::vector<PicoSample>& samples);
    void LoadGraphPoints(std::vector<double> timesSeconds,
                         std::vector<float> values,
                         const MeterSettings& settings,
                         double firstWallTimeSeconds);
    void RefreshMetrics();
    void ResetSampleRate();

    const MeterSettings& Settings() const;
    const MeterMetrics& Metrics() const;

    size_t GraphCount() const;
    GraphPoint GraphAt(size_t chronologicalIndex) const;
    size_t HistoryCount() const;
    const GraphHistoryBin& HistoryAt(size_t chronologicalIndex) const;
    MeterRangeStatistics StatisticsForTimeRange(double startSeconds,
                                                double endSeconds) const;
    MeterRangeStatistics StatisticsForHistoryTimeRange(
        double startSeconds, double endSeconds) const;
    static MeterRangeStatistics StatisticsForGraphPoints(
        const std::vector<GraphPoint>& points, double startSeconds,
        double endSeconds);
    static MeterRangeStatistics StatisticsForHistoryBins(
        const std::vector<GraphHistoryBin>& bins, double startSeconds,
        double endSeconds);

    double RawToVoltage(int32_t rawCode) const;
    double RawToDisplayValue(int32_t rawCode) const;
    uint8_t RecommendedGainCode(double peakInputVoltage) const;
    static bool DifferentialBiasInRange(double commonModeVoltage,
                                        bool bufferEnabled);
    double WallTimeForGraphTime(double graphTimeSeconds) const;
    const char* PrimaryUnit() const;
    const char* SecondaryUnit() const;

private:
    void UpdateMetrics(bool force);
    void UpdateHistory(double timeSeconds, float value);

    MeterSettings settings_;
    MeterMetrics metrics_;
    std::unique_ptr<float[]> graphValues_;
    size_t graphHead_ = 0;
    size_t graphCount_ = 0;
    bool reviewMode_ = false;
    std::vector<double> reviewTimes_;
    std::vector<float> reviewValues_;
    MeterRangeStatistics reviewFullStatistics_;
    std::vector<GraphHistoryBin> history_ =
        std::vector<GraphHistoryBin>(kHistoryCapacity);
    size_t historyCapacity_ = kHistoryCapacity;
    size_t historyHead_ = 0;
    size_t historyCount_ = 0;
    int64_t historyCurrentBucket_ = 0;
    bool historyHasData_ = false;
    double steadyTimeAnchorSeconds_ = 0.0;
    double wallTimeAnchorSeconds_ = 0.0;
    double previousHistorySampleTimeSeconds_ = 0.0;
    uint64_t metricSampleAnchor_ = 0;
    uint64_t rateSampleAnchor_ = 0;
    uint64_t rateTimeAnchorUs_ = 0;
    uint64_t lastMetricsRefreshUs_ = 0;
};
