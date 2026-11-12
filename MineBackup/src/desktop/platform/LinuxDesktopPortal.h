#pragma once

#include "DesktopServices.h"

#include <functional>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

struct LinuxPortalShortcutBinding {
    int hotkeyId = 0;
    std::string shortcutId;
    std::wstring description;
    std::string preferredTrigger;
};

struct LinuxPortalShortcutResult {
    CapabilityStatus status;
    std::map<int, std::wstring> actualTriggers;
    bool denied = false;
    bool cancelled = false;
};

[[nodiscard]] CapabilityStatus ProbeLinuxPortalInterface(const char* interfaceName);
[[nodiscard]] CapabilityStatus ProbeLinuxStatusNotifierHost();
using LinuxPortalCompletion = std::function<void(CapabilityStatus, bool)>;
void PumpLinuxDesktopPortal();
void RefreshLinuxDesktopPortal();
std::uint64_t LinuxDesktopPortalGeneration();
std::uint64_t LinuxDesktopTrayGeneration();
bool LinuxDesktopTrayProbePending();
void BeginLinuxPortalUri(DesktopRequestId id, const std::wstring& uri, LinuxPortalCompletion done);
void BeginLinuxPortalPath(DesktopRequestId id, const std::filesystem::path& path, bool reveal, LinuxPortalCompletion done);
void CancelLinuxPortalRequest(DesktopRequestId id);
[[nodiscard]] CapabilityStatus NotifyWithLinuxPortal(
    const std::wstring& title, const std::wstring& message);
void BeginLinuxPortalShortcuts(DesktopRequestId id,
    const std::vector<LinuxPortalShortcutBinding>& bindings,
    std::function<void(int)> activatedCallback,
    std::function<void(LinuxPortalShortcutResult)> done);
std::map<int, std::wstring> LinuxPortalActualTriggers();
void ShutdownLinuxDesktopPortal();
