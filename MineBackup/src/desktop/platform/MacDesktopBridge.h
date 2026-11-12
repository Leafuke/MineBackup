#pragma once

#include "DesktopServices.h"

#include <filesystem>
#include <string>
#include <functional>
#include <cstdint>
#include <chrono>

void MacPrepareLaunchObservation();
bool MacLaunchedAtLogin();
void MacPumpDesktopBridge();
void MacRefreshDesktopBridge();
void MacShutdownDesktopBridge();
void MacRecordLaunchEvent(std::uint32_t eventId, std::uint32_t launchKind);
enum class MacNotificationAuthorization { NotDetermined, Denied, Authorized, Failed };
// Injection seam for noninteractive tests; production leaves these empty.
struct MacNotificationBackend {
    using Completion = std::function<void(MacNotificationAuthorization)>;
    std::function<void(Completion)> query;
    std::function<void(Completion)> authorize;
    std::function<void(const std::wstring&, const std::wstring&)> deliver;
    std::function<std::chrono::steady_clock::time_point()> now;
};
void MacInstallNotificationBackendForTests(MacNotificationBackend backend);

[[nodiscard]] DesktopPathResult MacSelectFile();
[[nodiscard]] DesktopPathResult MacSelectFolder();
[[nodiscard]] DesktopPathResult MacSelectSaveFile(const std::wstring& defaultFileName,
                                                  const std::wstring& filter);

[[nodiscard]] CapabilityStatus MacOpenUri(const std::wstring& uri);
[[nodiscard]] CapabilityStatus MacOpenFolder(const std::filesystem::path& folder);
[[nodiscard]] CapabilityStatus MacRevealInFolder(const std::filesystem::path& folder,
                                                 const std::filesystem::path& item);
[[nodiscard]] CapabilityStatus MacNotificationCapability();
[[nodiscard]] CapabilityStatus MacNotify(const std::wstring& title, const std::wstring& message);
[[nodiscard]] CapabilityStatus MacAutostartCapability();
[[nodiscard]] CapabilityStatus MacSetAutostart(bool enabled);
[[nodiscard]] CapabilityStatus MacOpenAutostartSettings();
[[nodiscard]] CapabilityStatus MacActivateApplication();

void MacShowAlert(const std::string& title, const std::string& message, int iconType);
[[nodiscard]] bool MacConfirmAlert(const std::string& title, const std::string& message);
