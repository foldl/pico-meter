#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <d3d11.h>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "capture_file.h"
#include "csv_export.h"
#include "measurement_model.h"
#include "pico_link.h"

LRESULT WINAPI WndProc(HWND window, UINT message, WPARAM wParam,
                       LPARAM lParam);

namespace {

constexpr const char* kWindowTitle = "Pico Meter";
constexpr const char* kIniSection = "MeterApp";
constexpr const char* kSamplingResistorKey = "SamplingResistorOhms";
constexpr const char* kDifferentialBiasKey = "DifferentialBiasVolts";
constexpr double kDefaultDifferentialBiasVoltage = 3.3;
constexpr ImU32 kAccent = IM_COL32(58, 201, 176, 255);
constexpr ImU32 kAccentMuted = IM_COL32(40, 135, 122, 255);
constexpr ImU32 kAmber = IM_COL32(238, 179, 88, 255);
constexpr ImU32 kSelectionFill = IM_COL32(238, 179, 88, 38);
constexpr ImU32 kSelectionBorder = IM_COL32(238, 179, 88, 210);
constexpr ImU32 kSelectionHandle = IM_COL32(238, 179, 88, 220);
constexpr ImU32 kDanger = IM_COL32(235, 100, 104, 255);
constexpr ImU32 kGrid = IM_COL32(53, 61, 74, 255);
constexpr ImU32 kPanel = IM_COL32(23, 28, 35, 255);
constexpr ImU32 kGraphBackground = IM_COL32(16, 20, 26, 255);
constexpr double kMinimumGraphViewSpanSeconds =
    10.0 / MeasurementModel::kGraphSampleRate;
constexpr int kGraphSmoothingWindowSamplesMax = 100;
constexpr int kGraphSmoothingWindowSamplesDefault = 10;

ID3D11Device* g_d3dDevice = nullptr;
ID3D11DeviceContext* g_d3dContext = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_renderTarget = nullptr;
bool g_swapChainOccluded = false;
UINT g_resizeWidth = 0;
UINT g_resizeHeight = 0;
UINT g_minWindowWidth = 1000;
UINT g_minWindowHeight = 700;
HWND g_mainWindow = nullptr;
float g_dpiScale = 1.0f;

bool CreateDeviceD3D(HWND window);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();
const char* GainLabel(uint8_t gainCode) {
    switch (gainCode) {
        case METER_GAIN_CODE_1:
            return "x1";
        case METER_GAIN_CODE_2:
            return "x2";
        case METER_GAIN_CODE_4:
            return "x4";
        case METER_GAIN_CODE_8:
            return "x8";
        case METER_GAIN_CODE_16:
            return "x16";
        case METER_GAIN_CODE_32:
            return "x32";
        case METER_GAIN_CODE_64:
            return "x64";
        default:
            return "x?";
    }
}

const char* GainProfileLabel(meter_gain_profile_t profile) {
    switch (profile) {
        case METER_GAIN_PROFILE_CONSERVATIVE:
            return "Conservative";
        case METER_GAIN_PROFILE_AGGRESSIVE:
            return "Aggressive";
        case METER_GAIN_PROFILE_BALANCED:
        default:
            return "Balanced";
    }
}

uint8_t GainCommandByte(const MeterSettings& settings) {
    uint8_t value =
        settings.gainCode & METER_GAIN_CODE_VALUE_MASK;
    value |= (uint8_t)(settings.gainProfile
                       << METER_GAIN_PROFILE_SHIFT);
    if (settings.picoAutoGain) {
        value |= METER_GAIN_CODE_PICO_AUTO;
    }
    return value;
}

const std::wstring& ApplicationIniPath() {
    static const std::wstring path = [] {
        wchar_t executablePath[32768] = {};
        const DWORD length = GetModuleFileNameW(
            nullptr, executablePath,
            (DWORD)(sizeof(executablePath) / sizeof(executablePath[0])));
        const std::wstring executable(executablePath, length);
        const size_t separator = executable.find_last_of(L"\\/");
        return separator == std::wstring::npos
                   ? std::wstring(L"meter_app.ini")
                   : executable.substr(0, separator + 1u) +
                         L"meter_app.ini";
    }();
    return path;
}

std::wstring AsWide(const char* text) {
    if (text == nullptr || *text == '\0') {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    std::wstring wide((size_t)std::max(size, 0), L'\0');
    if (size > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text, -1, wide.data(), size);
        wide.resize((size_t)size - 1u);
    }
    return wide;
}

double LoadIniDouble(const char* key, double fallback) {
    wchar_t text[64] = {};
    GetPrivateProfileStringW(
        AsWide(kIniSection).c_str(), AsWide(key).c_str(), L"",
        text, (DWORD)(sizeof(text) / sizeof(text[0])),
        ApplicationIniPath().c_str());
    wchar_t* end = nullptr;
    const double value = std::wcstod(text, &end);
    return end != text && std::isfinite(value) ? value : fallback;
}

void SaveIniDouble(const char* key, double value) {
    char text[64];
    std::snprintf(text, sizeof(text), "%.9g", value);
    WritePrivateProfileStringW(
        AsWide(kIniSection).c_str(), AsWide(key).c_str(),
        AsWide(text).c_str(), ApplicationIniPath().c_str());
}

bool IsDifferentialMode(meter_mode_t mode) {
    return mode == METER_MODE_DIFFERENTIAL ||
           mode == METER_MODE_DIFFERENTIAL_REVERSED;
}

bool IsSingleEndedMode(meter_mode_t mode) {
    return mode == METER_MODE_SINGLE ||
           mode == METER_MODE_SINGLE_REVERSED;
}

uint8_t ChannelCountForMode(meter_mode_t mode) {
    return IsSingleEndedMode(mode)
               ? METER_SINGLE_CHANNEL_COUNT
               : METER_DIFFERENTIAL_CHANNEL_COUNT;
}

std::string InputChannelLabel(meter_mode_t mode, uint8_t channel) {
    char label[32];
    if (mode == METER_MODE_SINGLE) {
        std::snprintf(label, sizeof(label), "AIN%u - AINCOM",
                      (unsigned)channel);
    } else if (mode == METER_MODE_SINGLE_REVERSED) {
        std::snprintf(label, sizeof(label), "AINCOM - AIN%u",
                      (unsigned)channel);
    } else {
        const unsigned evenPin = (unsigned)channel * 2u;
        const unsigned oddPin = evenPin + 1u;
        if (mode == METER_MODE_DIFFERENTIAL_REVERSED) {
            std::snprintf(label, sizeof(label), "AIN%u - AIN%u", oddPin,
                          evenPin);
        } else {
            std::snprintf(label, sizeof(label), "AIN%u - AIN%u", evenPin,
                          oddPin);
        }
    }
    return label;
}

std::string FormatMeasurement(double value, const char* unit) {
    char text[64];
    const double magnitude = std::abs(value);
    if (std::string(unit) == "A") {
        if (magnitude >= 1.0) {
            std::snprintf(text, sizeof(text), "%.6f A", value);
        } else if (magnitude >= 1.0e-3) {
            std::snprintf(text, sizeof(text), "%.3f mA", value * 1.0e3);
        } else if (magnitude >= 1.0e-6) {
            std::snprintf(text, sizeof(text), "%.3f uA", value * 1.0e6);
        } else {
            std::snprintf(text, sizeof(text), "%.3f nA", value * 1.0e9);
        }
        return text;
    }

    if (magnitude >= 1.0) {
        std::snprintf(text, sizeof(text), "%.6f V", value);
    } else if (magnitude >= 1.0e-3) {
        std::snprintf(text, sizeof(text), "%.3f mV", value * 1.0e3);
    } else {
        std::snprintf(text, sizeof(text), "%.3f uV", value * 1.0e6);
    }
    return text;
}

std::string FormatCharge(double coulombs) {
    char text[64];
    const double magnitude = std::abs(coulombs);
    if (magnitude >= 1.0) {
        std::snprintf(text, sizeof(text), "%.6f C", coulombs);
    } else if (magnitude >= 1.0e-3) {
        std::snprintf(text, sizeof(text), "%.3f mC", coulombs * 1.0e3);
    } else {
        std::snprintf(text, sizeof(text), "%.3f uC", coulombs * 1.0e6);
    }
    return text;
}

std::string FormatAxis(double value, const char* unit) {
    char text[48];
    if (std::string(unit) == "A") {
        if (std::abs(value) >= 1.0) {
            std::snprintf(text, sizeof(text), "%.6g A", value);
        } else if (std::abs(value) >= 1.0e-3) {
            std::snprintf(text, sizeof(text), "%.6g mA", value * 1.0e3);
        } else if (std::abs(value) >= 1.0e-6) {
            std::snprintf(text, sizeof(text), "%.6g uA", value * 1.0e6);
        } else {
            std::snprintf(text, sizeof(text), "%.6g nA", value * 1.0e9);
        }
    } else {
        if (std::abs(value) >= 0.1) {
            std::snprintf(text, sizeof(text), "%.6g V", value);
        } else if (std::abs(value) >= 1.0e-4) {
            std::snprintf(text, sizeof(text), "%.6g mV", value * 1.0e3);
        } else {
            std::snprintf(text, sizeof(text), "%.6g uV", value * 1.0e6);
        }
    }
    return text;
}

std::string FormatDuration(double seconds) {
    char text[48];
    if (seconds >= 1.0) {
        std::snprintf(text, sizeof(text), "%.3f s", seconds);
    } else {
        std::snprintf(text, sizeof(text), "%.1f ms", seconds * 1.0e3);
    }
    return text;
}

std::string FormatWallClock(double epochSeconds, int fractionalDigits) {
    if (!std::isfinite(epochSeconds) || epochSeconds <= 0.0) {
        return fractionalDigits > 0 ? "--:--:--.---" : "--:--:--";
    }

    fractionalDigits = std::clamp(fractionalDigits, 0, 6);
    double scale = 1.0;
    for (int digit = 0; digit < fractionalDigits; ++digit) {
        scale *= 10.0;
    }
    const double rounded =
        fractionalDigits > 0
            ? std::round(epochSeconds * scale) / scale
            : std::floor(epochSeconds);
    const std::time_t time = (std::time_t)std::floor(rounded);
    std::tm local = {};
    localtime_s(&local, &time);
    char base[16];
    std::strftime(base, sizeof(base), "%H:%M:%S", &local);
    if (fractionalDigits == 0) {
        return base;
    }

    const double fraction = std::max(0.0, rounded - (double)time);
    const long long digits =
        (long long)std::llround(fraction * scale);
    char text[32];
    std::snprintf(text, sizeof(text), "%s.%0*lld", base,
                  fractionalDigits, digits);
    return text;
}

bool DrawBoundedRangeSlider(const char* id, double* lowerValue,
                            double* upperValue, double minimumAllowed,
                            double maximumAllowed,
                            float sliderWidth = 220.0f) {
    constexpr float kSliderHeight = 22.0f;
    constexpr double kMinimumSpan = 1.0e-9;
    ImGui::PushID(id);
    const ImVec2 position = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##RangeSlider",
                           ImVec2(sliderWidth, kSliderHeight));
    const bool active = ImGui::IsItemActive();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const ImVec2 trackMin(position.x + 6.0f,
                          position.y + kSliderHeight * 0.5f);
    const ImVec2 trackMax(position.x + sliderWidth - 6.0f,
                          trackMin.y);

    *lowerValue = std::clamp(*lowerValue, minimumAllowed, maximumAllowed);
    *upperValue = std::clamp(*upperValue, minimumAllowed, maximumAllowed);
    if (*upperValue <= *lowerValue) {
        *upperValue = std::min(maximumAllowed,
                               *lowerValue + kMinimumSpan);
    }

    auto valueToX = [&](double value) {
        const double normalized =
            (value - minimumAllowed) /
            (maximumAllowed - minimumAllowed);
        return trackMin.x + (float)normalized *
                                (trackMax.x - trackMin.x);
    };
    auto xToValue = [&](float x) {
        const double normalized = std::clamp(
            (double)((x - trackMin.x) / (trackMax.x - trackMin.x)),
            0.0, 1.0);
        return minimumAllowed +
               normalized * (maximumAllowed - minimumAllowed);
    };

    static int activeHandle = 0;
    bool changed = false;
    if (active && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const float lowerX = valueToX(*lowerValue);
        const float upperX = valueToX(*upperValue);
        activeHandle =
            std::abs(ImGui::GetIO().MousePos.x - lowerX) <=
                    std::abs(ImGui::GetIO().MousePos.x - upperX)
                ? -1
                : 1;
    }
    if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        activeHandle != 0) {
        const double value = xToValue(ImGui::GetIO().MousePos.x);
        if (activeHandle < 0) {
            const double next =
                std::min(value, *upperValue - kMinimumSpan);
            if (next != *lowerValue) {
                *lowerValue = next;
                changed = true;
            }
        } else {
            const double next =
                std::max(value, *lowerValue + kMinimumSpan);
            if (next != *upperValue) {
                *upperValue = next;
                changed = true;
            }
        }
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        activeHandle = 0;
    }

    const float zeroX = valueToX(0.0);
    const float lowerX = valueToX(*lowerValue);
    const float upperX = valueToX(*upperValue);
    drawList->AddRectFilled(
        ImVec2(trackMin.x, trackMin.y - 2.0f),
        ImVec2(trackMax.x, trackMax.y + 2.0f),
        IM_COL32(42, 49, 59, 255), 4.0f);
    drawList->AddRectFilled(
        ImVec2(lowerX, trackMin.y - 2.0f),
        ImVec2(upperX, trackMax.y + 2.0f),
        IM_COL32(58, 201, 176, 100), 3.0f);
    drawList->AddLine(ImVec2(zeroX, trackMin.y - 4.0f),
                      ImVec2(zeroX, trackMax.y + 4.0f),
                      IM_COL32(132, 142, 158, 150), 1.0f);
    for (float handleX : {lowerX, upperX}) {
        drawList->AddCircleFilled(
            ImVec2(handleX, trackMin.y), 6.0f,
            active ? kAccent : IM_COL32(58, 201, 176, 235));
        drawList->AddCircle(
            ImVec2(handleX, trackMin.y), 6.0f,
            IM_COL32(11, 15, 20, 255), 1.0f);
    }
    ImGui::PopID();
    return changed;
}

void StyleApplication() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowPadding = ImVec2(18.0f, 16.0f);
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.ItemSpacing = ImVec2(10.0f, 9.0f);
    style.ItemInnerSpacing = ImVec2(8.0f, 6.0f);
    style.WindowRounding = 0.0f;
    style.ChildRounding = 4.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.PopupRounding = 4.0f;
    style.ScrollbarRounding = 4.0f;
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = ImVec4(0.88f, 0.90f, 0.94f, 1.00f);
    colors[ImGuiCol_TextDisabled] = ImVec4(0.48f, 0.53f, 0.61f, 1.00f);
    colors[ImGuiCol_WindowBg] = ImVec4(0.055f, 0.067f, 0.085f, 1.00f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.090f, 0.110f, 0.137f, 1.00f);
    colors[ImGuiCol_PopupBg] = ImVec4(0.075f, 0.090f, 0.112f, 0.98f);
    colors[ImGuiCol_Border] = ImVec4(0.20f, 0.24f, 0.30f, 1.00f);
    colors[ImGuiCol_FrameBg] = ImVec4(0.13f, 0.16f, 0.20f, 1.00f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.17f, 0.21f, 0.26f, 1.00f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.20f, 0.25f, 0.31f, 1.00f);
    colors[ImGuiCol_TitleBg] = colors[ImGuiCol_WindowBg];
    colors[ImGuiCol_TitleBgActive] = colors[ImGuiCol_WindowBg];
    colors[ImGuiCol_Button] = ImVec4(0.14f, 0.17f, 0.21f, 1.00f);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.18f, 0.23f, 0.28f, 1.00f);
    colors[ImGuiCol_ButtonActive] = ImVec4(0.21f, 0.27f, 0.33f, 1.00f);
    colors[ImGuiCol_Header] = ImVec4(0.16f, 0.21f, 0.26f, 1.00f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.20f, 0.26f, 0.32f, 1.00f);
    colors[ImGuiCol_HeaderActive] = ImVec4(0.24f, 0.31f, 0.37f, 1.00f);
    colors[ImGuiCol_CheckMark] = ImVec4(0.23f, 0.79f, 0.69f, 1.00f);
    colors[ImGuiCol_SliderGrab] = ImVec4(0.23f, 0.79f, 0.69f, 1.00f);
    colors[ImGuiCol_SliderGrabActive] = ImVec4(0.31f, 0.88f, 0.77f, 1.00f);
    colors[ImGuiCol_Separator] = ImVec4(0.16f, 0.19f, 0.24f, 1.00f);
    colors[ImGuiCol_ScrollbarBg] = colors[ImGuiCol_WindowBg];
    colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.22f, 0.27f, 0.33f, 1.00f);
}

void RequestApplicationDpiScale(float scale) {
    g_dpiScale = std::clamp(scale, 1.0f, 4.0f);
    g_minWindowWidth =
        (UINT)std::lround(1000.0f * g_dpiScale);
    g_minWindowHeight =
        (UINT)std::lround(700.0f * g_dpiScale);
}

void ApplyLogicalDisplayScale(ImGuiIO& io) {
    // Keep layout in DPI-independent logical pixels. The DirectX backend
    // multiplies the draw data by FramebufferScale for the physical surface.
    io.DisplaySize.x /= g_dpiScale;
    io.DisplaySize.y /= g_dpiScale;
    io.DisplayFramebufferScale = ImVec2(g_dpiScale, g_dpiScale);
}

void CorrectLogicalMousePosition(HWND window, ImGuiIO& io) {
    POINT position{};
    RECT clientRect{};
    if (!GetCursorPos(&position) ||
        !ScreenToClient(window, &position) ||
        !GetClientRect(window, &clientRect)) {
        return;
    }

    const bool insideClient =
        position.x >= clientRect.left && position.x < clientRect.right &&
        position.y >= clientRect.top && position.y < clientRect.bottom;
    if (!insideClient && GetCapture() != window) {
        return;
    }

    const ImVec2 logicalPosition(
        (float)position.x / g_dpiScale,
        (float)position.y / g_dpiScale);
    io.MouseDelta = io.MousePosPrev.x > -FLT_MAX * 0.5f
                        ? ImVec2(logicalPosition.x - io.MousePosPrev.x,
                                 logicalPosition.y - io.MousePosPrev.y)
                        : ImVec2(0.0f, 0.0f);
    io.MousePos = logicalPosition;
}

void DrawConnectionPill(bool connected, const char* text) {
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const ImVec2 position = ImGui::GetCursorScreenPos();
    const float height = 28.0f;
    const float textWidth = ImGui::CalcTextSize(text).x;
    const ImVec2 size(textWidth + 34.0f, height);
    drawList->AddRectFilled(
        position, ImVec2(position.x + size.x, position.y + size.y),
                            connected ? IM_COL32(26, 64, 57, 255)
                                      : IM_COL32(66, 35, 38, 255),
                            height * 0.5f);
    drawList->AddCircleFilled(
        ImVec2(position.x + 13.0f, position.y + height * 0.5f), 4.0f,
        connected ? kAccent : kDanger);
    drawList->AddText(ImVec2(position.x + 23.0f, position.y + 6.0f),
                      IM_COL32(218, 226, 236, 255), text);
    ImGui::Dummy(size);
}

void DrawMetric(const char* label, const std::string& value) {
    ImGui::TextDisabled("%s", label);
    ImGui::PushFont(nullptr, 18.0f);
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopFont();
}

std::string PortLabel(const SerialPortInfo& port) {
    return port.isPico ? port.port + " (Pico)" : port.port;
}

std::optional<std::filesystem::path> ChooseCaptureSavePath() {
    std::array<wchar_t, 4096> path{};
    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = g_mainWindow;
    dialog.lpstrFilter =
        L"Pico Meter Capture (*.pmcap)\0*.pmcap\0All files (*.*)\0*.*\0\0";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = (DWORD)path.size();
    dialog.lpstrDefExt = L"pmcap";
    dialog.lpstrTitle = L"Save Pico Meter Capture";
    dialog.Flags =
        OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&dialog)) {
        return std::nullopt;
    }
    return std::filesystem::path(path.data());
}

std::optional<std::filesystem::path> ChooseCaptureOpenPath() {
    std::array<wchar_t, 4096> path{};
    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = g_mainWindow;
    dialog.lpstrFilter =
        L"Pico Meter Capture (*.pmcap)\0*.pmcap\0All files (*.*)\0*.*\0\0";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = (DWORD)path.size();
    dialog.lpstrDefExt = L"pmcap";
    dialog.lpstrTitle = L"Open Pico Meter Capture";
    dialog.Flags =
        OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog)) {
        return std::nullopt;
    }
    return std::filesystem::path(path.data());
}

std::optional<std::filesystem::path> ChooseCsvSavePath() {
    std::array<wchar_t, 4096> path{};
    const wchar_t defaultName[] = L"pico_meter_capture.csv";
    std::copy(defaultName,
              defaultName + sizeof(defaultName) / sizeof(defaultName[0]),
              path.begin());

    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = g_mainWindow;
    dialog.lpstrFilter =
        L"CSV files (*.csv)\0*.csv\0All files (*.*)\0*.*\0\0";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = (DWORD)path.size();
    dialog.lpstrDefExt = L"csv";
    dialog.lpstrTitle = L"Export Pico Meter CSV";
    dialog.Flags =
        OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&dialog)) {
        return std::nullopt;
    }
    return std::filesystem::path(path.data());
}

class MeterApp {
public:
    MeterApp() {
        settings_.referenceVoltage = 2.5;
        settings_.shuntResistanceOhms =
            LoadIniDouble(kSamplingResistorKey,
                          settings_.shuntResistanceOhms);
        differentialBiasVoltage_ =
            LoadIniDouble(kDifferentialBiasKey,
                          kDefaultDifferentialBiasVoltage);
        SaveIniDouble(kSamplingResistorKey,
                      settings_.shuntResistanceOhms);
        SaveIniDouble(kDifferentialBiasKey,
                      differentialBiasVoltage_);
        RefreshPorts();
        model_.Reset(settings_);
        autoConnectAt_ = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(250);
    }

    ~MeterApp() {
        CloseConnection();
    }

    void Update() {
        if (!autoConnectAttempted_ &&
            std::chrono::steady_clock::now() >= autoConnectAt_) {
            autoConnectAttempted_ = true;
            if (portIndex_ >= 0) {
                Connect();
            }
        }

        if (connected_ && !link_.IsConnected()) {
            connected_ = false;
            acceptingSamples_ = false;
            configPending_ = false;
            model_.ResetSampleRate();
            connectionError_ = link_.LastError();
            if (connectionError_.empty()) {
                connectionError_ = "Pico disconnected";
            }
        }

        HandleDeviceStatus();
        HandleSamples();
        model_.RefreshMetrics();
        UpdateAutoGain();
    }

    void Draw(const ImVec2& displaySize) {
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(displaySize);
        ImGui::Begin("MeterRoot", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoCollapse |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar);

        DrawTopBar();
        ImGui::Separator();

        const ImVec2 available = ImGui::GetContentRegionAvail();
        const float settingsWidth = std::clamp(available.x * 0.25f, 270.0f, 330.0f);
        ImGui::BeginChild("SettingsPanel",
                          ImVec2(settingsWidth, available.y), true);
        DrawSettings();
        ImGui::EndChild();

        ImGui::SameLine();
        ImGui::BeginChild("MeasurementPanel",
                          ImVec2(0.0f, available.y), false,
                          ImGuiWindowFlags_NoScrollbar);
        DrawReadout();
        DrawStatistics();
        DrawGraphPanel();
        ImGui::EndChild();

        if (clearConfirmationRequested_) {
            ImGui::OpenPopup("Clear data?");
            clearConfirmationRequested_ = false;
        }
        DrawClearConfirmation();
        if (csvExportDialogRequested_) {
            ImGui::OpenPopup("Export CSV");
            csvExportDialogRequested_ = false;
        }
        DrawCsvExportDialog();

        ImGui::End();
    }

private:
    enum class CsvExportRange {
        FullData,
        CurrentWindow,
        CurrentSelection,
    };

    enum class SelectionEdge {
        None,
        Left,
        Right,
    };

    enum class OverviewDragEdge {
        None,
        Left,
        Right,
    };

    struct SelectionSnapshot {
        std::vector<GraphHistoryBin> historyBins;
        size_t graphCount = 0;
        double earliestTime = 0.0;
        double latestTime = 0.0;
    };

    void FreezeSelectionGraph() {
        selectionSnapshot_.reset();
        const MeasurementModel& model = ActiveModel();
        const size_t count = model.GraphCount();
        if (count == 0) {
            return;
        }

        selectionSnapshot_.emplace();
        selectionSnapshot_->graphCount = count;
        selectionSnapshot_->earliestTime =
            model.GraphAt(0).timeSeconds;
        selectionSnapshot_->latestTime =
            model.GraphAt(count - 1u).timeSeconds;
        const size_t historyCount = model.HistoryCount();
        selectionSnapshot_->historyBins.reserve(historyCount);
        for (size_t index = 0; index < historyCount; ++index) {
            selectionSnapshot_->historyBins.push_back(
                model.HistoryAt(index));
        }
    }

    void RefreshPorts() {
        const std::string selected =
            portIndex_ >= 0 && portIndex_ < (int)ports_.size()
                ? ports_[(size_t)portIndex_].port
                : std::string();
        ports_ = PicoLink::ListPorts();
        portIndex_ = -1;
        for (size_t index = 0; index < ports_.size(); ++index) {
            if (!selected.empty() && ports_[index].port == selected) {
                portIndex_ = (int)index;
                return;
            }
        }

        int picoIndex = -1;
        int picoCount = 0;
        for (size_t index = 0; index < ports_.size(); ++index) {
            if (ports_[index].isPico) {
                picoIndex = (int)index;
                ++picoCount;
            }
        }
        if (picoCount == 1) {
            portIndex_ = picoIndex;
        }
    }

    void Connect() {
        if (portIndex_ < 0 || portIndex_ >= (int)ports_.size()) {
            connectionError_ = "No serial port selected";
            return;
        }

        std::string error;
        if (!link_.Open(ports_[(size_t)portIndex_].port, error)) {
            connectionError_ = error;
            connected_ = false;
            return;
        }

        connected_ = true;
        connectionError_.clear();
        latestStatus_.reset();
        configPending_ = false;
        acceptingSamples_ = false;
        activeGeneration_ = 0;
        model_.Reset(settings_);
        if (!reviewMode_) {
            ResetGraphView();
        }
        SendConfiguration();
    }

    void CloseConnection() {
        link_.Close();
        connected_ = false;
        acceptingSamples_ = false;
        configPending_ = false;
        model_.ResetSampleRate();
    }

    void SendConfiguration() {
        if (!connected_) {
            return;
        }

        const uint32_t requestId =
            link_.SendCommand(METER_COMMAND_CONFIGURE, settings_.mode,
                              GainCommandByte(settings_),
                              settings_.bufferEnabled,
                              settings_.channel);
        if (requestId != 0) {
            configRequestId_ = requestId;
            configPending_ = true;
            acceptingSamples_ = false;
        }
    }

    void SendStreamCommand(meter_command_type_t commandType) {
        if (!connected_) {
            return;
        }
        const uint32_t requestId =
            link_.SendCommand(commandType, settings_.mode,
                              GainCommandByte(settings_),
                              settings_.bufferEnabled,
                              settings_.channel);
        if (requestId != 0) {
            streamRequestId_ = requestId;
            configPending_ = false;
            acceptingSamples_ = false;
        }
    }

    void HandleDeviceStatus() {
        const std::optional<PicoStatus> status = link_.TakeStatus();
        if (!status.has_value()) {
            return;
        }
        latestStatus_ = status;

        if (status->state == METER_STATE_ERROR) {
            acceptingSamples_ = false;
            configPending_ = false;
            model_.ResetSampleRate();
            connectionError_ = StatusErrorText(*status);
            return;
        }

        const bool configAck =
            status->commandType == METER_COMMAND_CONFIGURE &&
            status->requestId == configRequestId_;
        const bool streamAck =
            (status->commandType == METER_COMMAND_START ||
             status->commandType == METER_COMMAND_STOP) &&
            status->requestId == streamRequestId_;
        const bool initialStatus =
            status->requestId == 0 && !configPending_;

        if (configAck || initialStatus) {
            const bool measurementBasisChanged =
                model_.Settings().quantity != settings_.quantity ||
                model_.Settings().mode != (meter_mode_t)status->mode ||
                model_.Settings().channel != status->channel;
            settings_.mode = status->mode;
            settings_.channel = status->channel;
            settings_.gainCode = status->gainCode;
            settings_.bufferEnabled = status->bufferEnabled;
            settings_.picoAutoGain = status->picoAutoGain;
            settings_.gainProfile = status->gainProfile;
            if (status->picoAutoGain) {
                autoGainEnabled_ = false;
                autoGainCandidate_.reset();
            }
            if (settings_.quantity == MeterQuantity::Current) {
                currentInputMode_ = status->mode;
                currentChannel_ = status->channel;
            } else {
                voltageInputMode_ = status->mode;
                voltageChannel_ = status->channel;
            }
            activeGeneration_ = status->configGeneration;
            if (measurementBasisChanged) {
                model_.Reset(settings_);
                ResetGraphView();
            } else {
                model_.SetSettings(settings_);
            }
            configPending_ = false;
            acceptingSamples_ = status->state == METER_STATE_STREAMING;
            connectionError_.clear();
        } else if (streamAck) {
            activeGeneration_ = status->configGeneration;
            acceptingSamples_ = status->state == METER_STATE_STREAMING;
            if (acceptingSamples_) {
                model_.SetSettings(settings_);
            } else {
                model_.ResetSampleRate();
            }
        }
    }

    void HandleSamples() {
        std::vector<PicoSample> samples = link_.TakeSamples();
        if (!acceptingSamples_ || samples.empty()) {
            return;
        }

        if (activeGeneration_ != 0) {
            samples.erase(
                std::remove_if(samples.begin(), samples.end(),
                               [this](const PicoSample& sample) {
                                   return sample.configGeneration !=
                                          activeGeneration_;
                               }),
                samples.end());
        }

        model_.SetSequenceGaps(link_.GapCount());
        model_.Process(samples);
    }

    double InputPeakVoltage(const MeterMetrics& metrics) const {
        double peak =
            std::max(std::abs(metrics.minimum), std::abs(metrics.maximum));
        if (settings_.quantity == MeterQuantity::Current &&
            settings_.shuntResistanceOhms > 0.0) {
            peak *= settings_.shuntResistanceOhms;
        }
        return peak;
    }

    void SetMeasurementQuantity(MeterQuantity quantity) {
        meter_mode_t newMode =
            quantity == MeterQuantity::Current
                ? currentInputMode_
                : voltageInputMode_;
        uint8_t newChannel =
            quantity == MeterQuantity::Current ? currentChannel_
                                               : voltageChannel_;
        if (newChannel >= ChannelCountForMode(newMode)) {
            newChannel = (uint8_t)(ChannelCountForMode(newMode) - 1u);
        }
        if (settings_.quantity == quantity && settings_.mode == newMode) {
            return;
        }
        settings_.quantity = quantity;
        settings_.mode = newMode;
        settings_.channel = newChannel;
        if (quantity == MeterQuantity::Current) {
            currentChannel_ = newChannel;
        } else {
            voltageChannel_ = newChannel;
        }
        ResetData();
        SendConfiguration();
    }

    void SetInputMode(meter_mode_t mode) {
        meter_mode_t requestedMode = mode;
        const bool sameFamily =
            (IsSingleEndedMode(mode) &&
             IsSingleEndedMode(settings_.mode)) ||
            (IsDifferentialMode(mode) &&
             IsDifferentialMode(settings_.mode));
        if (sameFamily) {
            requestedMode = settings_.mode;
        }
        uint8_t& savedChannel =
            settings_.quantity == MeterQuantity::Current
                ? currentChannel_
                : voltageChannel_;
        meter_mode_t& savedMode =
            settings_.quantity == MeterQuantity::Current
                ? currentInputMode_
                : voltageInputMode_;
        savedMode = requestedMode;
        if (savedChannel >= ChannelCountForMode(requestedMode)) {
            savedChannel =
                (uint8_t)(ChannelCountForMode(requestedMode) - 1u);
        }
        if (settings_.mode == requestedMode &&
            settings_.channel == savedChannel) {
            return;
        }
        settings_.mode = requestedMode;
        settings_.channel = savedChannel;
        ResetData();
        SendConfiguration();
    }

    void SetInputPolarityInverted(bool invert) {
        meter_mode_t requestedMode = settings_.mode;
        if (IsDifferentialMode(settings_.mode)) {
            requestedMode =
                invert ? METER_MODE_DIFFERENTIAL_REVERSED
                       : METER_MODE_DIFFERENTIAL;
        } else {
            requestedMode =
                invert ? METER_MODE_SINGLE_REVERSED
                       : METER_MODE_SINGLE;
        }
        if (settings_.mode == requestedMode) {
            return;
        }
        if (settings_.quantity == MeterQuantity::Current) {
            currentInputMode_ = requestedMode;
        } else {
            voltageInputMode_ = requestedMode;
        }
        settings_.mode = requestedMode;
        ResetData();
        SendConfiguration();
    }

    void SetInputChannel(uint8_t channel) {
        if (channel >= ChannelCountForMode(settings_.mode) ||
            channel == settings_.channel) {
            return;
        }
        settings_.channel = channel;
        if (settings_.quantity == MeterQuantity::Current) {
            currentChannel_ = channel;
        } else {
            voltageChannel_ = channel;
        }
        ResetData();
        SendConfiguration();
    }

    void SetGainCode(uint8_t gainCode) {
        if (autoGainEnabled_ || settings_.picoAutoGain ||
            gainCode > METER_GAIN_CODE_64 ||
            gainCode == settings_.gainCode) {
            return;
        }
        settings_.gainCode = gainCode;
        autoGainCandidate_.reset();
        SendConfiguration();
    }

    void SetGainControl(int control) {
        const bool pcAuto = control == 1;
        const bool picoAuto = control == 2;
        if (autoGainEnabled_ == pcAuto &&
            settings_.picoAutoGain == picoAuto) {
            return;
        }
        autoGainEnabled_ = pcAuto;
        settings_.picoAutoGain = picoAuto;
        autoGainCandidate_.reset();
        SendConfiguration();
    }

    void SetGainProfile(meter_gain_profile_t profile) {
        if (settings_.gainProfile == profile) {
            return;
        }
        settings_.gainProfile = profile;
        autoGainCandidate_.reset();
        SendConfiguration();
    }

    double BaseGraphSpan() const {
        const double windowsSeconds[] = {2.0, 5.0, 10.0};
        return windowsSeconds[std::clamp(graphWindowIndex_, 0, 2)];
    }

    void SyncGraphWindowPreset() {
        const double windowsSeconds[] = {2.0, 5.0, 10.0};
        for (int index = 0; index < 3; ++index) {
            if (std::abs(graphViewSpanSeconds_ -
                         windowsSeconds[index]) <= 1.0e-9) {
                graphWindowIndex_ = index;
                graphWindowCustom_ = false;
                return;
            }
        }
        graphWindowCustom_ = true;
    }

    void EnterLiveMode(bool preserveSpan = false) {
        if (!preserveSpan) {
            graphViewSpanSeconds_ = BaseGraphSpan();
            graphWindowCustom_ = false;
        } else {
            SyncGraphWindowPreset();
        }
        graphViewEndSeconds_ = 0.0;
        graphFollowLive_ = true;
        graphPanning_ = false;
        graphMovingSelection_ = false;
        graphAdjustingSelection_ = SelectionEdge::None;
        graphSelectionPending_ = false;
        graphSelecting_ = false;
        graphRightClickPending_ = false;
        graphOverviewDragging_ = false;
        graphOverviewResizing_ = OverviewDragEdge::None;
        selectedRange_.reset();
        selectionSnapshot_.reset();
    }

    void EnterFixedMode() {
        if (graphFollowLive_) {
            FreezeSelectionGraph();
        }
        graphFollowLive_ = false;
        graphSelectionPending_ = false;
        graphSelecting_ = false;
    }

    void ClearSelection() {
        selectedRange_.reset();
        graphSelectionPending_ = false;
        graphSelecting_ = false;
        graphAdjustingSelection_ = SelectionEdge::None;
        graphMovingSelection_ = false;
        graphRightClickPending_ = false;
    }

    void ResetGraphView() {
        EnterLiveMode();
    }

    MeterRangeStatistics StatisticsForDisplayRange(double startSeconds,
                                                    double endSeconds) const {
        return ActiveModel().StatisticsForTimeRange(startSeconds, endSeconds);
    }

    void UpdateSelectionStatisticsForView(double startSeconds,
                                          double endSeconds) {
        const MeterRangeStatistics statistics =
            StatisticsForDisplayRange(startSeconds, endSeconds);
        if (statistics.valid && statistics.samples > 0u) {
            selectedRange_ = statistics;
        } else {
            selectedRange_.reset();
        }
    }

    void EnterSelectionMode(double startSeconds, double endSeconds) {
        if (!selectionSnapshot_.has_value()) {
            FreezeSelectionGraph();
        }
        graphFollowLive_ = false;
        graphSelectionPending_ = false;
        graphSelecting_ = false;
        graphOverviewDragging_ = false;
        graphOverviewResizing_ = OverviewDragEdge::None;
        UpdateSelectionStatisticsForView(
            std::min(startSeconds, endSeconds),
            std::max(startSeconds, endSeconds));
    }

    void ResetData() {
        model_.Reset(settings_);
        ResetGraphView();
        graphManualYRangeValid_ = false;
        autoGainCandidate_.reset();
    }

    void DrawClearConfirmation() {
        if (!ImGui::BeginPopupModal("Clear data?", nullptr,
                                    ImGuiWindowFlags_AlwaysAutoResize)) {
            return;
        }
        ImGui::TextUnformatted(
            "Clear all graph history and statistics?");
        ImGui::TextDisabled(
            "Acquisition settings and the current connection are kept.");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button,
                              ImVec4(0.48f, 0.16f, 0.18f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                              ImVec4(0.62f, 0.20f, 0.22f, 1.0f));
        if (ImGui::Button("Clear data", ImVec2(120.0f, 0.0f))) {
            ResetData();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(2);
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    void UpdateAutoGain() {
        if (reviewMode_ || !autoGainEnabled_ ||
            settings_.picoAutoGain || configPending_ || !connected_) {
            autoGainCandidate_.reset();
            return;
        }

        const MeterMetrics& metrics = model_.Metrics();
        if (!metrics.valid || metrics.windowSamples < 15000u) {
            autoGainCandidate_.reset();
            return;
        }
        if (IsDifferentialMode(settings_.mode) &&
            !MeasurementModel::DifferentialBiasInRange(
                differentialBiasVoltage_,
                settings_.bufferEnabled)) {
            autoGainCandidate_.reset();
            return;
        }

        double profileScale = 1.0;
        std::chrono::milliseconds decreaseSettle(400);
        std::chrono::milliseconds increaseSettle(1400);
        switch (settings_.gainProfile) {
            case METER_GAIN_PROFILE_CONSERVATIVE:
                profileScale = 1.30 / 1.15;
                decreaseSettle = std::chrono::milliseconds(800);
                increaseSettle = std::chrono::milliseconds(2500);
                break;
            case METER_GAIN_PROFILE_AGGRESSIVE:
                profileScale = 1.05 / 1.15;
                decreaseSettle = std::chrono::milliseconds(150);
                increaseSettle = std::chrono::milliseconds(700);
                break;
            case METER_GAIN_PROFILE_BALANCED:
            default:
                break;
        }

        const uint8_t recommended = model_.RecommendedGainCode(
            InputPeakVoltage(metrics) * profileScale);
        if (recommended == settings_.gainCode) {
            autoGainCandidate_.reset();
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        if (!autoGainCandidate_.has_value() ||
            *autoGainCandidate_ != recommended) {
            autoGainCandidate_ = recommended;
            autoGainCandidateSince_ = now;
            return;
        }

        const auto settleTime =
            recommended < settings_.gainCode
                ? decreaseSettle
                : increaseSettle;
        if (now - autoGainCandidateSince_ < settleTime) {
            return;
        }

        settings_.gainCode = recommended;
        autoGainCandidate_.reset();
        SendConfiguration();
    }

    std::string StatusErrorText(const PicoStatus& status) const {
        switch (status.error) {
            case METER_ERROR_INVALID_CONFIG:
                return "Pico rejected the measurement configuration";
            case METER_ERROR_ADC_CONFIG:
                return "ADS1256 configuration failed";
            case METER_ERROR_ADC_READ:
                return "ADS1256 sample read failed";
            case METER_ERROR_NONE:
            default:
                return "Pico reported an error";
        }
    }

    MeasurementModel& ActiveModel() {
        return reviewMode_ ? reviewModel_ : model_;
    }

    const MeasurementModel& ActiveModel() const {
        return reviewMode_ ? reviewModel_ : model_;
    }

    const MeterSettings& DisplaySettings() const {
        return ActiveModel().Settings();
    }

    void ShowFullReview() {
        const MeasurementModel& model = ActiveModel();
        const size_t count = model.GraphCount();
        if (count == 0u) {
            return;
        }
        const double earliest = model.GraphAt(0).timeSeconds;
        const double latest = model.GraphAt(count - 1u).timeSeconds;
        graphFollowLive_ = false;
        graphViewEndSeconds_ = latest;
        graphViewSpanSeconds_ =
            std::max(latest - earliest, kMinimumGraphViewSpanSeconds);
        graphPanning_ = false;
        graphOverviewDragging_ = false;
        graphOverviewResizing_ = OverviewDragEdge::None;
    }

    void SwitchToReview() {
        if (reviewModel_.GraphCount() == 0u) {
            return;
        }
        reviewMode_ = true;
        ClearSelection();
        selectionSnapshot_.reset();
        ShowFullReview();
    }

    void SwitchToLive() {
        if (!reviewMode_) {
            return;
        }
        reviewMode_ = false;
        EnterLiveMode();
    }

    void SaveCapture() {
        const auto path = ChooseCaptureSavePath();
        if (!path.has_value()) {
            return;
        }

        std::string error;
        if (SaveCaptureFile(*path, ActiveModel(), error)) {
            captureStatus_ =
                "Saved " + path->filename().string() + " (" +
                std::to_string(ActiveModel().GraphCount()) + " samples)";
            captureStatusIsError_ = false;
        } else {
            captureStatus_ = std::move(error);
            captureStatusIsError_ = true;
        }
    }

    void LoadCapture() {
        const auto path = ChooseCaptureOpenPath();
        if (!path.has_value()) {
            return;
        }

        MeasurementModel loaded;
        std::string error;
        if (!LoadCaptureFile(*path, loaded, error)) {
            captureStatus_ = std::move(error);
            captureStatusIsError_ = true;
            return;
        }

        reviewModel_ = std::move(loaded);
        reviewSourceName_ = path->filename().string();
        captureStatus_.clear();
        captureStatusIsError_ = false;
        SwitchToReview();
    }

    bool CurrentPlotRange(double& startSeconds, double& endSeconds) const {
        const MeasurementModel& model = ActiveModel();
        const size_t count = model.GraphCount();
        if (count == 0u) {
            return false;
        }

        const bool frozenWindow =
            !graphFollowLive_ && selectionSnapshot_.has_value();
        const double earliest =
            frozenWindow ? selectionSnapshot_->earliestTime
                         : model.GraphAt(0).timeSeconds;
        const double latest =
            frozenWindow ? selectionSnapshot_->latestTime
                         : model.GraphAt(count - 1u).timeSeconds;
        const double availableSpan =
            std::max(latest - earliest, kMinimumGraphViewSpanSeconds);
        const double maximumSpan = availableSpan;
        const double span = std::clamp(
            graphViewSpanSeconds_, kMinimumGraphViewSpanSeconds,
            maximumSpan);
        endSeconds =
            graphFollowLive_ || graphViewEndSeconds_ <= 0.0
                ? latest
                : std::clamp(graphViewEndSeconds_, earliest, latest);
        startSeconds = std::max(earliest, endSeconds - span);
        return startSeconds <= endSeconds;
    }

    std::optional<MeterRangeStatistics> CurrentWindowStatistics() const {
        double startSeconds = 0.0;
        double endSeconds = 0.0;
        if (!CurrentPlotRange(startSeconds, endSeconds)) {
            return std::nullopt;
        }

        const MeasurementModel& model = ActiveModel();
        const size_t count = model.GraphCount();
        const double earliest = model.GraphAt(0).timeSeconds;
        const double latest = model.GraphAt(count - 1u).timeSeconds;
        constexpr double kBoundaryTolerance = 1.0e-9;
        const bool wholeCapture =
            startSeconds <= earliest + kBoundaryTolerance &&
            endSeconds >= latest - kBoundaryTolerance;
        constexpr double kExactRawStatisticsLimitSeconds = 10.0;
        MeterRangeStatistics statistics;
        if ((reviewMode_ && wholeCapture) ||
            endSeconds - startSeconds <=
                kExactRawStatisticsLimitSeconds) {
            statistics =
                model.StatisticsForTimeRange(startSeconds, endSeconds);
        } else {
            statistics =
                model.StatisticsForHistoryTimeRange(startSeconds,
                                                    endSeconds);
            if (!statistics.valid) {
                statistics =
                    model.StatisticsForTimeRange(startSeconds, endSeconds);
            }
        }
        return statistics.valid ? std::optional<MeterRangeStatistics>(
                                      statistics)
                                : std::nullopt;
    }

    void DrawCsvExportDialog() {
        if (!ImGui::BeginPopupModal("Export CSV", nullptr,
                                    ImGuiWindowFlags_AlwaysAutoResize)) {
            return;
        }

        ImGui::TextUnformatted("Export raw samples to a CSV file.");
        ImGui::TextDisabled(
            "Each row contains a UTC wall-clock timestamp and the displayed "
            "measurement.");
        ImGui::TextDisabled("Graph smoothing is not applied.");
        ImGui::Spacing();

        int range = (int)csvExportRange_;
        if (ImGui::RadioButton("Full data", &range,
                               (int)CsvExportRange::FullData)) {
            csvExportRange_ = CsvExportRange::FullData;
        }
        if (ImGui::RadioButton("Current plot window", &range,
                               (int)CsvExportRange::CurrentWindow)) {
            csvExportRange_ = CsvExportRange::CurrentWindow;
        }
        const bool hasSelection =
            selectedRange_.has_value() && selectedRange_->valid;
        ImGui::BeginDisabled(!hasSelection);
        if (ImGui::RadioButton("Current selection", &range,
                               (int)CsvExportRange::CurrentSelection)) {
            csvExportRange_ = CsvExportRange::CurrentSelection;
        }
        ImGui::EndDisabled();
        if (!hasSelection) {
            ImGui::SameLine();
            ImGui::TextDisabled("(no selection)");
        }

        ImGui::Spacing();
        if (ImGui::Button("Choose file and export",
                          ImVec2(190.0f, 0.0f))) {
            double startSeconds = 0.0;
            double endSeconds = 0.0;
            bool rangeValid = true;
            switch (csvExportRange_) {
                case CsvExportRange::FullData: {
                    const MeasurementModel& model = ActiveModel();
                    if (model.GraphCount() > 0u) {
                        startSeconds = model.GraphAt(0).timeSeconds;
                        endSeconds =
                            model.GraphAt(model.GraphCount() - 1u).timeSeconds;
                    } else {
                        rangeValid = false;
                    }
                    break;
                }
                case CsvExportRange::CurrentWindow:
                    rangeValid = CurrentPlotRange(startSeconds, endSeconds);
                    break;
                case CsvExportRange::CurrentSelection:
                    if (selectedRange_.has_value() &&
                        selectedRange_->valid) {
                        startSeconds = selectedRange_->startSeconds;
                        endSeconds = selectedRange_->endSeconds;
                    } else {
                        rangeValid = false;
                    }
                    break;
            }

            if (!rangeValid) {
                captureStatus_ = "No samples are available in that range.";
                captureStatusIsError_ = true;
            } else {
                const auto path = ChooseCsvSavePath();
                if (path.has_value()) {
                    CsvExportSummary summary;
                    std::string error;
                    if (ExportCsvFile(*path, ActiveModel(), startSeconds,
                                      endSeconds, summary, error)) {
                        captureStatus_ =
                            "Exported " + path->filename().string() + " (" +
                            std::to_string(summary.sampleCount) +
                            " samples)";
                        captureStatusIsError_ = false;
                        ImGui::CloseCurrentPopup();
                    } else {
                        captureStatus_ = std::move(error);
                        captureStatusIsError_ = true;
                        ImGui::CloseCurrentPopup();
                    }
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    void DrawModeAndCaptureControls() {
        const bool liveSelected = !reviewMode_;
        const bool reviewSelected = reviewMode_;
        const bool reviewEnabled = reviewModel_.GraphCount() > 0u;
        constexpr float kSegmentHeight = 28.0f;
        constexpr float kLiveWidth = 54.0f;
        constexpr float kReviewWidth = 68.0f;
        const ImVec2 modeGroupStart = ImGui::GetCursorScreenPos();
        const ImVec2 modeGroupEnd(
            modeGroupStart.x + kLiveWidth + kReviewWidth,
            modeGroupStart.y + kSegmentHeight);
        ImDrawList* dataDrawList = ImGui::GetWindowDrawList();
        dataDrawList->AddRectFilled(
            modeGroupStart, modeGroupEnd, IM_COL32(16, 20, 26, 255), 4.0f);

        auto drawModeSegment =
            [&](const char* id, const char* label, bool selected,
                bool enabled, float width, bool drawDivider) {
            ImGui::PushID(id);
            const ImVec2 position = ImGui::GetCursorScreenPos();
            const bool activated = ImGui::InvisibleButton(
                "##segment", ImVec2(width, kSegmentHeight));
            const bool hovered = ImGui::IsItemHovered();
            const bool clicked = enabled && activated;
            if (enabled && hovered) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }

            const ImU32 fill =
                selected ? kAccentMuted
                         : (enabled && hovered
                                ? IM_COL32(34, 41, 50, 255)
                                : IM_COL32(0, 0, 0, 0));
            if (fill != IM_COL32(0, 0, 0, 0)) {
                dataDrawList->AddRectFilled(
                    position,
                    ImVec2(position.x + width,
                           position.y + kSegmentHeight),
                    fill);
            }

            const ImVec2 textSize = ImGui::CalcTextSize(label);
            dataDrawList->AddText(
                ImVec2(position.x + (width - textSize.x) * 0.5f,
                       position.y +
                           (kSegmentHeight - textSize.y) * 0.5f),
                selected
                    ? IM_COL32(235, 246, 243, 255)
                    : (enabled ? IM_COL32(175, 185, 199, 255)
                               : IM_COL32(102, 111, 124, 255)),
                label);
            if (drawDivider) {
                dataDrawList->AddLine(
                    ImVec2(position.x + width, position.y + 4.0f),
                    ImVec2(position.x + width,
                           position.y + kSegmentHeight - 4.0f),
                    IM_COL32(66, 76, 90, 255));
            }
            ImGui::PopID();
            return clicked;
        };

        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
        const bool liveClicked = drawModeSegment(
            "LiveMode", "Live", liveSelected, true, kLiveWidth, true);
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::BeginDisabled(!reviewEnabled);
        const bool reviewClicked = drawModeSegment(
            "ReviewMode", "Review", reviewSelected, reviewEnabled,
            kReviewWidth, false);
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        dataDrawList->AddRect(
            modeGroupStart, modeGroupEnd, IM_COL32(68, 78, 92, 255), 4.0f);

        if (liveClicked) {
            SwitchToLive();
        }
        if (reviewClicked) {
            SwitchToReview();
        }

        ImGui::SameLine(0.0f, 12.0f);
        const bool canSaveCapture =
            !reviewMode_ && model_.GraphCount() > 0u;
        ImGui::BeginDisabled(!canSaveCapture);
        if (ImGui::Button("Save")) {
            SaveCapture();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(reviewMode_
                                  ? "Save is available in Live mode."
                                  : "Save capture...");
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Load")) {
            LoadCapture();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Load capture...");
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(ActiveModel().GraphCount() == 0u);
        if (ImGui::Button("Export")) {
            csvExportRange_ =
                selectedRange_.has_value() && selectedRange_->valid
                    ? CsvExportRange::CurrentSelection
                    : CsvExportRange::FullData;
            csvExportDialogRequested_ = true;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Export CSV...");
        }
        ImGui::EndDisabled();
    }

    void DrawTopBar() {
        ImGui::PushFont(nullptr, 21.0f);
        ImGui::TextUnformatted("PICO METER");
        ImGui::PopFont();
        ImGui::SameLine(0.0f, 12.0f);
        DrawModeAndCaptureControls();

        const char* connectionText =
            connected_ && link_.IsConnected() ? "Connected" : "Disconnected";
        const bool connected = connected_ && link_.IsConnected();
        constexpr float kPortWidth = 132.0f;
        const float pillWidth = ImGui::CalcTextSize(connectionText).x + 34.0f;
        const float refreshWidth =
            ImGui::CalcTextSize("Refresh").x +
            ImGui::GetStyle().FramePadding.x * 2.0f;
        const float connectWidth = connected ? 96.0f : 88.0f;
        const float connectionWidth =
            pillWidth + kPortWidth + refreshWidth + connectWidth +
            ImGui::GetStyle().ItemSpacing.x * 3.0f;
        ImGui::SameLine();
        ImGui::SetCursorPosX(
            std::max(ImGui::GetCursorPosX(),
                     ImGui::GetWindowContentRegionMax().x - connectionWidth));

        DrawConnectionPill(connected, connectionText);
        ImGui::SameLine();

        ImGui::SetNextItemWidth(kPortWidth);
        if (ImGui::BeginCombo(
                "##Port",
                portIndex_ >= 0 && portIndex_ < (int)ports_.size()
                    ? PortLabel(ports_[(size_t)portIndex_]).c_str()
                    : (ports_.empty() ? "No ports" : "Select port"))) {
            for (size_t index = 0; index < ports_.size(); ++index) {
                const bool selected = (int)index == portIndex_;
                const std::string label = PortLabel(ports_[index]);
                if (ImGui::Selectable(label.c_str(), selected)) {
                    portIndex_ = (int)index;
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }

        ImGui::SameLine();
        if (ImGui::Button("Refresh")) {
            RefreshPorts();
        }

        ImGui::SameLine();
        if (!connected_ || !link_.IsConnected()) {
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImVec4(0.16f, 0.50f, 0.44f, 1.0f));
            if (ImGui::Button("Connect", ImVec2(88.0f, 0.0f))) {
                Connect();
            }
            ImGui::PopStyleColor();
        } else if (ImGui::Button("Disconnect", ImVec2(96.0f, 0.0f))) {
            CloseConnection();
        }

        ImGui::TextDisabled("Precision voltage and current measurement");
        if (reviewMode_ && !reviewSourceName_.empty()) {
            const std::string reviewInfo =
                "Review: " + reviewSourceName_ + " (" +
                std::to_string(reviewModel_.GraphCount()) + " samples)";
            ImGui::SameLine();
            ImGui::SetCursorPosX(
                std::max(ImGui::GetCursorPosX(),
                         ImGui::GetWindowContentRegionMax().x -
                             ImGui::CalcTextSize(reviewInfo.c_str()).x));
            ImGui::TextDisabled("%s", reviewInfo.c_str());
        }
        if (!captureStatus_.empty()) {
            if (captureStatusIsError_) {
                ImGui::TextColored(ImVec4(0.92f, 0.39f, 0.41f, 1.0f), "%s",
                                   captureStatus_.c_str());
            } else {
                ImGui::TextDisabled("%s", captureStatus_.c_str());
            }
        }
        if (!connectionError_.empty()) {
            ImGui::TextColored(ImVec4(0.92f, 0.39f, 0.41f, 1.0f), "%s",
                               connectionError_.c_str());
        }
    }

    void DrawSettings() {
        ImGui::TextDisabled(reviewMode_ ? "LIVE MEASUREMENT" : "MEASUREMENT");
        if (reviewMode_) {
            ImGui::TextColored(ImVec4(0.93f, 0.70f, 0.34f, 1.0f),
                               "Review mode");
            ImGui::TextDisabled(
                "Live settings are read-only while reviewing data.");
        }
        ImGui::Spacing();
        ImGui::BeginDisabled(reviewMode_);

        const float fullWidth = ImGui::GetContentRegionAvail().x;
        const float modeWidth = (fullWidth - ImGui::GetStyle().ItemSpacing.x) *
                                0.5f;
        const bool voltage =
            settings_.quantity == MeterQuantity::Voltage;
        if (voltage) {
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImVec4(0.10f, 0.38f, 0.34f, 1.0f));
        }
        if (ImGui::Button("Voltage\nvolts",
                          ImVec2(modeWidth, 54.0f))) {
            SetMeasurementQuantity(MeterQuantity::Voltage);
        }
        if (voltage) {
            ImGui::PopStyleColor();
        }

        ImGui::SameLine();
        if (!voltage) {
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImVec4(0.10f, 0.38f, 0.34f, 1.0f));
        }
        if (ImGui::Button("Current\namps",
                          ImVec2(modeWidth, 54.0f))) {
            SetMeasurementQuantity(MeterQuantity::Current);
        }
        if (!voltage) {
            ImGui::PopStyleColor();
        }

        ImGui::Spacing();
        ImGui::SeparatorText("Input mode");
        const float inputWidth =
            (fullWidth - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        const bool single = IsSingleEndedMode(settings_.mode);
        const bool differential = IsDifferentialMode(settings_.mode);
        if (single) {
            ImGui::PushStyleColor(
                ImGuiCol_Button, ImVec4(0.10f, 0.38f, 0.34f, 1.0f));
        }
        if (ImGui::Button("Single-ended\nAINx - AINCOM",
                          ImVec2(inputWidth, 48.0f))) {
            SetInputMode(METER_MODE_SINGLE);
        }
        if (single) {
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        if (differential) {
            ImGui::PushStyleColor(
                ImGuiCol_Button, ImVec4(0.10f, 0.38f, 0.34f, 1.0f));
        }
        if (ImGui::Button("Differential\nAdjacent inputs",
                          ImVec2(inputWidth, 48.0f))) {
            SetInputMode(METER_MODE_DIFFERENTIAL);
        }
        if (differential) {
            ImGui::PopStyleColor();
        }

        const std::string channelLabel =
            InputChannelLabel(settings_.mode, settings_.channel);
        ImGui::TextDisabled("Channel");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##InputChannel", channelLabel.c_str())) {
            const uint8_t channelCount =
                ChannelCountForMode(settings_.mode);
            for (uint8_t channel = 0; channel < channelCount; ++channel) {
                const bool selected = channel == settings_.channel;
                const std::string option =
                    InputChannelLabel(settings_.mode, channel);
                if (ImGui::Selectable(option.c_str(), selected)) {
                    SetInputChannel(channel);
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }

        bool invertPolarity =
            settings_.mode == METER_MODE_DIFFERENTIAL_REVERSED ||
            settings_.mode == METER_MODE_SINGLE_REVERSED;
        if (ImGui::Checkbox("Reverse polarity", &invertPolarity)) {
            SetInputPolarityInverted(invertPolarity);
        }

        ImGui::SeparatorText("Input");

        const int gainControl =
            settings_.picoAutoGain ? 2 : (autoGainEnabled_ ? 1 : 0);
        ImGui::TextDisabled("Gain");
        ImGui::BeginDisabled(gainControl != 0);
        ImGui::SetNextItemWidth(-1.0f);
        int gainIndex = settings_.gainCode;
        const char* gains[] = {"x1", "x2", "x4", "x8", "x16", "x32", "x64"};
        if (ImGui::Combo("##Gain", &gainIndex, gains, IM_ARRAYSIZE(gains))) {
            if (gainIndex >= 0 && gainIndex <= METER_GAIN_CODE_64 &&
                gainIndex != settings_.gainCode) {
                SetGainCode((uint8_t)gainIndex);
            }
        }
        ImGui::EndDisabled();

        ImGui::TextDisabled("Gain control");
        ImGui::SetNextItemWidth(-1.0f);
        const char* gainControls[] = {"Manual", "Auto (PC)", "Auto (Pico)"};
        int selectedGainControl = gainControl;
        if (ImGui::Combo("##GainControl", &selectedGainControl,
                         gainControls, IM_ARRAYSIZE(gainControls))) {
            SetGainControl(selectedGainControl);
        }
        if (gainControl != 0) {
            ImGui::TextDisabled("Profile");
            ImGui::SetNextItemWidth(-1.0f);
            int profile = (int)settings_.gainProfile;
            const char* profiles[] = {"Conservative", "Balanced",
                                      "Aggressive"};
            if (ImGui::Combo("##GainProfile", &profile, profiles,
                             IM_ARRAYSIZE(profiles))) {
                SetGainProfile((meter_gain_profile_t)profile);
            }
        }

        const MeterMetrics& liveMetrics = model_.Metrics();
        ImGui::TextDisabled("Recommended");
        ImGui::SameLine();
        const bool biasValid =
            !IsDifferentialMode(settings_.mode) ||
            MeasurementModel::DifferentialBiasInRange(
                differentialBiasVoltage_,
                settings_.bufferEnabled);
        if (settings_.picoAutoGain) {
            ImGui::Text("%s",
                        GainProfileLabel(settings_.gainProfile));
        } else if (liveMetrics.valid && biasValid) {
            const uint8_t recommended = model_.RecommendedGainCode(
                InputPeakVoltage(liveMetrics));
            ImGui::Text("%s", GainLabel(recommended));
            if (gainControl == 0 &&
                recommended != settings_.gainCode) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Apply")) {
                    SetGainCode(recommended);
                }
            }
        } else {
            ImGui::TextDisabled("--");
        }

        bool bufferEnabled = settings_.bufferEnabled;
        if (ImGui::Checkbox("Input buffer", &bufferEnabled)) {
            settings_.bufferEnabled = bufferEnabled;
            SendConfiguration();
        }

        if (IsDifferentialMode(settings_.mode)) {
            ImGui::TextDisabled("Common-mode bias");
            ImGui::SetNextItemWidth(-1.0f);
            double bias = differentialBiasVoltage_;
            if (ImGui::InputDouble("##DifferentialBias", &bias, 0.0, 0.0,
                                   "%.4f V",
                                   ImGuiInputTextFlags_EnterReturnsTrue)) {
                if (std::isfinite(bias) && bias != differentialBiasVoltage_) {
                    differentialBiasVoltage_ = bias;
                    SaveIniDouble(kDifferentialBiasKey, bias);
                    autoGainCandidate_.reset();
                }
            }
            if (!MeasurementModel::DifferentialBiasInRange(
                    differentialBiasVoltage_,
                    settings_.bufferEnabled)) {
                ImGui::TextColored(
                    ImVec4(0.92f, 0.39f, 0.41f, 1.0f),
                    "Common-mode bias is outside the input range.");
            }
        }

        ImGui::TextDisabled("Reference voltage");
        ImGui::SetNextItemWidth(-1.0f);
        double reference = settings_.referenceVoltage;
        if (ImGui::InputDouble("##Vref", &reference, 0.0, 0.0, "%.4f V",
                               ImGuiInputTextFlags_EnterReturnsTrue)) {
            if (reference > 0.0 && reference <= 5.5 &&
                reference != settings_.referenceVoltage) {
                settings_.referenceVoltage = reference;
                ResetData();
            }
        }

        if (settings_.quantity == MeterQuantity::Current) {
            ImGui::Spacing();
            ImGui::SeparatorText("Current conversion");
            ImGui::TextDisabled("Sampling resistor");
            ImGui::SetNextItemWidth(-1.0f);
            double shunt = settings_.shuntResistanceOhms;
            if (ImGui::InputDouble("##Shunt", &shunt, 0.0, 0.0, "%.6f ohm",
                                   ImGuiInputTextFlags_EnterReturnsTrue)) {
                if (shunt > 0.0 && shunt != settings_.shuntResistanceOhms) {
                    settings_.shuntResistanceOhms = shunt;
                    SaveIniDouble(kSamplingResistorKey, shunt);
                    ResetData();
                }
            }
            ImGui::TextDisabled("I = measured voltage / R");
        }

        ImGui::Spacing();
        ImGui::SeparatorText("Stream");
        const bool streaming =
            latestStatus_.has_value() &&
            latestStatus_->state == METER_STATE_STREAMING;
        if (streaming) {
            if (ImGui::Button("Stop acquisition", ImVec2(-1.0f, 0.0f))) {
                SendStreamCommand(METER_COMMAND_STOP);
            }
        } else if (ImGui::Button("Start acquisition", ImVec2(-1.0f, 0.0f))) {
            SendStreamCommand(METER_COMMAND_START);
        }

        if (ImGui::Button("Clear graph and statistics",
                          ImVec2(-1.0f, 0.0f))) {
            clearConfirmationRequested_ = true;
        }

        ImGui::Spacing();
        ImGui::SeparatorText("Device");
        ImGui::TextDisabled("Protocol");
        ImGui::SameLine();
        ImGui::Text("v%u", METER_PROTOCOL_VERSION);
        ImGui::TextDisabled("Generation");
        ImGui::SameLine();
        ImGui::Text("%u", latestStatus_.has_value()
                              ? latestStatus_->configGeneration
                              : 0u);
        ImGui::TextDisabled("Source gaps");
        ImGui::SameLine();
        ImGui::Text("%llu", (unsigned long long)link_.GapCount());

        if (configPending_) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.93f, 0.70f, 0.34f, 1.0f),
                               "Applying configuration...");
        }
        ImGui::EndDisabled();
    }

    void DrawReadout() {
        const MeasurementModel& model = ActiveModel();
        const MeterSettings& activeSettings = DisplaySettings();
        const MeterMetrics& metrics = model.Metrics();
        const char* unit = model.PrimaryUnit();

        ImGui::BeginChild("Readout", ImVec2(0.0f, 145.0f), true);
        const std::string inputLabel =
            InputChannelLabel(activeSettings.mode, activeSettings.channel);
        ImGui::TextDisabled(
            "%s %s  %s",
            IsDifferentialMode(activeSettings.mode) ? "DIFFERENTIAL"
                                                    : "SINGLE-ENDED",
            activeSettings.quantity == MeterQuantity::Current ? "CURRENT"
                                                              : "VOLTAGE",
            inputLabel.c_str());

        const std::string primary =
            metrics.valid ? FormatMeasurement(metrics.latestValue, unit)
                          : std::string("--");
        ImGui::PushFont(nullptr, 42.0f);
        ImGui::TextUnformatted(primary.c_str());
        ImGui::PopFont();

        if (activeSettings.quantity == MeterQuantity::Current) {
            const std::string measuredVoltage =
                metrics.valid
                    ? FormatMeasurement(metrics.latestVoltage, "V")
                    : std::string("--");
            ImGui::TextDisabled("Measured voltage");
            ImGui::SameLine();
            ImGui::TextUnformatted(measuredVoltage.c_str());

            char shuntLabel[64];
            std::snprintf(shuntLabel, sizeof(shuntLabel),
                          "Shunt %.6f ohm",
                          activeSettings.shuntResistanceOhms);
            const float shuntWidth =
                ImGui::CalcTextSize(shuntLabel).x;
            const float shuntX = std::max(
                ImGui::GetCursorPosX(),
                ImGui::GetWindowContentRegionMax().x - shuntWidth);
            ImGui::SameLine();
            ImGui::SetCursorPosX(shuntX);
            ImGui::TextDisabled("%s", shuntLabel);
        } else {
            ImGui::TextDisabled("Gain %s   Buffer %s   VREF %.3f V",
                                GainLabel(activeSettings.gainCode),
                                activeSettings.bufferEnabled ? "on" : "off",
                                activeSettings.referenceVoltage);
        }

        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 230.0f);
        ImGui::SetCursorPosY(36.0f);
        ImGui::BeginGroup();
        const bool connected = connected_ && link_.IsConnected();
        DrawMetric("SAMPLE RATE",
                   reviewMode_ || connected
                       ? std::to_string((int)std::lround(
                                            metrics.sampleRate)) +
                             " SPS"
                       : "--");
        ImGui::EndGroup();
        ImGui::EndChild();
    }

    void DrawStatistics() {
        const MeasurementModel& model = ActiveModel();
        const char* unit = model.PrimaryUnit();
        const std::optional<MeterRangeStatistics> selection =
            selectedRange_;
        const bool showSelection =
            selection.has_value() && selection->valid;
        const std::optional<MeterRangeStatistics> windowStatistics =
            showSelection ? std::nullopt
                          : CurrentWindowStatistics();
        const MeterRangeStatistics* displayedRange = nullptr;
        if (showSelection) {
            displayedRange = &*selection;
        } else if (windowStatistics.has_value() &&
                   windowStatistics->valid) {
            displayedRange = &*windowStatistics;
        }

        ImGui::BeginChild("Statistics", ImVec2(0.0f, 120.0f), true);
        if (showSelection) {
            ImGui::TextColored(ImVec4(0.93f, 0.70f, 0.34f, 1.0f),
                               "SELECTED RANGE");
            ImGui::SameLine();
            ImGui::TextDisabled(
                "%s  %zu samples",
                FormatDuration(selection->durationSeconds).c_str(),
                selection->samples);
            ImGui::SameLine();
            ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 112.0f);
            if (ImGui::SmallButton("Clear selection")) {
                ClearSelection();
            }
        } else {
            ImGui::TextDisabled(reviewMode_ ? "REVIEW WINDOW STATISTICS"
                                           : "LIVE WINDOW STATISTICS");
            if (displayedRange != nullptr) {
                ImGui::SameLine();
                ImGui::TextDisabled(
                    "%s  %zu samples",
                    FormatDuration(displayedRange->durationSeconds).c_str(),
                    displayedRange->samples);
            }
        }
        ImGui::Spacing();

        const bool valid =
            displayedRange != nullptr && displayedRange->valid;
        const double mean = valid ? displayedRange->mean : 0.0;
        const double rms = valid ? displayedRange->rms : 0.0;
        const double minimum = valid ? displayedRange->minimum : 0.0;
        const double maximum = valid ? displayedRange->maximum : 0.0;
        const double peakToPeak = valid ? displayedRange->peakToPeak : 0.0;
        const double standardDeviation =
            valid ? displayedRange->standardDeviation : 0.0;
        const bool showCharge =
            model.Settings().quantity == MeterQuantity::Current;

        if (ImGui::BeginTable("StatsTable", showCharge ? 7 : 6,
                              ImGuiTableFlags_SizingStretchSame |
                                  ImGuiTableFlags_NoPadOuterX)) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            DrawMetric("MEAN",
                       valid ? FormatMeasurement(mean, unit) : "--");
            ImGui::TableNextColumn();
            DrawMetric("RMS",
                       valid ? FormatMeasurement(rms, unit) : "--");
            ImGui::TableNextColumn();
            DrawMetric("MINIMUM",
                       valid ? FormatMeasurement(minimum, unit) : "--");
            ImGui::TableNextColumn();
            DrawMetric("MAXIMUM",
                       valid ? FormatMeasurement(maximum, unit) : "--");
            ImGui::TableNextColumn();
            DrawMetric("PEAK-PEAK",
                       valid ? FormatMeasurement(peakToPeak, unit) : "--");
            ImGui::TableNextColumn();
            DrawMetric("SIGMA",
                       valid ? FormatMeasurement(standardDeviation, unit)
                             : "--");
            if (showCharge) {
                ImGui::TableNextColumn();
                DrawMetric(
                    "CHARGE",
                    valid ? FormatCharge(displayedRange->chargeCoulombs)
                          : "--");
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
    }

    void DrawGraphPanel() {
        const MeasurementModel& model = ActiveModel();
        ImGui::BeginChild("GraphPanel", ImVec2(0.0f, 0.0f), true);

        ImGui::TextDisabled(reviewMode_ ? "REVIEW TRACE" : "ADC TRACE");
        ImGui::SameLine();
        ImGui::SetCursorPosX(
            std::max(ImGui::GetCursorPosX(),
                     ImGui::GetWindowWidth() - 530.0f));
        if (reviewMode_) {
            if (ImGui::Button("Fit all", ImVec2(64.0f, 0.0f))) {
                ClearSelection();
                ShowFullReview();
            }
        } else {
            ImGui::SetNextItemWidth(90.0f);
            const char* windows[] = {"2 s", "5 s", "10 s"};
            const char* preview =
                graphWindowCustom_
                    ? "Custom"
                    : windows[std::clamp(graphWindowIndex_, 0, 2)];
            if (ImGui::BeginCombo("##TimeWindow", preview)) {
                for (int index = 0; index < IM_ARRAYSIZE(windows);
                     ++index) {
                    const bool selected =
                        !graphWindowCustom_ &&
                        index == graphWindowIndex_;
                    if (ImGui::Selectable(windows[index], selected)) {
                        graphWindowIndex_ = index;
                        graphWindowCustom_ = false;
                        ResetGraphView();
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
        }
        ImGui::SameLine();
        ImGui::Checkbox("Auto scale", &graphAutoScale_);
        if (!reviewMode_) {
            ImGui::SameLine();
            const bool liveWasActive = graphFollowLive_;
            if (liveWasActive) {
                ImGui::PushStyleColor(
                    ImGuiCol_Button, ImVec4(0.10f, 0.38f, 0.34f, 1.0f));
            }
            if (ImGui::Button("Live", ImVec2(50.0f, 0.0f))) {
                EnterLiveMode(true);
            }
            if (liveWasActive) {
                ImGui::PopStyleColor();
            }
            ImGui::SameLine();
            const bool fixedWasActive = !graphFollowLive_;
            if (fixedWasActive) {
                ImGui::PushStyleColor(
                    ImGuiCol_Button, ImVec4(0.10f, 0.38f, 0.34f, 1.0f));
            }
            if (ImGui::Button("Fixed", ImVec2(58.0f, 0.0f))) {
                EnterFixedMode();
            }
            if (fixedWasActive) {
                ImGui::PopStyleColor();
            }
        }
        ImGui::SameLine();
        ImGui::Checkbox("Smooth", &graphSmoothingEnabled_);
        ImGui::SameLine();
        ImGui::BeginDisabled(!graphSmoothingEnabled_);
        graphSmoothingWindowSamples_ =
            std::clamp(graphSmoothingWindowSamples_, 0,
                       kGraphSmoothingWindowSamplesMax);
        ImGui::SetNextItemWidth(130.0f);
        ImGui::SliderInt("##SmoothingWindow",
                         &graphSmoothingWindowSamples_, 0,
                         kGraphSmoothingWindowSamplesMax, "%d smp.");
        ImGui::EndDisabled();

        if (!graphAutoScale_) {
            const MeterSettings& graphSettings = model.Settings();
            const double gain =
                (double)METER_GAIN_VALUE(graphSettings.gainCode);
            double yAxisLimit =
                2.0 * graphSettings.referenceVoltage / gain;
            if (graphSettings.quantity == MeterQuantity::Current &&
                graphSettings.shuntResistanceOhms > 0.0) {
                yAxisLimit /= graphSettings.shuntResistanceOhms;
            }
            yAxisLimit = std::max(yAxisLimit, 1.0e-6);
            if (!std::isfinite(graphManualYMinimum_) ||
                !std::isfinite(graphManualYMaximum_) ||
                graphManualYMinimum_ >= graphManualYMaximum_) {
                graphManualYMinimum_ = -yAxisLimit * 0.1;
                graphManualYMaximum_ = yAxisLimit * 0.1;
            }
            graphManualYMinimum_ = std::clamp(
                graphManualYMinimum_, -yAxisLimit, yAxisLimit);
            graphManualYMaximum_ = std::clamp(
                graphManualYMaximum_, -yAxisLimit, yAxisLimit);
            if (graphManualYMinimum_ >= graphManualYMaximum_) {
                graphManualYMinimum_ = -yAxisLimit * 0.1;
                graphManualYMaximum_ = yAxisLimit * 0.1;
            }

            ImGui::TextDisabled("Y RANGE");
            ImGui::SameLine();
            const float sliderWidth =
                std::max(180.0f,
                         ImGui::GetContentRegionAvail().x - 170.0f);
            DrawBoundedRangeSlider(
                "##ManualYRange", &graphManualYMinimum_,
                &graphManualYMaximum_, -yAxisLimit, yAxisLimit,
                sliderWidth);
            if (graphManualYMinimum_ > graphManualYMaximum_) {
                std::swap(graphManualYMinimum_,
                          graphManualYMaximum_);
            }
            graphManualYRangeValid_ = true;
            ImGui::SameLine();
            ImGui::TextDisabled(
                "%s to %s",
                FormatAxis(graphManualYMinimum_,
                           model.PrimaryUnit()).c_str(),
                FormatAxis(graphManualYMaximum_,
                           model.PrimaryUnit()).c_str());
        }

        DrawGraph();
        ImGui::EndChild();
    }

    void DrawGraph() {
        const MeasurementModel& model = ActiveModel();
        if (!graphFollowLive_ && !selectionSnapshot_.has_value()) {
            FreezeSelectionGraph();
        }
        auto graphAt = [&](size_t index) -> GraphPoint {
            return model.GraphAt(index);
        };
        const size_t count =
            !graphFollowLive_ && selectionSnapshot_.has_value()
                ? selectionSnapshot_->graphCount
                : model.GraphCount();
        const ImVec2 canvasPosition = ImGui::GetCursorScreenPos();
        ImVec2 canvasSize = ImGui::GetContentRegionAvail();
        canvasSize.y = std::max(canvasSize.y, 160.0f);

        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 canvasEnd(canvasPosition.x + canvasSize.x,
                               canvasPosition.y + canvasSize.y);
        drawList->AddRectFilled(canvasPosition, canvasEnd, kGraphBackground,
                                4.0f);
        drawList->AddRect(canvasPosition, canvasEnd, kGrid, 4.0f);

        ImGui::SetCursorScreenPos(canvasPosition);
        ImGui::InvisibleButton("##GraphCanvas", canvasSize);
        const bool hovered = ImGui::IsItemHovered();

        if (count < 2) {
            const char* message = "Waiting for ADS1256 samples";
            const ImVec2 textSize = ImGui::CalcTextSize(message);
            drawList->AddText(
                ImVec2(canvasPosition.x + (canvasSize.x - textSize.x) * 0.5f,
                       canvasPosition.y + (canvasSize.y - textSize.y) * 0.5f),
                IM_COL32(125, 135, 150, 255), message);
            return;
        }

        const double latestTime = graphAt(count - 1u).timeSeconds;
        const double earliestTime = graphAt(0).timeSeconds;
        const double availableSpan =
            std::max(latestTime - earliestTime, 0.001);

        const float leftGutter = 92.0f;
        const float rightGutter = 12.0f;
        const float topGutter = 12.0f;
        const float xLabelHeight = 30.0f;
        const float overviewHeight = 36.0f;
        const float overviewGap = 4.0f;
        const ImVec2 plotMin(canvasPosition.x + leftGutter,
                             canvasPosition.y + topGutter);
        const ImVec2 plotMax(canvasEnd.x - rightGutter,
                             canvasEnd.y - xLabelHeight - overviewHeight -
                                 overviewGap);
        const ImVec2 overviewMin(
            canvasPosition.x + leftGutter,
            canvasEnd.y - overviewHeight - overviewGap);
        const ImVec2 overviewMax(canvasEnd.x - rightGutter,
                                 canvasEnd.y - overviewGap);

        auto overviewHistoryAt =
            [&](size_t index) -> const GraphHistoryBin& {
            return !graphFollowLive_ && selectionSnapshot_.has_value()
                       ? selectionSnapshot_->historyBins[index]
                       : model.HistoryAt(index);
        };
        const size_t overviewHistoryCount =
            !graphFollowLive_ && selectionSnapshot_.has_value()
                ? selectionSnapshot_->historyBins.size()
                : model.HistoryCount();
        const bool hasHistoryOverview = overviewHistoryCount >= 2u;
        const double overviewEarliestTime =
            hasHistoryOverview
                ? overviewHistoryAt(0).timeSeconds
                : earliestTime;
        const double overviewLatestTime =
            hasHistoryOverview
                ? overviewHistoryAt(overviewHistoryCount - 1u).timeSeconds
                : latestTime;
        const double overviewAvailableSpan =
            std::max(overviewLatestTime - overviewEarliestTime, 0.001);

        auto clampViewEnd = [&](double viewEnd, double viewSpan) {
            const double first =
                graphFollowLive_ ? earliestTime : overviewEarliestTime;
            const double last =
                graphFollowLive_ ? latestTime : overviewLatestTime;
            const double lowerBound = first + viewSpan;
            if (!std::isfinite(viewEnd) || lowerBound >= last) {
                return last;
            }
            return std::clamp(viewEnd, lowerBound, last);
        };

        const double maximumViewSpan =
            std::max(availableSpan, kMinimumGraphViewSpanSeconds);
        double viewSpan = std::clamp(
            graphViewSpanSeconds_, kMinimumGraphViewSpanSeconds,
            maximumViewSpan);
        double viewEnd = graphFollowLive_
                             ? latestTime
                             : clampViewEnd(graphViewEndSeconds_, viewSpan);
        if (graphFollowLive_) {
            graphViewEndSeconds_ = viewEnd;
        }
        double viewStart = viewEnd - viewSpan;
        const double overviewSpan = overviewAvailableSpan;
        auto overviewXForTime = [&](double time) {
            const double normalized =
                std::clamp((time - overviewEarliestTime) / overviewSpan,
                           0.0, 1.0);
            return overviewMin.x + (float)normalized *
                                       (overviewMax.x - overviewMin.x);
        };
        auto overviewViewportBounds =
            [&](double start, double end) -> std::pair<float, float> {
            float left = overviewXForTime(start);
            float right = overviewXForTime(end);
            if (right - left < 6.0f) {
                const float center = (left + right) * 0.5f;
                left = center - 3.0f;
                right = center + 3.0f;
                if (left < overviewMin.x) {
                    right += overviewMin.x - left;
                    left = overviewMin.x;
                }
                if (right > overviewMax.x) {
                    left -= right - overviewMax.x;
                    right = overviewMax.x;
                }
            }
            left = std::clamp(left, overviewMin.x, overviewMax.x);
            right = std::clamp(right, overviewMin.x, overviewMax.x);
            return {left, right};
        };
        auto overviewTimeAtMouse = [&](float mouseX) {
            const double ratio = std::clamp(
                (double)((mouseX - overviewMin.x) /
                         (overviewMax.x - overviewMin.x)),
                0.0, 1.0);
            return overviewEarliestTime + ratio * overviewAvailableSpan;
        };
        ImGuiIO& io = ImGui::GetIO();
        const bool mouseInOverview =
            hovered && io.MousePos.x >= overviewMin.x &&
            io.MousePos.x <= overviewMax.x &&
            io.MousePos.y >= overviewMin.y &&
            io.MousePos.y <= overviewMax.y;
        const auto [currentViewportX0, currentViewportX1] =
            overviewViewportBounds(viewStart, viewEnd);
        constexpr float kOverviewHandleHitWidth = 8.0f;
        const float distanceToViewportLeft =
            std::abs(io.MousePos.x - currentViewportX0);
        const float distanceToViewportRight =
            std::abs(io.MousePos.x - currentViewportX1);
        const bool nearOverviewLeft =
            mouseInOverview && distanceToViewportLeft <=
                                   kOverviewHandleHitWidth &&
            distanceToViewportLeft <= distanceToViewportRight;
        const bool nearOverviewRight =
            mouseInOverview && distanceToViewportRight <=
                                   kOverviewHandleHitWidth &&
            distanceToViewportRight < distanceToViewportLeft;
        if (nearOverviewLeft || nearOverviewRight) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        } else if (mouseInOverview) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        auto navigateFromOverview = [&](float mouseX) {
            if (!selectionSnapshot_.has_value()) {
                FreezeSelectionGraph();
            }
            const double targetTime = overviewTimeAtMouse(mouseX);
            graphViewSpanSeconds_ = viewSpan;
            graphFollowLive_ = false;
            graphViewEndSeconds_ =
                clampViewEnd(targetTime + viewSpan * 0.5, viewSpan);
            viewEnd = graphViewEndSeconds_;
            viewStart = viewEnd - viewSpan;
        };

        if (hovered && io.MouseWheel != 0.0f &&
            plotMax.x > plotMin.x && plotMax.y > plotMin.y) {
            const double newSpan = std::clamp(
                viewSpan * std::pow(0.82, (double)io.MouseWheel),
                kMinimumGraphViewSpanSeconds, maximumViewSpan);
            if (std::abs(newSpan - viewSpan) > 1.0e-12) {
                graphViewSpanSeconds_ = newSpan;
                SyncGraphWindowPreset();
                if (graphFollowLive_) {
                    viewSpan = newSpan;
                    viewEnd = latestTime;
                    viewStart = viewEnd - viewSpan;
                    graphViewEndSeconds_ = viewEnd;
                } else {
                    const double cursorRatio = std::clamp(
                        (double)((io.MousePos.x - plotMin.x) /
                                 (plotMax.x - plotMin.x)),
                        0.0, 1.0);
                    const double cursorTime =
                        viewStart + cursorRatio * viewSpan;
                    graphViewEndSeconds_ = clampViewEnd(
                        cursorTime + (1.0 - cursorRatio) * newSpan,
                        newSpan);
                    viewSpan = newSpan;
                    viewEnd = graphViewEndSeconds_;
                    viewStart = viewEnd - viewSpan;
                }
            }
            io.MouseWheel = 0.0f;
        }

        auto timeAtMouse = [&](float mouseX) {
            const double ratio = std::clamp(
                (double)((mouseX - plotMin.x) / (plotMax.x - plotMin.x)),
                0.0, 1.0);
            return viewStart + ratio * viewSpan;
        };
        const bool mouseInPlot =
            hovered && io.MousePos.x >= plotMin.x &&
            io.MousePos.x <= plotMax.x &&
            io.MousePos.y >= plotMin.y &&
            io.MousePos.y <= plotMax.y;
        const double selectionRangeStart =
            selectedRange_.has_value()
                ? std::min(selectedRange_->startSeconds,
                           selectedRange_->endSeconds)
                : 0.0;
        const double selectionRangeEnd =
            selectedRange_.has_value()
                ? std::max(selectedRange_->startSeconds,
                           selectedRange_->endSeconds)
                : 0.0;
        auto plotXForTime = [&](double time) {
            const double normalized =
                std::clamp((time - viewStart) / viewSpan, 0.0, 1.0);
            return plotMin.x + (float)normalized *
                                   (plotMax.x - plotMin.x);
        };
        const float selectionX0 =
            selectedRange_.has_value()
                ? plotXForTime(selectionRangeStart)
                : plotMin.x;
        const float selectionX1 =
            selectedRange_.has_value()
                ? plotXForTime(selectionRangeEnd)
                : plotMin.x;
        constexpr float kSelectionHandleHitWidth = 8.0f;
        const float distanceToSelectionLeft =
            std::abs(io.MousePos.x - selectionX0);
        const float distanceToSelectionRight =
            std::abs(io.MousePos.x - selectionX1);
        const bool nearSelectionLeft =
            selectedRange_.has_value() && mouseInPlot &&
            distanceToSelectionLeft <= kSelectionHandleHitWidth;
        const bool nearSelectionRight =
            selectedRange_.has_value() && mouseInPlot &&
            distanceToSelectionRight <= kSelectionHandleHitWidth;
        const double mouseTimeForSelection = timeAtMouse(io.MousePos.x);
        const bool mouseInsideSelection =
            selectedRange_.has_value() && mouseInPlot &&
            !nearSelectionLeft && !nearSelectionRight &&
            mouseTimeForSelection >= selectionRangeStart &&
            mouseTimeForSelection <= selectionRangeEnd;
        const bool zoomSelectionRequested =
            mouseInsideSelection &&
            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        if (nearSelectionLeft || nearSelectionRight) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        } else if (mouseInsideSelection) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        }
        if (zoomSelectionRequested) {
            if (!selectionSnapshot_.has_value()) {
                FreezeSelectionGraph();
            }
            const double selectionSpan = std::max(
                selectionRangeEnd - selectionRangeStart,
                kMinimumGraphViewSpanSeconds);
            graphFollowLive_ = false;
            graphPanning_ = false;
            graphMovingSelection_ = false;
            graphAdjustingSelection_ = SelectionEdge::None;
            graphSelectionPending_ = false;
            graphSelecting_ = false;
            graphViewSpanSeconds_ = selectionSpan;
            graphViewEndSeconds_ =
                clampViewEnd(selectionRangeEnd, selectionSpan);
            viewSpan = graphViewSpanSeconds_;
            viewEnd = graphViewEndSeconds_;
            viewStart = viewEnd - viewSpan;
            SyncGraphWindowPreset();
        }

        if (hovered && !mouseInOverview &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            graphRightClickPending_ = true;
            graphRightClickInsideSelection_ = mouseInsideSelection;
            graphRightClickStartMouseX_ = io.MousePos.x;
        }
        if (graphRightClickPending_) {
            constexpr float kRightClickDragThreshold = 4.0f;
            const bool moved =
                std::abs(io.MousePos.x - graphRightClickStartMouseX_) >=
                kRightClickDragThreshold;
            if (ImGui::IsMouseDown(ImGuiMouseButton_Right) && moved) {
                if (graphFollowLive_ ||
                    !selectionSnapshot_.has_value()) {
                    FreezeSelectionGraph();
                }
                graphRightClickPending_ = false;
                graphPanning_ = true;
                graphPanLastMouseX_ = io.MousePos.x;
                graphFollowLive_ = false;
                graphViewSpanSeconds_ = viewSpan;
                graphViewEndSeconds_ = viewEnd;
            } else if (ImGui::IsMouseReleased(
                           ImGuiMouseButton_Right)) {
                if (graphRightClickInsideSelection_) {
                    ClearSelection();
                }
                graphRightClickPending_ = false;
            }
        }
        if (graphPanning_) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Right) &&
                plotMax.x > plotMin.x) {
                const double deltaSeconds =
                    -(double)(io.MousePos.x - graphPanLastMouseX_) /
                    (double)(plotMax.x - plotMin.x) * viewSpan;
                graphViewEndSeconds_ =
                    clampViewEnd(viewEnd + deltaSeconds, viewSpan);
                graphPanLastMouseX_ = io.MousePos.x;
                viewEnd = graphViewEndSeconds_;
                viewStart = viewEnd - viewSpan;
            }
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
                graphPanning_ = false;
            }
        }

        if (graphAdjustingSelection_ == SelectionEdge::None &&
            mouseInPlot &&
            (nearSelectionLeft || nearSelectionRight) &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (!selectionSnapshot_.has_value()) {
                FreezeSelectionGraph();
            }
            graphAdjustingSelection_ =
                distanceToSelectionLeft <= distanceToSelectionRight
                    ? SelectionEdge::Left
                    : SelectionEdge::Right;
            graphFollowLive_ = false;
            graphViewSpanSeconds_ = viewSpan;
            graphViewEndSeconds_ = viewEnd;
        }
        if (graphAdjustingSelection_ != SelectionEdge::None) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
                selectedRange_.has_value()) {
                constexpr double kMinimumSelectionSeconds =
                    1.0 / MeasurementModel::kGraphSampleRate;
                const double mouseTime = timeAtMouse(io.MousePos.x);
                if (graphAdjustingSelection_ == SelectionEdge::Left) {
                    const double maximumStart = std::min(
                        selectionRangeEnd - kMinimumSelectionSeconds,
                        overviewLatestTime);
                    selectedRange_->startSeconds = std::clamp(
                        mouseTime, overviewEarliestTime,
                        std::max(overviewEarliestTime, maximumStart));
                } else {
                    const double minimumEnd = std::max(
                        selectionRangeStart + kMinimumSelectionSeconds,
                        overviewEarliestTime);
                    selectedRange_->endSeconds = std::clamp(
                        mouseTime,
                        std::min(minimumEnd, overviewLatestTime),
                        overviewLatestTime);
                }
            }
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                graphAdjustingSelection_ = SelectionEdge::None;
                if (selectedRange_.has_value()) {
                    UpdateSelectionStatisticsForView(
                        selectedRange_->startSeconds,
                        selectedRange_->endSeconds);
                }
            }
        }

        if (graphAdjustingSelection_ == SelectionEdge::None &&
            mouseInsideSelection &&
            !zoomSelectionRequested &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (!selectionSnapshot_.has_value()) {
                FreezeSelectionGraph();
            }
            graphMovingSelection_ = true;
            graphSelectionMoveLastMouseX_ = io.MousePos.x;
            graphFollowLive_ = false;
        }
        if (graphMovingSelection_) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
                selectedRange_.has_value() &&
                plotMax.x > plotMin.x) {
                const double deltaSeconds =
                    (double)(io.MousePos.x -
                             graphSelectionMoveLastMouseX_) /
                    (double)(plotMax.x - plotMin.x) * viewSpan;
                const double duration =
                    selectionRangeEnd - selectionRangeStart;
                const double maximumStart =
                    overviewLatestTime - duration;
                if (maximumStart >= overviewEarliestTime) {
                    const double movedStart = std::clamp(
                        selectionRangeStart + deltaSeconds,
                        overviewEarliestTime, maximumStart);
                    selectedRange_->startSeconds = movedStart;
                    selectedRange_->endSeconds =
                        movedStart + duration;
                }
                graphSelectionMoveLastMouseX_ = io.MousePos.x;
            }
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                graphMovingSelection_ = false;
                if (selectedRange_.has_value()) {
                    UpdateSelectionStatisticsForView(
                        selectedRange_->startSeconds,
                        selectedRange_->endSeconds);
                }
            }
        }

        if (!graphPanning_ &&
            graphOverviewResizing_ == OverviewDragEdge::None &&
            hovered && mouseInOverview &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (nearOverviewLeft || nearOverviewRight) {
                if (!selectionSnapshot_.has_value()) {
                    FreezeSelectionGraph();
                }
                graphOverviewResizing_ =
                    nearOverviewLeft ? OverviewDragEdge::Left
                                     : OverviewDragEdge::Right;
                graphOverviewDragging_ = false;
                graphFollowLive_ = false;
                graphViewSpanSeconds_ = viewSpan;
                graphViewEndSeconds_ = viewEnd;
                graphOverviewResizeFixedStartSeconds_ = viewStart;
            } else {
                graphOverviewDragging_ = true;
                navigateFromOverview(io.MousePos.x);
            }
        }
        if (graphOverviewResizing_ != OverviewDragEdge::None) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                const double mouseTime =
                    overviewTimeAtMouse(io.MousePos.x);
                if (graphOverviewResizing_ == OverviewDragEdge::Left) {
                    const double fixedEnd = graphViewEndSeconds_;
                    const double newStart = std::clamp(
                        mouseTime, overviewEarliestTime,
                        std::max(overviewEarliestTime,
                                 fixedEnd -
                                     kMinimumGraphViewSpanSeconds));
                    graphViewSpanSeconds_ = fixedEnd - newStart;
                    viewSpan = graphViewSpanSeconds_;
                    viewEnd = fixedEnd;
                    viewStart = newStart;
                } else {
                    const double fixedStart =
                        graphOverviewResizeFixedStartSeconds_;
                    const double newEnd = std::clamp(
                        mouseTime,
                        std::min(
                            overviewLatestTime,
                            fixedStart +
                                kMinimumGraphViewSpanSeconds),
                        overviewLatestTime);
                    graphViewEndSeconds_ = newEnd;
                    graphViewSpanSeconds_ = newEnd - fixedStart;
                    viewSpan = graphViewSpanSeconds_;
                    viewStart = fixedStart;
                    viewEnd = newEnd;
                }
                SyncGraphWindowPreset();
            } else {
                graphOverviewResizing_ = OverviewDragEdge::None;
            }
        }
        if (graphOverviewDragging_) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                navigateFromOverview(io.MousePos.x);
            } else {
                graphOverviewDragging_ = false;
            }
        }

        if (mouseInPlot &&
            graphAdjustingSelection_ == SelectionEdge::None &&
            !graphMovingSelection_ &&
            !zoomSelectionRequested &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            graphSelectionPending_ = true;
            graphSelecting_ = false;
            graphSelectionStartMouseX_ = io.MousePos.x;
            graphSelectionStartSeconds_ = timeAtMouse(io.MousePos.x);
            graphSelectionEndSeconds_ = graphSelectionStartSeconds_;
            graphSelectionStartViewSpanSeconds_ = viewSpan;
            graphSelectionStartViewEndSeconds_ = viewEnd;
        }
        constexpr float kSelectionDragThreshold = 4.0f;
        if (graphSelectionPending_) {
            const bool mouseMoved =
                std::abs(io.MousePos.x - graphSelectionStartMouseX_) >=
                kSelectionDragThreshold;
            if (mouseMoved) {
                if (graphFollowLive_) {
                    FreezeSelectionGraph();
                }
                graphSelectionPending_ = false;
                graphSelecting_ = true;
                graphFollowLive_ = false;
                graphViewSpanSeconds_ =
                    graphSelectionStartViewSpanSeconds_;
                graphViewEndSeconds_ =
                    graphSelectionStartViewEndSeconds_;
                viewSpan = graphViewSpanSeconds_;
                viewEnd = graphViewEndSeconds_;
                viewStart = viewEnd - viewSpan;
                graphSelectionEndSeconds_ =
                    timeAtMouse(io.MousePos.x);
            } else if (ImGui::IsMouseReleased(
                           ImGuiMouseButton_Left)) {
                graphSelectionPending_ = false;
            }
        }
        if (graphSelecting_) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                graphSelectionEndSeconds_ = timeAtMouse(io.MousePos.x);
            } else {
                graphSelecting_ = false;
                const MeterRangeStatistics statistics =
                    StatisticsForDisplayRange(
                        graphSelectionStartSeconds_,
                        graphSelectionEndSeconds_);
                if (statistics.valid && statistics.samples > 0u) {
                    EnterSelectionMode(
                        graphSelectionStartSeconds_,
                        graphSelectionEndSeconds_);
                }
            }
        }

        auto lowerBound = [&](double time) {
            size_t low = 0;
            size_t high = count;
            while (low < high) {
                const size_t middle = low + (high - low) / 2u;
                if (graphAt(middle).timeSeconds < time) {
                    low = middle + 1u;
                } else {
                    high = middle;
                }
            }
            return low;
        };
        auto upperBound = [&](double time) {
            size_t low = 0;
            size_t high = count;
            while (low < high) {
                const size_t middle = low + (high - low) / 2u;
                if (graphAt(middle).timeSeconds <= time) {
                    low = middle + 1u;
                } else {
                    high = middle;
                }
            }
            return low;
        };

        const size_t firstIndex = lowerBound(viewStart);
        const size_t endIndex = upperBound(viewEnd);
        const size_t visibleCount =
            endIndex > firstIndex ? endIndex - firstIndex : 0u;
        double minimum = std::numeric_limits<double>::max();
        double maximum = std::numeric_limits<double>::lowest();
        size_t visibleSamples = 0;
        if (visibleCount > 0u) {
            minimum = graphAt(firstIndex).value;
            maximum = minimum;
            for (size_t index = firstIndex; index < endIndex; ++index) {
                const double value = graphAt(index).value;
                minimum = std::min(minimum, value);
                maximum = std::max(maximum, value);
            }
            visibleSamples = visibleCount;
        }

        if (visibleSamples < 2u) {
            const char* message = "No samples in this view";
            const ImVec2 textSize = ImGui::CalcTextSize(message);
            drawList->AddText(
                ImVec2(plotMin.x + (plotMax.x - plotMin.x - textSize.x) * 0.5f,
                       plotMin.y +
                           (plotMax.y - plotMin.y - textSize.y) * 0.5f),
                IM_COL32(125, 135, 150, 255), message);
            return;
        }

        if (graphAutoScale_) {
            const double span = std::max(maximum - minimum, 1.0e-12);
            const double padding = std::max(span * 0.10, 1.0e-9);
            minimum -= padding;
            maximum += padding;
            graphManualYRangeValid_ = true;
            graphManualYMinimum_ = minimum;
            graphManualYMaximum_ = maximum;
        } else if (graphManualYRangeValid_ &&
                   std::isfinite(graphManualYMinimum_) &&
                   std::isfinite(graphManualYMaximum_) &&
                   graphManualYMaximum_ > graphManualYMinimum_) {
            minimum = graphManualYMinimum_;
            maximum = graphManualYMaximum_;
        } else {
            const double center = (minimum + maximum) * 0.5;
            const double span = std::max(maximum - minimum, 1.0e-12) * 1.25;
            minimum = center - span * 0.5;
            maximum = center + span * 0.5;
            graphManualYRangeValid_ = true;
            graphManualYMinimum_ = minimum;
            graphManualYMaximum_ = maximum;
        }

        for (int line = 0; line <= 5; ++line) {
            const float fraction = (float)line / 5.0f;
            const float y = plotMax.y - (plotMax.y - plotMin.y) * fraction;
            drawList->AddLine(ImVec2(plotMin.x, y), ImVec2(plotMax.x, y),
                              kGrid, 1.0f);
            const double value =
                minimum + (maximum - minimum) * (double)fraction;
            const std::string label =
                FormatAxis(value, model.PrimaryUnit());
            drawList->AddText(ImVec2(canvasPosition.x + 8.0f, y - 7.0f),
                              IM_COL32(132, 142, 158, 255), label.c_str());
        }
        for (int line = 1; line < 5; ++line) {
            const float x = plotMin.x + (plotMax.x - plotMin.x) *
                                           ((float)line / 5.0f);
            drawList->AddLine(ImVec2(x, plotMin.y), ImVec2(x, plotMax.y),
                              IM_COL32(40, 47, 58, 255), 1.0f);
        }
        const double tickSeconds = viewSpan / 5.0;
        const int wallClockDigits =
            tickSeconds >= 1.0
                ? 0
                : std::clamp(
                      (int)std::ceil(-std::log10(
                          std::max(tickSeconds, 1.0e-12))),
                      1, 6);
        for (int tick = 0; tick <= 5; ++tick) {
            const float fraction = (float)tick / 5.0f;
            const float x =
                plotMin.x + (plotMax.x - plotMin.x) * fraction;
            const double time =
                viewStart + viewSpan * (double)fraction;
            const std::string label =
                FormatWallClock(model.WallTimeForGraphTime(time),
                                wallClockDigits);
            const ImVec2 textSize = ImGui::CalcTextSize(label.c_str());
            const float textX = std::clamp(
                x - textSize.x * 0.5f, plotMin.x,
                plotMax.x - textSize.x);
            drawList->AddText(ImVec2(textX, plotMax.y + 6.0f),
                              IM_COL32(132, 142, 158, 255),
                              label.c_str());
        }

        if (minimum < 0.0 && maximum > 0.0) {
            const float zeroY =
                plotMax.y - (float)((0.0 - minimum) / (maximum - minimum)) *
                                (plotMax.y - plotMin.y);
            drawList->AddLine(ImVec2(plotMin.x, zeroY),
                              ImVec2(plotMax.x, zeroY),
                              IM_COL32(135, 105, 56, 150), 1.0f);
        }

        const int pixelBuckets =
            std::max(2, (int)(plotMax.x - plotMin.x));
        const size_t bucketCount =
            std::min(visibleCount, (size_t)pixelBuckets);
        std::vector<double> bucketMinimum(bucketCount,
                                          std::numeric_limits<double>::max());
        std::vector<double> bucketMaximum(bucketCount,
                                          std::numeric_limits<double>::lowest());
        std::vector<double> bucketSum(bucketCount, 0.0);
        std::vector<uint32_t> bucketSamples(bucketCount, 0);

        auto addToBucket = [&](double time, double binMinimum,
                               double binMaximum, double sum,
                               uint32_t samples) {
            double normalized = (time - viewStart) / viewSpan;
            normalized = std::clamp(normalized, 0.0, 0.999999);
            const size_t bucket =
                std::min((size_t)(normalized * (double)bucketCount),
                         bucketCount - 1u);
            bucketMinimum[bucket] =
                std::min(bucketMinimum[bucket], binMinimum);
            bucketMaximum[bucket] =
                std::max(bucketMaximum[bucket], binMaximum);
            bucketSum[bucket] += sum;
            bucketSamples[bucket] += samples;
        };

        for (size_t index = firstIndex; index < endIndex; ++index) {
            const GraphPoint point = graphAt(index);
            addToBucket(point.timeSeconds, point.value, point.value,
                        point.value, 1u);
        }

        auto mapY = [&](double value) {
            const double normalized = (value - minimum) / (maximum - minimum);
            return std::clamp(
                plotMax.y - (float)normalized *
                                (plotMax.y - plotMin.y),
                plotMin.y, plotMax.y);
        };
        auto mapX = [&](size_t bucket) {
            return plotMin.x + ((float)bucket + 0.5f) /
                                   (float)bucketCount *
                                   (plotMax.x - plotMin.x);
        };

        std::optional<GraphPoint> cursorPoint;
        float cursorX = 0.0f;
        float cursorY = 0.0f;
        if (mouseInPlot) {
            const double mouseTime = timeAtMouse(io.MousePos.x);
            size_t nearestIndex = lowerBound(mouseTime);
            if (nearestIndex >= count) {
                nearestIndex = count - 1u;
            }
            if (nearestIndex > 0u) {
                const GraphPoint previous = graphAt(nearestIndex - 1u);
                const GraphPoint next = graphAt(nearestIndex);
                if (std::abs(previous.timeSeconds - mouseTime) <
                    std::abs(next.timeSeconds - mouseTime)) {
                    nearestIndex -= 1u;
                }
            }
            const GraphPoint nearest = graphAt(nearestIndex);
            if (nearest.timeSeconds >= viewStart &&
                nearest.timeSeconds <= viewEnd) {
                cursorPoint = nearest;
                cursorX = plotXForTime(nearest.timeSeconds);
                cursorY = mapY(nearest.value);
            }
        }

        std::vector<ImVec2> centerLine;
        centerLine.reserve(bucketCount);
        if (graphSmoothingEnabled_ &&
            graphSmoothingWindowSamples_ > 0) {
            const size_t smoothingSamples =
                (size_t)graphSmoothingWindowSamples_;
            std::vector<uint64_t> prefixSamples(bucketCount + 1u, 0u);
            for (size_t bucket = 0; bucket < bucketCount; ++bucket) {
                prefixSamples[bucket + 1u] =
                    prefixSamples[bucket] + bucketSamples[bucket];
            }
            const uint64_t totalSamples = prefixSamples[bucketCount];

            auto rangeAverage = [&](uint64_t firstSample,
                                    uint64_t lastSample) {
                double sum = 0.0;
                uint64_t samples = 0u;
                const auto firstBucket = std::lower_bound(
                    prefixSamples.begin() + 1, prefixSamples.end(),
                    firstSample + 1u);
                size_t bucket =
                    (size_t)(firstBucket - prefixSamples.begin() - 1);
                while (bucket < bucketCount &&
                       prefixSamples[bucket] < lastSample) {
                    if (bucketSamples[bucket] > 0u) {
                        const uint64_t bucketFirst =
                            prefixSamples[bucket];
                        const uint64_t bucketLast =
                            prefixSamples[bucket + 1u];
                        const uint64_t overlapFirst =
                            std::max(bucketFirst, firstSample);
                        const uint64_t overlapLast =
                            std::min(bucketLast, lastSample);
                        if (overlapLast > overlapFirst) {
                            const uint64_t overlap =
                                overlapLast - overlapFirst;
                            sum +=
                                (bucketSum[bucket] /
                                 (double)bucketSamples[bucket]) *
                                (double)overlap;
                            samples += overlap;
                        }
                    }
                    ++bucket;
                }
                return samples == 0u
                           ? std::optional<double>{}
                           : std::optional<double>(sum / (double)samples);
            };

            for (size_t bucket = 0; bucket < bucketCount; ++bucket) {
                if (bucketSamples[bucket] == 0u) {
                    continue;
                }
                const float x = mapX(bucket);
                const float yMin = mapY(bucketMinimum[bucket]);
                const float yMax = mapY(bucketMaximum[bucket]);
                drawList->AddLine(ImVec2(x, yMin), ImVec2(x, yMax),
                                  IM_COL32(58, 201, 176, 90), 1.0f);
                const uint64_t bucketFirst =
                    prefixSamples[bucket];
                const uint64_t bucketLast =
                    prefixSamples[bucket + 1u];
                const uint64_t center =
                    bucketFirst + (bucketLast - bucketFirst) / 2u;
                const uint64_t halfWindow = smoothingSamples / 2u;
                uint64_t firstSample =
                    center > halfWindow ? center - halfWindow : 0u;
                uint64_t lastSample =
                    std::min(totalSamples,
                             firstSample + smoothingSamples);
                if (lastSample - firstSample < smoothingSamples &&
                    totalSamples >= smoothingSamples) {
                    firstSample = lastSample - smoothingSamples;
                }
                const std::optional<double> average =
                    rangeAverage(firstSample, lastSample);
                if (!average.has_value()) {
                    continue;
                }
                centerLine.emplace_back(
                    x, mapY(average.value()));
            }
        } else {
            for (size_t bucket = 0; bucket < bucketCount; ++bucket) {
                if (bucketSamples[bucket] == 0) {
                    continue;
                }
                const float x = mapX(bucket);
                const float yMin = mapY(bucketMinimum[bucket]);
                const float yMax = mapY(bucketMaximum[bucket]);
                drawList->AddLine(ImVec2(x, yMin), ImVec2(x, yMax),
                                  IM_COL32(58, 201, 176, 90), 1.0f);
                centerLine.emplace_back(
                    x, mapY(bucketSum[bucket] /
                            (double)bucketSamples[bucket]));
            }
        }
        if (centerLine.size() >= 2) {
            drawList->AddPolyline(centerLine.data(), (int)centerLine.size(),
                                  kAccent, ImDrawFlags_None, 2.0f);
        }

        const double selectionStart =
            graphSelecting_ ? graphSelectionStartSeconds_
                            : (selectedRange_.has_value()
                                   ? selectedRange_->startSeconds
                                   : 0.0);
        const double selectionEnd =
            graphSelecting_ ? graphSelectionEndSeconds_
                            : (selectedRange_.has_value()
                                   ? selectedRange_->endSeconds
                                   : 0.0);
        const bool hasSelection =
            graphSelecting_ || selectedRange_.has_value();
        if (hasSelection && selectionEnd >= viewStart &&
            selectionStart <= viewEnd) {
            auto mapTimeX = [&](double time) {
                const double normalized =
                    (time - viewStart) / viewSpan;
                return plotMin.x + (float)normalized *
                                       (plotMax.x - plotMin.x);
            };
            const float selectionX0 =
                std::clamp(mapTimeX(std::min(selectionStart, selectionEnd)),
                           plotMin.x, plotMax.x);
            const float selectionX1 =
                std::clamp(mapTimeX(std::max(selectionStart, selectionEnd)),
                           plotMin.x, plotMax.x);
            if (selectionX1 - selectionX0 >= 1.0f) {
                drawList->AddRectFilled(
                    ImVec2(selectionX0, plotMin.y),
                    ImVec2(selectionX1, plotMax.y),
                    kSelectionFill);
                drawList->AddLine(
                    ImVec2(selectionX0, plotMin.y),
                    ImVec2(selectionX0, plotMax.y),
                    nearSelectionLeft ? kAmber : kSelectionBorder,
                    nearSelectionLeft ? 2.0f : 1.5f);
                drawList->AddLine(
                    ImVec2(selectionX1, plotMin.y),
                    ImVec2(selectionX1, plotMax.y),
                    nearSelectionRight ? kAmber : kSelectionBorder,
                    nearSelectionRight ? 2.0f : 1.5f);
                if (!graphSelecting_) {
                    for (float handleX : {selectionX0, selectionX1}) {
                        drawList->AddRectFilled(
                            ImVec2(handleX - 3.0f, plotMin.y),
                            ImVec2(handleX + 3.0f, plotMin.y + 18.0f),
                            kSelectionHandle, 2.0f);
                        drawList->AddRectFilled(
                            ImVec2(handleX - 3.0f, plotMax.y - 18.0f),
                            ImVec2(handleX + 3.0f, plotMax.y),
                            kSelectionHandle, 2.0f);
                    }
                }
            }
        }

        if (cursorPoint.has_value()) {
            const ImU32 cursorLine = IM_COL32(210, 222, 235, 105);
            drawList->AddLine(ImVec2(cursorX, plotMin.y),
                              ImVec2(cursorX, plotMax.y), cursorLine,
                              1.0f);
            drawList->AddLine(ImVec2(plotMin.x, cursorY),
                              ImVec2(plotMax.x, cursorY), cursorLine,
                              1.0f);
            drawList->AddCircleFilled(ImVec2(cursorX, cursorY), 3.5f,
                                      kAccent);

            const double secondsPerPixel =
                viewSpan /
                std::max(1.0, (double)(plotMax.x - plotMin.x));
            const int cursorTimeDigits = std::clamp(
                (int)std::ceil(-std::log10(
                    std::max(secondsPerPixel, 1.0e-9))),
                0, 6);
            const std::string cursorTime = FormatWallClock(
                model.WallTimeForGraphTime(cursorPoint->timeSeconds),
                cursorTimeDigits);
            const std::string cursorValue =
                FormatMeasurement(cursorPoint->value,
                                  model.PrimaryUnit());
            const ImVec2 timeTextSize =
                ImGui::CalcTextSize(cursorTime.c_str());
            const ImVec2 valueTextSize =
                ImGui::CalcTextSize(cursorValue.c_str());
            const float boxWidth =
                std::max(timeTextSize.x, valueTextSize.x) + 16.0f;
            const float boxHeight =
                timeTextSize.y + valueTextSize.y + 12.0f;
            float boxX = cursorX + 12.0f;
            if (boxX + boxWidth > plotMax.x) {
                boxX = cursorX - boxWidth - 12.0f;
            }
            boxX = std::clamp(boxX, plotMin.x,
                              plotMax.x - boxWidth);
            const float boxY = std::clamp(
                cursorY - boxHeight - 12.0f, plotMin.y,
                plotMax.y - boxHeight);
            drawList->AddRectFilled(
                ImVec2(boxX, boxY),
                ImVec2(boxX + boxWidth, boxY + boxHeight),
                IM_COL32(10, 15, 21, 235), 3.0f);
            drawList->AddRect(
                ImVec2(boxX, boxY),
                ImVec2(boxX + boxWidth, boxY + boxHeight),
                IM_COL32(58, 201, 176, 120), 3.0f);
            drawList->AddText(
                ImVec2(boxX + 8.0f, boxY + 4.0f),
                IM_COL32(156, 168, 184, 255), cursorTime.c_str());
            drawList->AddText(
                ImVec2(boxX + 8.0f,
                       boxY + 6.0f + timeTextSize.y),
                kAccent, cursorValue.c_str());
        }

        drawList->AddRectFilled(overviewMin, overviewMax,
                                IM_COL32(11, 15, 20, 255), 3.0f);
        drawList->AddRect(overviewMin, overviewMax, kGrid, 3.0f);
        double overviewMinimum = std::numeric_limits<double>::max();
        double overviewMaximum = std::numeric_limits<double>::lowest();
        if (hasHistoryOverview) {
            for (size_t index = 0; index < overviewHistoryCount; ++index) {
                const GraphHistoryBin& bin = overviewHistoryAt(index);
                overviewMinimum =
                    std::min(overviewMinimum, (double)bin.minimum);
                overviewMaximum =
                    std::max(overviewMaximum, (double)bin.maximum);
            }
        } else {
            const size_t overviewStride =
                std::max<size_t>(
                    1u, count /
                            (size_t)std::max(
                                64.0f, overviewMax.x - overviewMin.x) /
                            2u);
            for (size_t index = 0; index < count; index += overviewStride) {
                const double value = graphAt(index).value;
                overviewMinimum = std::min(overviewMinimum, value);
                overviewMaximum = std::max(overviewMaximum, value);
            }
            const double overviewLastValue = graphAt(count - 1u).value;
            overviewMinimum =
                std::min(overviewMinimum, overviewLastValue);
            overviewMaximum =
                std::max(overviewMaximum, overviewLastValue);
        }
        const double overviewRange =
            std::max(overviewMaximum - overviewMinimum, 1.0e-12);
        overviewMinimum -= overviewRange * 0.08;
        overviewMaximum += overviewRange * 0.08;

        auto overviewYForValue = [&](double value) {
            const double normalized =
                (value - overviewMinimum) /
                (overviewMaximum - overviewMinimum);
            return overviewMax.y -
                   (float)normalized *
                       (overviewMax.y - overviewMin.y);
        };

        std::vector<ImVec2> overviewLine;
        if (hasHistoryOverview) {
            const size_t overviewStride =
                std::max<size_t>(
                    1u, overviewHistoryCount /
                            (size_t)std::max(
                                64.0f, overviewMax.x - overviewMin.x) /
                            2u);
            overviewLine.reserve(
                overviewHistoryCount / overviewStride + 1u);
            for (size_t index = 0; index < overviewHistoryCount;
                 index += overviewStride) {
                const GraphHistoryBin& bin = overviewHistoryAt(index);
                const float x = overviewXForTime(bin.timeSeconds);
                drawList->AddLine(
                    ImVec2(x, overviewYForValue(bin.minimum)),
                    ImVec2(x, overviewYForValue(bin.maximum)),
                    IM_COL32(58, 201, 176, 55), 1.0f);
                overviewLine.emplace_back(
                    x, overviewYForValue(bin.sum / (double)bin.samples));
            }
            const GraphHistoryBin& finalBin =
                overviewHistoryAt(overviewHistoryCount - 1u);
            overviewLine.emplace_back(
                overviewXForTime(finalBin.timeSeconds),
                overviewYForValue(finalBin.sum / (double)finalBin.samples));
        } else {
            const size_t overviewStride =
                std::max<size_t>(
                    1u, count /
                            (size_t)std::max(
                                64.0f, overviewMax.x - overviewMin.x) /
                            2u);
            overviewLine.reserve(count / overviewStride + 1u);
            for (size_t index = 0; index < count; index += overviewStride) {
                const GraphPoint point = graphAt(index);
                overviewLine.emplace_back(
                    overviewXForTime(point.timeSeconds),
                    overviewYForValue(point.value));
            }
            const GraphPoint finalPoint = graphAt(count - 1u);
            overviewLine.emplace_back(
                overviewXForTime(finalPoint.timeSeconds),
                overviewYForValue(finalPoint.value));
        }
        if (overviewLine.size() >= 2u) {
            drawList->AddPolyline(overviewLine.data(),
                                  (int)overviewLine.size(),
                                  IM_COL32(58, 201, 176, 135),
                                  ImDrawFlags_None, 1.0f);
        }

        if (hasSelection) {
            const float selectionOverviewX0 =
                overviewXForTime(std::min(selectionStart, selectionEnd));
            const float selectionOverviewX1 =
                overviewXForTime(std::max(selectionStart, selectionEnd));
            drawList->AddRectFilled(
                ImVec2(selectionOverviewX0, overviewMin.y),
                ImVec2(selectionOverviewX1, overviewMax.y),
                kSelectionFill);
            drawList->AddRect(
                ImVec2(selectionOverviewX0, overviewMin.y),
                ImVec2(selectionOverviewX1, overviewMax.y),
                kSelectionBorder, 1.0f, 0, 2.0f);
        }

        const auto [viewportX0, viewportX1] =
            overviewViewportBounds(viewStart, viewEnd);
        drawList->AddRectFilled(
            ImVec2(viewportX0, overviewMin.y),
            ImVec2(viewportX1, overviewMax.y),
            IM_COL32(58, 201, 176, 35));
        drawList->AddRect(
            ImVec2(viewportX0, overviewMin.y),
            ImVec2(viewportX1, overviewMax.y),
            IM_COL32(58, 201, 176, 210), 1.0f);
        const bool highlightLeft =
            nearOverviewLeft ||
            graphOverviewResizing_ == OverviewDragEdge::Left;
        const bool highlightRight =
            nearOverviewRight ||
            graphOverviewResizing_ == OverviewDragEdge::Right;
        drawList->AddLine(
            ImVec2(viewportX0, overviewMin.y + 1.0f),
            ImVec2(viewportX0, overviewMax.y - 1.0f),
            highlightLeft ? kAccent : IM_COL32(58, 201, 176, 220),
            highlightLeft ? 3.0f : 2.0f);
        drawList->AddLine(
            ImVec2(viewportX1, overviewMin.y + 1.0f),
            ImVec2(viewportX1, overviewMax.y - 1.0f),
            highlightRight ? kAccent : IM_COL32(58, 201, 176, 220),
            highlightRight ? 3.0f : 2.0f);

        const char* graphMode =
            graphSelecting_
                ? "SELECTING "
                : (graphFollowLive_
                       ? "LIVE "
                       : (selectedRange_.has_value() ? "SELECTION "
                                                     : "FIXED "));
        const double labelDuration =
            !graphSelecting_ && selectedRange_.has_value()
                ? selectedRange_->durationSeconds
                : viewSpan;
        const std::string viewLabel =
            std::string(graphMode) + FormatDuration(labelDuration);
        drawList->AddText(ImVec2(plotMin.x + 8.0f, plotMin.y + 5.0f),
                          IM_COL32(132, 142, 158, 210),
                          viewLabel.c_str());
    }

    PicoLink link_;
    MeasurementModel model_;
    MeasurementModel reviewModel_;
    MeterSettings settings_;
    std::vector<SerialPortInfo> ports_;
    int portIndex_ = -1;
    meter_mode_t voltageInputMode_ = METER_MODE_SINGLE;
    meter_mode_t currentInputMode_ = METER_MODE_DIFFERENTIAL;
    uint8_t voltageChannel_ = 0;
    uint8_t currentChannel_ = 0;
    bool connected_ = false;
    bool reviewMode_ = false;
    bool acceptingSamples_ = false;
    bool configPending_ = false;
    uint32_t configRequestId_ = 0;
    uint32_t streamRequestId_ = 0;
    uint32_t activeGeneration_ = 0;
    std::optional<PicoStatus> latestStatus_;
    std::string connectionError_;
    std::string reviewSourceName_;
    std::string captureStatus_;
    bool captureStatusIsError_ = false;
    bool clearConfirmationRequested_ = false;
    bool csvExportDialogRequested_ = false;
    CsvExportRange csvExportRange_ = CsvExportRange::FullData;
    int graphWindowIndex_ = 1;
    bool graphWindowCustom_ = false;
    double graphViewSpanSeconds_ = 5.0;
    double graphViewEndSeconds_ = 0.0;
    bool graphFollowLive_ = true;
    bool graphPanning_ = false;
    bool graphRightClickPending_ = false;
    bool graphRightClickInsideSelection_ = false;
    float graphRightClickStartMouseX_ = 0.0f;
    bool graphOverviewDragging_ = false;
    OverviewDragEdge graphOverviewResizing_ = OverviewDragEdge::None;
    double graphOverviewResizeFixedStartSeconds_ = 0.0;
    float graphPanLastMouseX_ = 0.0f;
    bool graphMovingSelection_ = false;
    float graphSelectionMoveLastMouseX_ = 0.0f;
    SelectionEdge graphAdjustingSelection_ = SelectionEdge::None;
    bool graphSelectionPending_ = false;
    bool graphSelecting_ = false;
    float graphSelectionStartMouseX_ = 0.0f;
    double graphSelectionStartSeconds_ = 0.0;
    double graphSelectionEndSeconds_ = 0.0;
    double graphSelectionStartViewSpanSeconds_ = 5.0;
    double graphSelectionStartViewEndSeconds_ = 0.0;
    std::optional<MeterRangeStatistics> selectedRange_;
    std::optional<SelectionSnapshot> selectionSnapshot_;
    bool graphAutoScale_ = true;
    bool graphManualYRangeValid_ = false;
    double graphManualYMinimum_ = 0.0;
    double graphManualYMaximum_ = 1.0;
    bool graphSmoothingEnabled_ = false;
    int graphSmoothingWindowSamples_ =
        kGraphSmoothingWindowSamplesDefault;
    double differentialBiasVoltage_ =
        kDefaultDifferentialBiasVoltage;
    bool autoGainEnabled_ = false;
    std::optional<uint8_t> autoGainCandidate_;
    std::chrono::steady_clock::time_point autoGainCandidateSince_{};
    bool autoConnectAttempted_ = false;
    std::chrono::steady_clock::time_point autoConnectAt_;
};

}  // namespace

int main(int, char**) {
    ImGui_ImplWin32_EnableDpiAwareness();
    const float mainScale = ImGui_ImplWin32_GetDpiScaleForMonitor(
        MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
    RequestApplicationDpiScale(mainScale);

    WNDCLASSEXW windowClass = {
        sizeof(windowClass), CS_CLASSDC, WndProc, 0L, 0L,
        GetModuleHandle(nullptr), nullptr, nullptr, nullptr, nullptr,
        L"PicoMeterWindow", nullptr};
    RegisterClassExW(&windowClass);

    HWND window = CreateWindowW(
        windowClass.lpszClassName, L"Pico Meter", WS_OVERLAPPEDWINDOW,
        80, 80, (int)(1320 * mainScale), (int)(860 * mainScale),
        nullptr, nullptr, windowClass.hInstance, nullptr);
    if (window == nullptr || !CreateDeviceD3D(window)) {
        CleanupDeviceD3D();
        if (window != nullptr) {
            DestroyWindow(window);
        }
        UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
        return 1;
    }
    g_mainWindow = window;

    ShowWindow(window, SW_SHOWDEFAULT);
    UpdateWindow(window);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigWindowsMoveFromTitleBarOnly = true;
    // meter_app.ini stores application settings. The root layout is fixed,
    // so Dear ImGui window-state persistence is not needed.
    io.IniFilename = nullptr;

    ImFontConfig fontConfig;
    fontConfig.SizePixels = 16.0f;
    io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf",
                                 fontConfig.SizePixels, &fontConfig);

    StyleApplication();

    ImGui_ImplWin32_Init(window);
    ImGui_ImplDX11_Init(g_d3dDevice, g_d3dContext);

    MeterApp app;
    bool done = false;
    while (!done) {
        MSG message;
        while (PeekMessage(&message, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessage(&message);
            if (message.message == WM_QUIT) {
                done = true;
            }
        }
        if (done) {
            break;
        }

        if (g_swapChainOccluded &&
            g_swapChain->Present(0, DXGI_PRESENT_TEST) ==
                DXGI_STATUS_OCCLUDED) {
            Sleep(10);
            continue;
        }
        g_swapChainOccluded = false;

        if (g_resizeWidth != 0 && g_resizeHeight != 0) {
            CleanupRenderTarget();
            g_swapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight,
                                       DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = 0;
            g_resizeHeight = 0;
            CreateRenderTarget();
        }

        app.Update();

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ApplyLogicalDisplayScale(io);
        ImGui::NewFrame();
        CorrectLogicalMousePosition(window, io);
        app.Draw(io.DisplaySize);
        ImGui::Render();

        const float clearColor[4] = {0.055f, 0.067f, 0.085f, 1.0f};
        g_d3dContext->OMSetRenderTargets(1, &g_renderTarget, nullptr);
        g_d3dContext->ClearRenderTargetView(g_renderTarget, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        const HRESULT present = g_swapChain->Present(1, 0);
        g_swapChainOccluded = present == DXGI_STATUS_OCCLUDED;
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(window);
    UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
    return 0;
}

namespace {

bool CreateDeviceD3D(HWND window) {
    DXGI_SWAP_CHAIN_DESC description{};
    description.BufferCount = 2;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BufferDesc.RefreshRate.Numerator = 60;
    description.BufferDesc.RefreshRate.Denominator = 1;
    description.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.OutputWindow = window;
    description.SampleDesc.Count = 1;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL featureLevel{};
    HRESULT result = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, featureLevels,
        (UINT)std::size(featureLevels), D3D11_SDK_VERSION, &description,
        &g_swapChain, &g_d3dDevice, &featureLevel, &g_d3dContext);
    if (result == DXGI_ERROR_UNSUPPORTED) {
        result = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, featureLevels,
            (UINT)std::size(featureLevels), D3D11_SDK_VERSION, &description,
            &g_swapChain, &g_d3dDevice, &featureLevel, &g_d3dContext);
    }
    if (FAILED(result)) {
        return false;
    }
    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_swapChain != nullptr) {
        g_swapChain->Release();
        g_swapChain = nullptr;
    }
    if (g_d3dContext != nullptr) {
        g_d3dContext->Release();
        g_d3dContext = nullptr;
    }
    if (g_d3dDevice != nullptr) {
        g_d3dDevice->Release();
        g_d3dDevice = nullptr;
    }
}

void CreateRenderTarget() {
    ID3D11Texture2D* backBuffer = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (backBuffer != nullptr) {
        g_d3dDevice->CreateRenderTargetView(backBuffer, nullptr,
                                            &g_renderTarget);
        backBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_renderTarget != nullptr) {
        g_renderTarget->Release();
        g_renderTarget = nullptr;
    }
}

}  // namespace

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND window, UINT message, WPARAM wParam, LPARAM lParam);

LRESULT WINAPI WndProc(HWND window, UINT message, WPARAM wParam,
                       LPARAM lParam) {
    // Win32 mouse messages are physical pixels; ImGui uses logical pixels.
    if (message == WM_MOUSEMOVE) {
        const int logicalX =
            (int)std::lround(GET_X_LPARAM(lParam) / g_dpiScale);
        const int logicalY =
            (int)std::lround(GET_Y_LPARAM(lParam) / g_dpiScale);
        lParam = MAKELPARAM(logicalX, logicalY);
    }
    if (ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam)) {
        return true;
    }

    switch (message) {
        case WM_GETMINMAXINFO: {
            auto* minimum = reinterpret_cast<MINMAXINFO*>(lParam);
            minimum->ptMinTrackSize.x = (LONG)g_minWindowWidth;
            minimum->ptMinTrackSize.y = (LONG)g_minWindowHeight;
            return 0;
        }
        case WM_DPICHANGED: {
            const RECT* suggested =
                reinterpret_cast<const RECT*>(lParam);
            if (suggested != nullptr) {
                SetWindowPos(window, nullptr, suggested->left,
                             suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOACTIVATE | SWP_NOZORDER);
            }
            const UINT dpi = HIWORD(wParam);
            if (dpi != 0) {
                RequestApplicationDpiScale((float)dpi / 96.0f);
            }
            return 0;
        }
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) {
                return 0;
            }
            g_resizeWidth = (UINT)LOWORD(lParam);
            g_resizeHeight = (UINT)HIWORD(lParam);
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) {
                return 0;
            }
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
