#include "measurement_model.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace {

uint64_t NowMicroseconds() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

double SystemTimeSeconds() {
    return std::chrono::duration<double>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

template <typename TimeAccessor, typename ValueAccessor>
double TrapezoidalIntegral(size_t count, const TimeAccessor& timeAt,
                           const ValueAccessor& valueAt,
                           double startSeconds, double endSeconds) {
    if (count < 2u || !std::isfinite(startSeconds) ||
        !std::isfinite(endSeconds) || endSeconds <= startSeconds) {
        return 0.0;
    }

    size_t low = 0u;
    size_t high = count;
    while (low < high) {
        const size_t middle = low + (high - low) / 2u;
        if (timeAt(middle) < startSeconds) {
            low = middle + 1u;
        } else {
            high = middle;
        }
    }
    const size_t firstInside = low;
    const size_t firstInterval =
        firstInside > 0u ? firstInside - 1u : 0u;

    double charge = 0.0;
    for (size_t index = firstInterval; index + 1u < count; ++index) {
        const double t0 = timeAt(index);
        const double t1 = timeAt(index + 1u);
        if (!std::isfinite(t0) || !std::isfinite(t1) ||
            t1 <= t0 || t1 <= startSeconds) {
            continue;
        }
        if (t0 >= endSeconds) {
            break;
        }
        const double overlapStart = std::max(t0, startSeconds);
        const double overlapEnd = std::min(t1, endSeconds);
        if (overlapEnd <= overlapStart) {
            continue;
        }
        const double v0 = valueAt(index);
        const double v1 = valueAt(index + 1u);
        const double fraction0 = (overlapStart - t0) / (t1 - t0);
        const double fraction1 = (overlapEnd - t0) / (t1 - t0);
        const double overlapValue0 = v0 + (v1 - v0) * fraction0;
        const double overlapValue1 = v0 + (v1 - v0) * fraction1;
        charge += 0.5 * (overlapValue0 + overlapValue1) *
                  (overlapEnd - overlapStart);
    }
    return charge;
}

template <typename BinAccessor>
MeterRangeStatistics StatisticsForHistoryRange(
    size_t count, const BinAccessor& binAt, double startSeconds,
    double endSeconds) {
    MeterRangeStatistics statistics;
    if (count == 0u || !std::isfinite(startSeconds) ||
        !std::isfinite(endSeconds)) {
        return statistics;
    }

    statistics.startSeconds = std::min(startSeconds, endSeconds);
    statistics.endSeconds = std::max(startSeconds, endSeconds);
    statistics.durationSeconds =
        statistics.endSeconds - statistics.startSeconds;
    if (statistics.durationSeconds <= 0.0) {
        return statistics;
    }

    double sum = 0.0;
    double sumSquares = 0.0;
    double minimum = std::numeric_limits<double>::max();
    double maximum = std::numeric_limits<double>::lowest();
    double charge = 0.0;
    size_t samples = 0;
    for (size_t index = 0; index < count; ++index) {
        const GraphHistoryBin& bin = binAt(index);
        if (bin.samples == 0u ||
            bin.timeSeconds < statistics.startSeconds) {
            continue;
        }
        if (bin.timeSeconds > statistics.endSeconds) {
            break;
        }
        sum += bin.sum;
        sumSquares += bin.sumSquares;
        minimum = std::min(minimum, (double)bin.minimum);
        maximum = std::max(maximum, (double)bin.maximum);
        const double integrationSeconds =
            bin.intervalSeconds > 0.0
                ? bin.intervalSeconds
                : (double)bin.samples /
                      MeasurementModel::kGraphSampleRate;
        charge +=
            bin.sum / (double)bin.samples * integrationSeconds;
        samples += bin.samples;
    }
    if (samples == 0u) {
        return statistics;
    }

    statistics.valid = true;
    statistics.samples = samples;
    statistics.mean = sum / (double)samples;
    statistics.rms = std::sqrt(sumSquares / (double)samples);
    statistics.minimum = minimum;
    statistics.maximum = maximum;
    statistics.peakToPeak = maximum - minimum;
    statistics.chargeCoulombs = charge;
    const double varianceNumerator =
        std::max(0.0, sumSquares - sum * sum / (double)samples);
    statistics.standardDeviation =
        samples > 1u
            ? std::sqrt(varianceNumerator / (double)(samples - 1u))
            : 0.0;
    return statistics;
}

}  // namespace

void MeasurementModel::Reset(const MeterSettings& settings) {
    settings_ = settings;
    metrics_ = {};
    graphHead_ = 0;
    graphCount_ = 0;
    reviewMode_ = false;
    reviewTimes_.clear();
    reviewValues_.clear();
    reviewFullStatistics_ = {};
    history_.assign(kHistoryCapacity, {});
    historyCapacity_ = kHistoryCapacity;
    historyHead_ = 0;
    historyCount_ = 0;
    historyCurrentBucket_ = 0;
    historyHasData_ = false;
    steadyTimeAnchorSeconds_ = 0.0;
    wallTimeAnchorSeconds_ = 0.0;
    previousHistorySampleTimeSeconds_ = 0.0;
    metricSampleAnchor_ = 0;
    rateSampleAnchor_ = 0;
    rateTimeAnchorUs_ = NowMicroseconds();
    lastMetricsRefreshUs_ = 0;
}

void MeasurementModel::LoadGraphPoints(
    std::vector<double> timesSeconds, std::vector<float> values,
    const MeterSettings& settings, double firstWallTimeSeconds) {
    Reset(settings);
    if (timesSeconds.empty() || timesSeconds.size() != values.size()) {
        return;
    }

    reviewMode_ = true;
    reviewTimes_ = std::move(timesSeconds);
    reviewValues_ = std::move(values);

    const double firstTime = reviewTimes_.front();
    const double lastTime = reviewTimes_.back();
    const double duration =
        std::max(0.0, lastTime - firstTime);
    const size_t requiredHistory =
        (size_t)std::ceil(duration / kHistoryBinSeconds) + 2u;
    history_.assign(std::max<size_t>(requiredHistory, 2u), {});
    historyCapacity_ = history_.size();

    steadyTimeAnchorSeconds_ = firstTime;
    wallTimeAnchorSeconds_ = firstWallTimeSeconds;
    double sum = 0.0;
    double sumSquares = 0.0;
    double minimum = reviewValues_.front();
    double maximum = reviewValues_.front();
    for (size_t index = 0; index < reviewValues_.size(); ++index) {
        const double value = reviewValues_[index];
        sum += value;
        sumSquares += value * value;
        minimum = std::min(minimum, value);
        maximum = std::max(maximum, value);
        UpdateHistory(reviewTimes_[index], reviewValues_[index]);
    }

    reviewFullStatistics_.valid = true;
    reviewFullStatistics_.samples = reviewValues_.size();
    reviewFullStatistics_.startSeconds = firstTime;
    reviewFullStatistics_.endSeconds = lastTime;
    reviewFullStatistics_.durationSeconds = duration;
    reviewFullStatistics_.mean = sum / (double)reviewValues_.size();
    reviewFullStatistics_.rms =
        std::sqrt(sumSquares / (double)reviewValues_.size());
    reviewFullStatistics_.minimum = minimum;
    reviewFullStatistics_.maximum = maximum;
    reviewFullStatistics_.peakToPeak = maximum - minimum;
    reviewFullStatistics_.chargeCoulombs = TrapezoidalIntegral(
        reviewTimes_.size(),
        [this](size_t index) {
            return reviewTimes_[index];
        },
        [this](size_t index) {
            return (double)reviewValues_[index];
        },
        firstTime, lastTime);
    const double varianceNumerator = std::max(
        0.0, sumSquares -
                 sum * sum / (double)reviewValues_.size());
    reviewFullStatistics_.standardDeviation =
        reviewValues_.size() > 1u
            ? std::sqrt(varianceNumerator /
                        (double)(reviewValues_.size() - 1u))
            : 0.0;

    graphHead_ = 0;
    graphCount_ = reviewValues_.size();
    metrics_.totalSamples = reviewValues_.size();
    metrics_.latestValue = reviewValues_.back();
    metrics_.latestVoltage =
        settings_.quantity == MeterQuantity::Current &&
                settings_.shuntResistanceOhms > 0.0
            ? metrics_.latestValue * settings_.shuntResistanceOhms
            : metrics_.latestValue;
    UpdateMetrics(true);
    if (reviewValues_.size() > 1u && duration > 0.0) {
        metrics_.sampleRate =
            (double)(reviewValues_.size() - 1u) / duration;
    }
}

void MeasurementModel::SetSettings(const MeterSettings& settings) {
    settings_ = settings;
}

void MeasurementModel::SetSequenceGaps(uint64_t gaps) {
    metrics_.sequenceGaps = gaps;
}

void MeasurementModel::Process(const std::vector<PicoSample>& samples) {
    if (samples.empty()) {
        return;
    }

    if (!graphValues_) {
        graphValues_.reset(new float[kGraphCapacity]);
    }

    const double secondsPerSample = 1.0 / kGraphSampleRate;
    for (const PicoSample& sample : samples) {
        if (steadyTimeAnchorSeconds_ == 0.0) {
            steadyTimeAnchorSeconds_ =
                (double)NowMicroseconds() * 1.0e-6;
            wallTimeAnchorSeconds_ = SystemTimeSeconds();
        }

        const double sampleTime =
            steadyTimeAnchorSeconds_ +
            (double)metrics_.totalSamples * secondsPerSample;
        const float value = (float)RawToDisplayValue(sample.rawCode);
        graphValues_[graphHead_] = value;
        UpdateHistory(sampleTime, value);

        graphHead_ = (graphHead_ + 1u) % kGraphCapacity;
        if (graphCount_ < kGraphCapacity) {
            ++graphCount_;
        }
        ++metrics_.totalSamples;
    }

    metrics_.latestVoltage =
        RawToVoltage(samples.back().rawCode);
    metrics_.latestValue =
        RawToDisplayValue(samples.back().rawCode);
    metrics_.configGeneration = samples.back().configGeneration;
    UpdateMetrics(false);
}

void MeasurementModel::RefreshMetrics() {
    UpdateMetrics(false);
}

void MeasurementModel::ResetSampleRate() {
    metrics_.sampleRate = 0.0;
    rateTimeAnchorUs_ = NowMicroseconds();
    rateSampleAnchor_ = metrics_.totalSamples;
    lastMetricsRefreshUs_ = 0;
}

const MeterSettings& MeasurementModel::Settings() const {
    return settings_;
}

const MeterMetrics& MeasurementModel::Metrics() const {
    return metrics_;
}

size_t MeasurementModel::GraphCount() const {
    return graphCount_;
}

GraphPoint MeasurementModel::GraphAt(size_t chronologicalIndex) const {
    GraphPoint point;
    if (reviewMode_) {
        point.timeSeconds = reviewTimes_[chronologicalIndex];
        point.value = reviewValues_[chronologicalIndex];
        return point;
    }

    const size_t wrapped =
        (graphHead_ + kGraphCapacity - graphCount_ + chronologicalIndex) %
        kGraphCapacity;
    const uint64_t absoluteSample =
        metrics_.totalSamples - graphCount_ + chronologicalIndex;
    point.timeSeconds =
        steadyTimeAnchorSeconds_ +
        (double)absoluteSample / kGraphSampleRate;
    point.value = graphValues_[wrapped];
    return point;
}

size_t MeasurementModel::HistoryCount() const {
    return historyCount_;
}

const GraphHistoryBin& MeasurementModel::HistoryAt(
    size_t chronologicalIndex) const {
    const size_t wrapped =
        (historyHead_ + historyCapacity_ - historyCount_ +
         chronologicalIndex) %
        historyCapacity_;
    return history_[wrapped];
}

MeterRangeStatistics MeasurementModel::StatisticsForTimeRange(
    double startSeconds, double endSeconds) const {
    MeterRangeStatistics statistics;
    if (graphCount_ == 0 || !std::isfinite(startSeconds) ||
        !std::isfinite(endSeconds)) {
        return statistics;
    }

    statistics.startSeconds = std::min(startSeconds, endSeconds);
    statistics.endSeconds = std::max(startSeconds, endSeconds);
    statistics.durationSeconds =
        statistics.endSeconds - statistics.startSeconds;
    if (statistics.durationSeconds <= 0.0) {
        return statistics;
    }
    if (reviewMode_ && reviewFullStatistics_.valid &&
        statistics.startSeconds <=
            reviewFullStatistics_.startSeconds &&
        statistics.endSeconds >= reviewFullStatistics_.endSeconds) {
        statistics = reviewFullStatistics_;
        return statistics;
    }

    size_t low = 0;
    size_t high = graphCount_;
    while (low < high) {
        const size_t middle = low + (high - low) / 2u;
        if (GraphAt(middle).timeSeconds < statistics.startSeconds) {
            low = middle + 1u;
        } else {
            high = middle;
        }
    }
    const size_t first = low;

    double sum = 0.0;
    double sumSquares = 0.0;
    double minimum = std::numeric_limits<double>::max();
    double maximum = std::numeric_limits<double>::lowest();
    size_t samples = 0;
    for (size_t index = first; index < graphCount_; ++index) {
        const double value = GraphAt(index).value;
        if (GraphAt(index).timeSeconds > statistics.endSeconds) {
            break;
        }
        sum += value;
        sumSquares += value * value;
        minimum = std::min(minimum, value);
        maximum = std::max(maximum, value);
        ++samples;
    }

    if (samples == 0) {
        return statistics;
    }

    statistics.valid = true;
    statistics.samples = samples;
    statistics.mean = sum / (double)samples;
    statistics.rms = std::sqrt(sumSquares / (double)samples);
    statistics.minimum = minimum;
    statistics.maximum = maximum;
    statistics.peakToPeak = maximum - minimum;
    statistics.chargeCoulombs = TrapezoidalIntegral(
        graphCount_,
        [this](size_t index) {
            return GraphAt(index).timeSeconds;
        },
        [this](size_t index) {
            return (double)GraphAt(index).value;
        },
        statistics.startSeconds, statistics.endSeconds);

    double varianceSum = 0.0;
    for (size_t index = first; index < first + samples; ++index) {
        const double delta = GraphAt(index).value - statistics.mean;
        varianceSum += delta * delta;
    }
    statistics.standardDeviation =
        samples > 1 ? std::sqrt(varianceSum / (double)(samples - 1)) : 0.0;
    return statistics;
}

MeterRangeStatistics MeasurementModel::StatisticsForHistoryTimeRange(
    double startSeconds, double endSeconds) const {
    return StatisticsForHistoryRange(
        historyCount_,
        [this](size_t index) -> const GraphHistoryBin& {
            return HistoryAt(index);
        },
        startSeconds, endSeconds);
}

MeterRangeStatistics MeasurementModel::StatisticsForGraphPoints(
    const std::vector<GraphPoint>& points, double startSeconds,
    double endSeconds) {
    MeterRangeStatistics statistics;
    if (points.empty() || !std::isfinite(startSeconds) ||
        !std::isfinite(endSeconds)) {
        return statistics;
    }

    statistics.startSeconds = std::min(startSeconds, endSeconds);
    statistics.endSeconds = std::max(startSeconds, endSeconds);
    statistics.durationSeconds =
        statistics.endSeconds - statistics.startSeconds;
    if (statistics.durationSeconds <= 0.0) {
        return statistics;
    }

    auto first = std::lower_bound(
        points.begin(), points.end(), statistics.startSeconds,
        [](const GraphPoint& point, double time) {
            return point.timeSeconds < time;
        });
    double sum = 0.0;
    double sumSquares = 0.0;
    double minimum = std::numeric_limits<double>::max();
    double maximum = std::numeric_limits<double>::lowest();
    size_t samples = 0;
    for (auto point = first; point != points.end(); ++point) {
        if (point->timeSeconds > statistics.endSeconds) {
            break;
        }
        const double value = point->value;
        sum += value;
        sumSquares += value * value;
        minimum = std::min(minimum, value);
        maximum = std::max(maximum, value);
        ++samples;
    }
    if (samples == 0) {
        return statistics;
    }

    statistics.valid = true;
    statistics.samples = samples;
    statistics.mean = sum / (double)samples;
    statistics.rms = std::sqrt(sumSquares / (double)samples);
    statistics.minimum = minimum;
    statistics.maximum = maximum;
    statistics.peakToPeak = maximum - minimum;
    statistics.chargeCoulombs = TrapezoidalIntegral(
        points.size(),
        [&points](size_t index) {
            return points[index].timeSeconds;
        },
        [&points](size_t index) {
            return (double)points[index].value;
        },
        statistics.startSeconds, statistics.endSeconds);
    const double varianceNumerator =
        std::max(0.0, sumSquares - sum * sum / (double)samples);
    statistics.standardDeviation =
        samples > 1u
            ? std::sqrt(varianceNumerator / (double)(samples - 1u))
            : 0.0;
    return statistics;
}

MeterRangeStatistics MeasurementModel::StatisticsForHistoryBins(
    const std::vector<GraphHistoryBin>& bins, double startSeconds,
    double endSeconds) {
    return StatisticsForHistoryRange(
        bins.size(),
        [&bins](size_t index) -> const GraphHistoryBin& {
            return bins[index];
        },
        startSeconds, endSeconds);
}

double MeasurementModel::RawToVoltage(int32_t rawCode) const {
    const double gain = (double)METER_GAIN_VALUE(settings_.gainCode);
    const double fullScale = 2.0 * settings_.referenceVoltage / gain;
    return (double)rawCode / 8388607.0 * fullScale;
}

double MeasurementModel::RawToDisplayValue(int32_t rawCode) const {
    const double voltage = RawToVoltage(rawCode);
    double value = voltage;
    if (settings_.quantity == MeterQuantity::Current &&
        settings_.shuntResistanceOhms > 0.0) {
        value = voltage / settings_.shuntResistanceOhms;
    }
    return value;
}

uint8_t MeasurementModel::RecommendedGainCode(double peakInputVoltage) const {
    constexpr double kHeadroom = 1.15;
    const double peak = std::abs(peakInputVoltage);
    if (!std::isfinite(peak)) {
        return settings_.gainCode;
    }
    for (int gainCode = (int)METER_GAIN_CODE_64;
         gainCode >= (int)METER_GAIN_CODE_1; --gainCode) {
        const double gain = (double)METER_GAIN_VALUE(gainCode);
        const double fullScale = 2.0 * settings_.referenceVoltage / gain;
        if (peak * kHeadroom <= fullScale) {
            return (uint8_t)gainCode;
        }
    }
    return METER_GAIN_CODE_1;
}

bool MeasurementModel::DifferentialBiasInRange(
    double commonModeVoltage, bool bufferEnabled) {
    if (!std::isfinite(commonModeVoltage)) {
        return false;
    }
    constexpr double kAnalogSupplyVoltage = 5.0;
    const double minimum = bufferEnabled ? 0.0 : -0.1;
    const double maximum =
        bufferEnabled ? kAnalogSupplyVoltage - 2.0
                      : kAnalogSupplyVoltage + 0.1;
    return commonModeVoltage >= minimum &&
           commonModeVoltage <= maximum;
}

double MeasurementModel::WallTimeForGraphTime(double graphTimeSeconds) const {
    if (wallTimeAnchorSeconds_ == 0.0 || steadyTimeAnchorSeconds_ == 0.0) {
        return 0.0;
    }
    return wallTimeAnchorSeconds_ +
           (graphTimeSeconds - steadyTimeAnchorSeconds_);
}

const char* MeasurementModel::PrimaryUnit() const {
    return settings_.quantity == MeterQuantity::Current ? "A" : "V";
}

const char* MeasurementModel::SecondaryUnit() const {
    return settings_.quantity == MeterQuantity::Current ? "V" : "";
}

void MeasurementModel::UpdateHistory(double timeSeconds, float value) {
    double intervalSeconds = 0.0;
    if (previousHistorySampleTimeSeconds_ > 0.0 &&
        timeSeconds > previousHistorySampleTimeSeconds_) {
        intervalSeconds =
            timeSeconds - previousHistorySampleTimeSeconds_;
    }
    previousHistorySampleTimeSeconds_ = timeSeconds;

    const int64_t bucket = (int64_t)std::floor(
        timeSeconds / kHistoryBinSeconds);
    if (!historyHasData_ || bucket != historyCurrentBucket_) {
        if (historyHasData_ &&
            (bucket < historyCurrentBucket_ ||
             (uint64_t)(bucket - historyCurrentBucket_) >=
                 historyCapacity_)) {
            historyHead_ = 0;
            historyCount_ = 0;
        }
        historyHasData_ = true;
        historyCurrentBucket_ = bucket;
        GraphHistoryBin& fresh = history_[historyHead_];
        fresh = {};
        fresh.timeSeconds =
            ((double)bucket + 0.5) * kHistoryBinSeconds;
        historyHead_ = (historyHead_ + 1u) % historyCapacity_;
        if (historyCount_ < historyCapacity_) {
            ++historyCount_;
        }
    }

    GraphHistoryBin& current =
        history_[(historyHead_ + historyCapacity_ - 1u) %
                 historyCapacity_];
    if (current.samples == 0u) {
        current.minimum = value;
        current.maximum = value;
    } else {
        current.minimum = std::min(current.minimum, value);
        current.maximum = std::max(current.maximum, value);
    }
    const double sample = (double)value;
    current.sum += sample;
    current.sumSquares += sample * sample;
    current.intervalSeconds += intervalSeconds;
    ++current.samples;
}

void MeasurementModel::UpdateMetrics(bool force) {
    const uint64_t now = NowMicroseconds();
    if (!force && now - lastMetricsRefreshUs_ < 200000u) {
        return;
    }
    lastMetricsRefreshUs_ = now;

    if (!reviewMode_) {
        if (rateTimeAnchorUs_ == 0) {
            rateTimeAnchorUs_ = now;
            rateSampleAnchor_ = metrics_.totalSamples;
        } else {
            const double elapsed =
                (double)(now - rateTimeAnchorUs_) * 1.0e-6;
            if (elapsed >= 0.5) {
                metrics_.sampleRate =
                    (double)(metrics_.totalSamples - rateSampleAnchor_) /
                    elapsed;
                rateTimeAnchorUs_ = now;
                rateSampleAnchor_ = metrics_.totalSamples;
            }
        }
    }

    const size_t count = std::min(graphCount_, kStatisticsWindow);
    metrics_.windowSamples = count;
    metrics_.valid = count > 0;
    if (count == 0) {
        return;
    }

    const size_t first = graphCount_ - count;
    double sum = 0.0;
    double sumSquares = 0.0;
    double minimum = 0.0;
    double maximum = 0.0;
    for (size_t index = 0; index < count; ++index) {
        const double value = GraphAt(first + index).value;
        sum += value;
        sumSquares += value * value;
        if (index == 0) {
            minimum = value;
            maximum = value;
        } else {
            minimum = std::min(minimum, value);
            maximum = std::max(maximum, value);
        }
    }

    metrics_.mean = sum / (double)count;
    metrics_.rms = std::sqrt(sumSquares / (double)count);
    metrics_.minimum = minimum;
    metrics_.maximum = maximum;
    metrics_.peakToPeak = maximum - minimum;

    double varianceSum = 0.0;
    for (size_t index = 0; index < count; ++index) {
        const double delta = GraphAt(first + index).value - metrics_.mean;
        varianceSum += delta * delta;
    }
    metrics_.standardDeviation =
        count > 1 ? std::sqrt(varianceSum / (double)(count - 1)) : 0.0;
}
