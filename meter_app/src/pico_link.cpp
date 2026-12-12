#include "pico_link.h"

#include <devguid.h>
#include <setupapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <sstream>

namespace {

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(),
                                   nullptr, 0, nullptr, nullptr);
    std::string utf8((size_t)std::max(size, 0), '\0');
    if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(),
                            utf8.data(), size, nullptr, nullptr);
    }
    return utf8;
}

std::string WindowsErrorText(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    if (length == 0 || buffer == nullptr) {
        std::ostringstream fallback;
        fallback << "Windows error " << code;
        return fallback.str();
    }

    std::wstring wide(buffer, length);
    LocalFree(buffer);
    while (!wide.empty() &&
           (wide.back() == L'\r' || wide.back() == L'\n' || wide.back() == L' ')) {
        wide.pop_back();
    }

    return WideToUtf8(wide);
}

std::wstring AsWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(),
                                   nullptr, 0);
    std::wstring wide((size_t)std::max(size, 0), L'\0');
    if (size > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(),
                            wide.data(), size);
    }
    return wide;
}

bool IsKnownMagic(uint16_t magic) {
    return magic == METER_SAMPLE_MAGIC || magic == METER_STATUS_MAGIC;
}

bool IsValidStatus(const meter_status_t& frame) {
    const bool singleEnded =
        frame.mode == METER_MODE_SINGLE ||
        frame.mode == METER_MODE_SINGLE_REVERSED;
    const bool channelValid =
        singleEnded
            ? frame.channel < METER_SINGLE_CHANNEL_COUNT
            : frame.channel < METER_DIFFERENTIAL_CHANNEL_COUNT;
    return frame.magic == METER_STATUS_MAGIC &&
           frame.version == METER_PROTOCOL_VERSION &&
           frame.command_type >= METER_COMMAND_CONFIGURE &&
           frame.command_type <= METER_COMMAND_PING &&
           frame.state <= METER_STATE_ERROR &&
           frame.mode <= METER_MODE_SINGLE_REVERSED &&
           frame.gain_code <= METER_GAIN_CODE_64 &&
           frame.buffer_enabled <= 1u &&
           channelValid &&
           frame.error <= METER_ERROR_ADC_READ &&
           (frame.reserved[0] &
            (uint8_t)~METER_STATUS_FLAG_PICO_AUTO_GAIN) == 0u &&
           frame.reserved[1] <= METER_GAIN_PROFILE_AGGRESSIVE;
}

bool IsValidSample(const meter_sample_t& frame) {
    return frame.magic == METER_SAMPLE_MAGIC &&
           frame.version == METER_PROTOCOL_VERSION &&
           frame.flags == METER_SAMPLE_FLAG_NONE;
}

std::wstring RegistryString(HDEVINFO devices,
                            SP_DEVINFO_DATA& device,
                            DWORD property) {
    DWORD type = 0;
    DWORD required = 0;
    SetupDiGetDeviceRegistryPropertyW(devices, &device, property, &type,
                                      nullptr, 0, &required);
    if (required == 0 ||
        (type != REG_SZ && type != REG_MULTI_SZ)) {
        return {};
    }

    std::vector<BYTE> buffer(required + sizeof(wchar_t), 0);
    if (!SetupDiGetDeviceRegistryPropertyW(
            devices, &device, property, &type, buffer.data(),
            (DWORD)buffer.size(), nullptr)) {
        return {};
    }

    if (type == REG_SZ) {
        return std::wstring(reinterpret_cast<const wchar_t*>(buffer.data()));
    }

    std::wstring values;
    const wchar_t* current =
        reinterpret_cast<const wchar_t*>(buffer.data());
    const wchar_t* end =
        reinterpret_cast<const wchar_t*>(buffer.data() + buffer.size());
    while (current < end && *current != L'\0') {
        if (!values.empty()) {
            values += L';';
        }
        values += current;
        current += wcslen(current) + 1;
    }
    return values;
}

std::string PortName(HDEVINFO devices, SP_DEVINFO_DATA& device) {
    HKEY key = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0,
                                    DIREG_DEV, KEY_READ);
    if (key == INVALID_HANDLE_VALUE) {
        return {};
    }

    wchar_t port[64] = {};
    DWORD type = 0;
    DWORD size = sizeof(port);
    const LONG result =
        RegQueryValueExW(key, L"PortName", nullptr, &type,
                         reinterpret_cast<BYTE*>(port), &size);
    RegCloseKey(key);
    if (result != ERROR_SUCCESS || type != REG_SZ) {
        return {};
    }
    return WideToUtf8(port);
}

bool IsPicoHardwareId(const std::string& hardwareId) {
    std::string upper = hardwareId;
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char value) {
                       return (char)std::toupper(value);
                   });
    return upper.find("VID_2E8A") != std::string::npos;
}

int ComPortNumber(const SerialPortInfo& port) {
    if (port.port.size() <= 3 ||
        port.port.compare(0, 3, "COM") != 0) {
        return 1000000;
    }

    int number = 0;
    for (size_t index = 3; index < port.port.size(); ++index) {
        const char value = port.port[index];
        if (value < '0' || value > '9') {
            return 1000000;
        }
        number = number * 10 + (value - '0');
    }
    return number;
}

std::vector<SerialPortInfo> ListPortsFromRegistry() {
    std::vector<SerialPortInfo> ports;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM",
                      0, KEY_READ, &key) != ERROR_SUCCESS) {
        return ports;
    }

    wchar_t valueName[256];
    BYTE valueData[256];
    for (DWORD index = 0;; ++index) {
        DWORD nameLength = (DWORD)std::size(valueName);
        DWORD dataLength = (DWORD)sizeof(valueData);
        DWORD valueType = 0;
        const LONG result = RegEnumValueW(
            key, index, valueName, &nameLength, nullptr, &valueType,
            valueData, &dataLength);
        if (result == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (result != ERROR_SUCCESS || valueType != REG_SZ || dataLength < 2) {
            continue;
        }

        const wchar_t* port = reinterpret_cast<const wchar_t*>(valueData);
        std::string name = WideToUtf8(port);
        if (!name.empty()) {
            ports.push_back({name, {}, {}, false});
        }
    }
    RegCloseKey(key);
    return ports;
}

}  // namespace

PicoLink::~PicoLink() {
    Close();
}

std::vector<SerialPortInfo> PicoLink::ListPorts() {
    std::vector<SerialPortInfo> ports;
    HDEVINFO devices = SetupDiGetClassDevsW(
        &GUID_DEVCLASS_PORTS, nullptr, nullptr, DIGCF_PRESENT);
    if (devices != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA device = {};
        device.cbSize = sizeof(device);
        for (DWORD index = 0;
             SetupDiEnumDeviceInfo(devices, index, &device); ++index) {
            SerialPortInfo info;
            info.port = PortName(devices, device);
            if (info.port.empty()) {
                continue;
            }

            info.friendlyName = WideToUtf8(
                RegistryString(devices, device, SPDRP_FRIENDLYNAME));
            if (info.friendlyName.empty()) {
                info.friendlyName = WideToUtf8(
                    RegistryString(devices, device, SPDRP_DEVICEDESC));
            }
            info.hardwareId = WideToUtf8(
                RegistryString(devices, device, SPDRP_HARDWAREID));
            info.isPico = IsPicoHardwareId(info.hardwareId);
            ports.push_back(std::move(info));
        }
        SetupDiDestroyDeviceInfoList(devices);
    }

    if (ports.empty()) {
        ports = ListPortsFromRegistry();
    }

    const auto samePort = [](const SerialPortInfo& left,
                             const SerialPortInfo& right) {
        return left.port == right.port;
    };
    std::sort(ports.begin(), ports.end(),
              [](const SerialPortInfo& left, const SerialPortInfo& right) {
                  const int leftNumber = ComPortNumber(left);
                  const int rightNumber = ComPortNumber(right);
                  if (leftNumber != rightNumber) {
                      return leftNumber < rightNumber;
                  }
                  return left.port < right.port;
              });
    ports.erase(std::unique(ports.begin(), ports.end(), samePort),
                ports.end());
    return ports;
}

bool PicoLink::Open(const std::string& port, std::string& error) {
    Close();

    const std::wstring path = L"\\\\.\\" + AsWide(port);
    serial_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                          nullptr, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    if (serial_ == INVALID_HANDLE_VALUE) {
        error = "Cannot open " + port + ": " +
                WindowsErrorText(GetLastError());
        return false;
    }

    SetupComm(serial_, 1u << 20, 1u << 20);

    DCB dcb{};
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(serial_, &dcb)) {
        error = "Cannot read serial settings: " +
                WindowsErrorText(GetLastError());
        CloseHandle(serial_);
        serial_ = INVALID_HANDLE_VALUE;
        return false;
    }

    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    if (!SetCommState(serial_, &dcb)) {
        error = "Cannot configure serial port: " +
                WindowsErrorText(GetLastError());
        CloseHandle(serial_);
        serial_ = INVALID_HANDLE_VALUE;
        return false;
    }

    COMMTIMEOUTS timeouts{};
    timeouts.ReadIntervalTimeout = 5;
    timeouts.ReadTotalTimeoutMultiplier = 0;
    timeouts.ReadTotalTimeoutConstant = 50;
    timeouts.WriteTotalTimeoutMultiplier = 0;
    timeouts.WriteTotalTimeoutConstant = 200;
    SetCommTimeouts(serial_, &timeouts);
    PurgeComm(serial_, PURGE_RXCLEAR | PURGE_TXCLEAR);

    {
        std::lock_guard lock(dataMutex_);
        rxBuffer_.clear();
        rxBuffer_.reserve(1u << 20);
        pendingSamples_.clear();
        pendingStatus_.reset();
        lastSequence_ = 0;
        lastGeneration_ = 0;
        hasLastSequence_ = false;
    }
    {
        std::lock_guard lock(errorMutex_);
        lastError_.clear();
    }
    gapCount_ = 0;
    frameCount_ = 0;
    hasDisconnectError_ = false;
    stopRequested_ = false;
    connected_ = true;
    reader_ = std::thread(&PicoLink::ReaderMain, this);
    return true;
}

void PicoLink::Close() {
    stopRequested_ = true;
    if (serial_ != INVALID_HANDLE_VALUE) {
        CancelIoEx(serial_, nullptr);
    }
    if (reader_.joinable()) {
        reader_.join();
    }
    if (serial_ != INVALID_HANDLE_VALUE) {
        CloseHandle(serial_);
        serial_ = INVALID_HANDLE_VALUE;
    }
    connected_ = false;
}

bool PicoLink::IsConnected() const {
    return connected_.load();
}

std::string PicoLink::LastError() const {
    std::lock_guard lock(errorMutex_);
    return lastError_;
}

uint32_t PicoLink::SendCommand(meter_command_type_t type, meter_mode_t mode,
                               uint8_t gainCode, bool bufferEnabled,
                               uint8_t channel) {
    if (!connected_.load() || serial_ == INVALID_HANDLE_VALUE) {
        return 0;
    }

    const uint32_t requestId = nextRequestId_.fetch_add(1);
    const meter_command_t command = {
        .magic = METER_COMMAND_MAGIC,
        .version = METER_PROTOCOL_VERSION,
        .command_type = (uint8_t)type,
        .request_id = requestId,
        .mode = (uint8_t)mode,
        .gain_code = gainCode,
        .buffer_enabled = (uint8_t)(bufferEnabled ? 1u : 0u),
        .channel = channel,
    };

    std::lock_guard lock(writeMutex_);
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&command);
    size_t writtenTotal = 0;
    while (writtenTotal < sizeof(command)) {
        DWORD written = 0;
        if (!WriteFile(serial_, bytes + writtenTotal,
                       (DWORD)(sizeof(command) - writtenTotal),
                       &written, nullptr) ||
            written == 0) {
            SetConnectionError("Serial write failed: " +
                               WindowsErrorText(GetLastError()));
            return 0;
        }
        writtenTotal += written;
    }
    return requestId;
}

std::vector<PicoSample> PicoLink::TakeSamples() {
    std::lock_guard lock(dataMutex_);
    std::vector<PicoSample> samples;
    samples.swap(pendingSamples_);
    return samples;
}

std::optional<PicoStatus> PicoLink::TakeStatus() {
    std::lock_guard lock(dataMutex_);
    std::optional<PicoStatus> status = pendingStatus_;
    pendingStatus_.reset();
    return status;
}

uint64_t PicoLink::GapCount() const {
    return gapCount_.load();
}

uint64_t PicoLink::FrameCount() const {
    return frameCount_.load();
}

void PicoLink::ReaderMain() {
    std::array<uint8_t, 16384> chunk{};
    const HANDLE handle = serial_;

    while (!stopRequested_.load()) {
        DWORD bytesRead = 0;
        if (!ReadFile(handle, chunk.data(), (DWORD)chunk.size(), &bytesRead,
                      nullptr)) {
            const DWORD error = GetLastError();
            if (stopRequested_.load() || error == ERROR_OPERATION_ABORTED) {
                break;
            }
            SetConnectionError("Serial read failed: " + WindowsErrorText(error));
            break;
        }
        if (bytesRead > 0) {
            ParseFrames(chunk.data(), bytesRead);
        }
    }

    connected_ = false;
}

void PicoLink::ParseFrames(const uint8_t* data, size_t length) {
    std::lock_guard lock(dataMutex_);
    rxBuffer_.insert(rxBuffer_.end(), data, data + length);
    if (rxBuffer_.size() > (1u << 20)) {
        rxBuffer_.erase(rxBuffer_.begin(), rxBuffer_.begin() + 512u * 1024u);
    }

    size_t offset = 0;
    while (rxBuffer_.size() - offset >= 4u) {
        uint16_t magic = 0;
        std::memcpy(&magic, rxBuffer_.data() + offset, sizeof(magic));

        if (magic == METER_SAMPLE_MAGIC) {
            if (rxBuffer_.size() - offset < sizeof(meter_sample_t)) {
                break;
            }

            meter_sample_t frame{};
            std::memcpy(&frame, rxBuffer_.data() + offset, sizeof(frame));
            if (IsValidSample(frame)) {
                HandleSample(frame);
                offset += sizeof(frame);
                continue;
            }
            ++offset;
            continue;
        }

        if (magic == METER_STATUS_MAGIC) {
            if (rxBuffer_.size() - offset < sizeof(meter_status_t)) {
                break;
            }

            meter_status_t frame{};
            std::memcpy(&frame, rxBuffer_.data() + offset, sizeof(frame));
            if (IsValidStatus(frame)) {
                HandleStatus(frame);
                offset += sizeof(frame);
                continue;
            }
            ++offset;
            continue;
        }

        ++offset;
        while (rxBuffer_.size() - offset >= 2u) {
            uint16_t candidate = 0;
            std::memcpy(&candidate, rxBuffer_.data() + offset,
                        sizeof(candidate));
            if (IsKnownMagic(candidate)) {
                break;
            }
            ++offset;
        }
    }

    if (offset > 0) {
        rxBuffer_.erase(rxBuffer_.begin(), rxBuffer_.begin() + offset);
    }
}

void PicoLink::HandleSample(const meter_sample_t& frame) {
    if (hasLastSequence_ &&
        frame.config_generation == lastGeneration_) {
        const uint32_t expected = lastSequence_ + 1u;
        if (frame.sequence != expected) {
            gapCount_.fetch_add(frame.sequence - expected);
        }
    }
    hasLastSequence_ = true;
    lastSequence_ = frame.sequence;
    lastGeneration_ = frame.config_generation;
    pendingSamples_.push_back(
        {frame.sequence, frame.raw_code, frame.config_generation});
    frameCount_.fetch_add(1);
}

void PicoLink::HandleStatus(const meter_status_t& frame) {
    PicoStatus status;
    status.commandType = (meter_command_type_t)frame.command_type;
    status.requestId = frame.request_id;
    status.state = (meter_state_t)frame.state;
    status.mode = (meter_mode_t)frame.mode;
    status.gainCode = frame.gain_code;
    status.bufferEnabled = frame.buffer_enabled != 0;
    status.picoAutoGain =
        (frame.reserved[0] & METER_STATUS_FLAG_PICO_AUTO_GAIN) != 0u;
    status.gainProfile =
        (meter_gain_profile_t)frame.reserved[1];
    status.channel = frame.channel;
    status.error = (meter_error_t)frame.error;
    status.configGeneration = frame.config_generation;
    pendingStatus_ = status;
}

void PicoLink::SetConnectionError(const std::string& message) {
    {
        std::lock_guard lock(errorMutex_);
        lastError_ = message;
    }
    hasDisconnectError_ = true;
    connected_ = false;
}
