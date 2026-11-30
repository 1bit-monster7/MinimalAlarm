#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <numbers>
#include <string>
#include <string_view>

#include "alarm_store.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {

using Microsoft::WRL::ComPtr;
using alarm::AlarmId;
using alarm::AlarmItem;
using alarm::Date;
using alarm::Schedule;
using alarm::UiSize;

constexpr wchar_t kWindowClass[] = L"MinimalAlarm.Window";
constexpr wchar_t kStartupKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kStartupName[] = L"MinimalAlarm";
constexpr wchar_t kSettingsKey[] = L"Software\\MinimalAlarm";
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kOpenMessage = WM_APP + 2;
constexpr UINT_PTR kAlarmTimer = 1;
constexpr int kClientWidth = 300;
constexpr int kClockHeight = 111;
constexpr int kSetupHeight = 120;
constexpr int kManageHeight = 314;
constexpr int kSizesHeight = 94;
constexpr DWORD kMaxStorageBytes = 1024 * 1024 + sizeof(std::uint32_t);
constexpr int kRingingHeight = 118;
constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};

enum TrayAction : UINT { Open = 1, Startup, Exit };
enum class View { Clock, Manager, History, Sizes };

struct Picker {
    bool open = false;
    AlarmId id = 0;
    Schedule value;
    Date month;
    std::array<std::array<char, 3>, 3> time{};
    std::array<int, 3> timeWheel{};
    std::array<RECT, 3> timeBounds{};
    std::array<char, alarm::kMaxNoteBytes + 1> note{};
};

struct App {
    HWND window = nullptr;
    HICON icon = nullptr;
    UINT taskbarCreated = 0;
    UINT dpi = USER_DEFAULT_SCREEN_DPI;
    bool tray = false;
    bool firstRun = false;
    bool startWithWindows = false;
    AlarmId ringingId = 0;
    bool soundPlaying = false;
    bool visibleBeforeAlarm = false;
    bool acknowledgementPending = false;
    bool resizeTarget = false;
    const char* error = nullptr;
    alarm::State records;
    bool confirmHistoryClear = false;
    View view = View::Clock;
    UiSize uiSize = alarm::kDefaultUiSize;
    Picker picker;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swap;
    ComPtr<ID3D11RenderTargetView> target;
} app;

int Scale(int value) {
    return MulDiv(value, static_cast<int>(app.dpi) * alarm::ScalePercent(app.uiSize),
                  USER_DEFAULT_SCREEN_DPI * 100);
}

float Pixels(float value) {
    return value * static_cast<float>(app.dpi) * static_cast<float>(alarm::ScalePercent(app.uiSize)) /
           (USER_DEFAULT_SCREEN_DPI * 100);
}

Schedule Now(SYSTEMTIME* systemTime = nullptr) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    if (systemTime) {
        *systemTime = now;
    }
    return {{now.wYear, now.wMonth, now.wDay}, true, now.wHour, now.wMinute, now.wSecond};
}

std::uint64_t ReadSetting(const wchar_t* name, std::uint64_t fallback = 0) {
    std::uint64_t value = 0;
    DWORD size = sizeof(value);
    const auto status = RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_QWORD,
                                     nullptr, &value, &size);
    return status == ERROR_SUCCESS ? value : fallback;
}

bool WriteSettingsValue(const wchar_t* name, DWORD type, const void* data, DWORD size) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const LSTATUS result = RegSetValueExW(key, name, 0, type, static_cast<const BYTE*>(data), size);
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

bool SaveSetting(const wchar_t* name, std::uint64_t value) {
    return WriteSettingsValue(name, REG_QWORD, &value, sizeof(value));
}

bool SaveRecords(const alarm::State& records, bool* full = nullptr) {
    const auto bytes = alarm::Serialize(records);
    const bool exceedsLimit = bytes.size() > kMaxStorageBytes;
    if (full) {
        *full = exceedsLimit;
    }
    return !exceedsLimit &&
           WriteSettingsValue(L"Alarms", REG_BINARY, bytes.data(), static_cast<DWORD>(bytes.size()));
}

std::optional<alarm::State> LoadRecords() {
    DWORD size = 0;
    const auto status = RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"Alarms",
                                     RRF_RT_REG_BINARY, nullptr, nullptr, &size);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) {
        alarm::State legacy{alarm::FromLegacy(ReadSetting(L"Alarm")), {}};
        if (!legacy.pending.empty()) {
            // Keep the original value so recovery remains possible if migration cannot be saved.
            SaveRecords(legacy);
        }
        return legacy;
    }
    if (status != ERROR_SUCCESS || size == 0 || size > kMaxStorageBytes) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(size);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"Alarms", RRF_RT_REG_BINARY,
                     nullptr, bytes.data(), &size) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    bytes.resize(size);
    return alarm::Deserialize(bytes);
}

std::wstring StartupCommand() {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path)) {
        return {};
    }
    std::wstring command = L"\"" + std::wstring(path, length) + L"\" --startup";
    if (command.size() >= MAX_PATH) {
        return {};
    }
    return command;
}

bool StartupEnabled() {
    wchar_t stored[MAX_PATH]{};
    DWORD size = sizeof(stored);
    const auto expected = StartupCommand();
    return !expected.empty() &&
           RegGetValueW(HKEY_CURRENT_USER, kStartupKey, kStartupName, RRF_RT_REG_SZ,
                        nullptr, stored, &size) == ERROR_SUCCESS &&
           CompareStringOrdinal(stored, -1, expected.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool SetStartup(bool enabled) {
    if (!enabled) {
        const auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, kStartupKey, kStartupName);
        return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
    }
    const auto command = StartupCommand();
    return !command.empty() &&
           RegSetKeyValueW(HKEY_CURRENT_USER, kStartupKey, kStartupName, REG_SZ,
               command.c_str(), static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

constexpr int kSampleRate = 16000;
struct Chime {
    char riff[4] = {'R', 'I', 'F', 'F'};
    std::uint32_t riffSize = 36 + kSampleRate * 3 * sizeof(std::int16_t);
    char wave[4] = {'W', 'A', 'V', 'E'};
    char format[4] = {'f', 'm', 't', ' '};
    std::uint32_t formatSize = 16;
    std::uint16_t pcm = 1;
    std::uint16_t channels = 1;
    std::uint32_t sampleRate = kSampleRate;
    std::uint32_t bytesPerSecond = kSampleRate * sizeof(std::int16_t);
    std::uint16_t blockAlign = sizeof(std::int16_t);
    std::uint16_t bits = 16;
    char data[4] = {'d', 'a', 't', 'a'};
    std::uint32_t dataSize = kSampleRate * 3 * sizeof(std::int16_t);
    std::array<std::int16_t, kSampleRate * 3> samples{};
};
static_assert(offsetof(Chime, samples) == 44);

bool StartSound() {
    static const auto chime = [] {
        Chime result;
        constexpr int toneSamples = kSampleRate / 4;
        constexpr int fadeSamples = kSampleRate / 50;
        for (int i = 0; i < toneSamples; ++i) {
            const double gain = 9500.0 * std::min({i, toneSamples - i, fadeSamples}) / fadeSamples;
            const double phase = 2 * std::numbers::pi * i / kSampleRate;
            result.samples[i] = static_cast<std::int16_t>(gain * std::sin(phase * 740));
            result.samples[kSampleRate * 3 / 8 + i] = static_cast<std::int16_t>(gain * std::sin(phase * 880));
        }
        return result;
    }();
    return PlaySoundW(reinterpret_cast<LPCWSTR>(&chime), nullptr,
                      SND_MEMORY | SND_ASYNC | SND_LOOP | SND_NODEFAULT) != FALSE;
}

int PickerRows() {
    const Date month = app.picker.month;
    return (alarm::MondayOffset(month.year, month.month) +
            alarm::DaysInMonth(month.year, month.month) + 6) / 7;
}

int PickerTop() {
    return app.view == View::Clock ? kClockHeight - 7 : 45;
}

std::optional<Schedule> ReadPickerSchedule() {
    auto value = app.picker.value;
    if (value.exact) {
        const auto& time = app.picker.time;
        const auto hours = alarm::ReadTimePart(time[0].data(), alarm::kTimePartMax[0]);
        const auto minutes = alarm::ReadTimePart(time[1].data(), alarm::kTimePartMax[1]);
        const auto seconds = alarm::ReadTimePart(time[2].data(), alarm::kTimePartMax[2]);
        if (!hours || !minutes || !seconds) {
            return std::nullopt;
        }
        value.hour = *hours;
        value.minute = *minutes;
        value.second = *seconds;
    }
    return value;
}

int ClientHeight() {
    if (const auto* ringing = alarm::Find(app.records.pending, app.ringingId)) {
        return kRingingHeight + (ringing->note.empty() ? 0 : 57);
    }
    if (app.firstRun) {
        return kSetupHeight + (app.error ? 25 : 0);
    }
    const int errorHeight = app.error ? 24 : 0;
    if (app.picker.open) {
        const int timeHeight = app.picker.value.exact ? 37 : 0;
        return PickerTop() + 233 + PickerRows() * 23 + timeHeight + errorHeight;
    }
    switch (app.view) {
        case View::History:
        case View::Manager: return kManageHeight + errorHeight;
        case View::Sizes: return kSizesHeight + errorHeight;
        case View::Clock: return kClockHeight;
    }
    return kClockHeight;
}

void FitWindow(bool center = false, POINT suggested = {}) {
    RECT bounds{};
    GetWindowRect(app.window, &bounds);
    const HMONITOR monitor = center ? MonitorFromWindow(app.window, MONITOR_DEFAULTTONEAREST)
                                   : MonitorFromPoint(suggested, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo{sizeof(monitorInfo), {}, {}, 0};
    GetMonitorInfoW(monitor, &monitorInfo);
    const RECT work = monitorInfo.rcWork;
    RECT frame{0, 0, Scale(kClientWidth), Scale(ClientHeight())};
    AdjustWindowRectExForDpi(&frame, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             FALSE, 0, app.dpi);
    const int width = std::min(frame.right - frame.left, work.right - work.left);
    const int height = std::min(frame.bottom - frame.top, work.bottom - work.top);
    const int maxX = std::max<int>(work.left, work.right - width);
    const int maxY = std::max<int>(work.top, work.bottom - height);
    const int x = center ? work.left + (work.right - work.left - width) / 2
                         : std::clamp<int>(suggested.x, work.left, maxX);
    const int y = center ? work.top + (work.bottom - work.top - height) / 2
                         : std::clamp<int>(suggested.y, work.top, maxY);
    SetWindowPos(app.window, nullptr, x, y, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
}

void ResizeWindow() {
    RECT rect{};
    GetWindowRect(app.window, &rect);
    FitWindow(false, {rect.left, rect.top});
}

void RevealWindow() {
    if (IsIconic(app.window)) {
        ShowWindow(app.window, SW_RESTORE);
        if (IsIconic(app.window)) {
            ShowWindow(app.window, SW_RESTORE);
        }
    }
    // ShowWindow's first call can inherit SW_HIDE from the launching process.
    if (!IsWindowVisible(app.window)) {
        SetWindowPos(app.window, nullptr, 0, 0, 0, 0,
                     SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
    SetForegroundWindow(app.window);
}

void HideWindow() {
    SetWindowPos(app.window, nullptr, 0, 0, 0, 0,
                 SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW);
}

void ClosePicker() {
    if (app.picker.open) {
        app.picker.open = false;
        app.error = nullptr;
        ResizeWindow();
    }
}

void AddTray() {
    NOTIFYICONDATAW notification{};
    notification.cbSize = sizeof(notification);
    notification.hWnd = app.window;
    notification.uID = 1;
    notification.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    notification.hIcon = app.icon;
    notification.uCallbackMessage = kTrayMessage;
    wcscpy_s(notification.szTip, L"闹钟");
    app.tray = Shell_NotifyIconW(NIM_ADD, &notification) != FALSE;
}

void RemoveTray() {
    if (app.tray) {
        NOTIFYICONDATAW notification{};
        notification.cbSize = sizeof(notification);
        notification.hWnd = app.window;
        notification.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &notification);
        app.tray = false;
    }
}

void TrayMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }
    app.startWithWindows = StartupEnabled();
    AppendMenuW(menu, MF_STRING, Open, L"打开闹钟");
    AppendMenuW(menu, MF_STRING | (app.startWithWindows ? MF_CHECKED : MF_UNCHECKED),
                Startup, L"登录 Windows 后自动启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (app.ringingId ? MF_GRAYED : MF_ENABLED), Exit, L"退出");
    POINT cursor{};
    GetCursorPos(&cursor);
    SetForegroundWindow(app.window);
    const UINT action = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                       cursor.x, cursor.y, 0, app.window, nullptr);
    PostMessageW(app.window, WM_NULL, 0, 0);
    DestroyMenu(menu);
    switch (action) {
        case Open:
            RevealWindow();
            break;
        case Startup:
            if (SetStartup(!app.startWithWindows)) {
                app.startWithWindows = !app.startWithWindows;
            } else {
                MessageBoxW(app.window, L"无法更改登录自启动设置。", L"闹钟", MB_OK | MB_ICONERROR);
            }
            break;
        case Exit:
            if (!app.ringingId) {
                DestroyWindow(app.window);
            }
            break;
    }
}

void BeginAlarm(const AlarmItem& item) {
    if (!app.ringingId) {
        app.visibleBeforeAlarm = IsWindowVisible(app.window) && !IsIconic(app.window);
        EnableMenuItem(GetSystemMenu(app.window, FALSE), SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        EnableMenuItem(GetSystemMenu(app.window, FALSE), SC_MINIMIZE, MF_BYCOMMAND | MF_GRAYED);
        SetWindowPos(app.window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE);
    }
    app.ringingId = item.id;
    ResizeWindow();
    RevealWindow();
    app.soundPlaying = StartSound();
}

void CheckAlarm() {
    if (app.acknowledgementPending) {
        app.acknowledgementPending = !SaveRecords(app.records);
    }
    if (app.ringingId) {
        if (!app.soundPlaying) {
            app.soundPlaying = StartSound();
        }
        return;
    }
    if (const auto* due = alarm::NextDue(app.records.pending, Now())) {
        BeginAlarm(*due);
    }
}

void StopAlarm() {
    if (!alarm::Complete(app.records, app.ringingId, Now())) {
        return;
    }
    PlaySoundW(nullptr, nullptr, 0);
    app.soundPlaying = false;
    if (app.picker.open && app.picker.id == app.ringingId) {
        app.picker.open = false;
        app.error = nullptr;
    }
    app.acknowledgementPending = !SaveRecords(app.records);
    if (const auto* next = alarm::NextDue(app.records.pending, Now())) {
        BeginAlarm(*next);
        return;
    }

    app.ringingId = 0;
    EnableMenuItem(GetSystemMenu(app.window, FALSE), SC_CLOSE, MF_BYCOMMAND | MF_ENABLED);
    EnableMenuItem(GetSystemMenu(app.window, FALSE), SC_MINIMIZE, MF_BYCOMMAND | MF_ENABLED);
    SetWindowPos(app.window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE);
    if (!app.visibleBeforeAlarm && app.tray) {
        HideWindow();
    }
    ResizeWindow();
    if (app.acknowledgementPending) {
        MessageBoxW(app.window, L"铃声已停止。暂时无法保存，程序会继续尝试。", L"闹钟", MB_OK | MB_ICONWARNING);
    }
}

bool CreateTarget() {
    ComPtr<ID3D11Texture2D> backBuffer;
    return SUCCEEDED(app.swap->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf()))) &&
           SUCCEEDED(app.device->CreateRenderTargetView(backBuffer.Get(), nullptr, app.target.GetAddressOf()));
}

bool CreateGraphics(D3D_DRIVER_TYPE driver) {
    DXGI_SWAP_CHAIN_DESC swap{};
    swap.BufferCount = 2;
    swap.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swap.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap.OutputWindow = app.window;
    swap.SampleDesc.Count = 1;
    swap.Windowed = TRUE;
    swap.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    return SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, driver, nullptr, 0, kFeatureLevels,
        ARRAYSIZE(kFeatureLevels), D3D11_SDK_VERSION, &swap, app.swap.ReleaseAndGetAddressOf(),
        app.device.ReleaseAndGetAddressOf(), nullptr, app.context.ReleaseAndGetAddressOf())) && CreateTarget();
}

bool RouteTimeWheel(HWND window, WPARAM wParam, LPARAM lParam) {
    auto& picker = app.picker;
    if (!picker.open || !picker.value.exact || app.ringingId || IsIconic(window) ||
        !IsWindowVisible(window)) {
        return false;
    }
    POINT position{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    if (!ScreenToClient(window, &position)) {
        return false;
    }
    for (std::size_t i = 0; i < picker.timeBounds.size(); ++i) {
        if (PtInRect(&picker.timeBounds[i], position)) {
            picker.timeWheel[i] += GET_WHEEL_DELTA_WPARAM(wParam);
            return true;
        }
    }
    return false;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_MOUSEWHEEL && RouteTimeWheel(window, wParam, lParam)) {
        return 0;
    }
    if (app.taskbarCreated && message == app.taskbarCreated) {
        AddTray();
        return 0;
    }
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam)) {
        return 1;
    }

    switch (message) {
        case WM_SIZE:
            app.resizeTarget = wParam != SIZE_MINIMIZED;
            app.picker.timeBounds.fill({});
            return 0;
        case WM_DPICHANGED: {
            app.dpi = HIWORD(wParam);
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            FitWindow(false, {suggested->left, suggested->top});
            return 0;
        }
        case WM_TIMER:
            if (wParam == kAlarmTimer) {
                CheckAlarm();
                return 0;
            }
            break;
        case WM_TIMECHANGE:
        case WM_POWERBROADCAST:
            CheckAlarm();
            break;
        case kOpenMessage:
            RevealWindow();
            return 0;
        case kTrayMessage:
            if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                RevealWindow();
            } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                TrayMenu();
            }
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xFFF0) == SC_MINIMIZE && app.ringingId) {
                return 0;
            }
            break;
        case WM_CLOSE:
            if (!app.ringingId) {
                ClosePicker();
                if (app.tray) {
                    HideWindow();
                } else {
                    DestroyWindow(window);
                }
            }
            return 0;
        case WM_DESTROY:
            PlaySoundW(nullptr, nullptr, 0);
            RemoveTray();
            KillTimer(window, kAlarmTimer);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

ImVec4 Gray(int level) {
    const float value = static_cast<float>(level) / 255;
    return {value, value, value, 1};
}

void StyleUi() {
    ImGuiStyle style{};
    style.WindowRounding = 0;
    style.ChildRounding = 7;
    style.ChildBorderSize = 1;
    style.FrameRounding = 4;
    style.FrameBorderSize = 1;
    style.WindowPadding = {12, 9};
    style.FramePadding = {8, 4};
    style.ItemSpacing = {6, 5};
    style.ScrollbarSize = 8;
    style.Colors[ImGuiCol_Text] = Gray(236);
    style.Colors[ImGuiCol_TextDisabled] = Gray(129);
    style.Colors[ImGuiCol_WindowBg] = Gray(24);
    style.Colors[ImGuiCol_ChildBg] = Gray(33);
    style.Colors[ImGuiCol_Border] = Gray(58);
    style.Colors[ImGuiCol_Separator] = Gray(52);
    style.Colors[ImGuiCol_FrameBg] = Gray(38);
    style.Colors[ImGuiCol_FrameBgHovered] = Gray(49);
    style.Colors[ImGuiCol_FrameBgActive] = Gray(53);
    style.Colors[ImGuiCol_Button] = Gray(38);
    style.Colors[ImGuiCol_ButtonHovered] = Gray(53);
    style.Colors[ImGuiCol_ButtonActive] = Gray(64);
    style.Colors[ImGuiCol_CheckMark] = Gray(242);
    style.Colors[ImGuiCol_NavCursor] = Gray(194);
    style.Colors[ImGuiCol_TextSelectedBg] = Gray(78);
    style.ScaleAllSizes(Pixels(1));
    ImGui::GetStyle() = style;
}

bool LoadFont() {
    wchar_t windows[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(windows, ARRAYSIZE(windows));
    if (!length || length >= ARRAYSIZE(windows)) {
        return false;
    }

    for (const wchar_t* name : {L"msyh.ttc", L"simsun.ttc"}) {
        const auto path = std::wstring(windows, length) + L"\\Fonts\\" + name;
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            continue;
        }
        const int size = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size <= 0) {
            continue;
        }
        std::string utf8(size, '\0');
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, utf8.data(), size, nullptr, nullptr);
        if (ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(utf8.c_str(), 13)) {
            ImGui::GetIO().FontDefault = font;
            return true;
        }
    }
    return false;
}

std::string FormatDate(Schedule value) {
    char text[64]{};
    if (value.exact) {
        std::snprintf(text, sizeof(text), "%04d-%02d-%02d  %02d:%02d:%02d",
            value.date.year, value.date.month, value.date.day, value.hour, value.minute, value.second);
    } else {
        std::snprintf(text, sizeof(text), "%04d-%02d-%02d",
            value.date.year, value.date.month, value.date.day);
    }
    return text;
}

void CenterItem(float width) {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
        std::max(0.0f, (ImGui::GetContentRegionAvail().x - width) / 2));
}

void CenterText(std::string_view text) {
    if (text.empty()) {
        ImGui::Dummy({0, ImGui::GetTextLineHeight()});
        return;
    }
    const char* end = text.data() + text.size();
    CenterItem(ImGui::CalcTextSize(text.data(), end).x);
    ImGui::TextUnformatted(text.data(), end);
}

void CenterParagraph(std::string_view text) {
    const float width = ImGui::GetContentRegionAvail().x;
    auto* font = ImGui::GetFont();
    while (!text.empty()) {
        const auto newline = text.find('\n');
        auto line = text.substr(0, newline);
        if (line.empty()) {
            CenterText(line);
        }
        while (!line.empty()) {
            const auto* begin = line.data();
            const auto* end = begin + line.size();
            const auto* wrap = font->CalcWordWrapPosition(ImGui::GetFontSize(), begin, end, width);
            const auto length = wrap == begin ? line.size() : static_cast<std::size_t>(wrap - begin);
            CenterText(line.substr(0, length));
            line.remove_prefix(length);
            const auto next = line.find_first_not_of(" \t");
            line.remove_prefix(next == std::string_view::npos ? line.size() : next);
        }
        text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
    }
}

void CenterOnLine(float rowStart, float rowWidth, const char* text) {
    ImGui::SameLine(rowStart + (rowWidth - ImGui::CalcTextSize(text).x) / 2);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text);
}

bool Primary(const char* label, float width = 0) {
    if (width == 0) {
        width = ImGui::CalcTextSize(label).x + Pixels(20);
        CenterItem(width);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Pixels(13));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    ImGui::PushStyleColor(ImGuiCol_Button, Gray(242));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Gray(215));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Gray(197));
    ImGui::PushStyleColor(ImGuiCol_Text, Gray(22));
    const bool clicked = ImGui::Button(label, {width, Pixels(25)});
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
    return clicked;
}

void ErrorText() {
    if (app.error) {
        ImGui::PushStyleColor(ImGuiCol_Text, Gray(208));
        CenterParagraph(app.error);
        ImGui::PopStyleColor();
    }
}

void OpenPicker(Schedule now, const AlarmItem* item = nullptr) {
    auto& picker = app.picker;
    picker.id = item ? item->id : 0;
    picker.value = item ? item->schedule : Schedule{now.date, false, 0, 0, 0};
    if (picker.value.date < now.date) {
        picker.value.date = now.date;
    }
    picker.month = {picker.value.date.year, picker.value.date.month, 1};
    const Schedule initialTime = picker.value.exact ? picker.value : now;
    const int values[] = {initialTime.hour, initialTime.minute, initialTime.second};
    for (int i = 0; i < 3; ++i) {
        std::snprintf(picker.time[i].data(), picker.time[i].size(), "%02d", values[i]);
    }
    picker.timeWheel.fill(0);
    picker.timeBounds.fill({});
    picker.note.fill(0);
    if (item) {
        std::ranges::copy(item->note, picker.note.begin());
    }
    picker.open = true;
    app.error = nullptr;
    ResizeWindow();
}

bool CommitRecords(alarm::State records, const char* failure) {
    bool full = false;
    if (!SaveRecords(records, &full)) {
        app.error = full ? "存储已满，请先清理闹钟历史。" : failure;
        return false;
    }
    app.records = std::move(records);
    app.acknowledgementPending = false;
    app.error = nullptr;
    return true;
}

void SavePicker() {
    const auto picked = ReadPickerSchedule();
    if (!picked) {
        return;
    }
    const Schedule value = *picked;
    if (!alarm::CanSave(value, Now())) {
        app.error = "请选择当前或未来的时间。";
        ResizeWindow();
        return;
    }
    auto records = app.records;
    const char* failure = "无法保存闹钟，请重试。";
    if (!alarm::Upsert(records.pending, app.picker.id, value, app.picker.note.data())) {
        app.error = failure;
        ResizeWindow();
        return;
    }
    if (!CommitRecords(std::move(records), failure)) {
        ResizeWindow();
        return;
    }
    ClosePicker();
    CheckAlarm();
}

bool ChangeMonth(Date today, int direction) {
    const Date next = alarm::MonthAfter(app.picker.month, direction);
    if (next < Date{today.year, today.month, 1} || next.year > 9999) {
        return false;
    }
    app.picker.month = next;
    app.error = nullptr;
    ResizeWindow();
    return true;
}

void DrawCalendar(Date today) {
    const auto month = app.picker.month;
    char title[32]{};
    std::snprintf(title, sizeof(title), "%d年%d月", month.year, month.month);

    const float gap = Pixels(3);
    const float rowWidth = ImGui::GetContentRegionAvail().x;
    const float origin = ImGui::GetCursorPosX();
    const float arrow = Pixels(23);
    ImGui::BeginDisabled(month <= Date{today.year, today.month, 1});
    const bool prior = ImGui::Button("<##PreviousMonth", {arrow, Pixels(23)});
    ImGui::EndDisabled();
    CenterOnLine(origin, rowWidth, title);
    ImGui::SameLine(origin + rowWidth - arrow);
    ImGui::BeginDisabled(month.year == 9999 && month.month == 12);
    const bool following = ImGui::Button(">##NextMonth", {arrow, Pixels(23)});
    ImGui::EndDisabled();
    if (prior) {
        ChangeMonth(today, -1);
    } else if (following) {
        ChangeMonth(today, 1);
    }

    const Date shown = app.picker.month;
    const int offset = alarm::MondayOffset(shown.year, shown.month);
    const int days = alarm::DaysInMonth(shown.year, shown.month);
    const float width = (rowWidth - 6 * gap) / 7.0f;
    const float height = Pixels(20);
    const char* weekdays[] = {"一", "二", "三", "四", "五", "六", "日"};
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {gap, Pixels(3)});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Pixels(10));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0, 0});
    for (int column = 0; column < 7; ++column) {
        if (column) {
            ImGui::SameLine();
        }
        ImGui::Dummy({width, height});
        const auto position = ImGui::GetItemRectMin();
        const auto textSize = ImGui::CalcTextSize(weekdays[column]);
        ImGui::GetWindowDrawList()->AddText(
            {position.x + (width - textSize.x) / 2, position.y + (height - textSize.y) / 2},
            ImGui::GetColorU32(Gray(164)), weekdays[column]);
    }
    for (int index = 0; index < PickerRows() * 7; ++index) {
        if (index % 7) {
            ImGui::SameLine();
        }
        const int day = index - offset + 1;
        if (day < 1 || day > days) {
            ImGui::Dummy({width, height});
            continue;
        }

        const Date date{shown.year, shown.month, day};
        const bool selected = date == app.picker.value.date;
        char label[8]{};
        std::snprintf(label, sizeof(label), "%d", day);
        ImGui::BeginDisabled(date < today);
        ImGui::PushStyleColor(ImGuiCol_Button, selected ? Gray(233) : ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selected ? Gray(213) : Gray(59));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, selected ? Gray(193) : Gray(71));
        ImGui::PushStyleColor(ImGuiCol_Text, selected ? Gray(22) : Gray(225));
        if (ImGui::Button(label, {width, height})) {
            app.picker.value.date = date;
            if (app.error) {
                app.error = nullptr;
                ResizeWindow();
            }
        }
        ImGui::PopStyleColor(4);
        ImGui::EndDisabled();
    }
    ImGui::PopStyleVar(4);
}

bool ExactTimeToggle(bool& enabled) {
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = Pixels(21);
    const float trackWidth = Pixels(29);
    const float radius = Pixels(7);
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("指定时间", {width, height}, ImGuiButtonFlags_EnableNav);
    if (clicked) {
        enabled = !enabled;
    }
    const bool hovered = ImGui::IsItemHovered();
    const int trackShade = enabled ? 236 : 70;
    const ImU32 track = ImGui::GetColorU32(Gray(trackShade + (hovered ? (enabled ? -21 : 21) : 0)));
    const ImU32 thumb = ImGui::GetColorU32(Gray(enabled ? 29 : 204));
    const float x = start.x + width - trackWidth;
    const float y = start.y + height / 2;
    auto* draw = ImGui::GetWindowDrawList();
    const float labelWidth = ImGui::CalcTextSize("指定时间").x;
    draw->AddText({start.x + (width - labelWidth) / 2,
                   start.y + (height - ImGui::GetTextLineHeight()) / 2},
                  ImGui::GetColorU32(ImGuiCol_Text), "指定时间");
    draw->AddRectFilled({x, y - radius}, {x + trackWidth, y + radius}, track, radius);
    draw->AddCircleFilled({enabled ? x + trackWidth - radius : x + radius, y}, radius - Pixels(2), thumb);
    return clicked;
}

struct TimeEdit {
    int index;
    std::array<char, 3> wheelText{};
};

int TimeInputCallback(ImGuiInputTextCallbackData* input) {
    if (input->EventFlag == ImGuiInputTextFlags_CallbackCharFilter) {
        return input->EventChar < '0' || input->EventChar > '9';
    }

    const auto& edit = *static_cast<const TimeEdit*>(input->UserData);
    const std::string_view current(input->Buf, input->BufTextLen);
    auto replacement = edit.wheelText;
    const bool fromWheel = replacement.front() != '\0';
    if (!fromWheel) {
        if (alarm::ReadTimePart(current, alarm::kTimePartMax[edit.index])) {
            return 0;
        }
        const auto corrected = alarm::NormalizeTimePart(current, edit.index);
        if (!corrected) {
            return 0;
        }
        std::snprintf(replacement.data(), replacement.size(), "%02d", *corrected);
    }

    if (current != replacement.data()) {
        input->DeleteChars(0, input->BufTextLen);
        input->InsertChars(0, replacement.data());
        if (!fromWheel) {
            input->SelectionStart = 0;
            input->SelectionEnd = input->BufTextLen;
        }
    }
    return 0;
}

bool DrawTimePart(const char* id, int index, float width) {
    auto& text = app.picker.time[index];
    auto& wheel = app.picker.timeWheel[index];
    const int steps = wheel / WHEEL_DELTA;
    wheel %= WHEEL_DELTA;

    ImGuiInputTextFlags flags = ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_AutoSelectAll |
        ImGuiInputTextFlags_CallbackCharFilter | ImGuiInputTextFlags_CallbackEdit;
    TimeEdit edit{index};
    if (steps) {
        std::snprintf(edit.wheelText.data(), edit.wheelText.size(), "%02d",
                      alarm::StepTimePart(text.data(), alarm::kTimePartMax[index], steps));
        text = edit.wheelText;
        // An active text field keeps its own editing buffer.
        flags |= ImGuiInputTextFlags_CallbackAlways;
    }

    ImGui::SetNextItemWidth(width);
    const bool changed = ImGui::InputText(id, text.data(), text.size(), flags, TimeInputCallback, &edit);
    const auto itemMin = ImGui::GetItemRectMin();
    const auto itemMax = ImGui::GetItemRectMax();
    const auto* draw = ImGui::GetWindowDrawList();
    const auto clipMin = draw->GetClipRectMin();
    const auto clipMax = draw->GetClipRectMax();
    app.picker.timeBounds[index] = {
        static_cast<LONG>(std::ceil(std::max(itemMin.x, clipMin.x))),
        static_cast<LONG>(std::ceil(std::max(itemMin.y, clipMin.y))),
        static_cast<LONG>(std::ceil(std::min(itemMax.x, clipMax.x))),
        static_cast<LONG>(std::ceil(std::min(itemMax.y, clipMax.y)))
    };

    if (!ImGui::IsItemActive() && !text.front()) {
        text = {'0', '0', '\0'};
        return true;
    }
    return changed || steps != 0;
}

bool DrawTimeInputs() {
    const float segmentWidth = Pixels(45);
    const float width = segmentWidth * 3 + ImGui::CalcTextSize(":").x * 2 +
                        ImGui::GetStyle().ItemSpacing.x * 4;
    CenterItem(width);
    const float digitPadding = std::max(Pixels(9), (segmentWidth - ImGui::CalcTextSize("88").x) / 2);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {digitPadding, Pixels(6)});
    const char* ids[] = {"##小时", "##分钟", "##秒"};
    bool edited = false;
    for (int index = 0; index < 3; ++index) {
        if (index) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(":");
            ImGui::SameLine();
        }
        edited = DrawTimePart(ids[index], index, segmentWidth) || edited;
    }
    ImGui::PopStyleVar();
    return edited;
}

void DrawPicker(Date today) {
    ImGui::SetCursorPosY(Pixels(static_cast<float>(PickerTop())));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {Pixels(8), Pixels(7)});
    const bool visible = ImGui::BeginChild("DatePicker", {0, 0},
        ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
    if (visible) {
        DrawCalendar(today);
        ImGui::Separator();
        if (ExactTimeToggle(app.picker.value.exact)) {
            app.error = nullptr;
            app.picker.timeWheel.fill(0);
            ResizeWindow();
        }

        const bool timeEdited = app.picker.value.exact && DrawTimeInputs();
        if (timeEdited && app.error) {
            app.error = nullptr;
            ResizeWindow();
        }

        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, Gray(164));
        CenterText("备注（可选）");
        ImGui::PopStyleColor();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {Pixels(12), Pixels(9)});
        ImGui::InputTextMultiline("##备注", app.picker.note.data(), app.picker.note.size(),
                                  {-1, Pixels(54)}, ImGuiInputTextFlags_WordWrap);
        ImGui::PopStyleVar();
        ErrorText();
        ImGui::Dummy({0, Pixels(5)});
        ImGui::BeginDisabled(!ReadPickerSchedule());
        const bool save = Primary("保存闹钟");
        ImGui::EndDisabled();
        ImGui::Dummy({0, Pixels(5)});
        if (save) {
            SavePicker();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void DrawClock() {
    SYSTEMTIME current{};
    const Schedule now = Now(&current);
    const char* week[] = {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
    char clock[16]{};
    char date[64]{};
    std::snprintf(clock, sizeof(clock), "%02d:%02d:%02d", now.hour, now.minute, now.second);
    std::snprintf(date, sizeof(date), "%d年%d月%d日  %s",
        now.date.year, now.date.month, now.date.day, week[current.wDayOfWeek]);
    ImGui::PushFont(nullptr, 28);
    CenterText(clock);
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, Gray(174));
    CenterText(date);
    ImGui::PopStyleColor();
    ImGui::Separator();

    const auto* upcoming = app.records.pending.empty() ? nullptr : &app.records.pending.front();
    const auto text = upcoming ? FormatDate(upcoming->schedule) : "设置提醒";
    const float sideWidth = Pixels(43);
    const float summaryWidth = ImGui::GetContentRegionAvail().x -
        2 * (sideWidth + ImGui::GetStyle().ItemSpacing.x);
    const bool manage = ImGui::Button("管理", {sideWidth, Pixels(28)});
    ImGui::SameLine();
    const std::string field = text + "###ReminderSummary";
    const bool open = ImGui::Button(field.c_str(), {summaryWidth, Pixels(28)});
    const ImVec2 begin = ImGui::GetItemRectMin();
    const ImVec2 end = ImGui::GetItemRectMax();
    const float middle = (begin.y + end.y) / 2;
    const ImU32 ink = ImGui::GetColorU32(Gray(189));
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float left = begin.x + Pixels(10);
    draw->AddRect({left, middle - Pixels(5)}, {left + Pixels(11), middle + Pixels(6)}, ink, Pixels(2));
    draw->AddLine({left, middle - Pixels(1)}, {left + Pixels(11), middle - Pixels(1)}, ink);
    draw->AddLine({left + Pixels(3), middle - Pixels(7)}, {left + Pixels(3), middle - Pixels(3)}, ink);
    draw->AddLine({left + Pixels(8), middle - Pixels(7)}, {left + Pixels(8), middle - Pixels(3)}, ink);
    const float chevron = end.x - Pixels(13);
    draw->AddLine({chevron - Pixels(3), middle - Pixels(1)}, {chevron, middle + Pixels(2)}, ink);
    draw->AddLine({chevron, middle + Pixels(2)}, {chevron + Pixels(3), middle - Pixels(1)}, ink);
    if (open) {
        if (app.picker.open) {
            ClosePicker();
        } else {
            OpenPicker(now, upcoming);
        }
    }
    ImGui::SameLine();
    const bool sizes = ImGui::Button("尺寸", {sideWidth, Pixels(28)});
    if (manage || sizes) {
        ClosePicker();
        app.view = manage ? View::Manager : View::Sizes;
        app.error = nullptr;
        ResizeWindow();
        return;
    }
    if (app.picker.open && !ImGui::GetIO().WantTextInput &&
        ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ClosePicker();
    }
    if (app.picker.open) {
        DrawPicker(now.date);
    }
}

void DrawSizes() {
    const float origin = ImGui::GetCursorPosX();
    const float available = ImGui::GetContentRegionAvail().x;
    if (ImGui::Button("返回", {Pixels(43), Pixels(25)})) {
        app.view = View::Clock;
        app.error = nullptr;
        ResizeWindow();
        return;
    }
    CenterOnLine(origin, available, "界面尺寸");
    ImGui::Spacing();
    const char* labels[] = {"小", "中", "大"};
    const UiSize sizes[] = {UiSize::Small, UiSize::Medium, UiSize::Large};
    const float width = Pixels(43);
    const float rowWidth = width * 3 + 2 * ImGui::GetStyle().ItemSpacing.x;
    CenterItem(rowWidth);
    for (int index = 0; index < 3; ++index) {
        if (index) {
            ImGui::SameLine();
        }
        const bool selected = app.uiSize == sizes[index];
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, Gray(233));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Gray(218));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, Gray(203));
            ImGui::PushStyleColor(ImGuiCol_Text, Gray(23));
        }
        const bool clicked = ImGui::Button(labels[index], {width, Pixels(24)});
        if (selected) {
            ImGui::PopStyleColor(4);
        }
        if (clicked && !selected) {
            if (SaveSetting(L"UiSize", static_cast<std::uint64_t>(sizes[index]))) {
                app.uiSize = sizes[index];
                app.error = nullptr;
            } else {
                app.error = "无法保存界面尺寸，请重试。";
            }
            ResizeWindow();
        }
    }
    ErrorText();
}

void DrawManager() {
    const bool editing = app.picker.open;
    const float origin = ImGui::GetCursorPosX();
    const float available = ImGui::GetContentRegionAvail().x;
    const float actionWidth = Pixels(43);
    if (ImGui::Button("返回", {actionWidth, Pixels(25)})) {
        if (editing) {
            ClosePicker();
        } else {
            app.view = View::Clock;
            app.error = nullptr;
            ResizeWindow();
        }
        return;
    }
    CenterOnLine(origin, available, editing ? (app.picker.id ? "编辑闹钟" : "新增闹钟") : "闹钟管理");
    if (editing) {
        if (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            ClosePicker();
        } else {
            DrawPicker(Now().date);
        }
        return;
    }
    ImGui::SameLine(origin + available - 2 * actionWidth - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::Button("历史", {actionWidth, Pixels(25)})) {
        app.view = View::History;
        app.confirmHistoryClear = false;
        app.error = nullptr;
        ResizeWindow();
        return;
    }
    ImGui::SameLine();
    if (Primary("新增", actionWidth)) {
        OpenPicker(Now());
        return;
    }

    ErrorText();
    AlarmId edit = 0;
    AlarmId remove = 0;
    if (ImGui::BeginChild("AlarmList", {0, 0},
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding)) {
        if (app.records.pending.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, Gray(164));
            CenterText("暂无闹钟");
            ImGui::PopStyleColor();
        }
        for (const auto& item : app.records.pending) {
            char id[24]{};
            std::snprintf(id, sizeof(id), "%llu", static_cast<unsigned long long>(item.id));
            ImGui::PushID(id);
            const auto time = FormatDate(item.schedule);
            const float buttonWidth = Pixels(41);
            CenterText(time);
            if (!item.note.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, Gray(183));
                CenterParagraph(item.note);
                ImGui::PopStyleColor();
            }
            CenterItem(buttonWidth * 2 + ImGui::GetStyle().ItemSpacing.x);
            if (ImGui::Button("编辑", {buttonWidth, Pixels(23)})) {
                edit = item.id;
            }
            ImGui::SameLine();
            if (ImGui::Button("删除", {buttonWidth, Pixels(23)})) {
                remove = item.id;
            }
            ImGui::Separator();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    if (edit) {
        if (const auto* item = alarm::Find(app.records.pending, edit)) {
            OpenPicker(Now(), item);
        }
    } else if (remove) {
        auto records = app.records;
        if (alarm::Remove(records.pending, remove)) {
            CommitRecords(std::move(records), "无法删除闹钟，请重试。");
        }
        ResizeWindow();
    }
}

void DrawHistory() {
    const float origin = ImGui::GetCursorPosX();
    const float available = ImGui::GetContentRegionAvail().x;
    const float actionWidth = Pixels(43);
    if (ImGui::Button("返回", {actionWidth, Pixels(25)})) {
        app.view = View::Manager;
        app.confirmHistoryClear = false;
        app.error = nullptr;
        ResizeWindow();
        return;
    }
    CenterOnLine(origin, available, "闹钟历史");
    ImGui::SameLine(origin + available - actionWidth);
    ImGui::BeginDisabled(app.records.history.empty() || app.confirmHistoryClear);
    if (ImGui::Button("清空##RequestHistoryClear", {actionWidth, Pixels(25)})) {
        app.confirmHistoryClear = true;
    }
    ImGui::EndDisabled();

    bool clear = false;
    if (app.confirmHistoryClear) {
        CenterText("清空全部历史？");
        CenterItem(2 * actionWidth + ImGui::GetStyle().ItemSpacing.x);
        if (ImGui::Button("取消", {actionWidth, Pixels(25)})) {
            app.confirmHistoryClear = false;
        }
        ImGui::SameLine();
        clear = Primary("清空##ConfirmHistoryClear", actionWidth);
    }
    ErrorText();

    std::optional<std::size_t> remove;
    if (ImGui::BeginChild("HistoryList", {0, 0},
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding)) {
        if (app.records.history.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, Gray(164));
            CenterText("暂无历史");
            ImGui::PopStyleColor();
        }
        for (std::size_t next = app.records.history.size(); next > 0; --next) {
            const std::size_t index = next - 1;
            const auto& item = app.records.history[index];
            ImGui::PushID(static_cast<int>(index));
            CenterText(FormatDate(item.scheduled));
            if (!item.note.empty()) {
                CenterParagraph(item.note);
            }
            ImGui::PushStyleColor(ImGuiCol_Text, Gray(164));
            CenterText("停止于 " + FormatDate(item.stoppedAt));
            ImGui::PopStyleColor();
            CenterItem(actionWidth);
            if (ImGui::Button("删除", {actionWidth, Pixels(23)})) {
                remove = index;
            }
            ImGui::Separator();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    if (clear || remove) {
        auto records = app.records;
        if (clear) {
            records.history.clear();
        } else {
            alarm::RemoveHistory(records, *remove);
        }
        if (CommitRecords(std::move(records), "无法保存历史，请重试。")) {
            app.confirmHistoryClear = false;
        }
        ResizeWindow();
    }
}

void DrawSetup() {
    ImGui::PushFont(nullptr, 16);
    CenterText("开机启动");
    ImGui::PopFont();
    const char* startup = "登录 Windows 后自动启动";
    CenterItem(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x +
               ImGui::CalcTextSize(startup).x);
    ImGui::Checkbox(startup, &app.startWithWindows);
    ErrorText();
    ImGui::SetCursorPosY(Pixels(static_cast<float>(ClientHeight() - 36)));
    if (Primary("完成")) {
        if (!SetStartup(app.startWithWindows)) {
            app.error = "无法更改登录自启动，请重试。";
            ResizeWindow();
        } else if (!SaveSetting(L"SetupComplete", 1)) {
            app.error = "无法保存设置，请重试。";
            ResizeWindow();
        } else {
            app.firstRun = false;
            app.error = nullptr;
            ResizeWindow();
        }
    }
}

void DrawAlarm() {
    const auto& ringing = *alarm::Find(app.records.pending, app.ringingId);
    const char* title = "闹钟响了";
    ImGui::PushFont(nullptr, 16);
    CenterItem(Pixels(16) + ImGui::GetStyle().ItemSpacing.x + ImGui::CalcTextSize(title).x);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const auto point = [p](float x, float y) { return ImVec2{p.x + Pixels(x), p.y + Pixels(y)}; };
    auto* draw = ImGui::GetWindowDrawList();
    const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
    draw->PathLineTo(point(2, 14));
    draw->PathLineTo(point(4, 11));
    draw->PathLineTo(point(4, 8));
    draw->PathBezierCubicCurveTo(point(4, 3), point(12, 3), point(12, 8));
    draw->PathLineTo(point(12, 11));
    draw->PathLineTo(point(14, 14));
    draw->PathStroke(ink, ImDrawFlags_Closed, Pixels(1));
    draw->PathLineTo(point(6, 15));
    draw->PathBezierCubicCurveTo(point(6, 17), point(10, 17), point(10, 15));
    draw->PathStroke(ink, 0, Pixels(1));
    ImGui::Dummy({Pixels(16), Pixels(18)});
    ImGui::SameLine();
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    const auto time = FormatDate(ringing.schedule);
    ImGui::PushStyleColor(ImGuiCol_Text, Gray(164));
    CenterText(time);
    ImGui::PopStyleColor();
    if (!ringing.note.empty()) {
        const float height = std::max(Pixels(22), ImGui::GetContentRegionAvail().y - Pixels(32));
        if (ImGui::BeginChild("RingingNote", {0, height}, ImGuiChildFlags_Borders)) {
            CenterParagraph(ringing.note);
        }
        ImGui::EndChild();
    } else {
        const float bottom = ImGui::GetCursorPosY() + ImGui::GetContentRegionAvail().y;
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), bottom - Pixels(27)));
    }
    if (Primary("停止提醒")) {
        StopAlarm();
    }
}

bool Render() {
    if (app.resizeTarget) {
        app.resizeTarget = false;
        app.context->OMSetRenderTargets(0, nullptr, nullptr);
        app.target.Reset();
        if (FAILED(app.swap->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0)) || !CreateTarget()) {
            return false;
        }
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    StyleUi();
    ImGui::GetStyle().FontScaleDpi = Pixels(1);
    ImGui::NewFrame();
    app.picker.timeBounds.fill({});
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("MinimalAlarm", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (app.ringingId) {
        DrawAlarm();
    } else if (app.firstRun) {
        DrawSetup();
    } else if (app.view == View::Manager) {
        DrawManager();
    } else if (app.view == View::History) {
        DrawHistory();
    } else if (app.view == View::Sizes) {
        DrawSizes();
    } else {
        DrawClock();
    }
    ImGui::End();
    ImGui::Render();

    constexpr float background[] = {0.094f, 0.094f, 0.094f, 1};
    auto* target = app.target.Get();
    app.context->OMSetRenderTargets(1, &target, nullptr);
    app.context->ClearRenderTargetView(target, background);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    return SUCCEEDED(app.swap->Present(1, 0));
}

int Run(HINSTANCE instance, bool background) {
    app.firstRun = ReadSetting(L"SetupComplete") != 1;
    app.startWithWindows = StartupEnabled();
    app.uiSize = alarm::ReadSize(ReadSetting(L"UiSize", static_cast<std::uint64_t>(alarm::kDefaultUiSize)));
    auto records = LoadRecords();
    if (!records) {
        MessageBoxW(nullptr, L"无法读取已保存的闹钟。原有数据已保留。", L"闹钟", MB_OK | MB_ICONERROR);
        return 1;
    }
    app.records = std::move(*records);
    app.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    app.icon = LoadIconW(instance, MAKEINTRESOURCEW(101));

    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hIcon = app.icon;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassW(&windowClass)) {
        return 1;
    }

    app.window = CreateWindowExW(0, kWindowClass, L"闹钟", WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 320, 185, nullptr, nullptr, instance, nullptr);
    if (!app.window) {
        return 1;
    }
    app.dpi = GetDpiForWindow(app.window);
    const BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(app.window, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(app.window, 19, &dark, sizeof(dark));
    }
    FitWindow(true);
    if (!CreateGraphics(D3D_DRIVER_TYPE_HARDWARE) && !CreateGraphics(D3D_DRIVER_TYPE_WARP)) {
        MessageBoxW(app.window, L"无法初始化 Direct3D 11。", L"闹钟", MB_OK | MB_ICONERROR);
        DestroyWindow(app.window);
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    const bool font = LoadFont();
    const bool win32 = font && ImGui_ImplWin32_Init(app.window);
    const bool graphics = win32 && ImGui_ImplDX11_Init(app.device.Get(), app.context.Get());
    int result = 1;
    if (graphics && SetTimer(app.window, kAlarmTimer, 200, nullptr)) {
        AddTray();
        if (!background || app.firstRun || !app.tray) {
            RevealWindow();
        }
        CheckAlarm();

        result = 0;
        for (;;) {
            MSG message{};
            bool quit = false;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_QUIT) {
                    quit = true;
                    break;
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if (quit) {
                break;
            }

            const bool visible = IsWindowVisible(app.window) && !IsIconic(app.window);
            if (visible && !Render()) {
                app.context->OMSetRenderTargets(0, nullptr, nullptr);
                app.target.Reset();
                app.swap.Reset();
                ImGui_ImplDX11_Shutdown();
                if ((!CreateGraphics(D3D_DRIVER_TYPE_HARDWARE) && !CreateGraphics(D3D_DRIVER_TYPE_WARP)) ||
                    !ImGui_ImplDX11_Init(app.device.Get(), app.context.Get())) {
                    MessageBoxW(app.window, L"显示设备已停止工作。", L"闹钟", MB_OK | MB_ICONERROR);
                    result = 1;
                    break;
                }
            }
            MsgWaitForMultipleObjectsEx(0, nullptr, visible ? 33 : INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
    } else {
        MessageBoxW(app.window, font ? L"无法初始化闹钟。" : L"缺少 Windows 中文系统字体。",
                    L"闹钟", MB_OK | MB_ICONERROR);
    }

    if (ImGui::GetIO().BackendRendererUserData) {
        ImGui_ImplDX11_Shutdown();
    }
    if (win32) {
        ImGui_ImplWin32_Shutdown();
    }
    ImGui::DestroyContext();
    if (IsWindow(app.window)) {
        DestroyWindow(app.window);
    }
    return result;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR args, int) {
    HANDLE singleton = CreateMutexW(nullptr, FALSE, L"Local\\MinimalAlarm.1");
    if (!singleton) {
        return 1;
    }
    const bool background = std::wcscmp(args, L"--startup") == 0;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!background) {
            if (const HWND window = FindWindowW(kWindowClass, nullptr)) {
                PostMessageW(window, kOpenMessage, 0, 0);
            }
        }
        CloseHandle(singleton);
        return 0;
    }
    const int result = Run(instance, background);
    CloseHandle(singleton);
    return result;
}
