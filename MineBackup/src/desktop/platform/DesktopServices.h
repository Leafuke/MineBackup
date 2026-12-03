#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <functional>

enum class CapabilityState { Available, Unavailable, PermissionRequired, Failed };

struct CapabilityStatus {
    CapabilityState state = CapabilityState::Unavailable;
    std::wstring diagnostic;

    [[nodiscard]] bool IsAvailable() const noexcept { return state == CapabilityState::Available; }

    static CapabilityStatus Ready(std::wstring diagnostic = {});
    static CapabilityStatus Unavailable(std::wstring diagnostic);
    static CapabilityStatus PermissionRequired(std::wstring diagnostic);
    static CapabilityStatus Failed(std::wstring diagnostic);
};

struct PlatformCapabilities {
    CapabilityStatus fileDialogs;
    CapabilityStatus openUri;
    CapabilityStatus notifications;
    CapabilityStatus tray;
    CapabilityStatus globalHotkeys;
    CapabilityStatus autostart;
    CapabilityStatus windowActivation;
};

struct DesktopPathResult {
    CapabilityStatus status;
    std::filesystem::path path;
    bool cancelled = false;
};
struct SaveFileType { std::wstring label; std::vector<std::wstring> extensions; };
struct SaveFileOptions {
    std::wstring defaultName;
    std::vector<SaveFileType> types;
    std::wstring defaultExtension;
};
bool ValidateSavePath(const SaveFileOptions&, std::filesystem::path&, std::wstring& error);

struct GlobalHotkeyBinding {
    int hotkeyId = 0;
    int key = 0;
    std::wstring description;
};

using DesktopRequestId = std::uint64_t;
enum class DesktopOperationKind { OpenUri, OpenFolder, Reveal, Hotkeys, Restart };
enum class DesktopRequestState { Pending, Completed, Cancelled };
struct DesktopOperationResult {
    DesktopRequestId id = 0;
    DesktopOperationKind kind = DesktopOperationKind::OpenUri;
    DesktopRequestState state = DesktopRequestState::Pending;
    CapabilityStatus status;
    std::map<int, std::wstring> actualTriggers;
    std::uint64_t serviceGeneration = 0;
};
struct DesktopHotkeyState {
    int id = 0;
    CapabilityStatus status;
    std::wstring trigger;
};
struct DesktopNotice {
    std::wstring title, message;
};
void PostDesktopNotice(DesktopNotice notice);
std::vector<DesktopNotice> PollDesktopNotices();

class DesktopServices {
  public:
    DesktopServices();
    virtual ~DesktopServices() = default;

    [[nodiscard]] virtual PlatformCapabilities Capabilities() const = 0;
    virtual void SetNativeWindow(void* nativeWindow) = 0;
    virtual void Pump(bool windowVisible, bool onboarding = false) {}
    virtual void Shutdown();
    virtual void RefreshCapabilities() {}
    virtual DesktopRequestId BeginOpenUri(const std::wstring& uri);
    virtual DesktopRequestId BeginOpenFolder(const std::filesystem::path& folder);
    virtual DesktopRequestId BeginRevealInFolder(const std::filesystem::path& folder,
                                                 const std::filesystem::path& item);
    virtual DesktopRequestId BeginConfigureHotkeys(const std::vector<GlobalHotkeyBinding>& bindings,
                                                   bool manual = true);
    virtual DesktopRequestId BeginRestart(const std::function<bool()>& save);
    virtual void CancelRequest(DesktopRequestId id);
    virtual std::vector<DesktopHotkeyState> HotkeyStates() const { return {}; }
    virtual bool TrayPresent() const { return false; }
    CapabilityStatus EnsureTrayReachable();
    std::vector<DesktopOperationResult> PollOperations();
    bool HasPendingHotkeys() const;
    DesktopRequestId PendingHotkeyRequest() const;

    [[nodiscard]] virtual DesktopPathResult SelectFile() = 0;
    [[nodiscard]] virtual DesktopPathResult SelectFolder() = 0;
    [[nodiscard]] virtual DesktopPathResult SelectSaveFile(const SaveFileOptions& options) = 0;
    [[nodiscard]] virtual CapabilityStatus OpenUri(const std::wstring& uri) = 0;
    [[nodiscard]] virtual CapabilityStatus OpenFolder(const std::filesystem::path& folder) = 0;
    [[nodiscard]] virtual CapabilityStatus RevealInFolder(const std::filesystem::path& folder,
                                                          const std::filesystem::path& item) = 0;
    [[nodiscard]] virtual CapabilityStatus Notify(const std::wstring& title, const std::wstring& message) = 0;
    [[nodiscard]] virtual CapabilityStatus SetTrayVisible(bool visible) = 0;
    [[nodiscard]] virtual CapabilityStatus
    ConfigureGlobalHotkeys(const std::vector<GlobalHotkeyBinding>& bindings) = 0;
    [[nodiscard]] virtual CapabilityStatus SetAutostart(bool enabled) = 0;
    virtual CapabilityStatus ReconcileAutostart(bool enabled) { return SetAutostart(enabled); }
    [[nodiscard]] virtual CapabilityStatus OpenAutostartSettings() = 0;
    [[nodiscard]] virtual CapabilityStatus ActivateWindow() = 0;
    [[nodiscard]] virtual CapabilityStatus RestartApplication() = 0;

  protected:
    DesktopRequestId NewRequest(DesktopOperationKind kind);
    void CompleteRequest(DesktopRequestId id, CapabilityStatus status,
                         std::map<int, std::wstring> triggers = {}, bool cancelled = false);

  private:
    DesktopRequestId nextRequest_ = 0;
    std::uint64_t generation_ = 0;
    std::map<DesktopRequestId, DesktopOperationResult> pendingRequests_;
    std::vector<DesktopOperationResult> completedRequests_;
};

// The registry always owns a service instance. Before the native desktop layer is
// installed, callers receive an honest unavailable implementation instead of null.
[[nodiscard]] std::shared_ptr<DesktopServices> GetDesktopServices();
void InstallDesktopServices(std::shared_ptr<DesktopServices> services);
void ResetDesktopServices();

[[nodiscard]] bool CanHideToTray(const PlatformCapabilities& capabilities) noexcept;
