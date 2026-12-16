// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#ifdef _WIN32

#include <QString>

class QWidget;

namespace LosslessScalingWin {

struct Status {
    QString exe_path;
    bool using_custom_path = false;
    bool custom_path_missing = false;
    bool is_running = false;
    bool auto_scale_enabled = false;
};

/// Inspects Lossless Scaling availability, running state, and AutoScale config for Azahar.
Status QueryStatus(const QString& custom_path = {});

/// Resolves LosslessScaling.exe from custom_path, Steam registry, or libraryfolders.vdf.
QString LocateExecutable(const QString& custom_path = {});

/// Returns true if LosslessScaling.exe is currently running.
bool IsRunning();

/// Returns true if LosslessScaling.exe currently has a visible scaling overlay window active.
bool IsScalingActive();

/// Returns true if %LOCALAPPDATA%\Lossless Scaling\Settings.xml has AutoScale=true for azahar.exe.
bool IsAutoScaleEnabledForAzahar();

/// Launches LosslessScaling.exe minimized (without stealing focus) if not already running.
/// Returns true if a new process was started (caller should allow startup settle time),
/// or false if it was already running or could not be launched.
bool LaunchIfNeeded(const QString& custom_path = {});

/// Sends the default Lossless Scaling toggle hotkey (Ctrl+Alt+S) via Win32 SendInput.
/// If target_window is non-null, brings it to the foreground first.
bool SendToggleHotkey(QWidget* target_window = nullptr);

/// Activates Lossless Scaling on target_window only if scaling is not already active and
/// target_window is visible, enabled (not modal-blocked), and in the foreground.
bool ActivateOnWindow(QWidget* target_window);

/// If Lossless Scaling is currently active, sends the toggle hotkey to deactivate it and waits
/// briefly (up to wait_timeout_ms) for the overlay window to close.
/// Returns true if scaling was active and deactivation was requested.
bool DeactivateIfActive(int wait_timeout_ms = 350);

} // namespace LosslessScalingWin

#endif // _WIN32
