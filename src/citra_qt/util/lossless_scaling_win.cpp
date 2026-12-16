// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#ifdef _WIN32

#include "citra_qt/util/lossless_scaling_win.h"

#include <array>
#include <cwchar>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <QStringList>
#include <QTextStream>
#include <QWidget>
#include <QXmlStreamReader>

#include "common/logging/log.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

namespace LosslessScalingWin {

namespace {

void AppendUniquePath(QStringList& list, const QString& path) {
    if (path.isEmpty()) {
        return;
    }
    const QString cleaned = QDir::cleanPath(path);
    for (const QString& existing : list) {
        if (existing.compare(cleaned, Qt::CaseInsensitive) == 0) {
            return;
        }
    }
    list.append(cleaned);
}

void CollectLibrariesFromVdf(const QString& vdf_path, QStringList& libraries) {
    QFile file(vdf_path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return;
    }
    static const QRegularExpression path_regex(QStringLiteral("\"path\"\\s+\"([^\"]+)\""));
    QTextStream stream(&file);
    while (!stream.atEnd()) {
        const QString line = stream.readLine();
        const QRegularExpressionMatch match = path_regex.match(line);
        if (match.hasMatch()) {
            QString lib_path = match.captured(1);
            lib_path.replace(QStringLiteral("\\\\"), QStringLiteral("/"));
            AppendUniquePath(libraries, lib_path);
        }
    }
}

std::vector<DWORD> FindLosslessScalingPids() {
    std::vector<DWORD> pids;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return pids;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, L"LosslessScaling.exe") == 0) {
                pids.push_back(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return pids;
}

bool IsIgnoredHelperClass(const wchar_t* class_name) {
    if (class_name[0] == L'\0') {
        return true;
    }
    // WPF GUI windows (main settings UI, menus, tooltips) always use HwndWrapper[...].
    if (_wcsnicmp(class_name, L"HwndWrapper", 11) == 0) {
        return true;
    }
    // Standard Win32 dialog/tooltip/IME/GDI+ helper classes are not the DirectX scaling overlay.
    static constexpr std::array<const wchar_t*, 6> ignored_classes = {
        L"#32770",
        L"IME",
        L"MSCTFIME UI",
        L"CiceroUIWndFrame",
        L"GDI+ Hook Window Class",
        L"tooltips_class32",
    };
    for (const wchar_t* ignored : ignored_classes) {
        if (_wcsicmp(class_name, ignored) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

QString LocateExecutable(const QString& custom_path) {
    const QString trimmed = custom_path.trimmed();
    if (!trimmed.isEmpty()) {
        if (QFileInfo::exists(trimmed)) {
            return QDir::toNativeSeparators(trimmed);
        }
        return {};
    }

    QStringList steam_roots;

    // Check Steam install path from Windows registry.
    const QSettings steam_reg(QStringLiteral("HKEY_CURRENT_USER\\Software\\Valve\\Steam"),
                              QSettings::NativeFormat);
    const QString reg_steam_path = steam_reg.value(QStringLiteral("SteamPath")).toString();
    AppendUniquePath(steam_roots, reg_steam_path);

    // Common fallback locations.
    const QStringList common_roots = {
        QStringLiteral("C:/Program Files (x86)/Steam"),
        QStringLiteral("C:/Program Files/Steam"),
        QStringLiteral("D:/SteamLibrary"),
        QStringLiteral("D:/Steam"),
        QStringLiteral("E:/SteamLibrary"),
        QStringLiteral("I:/SteamLibrary"),
        QStringLiteral("I:/Steam"),
    };
    for (const QString& root : common_roots) {
        AppendUniquePath(steam_roots, root);
    }

    // Parse Steam libraryfolders.vdf from discovered Steam installs.
    QStringList library_roots = steam_roots;
    for (const QString& root : steam_roots) {
        const QString vdf_path =
            QDir(root).filePath(QStringLiteral("steamapps/libraryfolders.vdf"));
        if (QFileInfo::exists(vdf_path)) {
            CollectLibrariesFromVdf(vdf_path, library_roots);
        }
    }

    for (const QString& lib : library_roots) {
        const QString candidate = QDir(lib).filePath(
            QStringLiteral("steamapps/common/Lossless Scaling/LosslessScaling.exe"));
        if (QFileInfo::exists(candidate)) {
            return QDir::toNativeSeparators(candidate);
        }
    }

    return {};
}

bool IsRunning() {
    return !FindLosslessScalingPids().empty();
}

bool IsScalingActive() {
    const std::vector<DWORD> pids = FindLosslessScalingPids();
    if (pids.empty()) {
        return false;
    }

    struct EnumContext {
        const std::vector<DWORD>* pids;
        bool overlay_found = false;
    };

    EnumContext ctx{&pids, false};
    EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* context = reinterpret_cast<EnumContext*>(lparam);
            DWORD window_pid = 0;
            GetWindowThreadProcessId(hwnd, &window_pid);

            bool matches_pid = false;
            for (DWORD pid : *context->pids) {
                if (window_pid == pid) {
                    matches_pid = true;
                    break;
                }
            }
            if (!matches_pid) {
                return TRUE;
            }

            if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
                return TRUE;
            }

            RECT rect{};
            if (!GetWindowRect(hwnd, &rect)) {
                return TRUE;
            }
            const int width = rect.right - rect.left;
            const int height = rect.bottom - rect.top;
            if (width < 100 || height < 100) {
                return TRUE;
            }

            wchar_t class_name[256]{};
            GetClassNameW(hwnd, class_name, static_cast<int>(std::size(class_name)));
            if (IsIgnoredHelperClass(class_name)) {
                return TRUE;
            }

            context->overlay_found = true;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return ctx.overlay_found;
}

bool IsAutoScaleEnabledForAzahar() {
    const QString local_app_data = qEnvironmentVariable("LOCALAPPDATA");
    if (local_app_data.isEmpty()) {
        return false;
    }

    const QString settings_path =
        QDir(local_app_data).filePath(QStringLiteral("Lossless Scaling/Settings.xml"));
    QFile file(settings_path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }

    const QString app_exe_name =
        QFileInfo(QCoreApplication::applicationFilePath()).fileName().toLower();
    const QString azahar_default = QStringLiteral("azahar.exe");

    QXmlStreamReader xml(&file);
    bool in_profile = false;
    bool path_matches = false;
    bool auto_scale = false;

    while (!xml.atEnd()) {
        const auto token = xml.readNext();
        if (token == QXmlStreamReader::StartElement) {
            const QString name = xml.name().toString();
            if (name == QStringLiteral("Profile")) {
                in_profile = true;
                path_matches = false;
                auto_scale = false;
            } else if (in_profile && name == QStringLiteral("Path")) {
                const QString value = xml.readElementText().trimmed().toLower();
                if (!value.isEmpty() &&
                    (value.contains(azahar_default) ||
                     (!app_exe_name.isEmpty() && value.contains(app_exe_name)))) {
                    path_matches = true;
                }
            } else if (in_profile && name == QStringLiteral("AutoScale")) {
                const QString value = xml.readElementText().trimmed();
                auto_scale = (value.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0);
            }
        } else if (token == QXmlStreamReader::EndElement &&
                   xml.name().toString() == QStringLiteral("Profile")) {
            if (path_matches && auto_scale) {
                return true;
            }
            in_profile = false;
        }
    }

    return false;
}

Status QueryStatus(const QString& custom_path) {
    Status status;
    const QString trimmed = custom_path.trimmed();
    status.using_custom_path = !trimmed.isEmpty();
    status.exe_path = LocateExecutable(trimmed);
    status.custom_path_missing = status.using_custom_path && status.exe_path.isEmpty();
    status.is_running = IsRunning();
    status.auto_scale_enabled = IsAutoScaleEnabledForAzahar();
    return status;
}

bool LaunchIfNeeded(const QString& custom_path) {
    if (IsRunning()) {
        LOG_INFO(Frontend, "Lossless Scaling is already running");
        return false;
    }

    const QString exe_path = LocateExecutable(custom_path);
    if (!exe_path.isEmpty()) {
        const std::wstring exe_wide = exe_path.toStdWString();
        const std::wstring dir_wide =
            QDir::toNativeSeparators(QFileInfo(exe_path).absolutePath()).toStdWString();
        const HINSTANCE result = ShellExecuteW(nullptr, L"open", exe_wide.c_str(), nullptr,
                                               dir_wide.c_str(), SW_SHOWMINNOACTIVE);
        if (reinterpret_cast<INT_PTR>(result) > 32) {
            LOG_INFO(Frontend, "Launched Lossless Scaling minimized: {}", exe_path.toStdString());
            return true;
        }
        LOG_WARNING(Frontend, "Failed to launch Lossless Scaling from {}", exe_path.toStdString());
        return false;
    }

    // Fallback to Steam URI when no explicit custom path was provided.
    if (custom_path.trimmed().isEmpty()) {
        const HINSTANCE result = ShellExecuteW(nullptr, L"open", L"steam://rungameid/993090",
                                               nullptr, nullptr, SW_SHOWMINNOACTIVE);
        if (reinterpret_cast<INT_PTR>(result) > 32) {
            LOG_INFO(Frontend, "Launched Lossless Scaling via Steam (steam://rungameid/993090)");
            return true;
        }
        LOG_WARNING(Frontend, "Failed to launch Lossless Scaling via Steam URI");
    }

    return false;
}

bool SendToggleHotkey(QWidget* target_window) {
    if (!IsRunning()) {
        LOG_WARNING(Frontend,
                    "Skipped Lossless Scaling hotkey: LosslessScaling.exe is not running");
        return false;
    }

    if (target_window != nullptr) {
        target_window->raise();
        target_window->activateWindow();
        if (HWND hwnd = reinterpret_cast<HWND>(target_window->winId()); hwnd != nullptr) {
            SetForegroundWindow(hwnd);
        }
    }

    // Default Lossless Scaling toggle hotkey: Ctrl + Alt + S.
    std::array<INPUT, 6> inputs{};
    const auto make_key = [](WORD vk, DWORD flags) {
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = vk;
        input.ki.dwFlags = flags;
        return input;
    };

    inputs[0] = make_key(VK_CONTROL, 0);
    inputs[1] = make_key(VK_MENU, 0);
    inputs[2] = make_key('S', 0);
    inputs[3] = make_key('S', KEYEVENTF_KEYUP);
    inputs[4] = make_key(VK_MENU, KEYEVENTF_KEYUP);
    inputs[5] = make_key(VK_CONTROL, KEYEVENTF_KEYUP);

    const UINT sent =
        SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    if (sent != inputs.size()) {
        LOG_WARNING(Frontend, "SendInput sent {}/{} events for Lossless Scaling hotkey", sent,
                    inputs.size());
        return false;
    }

    LOG_INFO(Frontend, "Sent Lossless Scaling toggle hotkey (Ctrl+Alt+S)");
    return true;
}

bool ActivateOnWindow(QWidget* target_window) {
    if (!IsRunning()) {
        LOG_WARNING(Frontend,
                    "Skipped Lossless Scaling activation: LosslessScaling.exe is not running");
        return false;
    }

    if (IsScalingActive()) {
        LOG_INFO(Frontend, "Lossless Scaling overlay is already active; skipping activation");
        return true;
    }

    if (target_window == nullptr) {
        return false;
    }

    QWidget* top_level = target_window->window();
    if (top_level == nullptr || !top_level->isVisible()) {
        return false;
    }

    HWND target_hwnd = reinterpret_cast<HWND>(top_level->winId());
    if (target_hwnd == nullptr || !IsWindowVisible(target_hwnd) || IsIconic(target_hwnd) ||
        !IsWindowEnabled(target_hwnd)) {
        LOG_INFO(Frontend,
                 "Skipped Lossless Scaling activation: target window is hidden, minimized, or "
                 "blocked by a modal dialog");
        return false;
    }

    top_level->raise();
    top_level->activateWindow();
    SetForegroundWindow(target_hwnd);

    // Ensure the game window actually owns foreground focus before firing the hotkey so
    // Lossless Scaling cannot latch onto a modal dialog or another application.
    HWND foreground_hwnd = GetForegroundWindow();
    if (foreground_hwnd != target_hwnd && GetAncestor(foreground_hwnd, GA_ROOT) != target_hwnd) {
        LOG_INFO(Frontend,
                 "Skipped Lossless Scaling activation: target window did not acquire foreground");
        return false;
    }

    return SendToggleHotkey(nullptr);
}

bool DeactivateIfActive(int wait_timeout_ms) {
    if (!IsScalingActive()) {
        return false;
    }

    LOG_INFO(Frontend, "Lossless Scaling overlay is active; deactivating");
    if (!SendToggleHotkey(nullptr)) {
        return false;
    }

    constexpr int poll_interval_ms = 15;
    int waited_ms = 0;
    while (waited_ms < wait_timeout_ms && IsScalingActive()) {
        Sleep(poll_interval_ms);
        waited_ms += poll_interval_ms;
    }

    if (IsScalingActive()) {
        LOG_WARNING(Frontend,
                    "Lossless Scaling overlay still visible after {} ms deactivate wait",
                    waited_ms);
    } else {
        LOG_INFO(Frontend, "Lossless Scaling overlay deactivated in {} ms", waited_ms);
    }
    return true;
}

} // namespace LosslessScalingWin

#endif // _WIN32
