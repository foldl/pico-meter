#include <cmath>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "measurement_model.h"

namespace {

constexpr double kFullScaleCode = 8388607.0;

bool NearlyEqual(double actual, double expected, double tolerance) {
    return std::abs(actual - expected) <= tolerance;
}

int32_t CodeForVoltage(double voltage, double referenceVoltage,
                       uint8_t gainCode) {
    const double fullScale =
        2.0 * referenceVoltage / (double)METER_GAIN_VALUE(gainCode);
    return (int32_t)std::lround(voltage / fullScale * kFullScaleCode);
}

}  // namespace

int main() {
    MeterSettings settings;
    settings.referenceVoltage = 2.5;
    settings.gainCode = METER_GAIN_CODE_1;
    settings.bufferEnabled = true;

    MeasurementModel model;
    model.Reset(settings);
    if (MeasurementModel::kGraphCapacity !=
            (size_t)(MeasurementModel::kGraphSampleRate * 3600.0) ||
        MeasurementModel::kGraphRetentionSeconds != 3600u) {
        std::cerr << "Raw graph retention is not one hour\n";
        return 1;
    }
    model.Process({{1, CodeForVoltage(1.6, 2.5, settings.gainCode), 1}});
    if (!NearlyEqual(model.Metrics().latestVoltage, 1.6, 1.0e-6) ||
        std::string(model.PrimaryUnit()) != "V") {
        std::cerr << "Single-ended voltage conversion failed\n";
        return 1;
    }

    if (model.RecommendedGainCode(1.6) != METER_GAIN_CODE_2 ||
        model.RecommendedGainCode(0.07) != METER_GAIN_CODE_32 ||
        model.RecommendedGainCode(0.0) != METER_GAIN_CODE_64) {
        std::cerr << "Recommended gain calculation failed\n";
        return 1;
    }

    settings.mode = METER_MODE_DIFFERENTIAL;
    settings.quantity = MeterQuantity::Current;
    settings.shuntResistanceOhms = 5.0;
    model.SetSettings(settings);
    if (model.RecommendedGainCode(2.3e-3 * 5.0) !=
            METER_GAIN_CODE_64 ||
        model.RecommendedGainCode(3.587e-3 * 5.0) !=
            METER_GAIN_CODE_64 ||
        model.RecommendedGainCode(0.068) != METER_GAIN_CODE_32 ||
        model.RecommendedGainCode(1.6) != METER_GAIN_CODE_2) {
        std::cerr << "Differential recommended gain calculation failed\n";
        return 1;
    }
    if (!MeasurementModel::DifferentialBiasInRange(0.0, true) ||
        !MeasurementModel::DifferentialBiasInRange(3.0, true) ||
        MeasurementModel::DifferentialBiasInRange(3.3, true)) {
        std::cerr << "Buffered differential bias range failed\n";
        return 1;
    }
    settings.bufferEnabled = false;
    model.SetSettings(settings);
    if (!MeasurementModel::DifferentialBiasInRange(3.3, false)) {
        std::cerr << "Unbuffered differential bias range failed\n";
        return 1;
    }
    settings.bufferEnabled = true;
    model.SetSettings(settings);
    settings.mode = METER_MODE_SINGLE;
    settings.quantity = MeterQuantity::Voltage;

    model.Reset(settings);
    model.Process({
        {10, CodeForVoltage(1.0, 2.5, settings.gainCode), 10},
        {11, CodeForVoltage(1.1, 2.5, settings.gainCode), 10},
        {12, CodeForVoltage(1.2, 2.5, settings.gainCode), 10},
        {13, CodeForVoltage(1.3, 2.5, settings.gainCode), 10},
        {14, CodeForVoltage(1.4, 2.5, settings.gainCode), 10},
    });
    const MeterRangeStatistics range = model.StatisticsForTimeRange(
        model.GraphAt(0).timeSeconds,
        model.GraphAt(model.GraphCount() - 1u).timeSeconds);
    if (!range.valid || range.samples != 5u ||
        !NearlyEqual(range.mean, 1.2, 1.0e-5) ||
        !NearlyEqual(range.minimum, 1.0, 1.0e-6) ||
        !NearlyEqual(range.maximum, 1.4, 1.0e-6)) {
        std::cerr << "Selected range statistics failed\n";
        return 1;
    }
    const double sampleInterval =
        model.GraphAt(1).timeSeconds - model.GraphAt(0).timeSeconds;
    if (!NearlyEqual(sampleInterval, 1.0 / 30000.0, 1.0e-7)) {
        std::cerr << "Raw graph time mapping failed\n";
        return 1;
    }

    std::vector<GraphHistoryBin> history;
    history.reserve(model.HistoryCount());
    for (size_t index = 0; index < model.HistoryCount(); ++index) {
        history.push_back(model.HistoryAt(index));
    }
    const MeterRangeStatistics historyRange =
        MeasurementModel::StatisticsForHistoryBins(
            history, history.front().timeSeconds - 0.05,
            history.back().timeSeconds + 0.05);
    if (!historyRange.valid || historyRange.samples != 5u ||
        !NearlyEqual(historyRange.mean, 1.2, 1.0e-5) ||
        !NearlyEqual(historyRange.minimum, 1.0, 1.0e-6) ||
        !NearlyEqual(historyRange.maximum, 1.4, 1.0e-6)) {
        std::cerr << "History range statistics failed\n";
        return 1;
    }
    const MeterRangeStatistics directHistoryRange =
        model.StatisticsForHistoryTimeRange(
            history.front().timeSeconds - 0.05,
            history.back().timeSeconds + 0.05);
    if (!directHistoryRange.valid ||
        directHistoryRange.samples != historyRange.samples ||
        !NearlyEqual(directHistoryRange.mean, historyRange.mean, 1.0e-12)) {
        std::cerr << "Direct history statistics failed\n";
        return 1;
    }

    const double nowWallTime =
        std::chrono::duration<double>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    const double graphWallTime = model.WallTimeForGraphTime(
        model.GraphAt(model.GraphCount() - 1u).timeSeconds);
    if (std::abs(graphWallTime - nowWallTime) > 5.0) {
        std::cerr << "Wall-clock mapping failed\n";
        return 1;
    }

    const size_t graphCountBeforeGainChange = model.GraphCount();
    const double firstTimeBeforeGainChange = model.GraphAt(0).timeSeconds;
    const double lastTimeBeforeGainChange =
        model.GraphAt(graphCountBeforeGainChange - 1u).timeSeconds;
    settings.gainCode = METER_GAIN_CODE_2;
    model.SetSettings(settings);
    if (model.GraphCount() != graphCountBeforeGainChange ||
        !NearlyEqual(model.GraphAt(0).timeSeconds,
                     firstTimeBeforeGainChange, 1.0e-12) ||
        !NearlyEqual(
            model.GraphAt(model.GraphCount() - 1u).timeSeconds,
            lastTimeBeforeGainChange, 1.0e-12)) {
        std::cerr << "Gain update cleared graph history\n";
        return 1;
    }

    model.Process(
        {{15, CodeForVoltage(1.5, 2.5, settings.gainCode), 11}});
    if (model.GraphCount() != graphCountBeforeGainChange + 1u ||
        !NearlyEqual(model.Metrics().latestVoltage, 1.5, 1.0e-6)) {
        std::cerr << "Gain update did not apply to new samples\n";
        return 1;
    }

    settings.gainCode = METER_GAIN_CODE_1;
    settings.quantity = MeterQuantity::Voltage;
    settings.mode = METER_MODE_DIFFERENTIAL;
    settings.channel = 0;
    settings.shuntResistanceOhms = 0.1;
    model.Reset(settings);
    model.Process({{4, CodeForVoltage(0.05, 2.5, settings.gainCode), 4}});
    if (!NearlyEqual(model.Metrics().latestValue, 0.05, 1.0e-6) ||
        !NearlyEqual(model.Metrics().latestVoltage, 0.05, 1.0e-6) ||
        std::string(model.PrimaryUnit()) != "V") {
        std::cerr << "Differential voltage conversion failed\n";
        return 1;
    }

    settings.mode = METER_MODE_DIFFERENTIAL_REVERSED;
    model.Reset(settings);
    model.Process({{5, CodeForVoltage(-0.05, 2.5, settings.gainCode), 5}});
    if (!NearlyEqual(model.Metrics().latestValue, -0.05, 1.0e-6) ||
        !NearlyEqual(model.Metrics().latestVoltage, -0.05, 1.0e-6) ||
        std::string(model.PrimaryUnit()) != "V") {
        std::cerr << "Reversed differential voltage conversion failed\n";
        return 1;
    }

    settings.gainCode = METER_GAIN_CODE_1;
    settings.mode = METER_MODE_SINGLE;
    settings.quantity = MeterQuantity::Current;
    settings.shuntResistanceOhms = 5.0;
    model.Reset(settings);
    model.Process({{7, CodeForVoltage(0.25, 2.5, settings.gainCode), 7}});
    if (!NearlyEqual(model.Metrics().latestValue, 0.05, 1.0e-6) ||
        !NearlyEqual(model.Metrics().latestVoltage, 0.25, 1.0e-6) ||
        std::string(model.PrimaryUnit()) != "A") {
        std::cerr << "Single-ended current conversion failed\n";
        return 1;
    }

    settings.mode = METER_MODE_SINGLE_REVERSED;
    model.Reset(settings);
    model.Process({{8, CodeForVoltage(-0.25, 2.5, settings.gainCode), 8}});
    if (!NearlyEqual(model.Metrics().latestValue, -0.05, 1.0e-6) ||
        !NearlyEqual(model.Metrics().latestVoltage, -0.25, 1.0e-6) ||
        std::string(model.PrimaryUnit()) != "A") {
        std::cerr << "Reversed single-ended current conversion failed\n";
        return 1;
    }

    settings.mode = METER_MODE_DIFFERENTIAL;
    settings.quantity = MeterQuantity::Current;
    settings.shuntResistanceOhms = 0.1;
    model.Reset(settings);
    model.Process({{2, CodeForVoltage(0.05, 2.5, settings.gainCode), 2}});
    if (!NearlyEqual(model.Metrics().latestValue, 0.5, 1.0e-6) ||
        std::string(model.PrimaryUnit()) != "A") {
        std::cerr << "Differential current conversion failed\n";
        return 1;
    }

    settings.mode = METER_MODE_DIFFERENTIAL_REVERSED;
    model.Reset(settings);
    model.Process({{6, CodeForVoltage(-0.05, 2.5, settings.gainCode), 6}});
    if (!NearlyEqual(model.Metrics().latestValue, -0.5, 1.0e-6) ||
        std::string(model.PrimaryUnit()) != "A") {
        std::cerr << "Reversed differential current conversion failed\n";
        return 1;
    }

    settings.gainCode = METER_GAIN_CODE_4;
    settings.shuntResistanceOhms = 0.01;
    settings.mode = METER_MODE_DIFFERENTIAL;
    model.Reset(settings);
    model.Process({{3, CodeForVoltage(0.025, 2.5, settings.gainCode), 3}});
    if (!NearlyEqual(model.Metrics().latestValue, 2.5, 1.0e-5)) {
        std::cerr << "Gain-aware current conversion failed\n";
        return 1;
    }

    MeasurementModel reviewed;
    reviewed.LoadGraphPoints(
        {200.0, 200.001, 200.002, 200.003},
        {1.0f, 1.1f, 1.2f, 1.3f}, settings, 1000.0);
    if (reviewed.GraphCount() != 4u ||
        !NearlyEqual(reviewed.GraphAt(2).timeSeconds, 200.002, 1.0e-9) ||
        !NearlyEqual(reviewed.Metrics().latestValue, 1.3, 1.0e-6) ||
        !NearlyEqual(reviewed.Metrics().sampleRate, 1000.0, 1.0e-6) ||
        !NearlyEqual(reviewed.WallTimeForGraphTime(200.002), 1000.002,
                     1.0e-9)) {
        std::cerr << "Review graph loading failed\n";
        return 1;
    }
    reviewed.RefreshMetrics();
    if (!NearlyEqual(reviewed.Metrics().sampleRate, 1000.0, 1.0e-6)) {
        std::cerr << "Review sample rate was overwritten\n";
        return 1;
    }
    const MeterRangeStatistics reviewRange = reviewed.StatisticsForTimeRange(
        200.0, 200.003);
    if (!reviewRange.valid || reviewRange.samples != 4u ||
        !NearlyEqual(reviewRange.mean, 1.15, 1.0e-6) ||
        !NearlyEqual(reviewRange.chargeCoulombs, 0.00345, 1.0e-9)) {
        std::cerr << "Review graph statistics failed\n";
        return 1;
    }
    const MeterRangeStatistics reviewHistoryRange =
        reviewed.StatisticsForHistoryTimeRange(199.95, 200.15);
    if (!reviewHistoryRange.valid ||
        reviewHistoryRange.samples != 4u ||
        !NearlyEqual(reviewHistoryRange.mean, 1.15, 1.0e-6) ||
        !NearlyEqual(reviewHistoryRange.chargeCoulombs, 0.00345,
                     1.0e-9)) {
        std::cerr << "Review history statistics failed\n";
        return 1;
    }
    const std::vector<GraphPoint> negativeChargePoints = {
        {200.0, -1.0f},
        {200.001, -1.1f},
        {200.002, -1.2f},
        {200.003, -1.3f},
    };
    const MeterRangeStatistics negativeCharge =
        MeasurementModel::StatisticsForGraphPoints(
            negativeChargePoints, 200.0, 200.003);
    if (!negativeCharge.valid ||
        !NearlyEqual(negativeCharge.chargeCoulombs, -0.00345,
                     1.0e-9)) {
        std::cerr << "Signed charge integration failed\n";
        return 1;
    }
    reviewed.ResetSampleRate();
    if (!NearlyEqual(reviewed.Metrics().sampleRate, 0.0, 1.0e-12)) {
        std::cerr << "Sample rate reset failed\n";
        return 1;
    }

    std::cout << "measurement model smoke test passed\n";
    return 0;
}
