#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "meter_protocol.h"

struct PicoSample {
    uint32_t sequence = 0;
    int32_t rawCode = 0;
    uint32_t configGeneration = 0;
};

struct PicoStatus {
    meter_command_type_t commandType = METER_COMMAND_PING;
    uint32_t requestId = 0;
    meter_state_t state = METER_STATE_STOPPED;
    meter_mode_t mode = METER_MODE_SINGLE;
    uint8_t gainCode = METER_GAIN_CODE_1;
    bool bufferEnabled = true;
    bool picoAutoGain = false;
    meter_gain_profile_t gainProfile =
        METER_GAIN_PROFILE_BALANCED;
    uint8_t channel = 0;
    meter_error_t error = METER_ERROR_NONE;
    uint32_t configGeneration = 0;
};

struct SerialPortInfo {
    std::string port;
    std::string friendlyName;
    std::string hardwareId;
    bool isPico = false;
};

class PicoLink {
public:
    PicoLink() = default;
    ~PicoLink();

    PicoLink(const PicoLink&) = delete;
    PicoLink& operator=(const PicoLink&) = delete;

    static std::vector<SerialPortInfo> ListPorts();

    bool Open(const std::string& port, std::string& error);
    void Close();

    bool IsConnected() const;
    std::string LastError() const;

    uint32_t SendCommand(meter_command_type_t type,
                         meter_mode_t mode = METER_MODE_SINGLE,
                         uint8_t gainCode = METER_GAIN_CODE_1,
                         bool bufferEnabled = true,
                         uint8_t channel = 0);

    std::vector<PicoSample> TakeSamples();
    std::optional<PicoStatus> TakeStatus();

    uint64_t GapCount() const;
    uint64_t FrameCount() const;

private:
    void ReaderMain();
    void ParseFrames(const uint8_t* data, size_t length);
    void HandleSample(const meter_sample_t& frame);
    void HandleStatus(const meter_status_t& frame);
    void SetConnectionError(const std::string& message);

    HANDLE serial_ = INVALID_HANDLE_VALUE;
    std::thread reader_;
    std::atomic<bool> stopRequested_ = false;
    std::atomic<bool> connected_ = false;
    std::atomic<bool> hasDisconnectError_ = false;
    std::atomic<uint32_t> nextRequestId_ = 1;
    std::atomic<uint64_t> gapCount_ = 0;
    std::atomic<uint64_t> frameCount_ = 0;

    mutable std::mutex dataMutex_;
    mutable std::mutex writeMutex_;
    mutable std::mutex errorMutex_;
    std::vector<uint8_t> rxBuffer_;
    std::vector<PicoSample> pendingSamples_;
    std::optional<PicoStatus> pendingStatus_;
    uint32_t lastSequence_ = 0;
    uint32_t lastGeneration_ = 0;
    bool hasLastSequence_ = false;
    std::string lastError_;
};
