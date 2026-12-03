#include "NativePath.h"
#include "DesktopServices.h"

#include <mutex>
#include <atomic>
#include <utility>

using namespace std;

namespace {

class UnavailableDesktopServices final : public DesktopServices {
  public:
    PlatformCapabilities Capabilities() const override {
        const auto unavailable =
            CapabilityStatus::Unavailable(L"The native desktop service has not been initialized.");
        return {unavailable, unavailable, unavailable, unavailable, unavailable, unavailable, unavailable};
    }

    void SetNativeWindow(void*) override {}

    DesktopPathResult SelectFile() override { return UnavailablePath(); }
    DesktopPathResult SelectFolder() override { return UnavailablePath(); }
    DesktopPathResult SelectSaveFile(const SaveFileOptions&) override { return UnavailablePath(); }
    CapabilityStatus OpenUri(const wstring&) override { return Unavailable(); }
    CapabilityStatus OpenFolder(const NativeFs::path&) override { return Unavailable(); }
    CapabilityStatus RevealInFolder(const NativeFs::path&, const NativeFs::path&) override {
        return Unavailable();
    }
    CapabilityStatus Notify(const wstring&, const wstring&) override { return Unavailable(); }
    CapabilityStatus SetTrayVisible(bool) override { return Unavailable(); }
    CapabilityStatus ConfigureGlobalHotkeys(const vector<GlobalHotkeyBinding>&) override {
        return Unavailable();
    }
    CapabilityStatus SetAutostart(bool) override { return Unavailable(); }
    CapabilityStatus OpenAutostartSettings() override { return Unavailable(); }
    CapabilityStatus ActivateWindow() override { return Unavailable(); }
    CapabilityStatus RestartApplication() override { return Unavailable(); }

  private:
    static CapabilityStatus Unavailable() {
        return CapabilityStatus::Unavailable(L"The native desktop service has not been initialized.");
    }
    static DesktopPathResult UnavailablePath() { return {Unavailable(), {}, false}; }
};

mutex g_servicesMutex;
shared_ptr<DesktopServices> g_services = make_shared<UnavailableDesktopServices>();
vector<DesktopNotice> g_notices;

} // namespace

void PostDesktopNotice(DesktopNotice notice) {
    lock_guard lock(g_servicesMutex);
    if (g_notices.size() == 16)
        g_notices.erase(g_notices.begin());
    g_notices.push_back(std::move(notice));
}
vector<DesktopNotice> PollDesktopNotices() {
    lock_guard lock(g_servicesMutex);
    vector<DesktopNotice> result;
    result.swap(g_notices);
    return result;
}

CapabilityStatus CapabilityStatus::Ready(wstring diagnostic) {
    return {CapabilityState::Available, std::move(diagnostic)};
}

CapabilityStatus CapabilityStatus::Unavailable(wstring diagnostic) {
    return {CapabilityState::Unavailable, std::move(diagnostic)};
}

CapabilityStatus CapabilityStatus::PermissionRequired(wstring diagnostic) {
    return {CapabilityState::PermissionRequired, std::move(diagnostic)};
}

CapabilityStatus CapabilityStatus::Failed(wstring diagnostic) {
    return {CapabilityState::Failed, std::move(diagnostic)};
}

shared_ptr<DesktopServices> GetDesktopServices() {
    lock_guard lock(g_servicesMutex);
    return g_services;
}

void InstallDesktopServices(shared_ptr<DesktopServices> services) {
    auto replacement = services ? std::move(services) : make_shared<UnavailableDesktopServices>();
    {
        lock_guard lock(g_servicesMutex);
        g_services.swap(replacement);
    } // Destroy the old backend outside the registry lock: shutdown may post diagnostics.
}

void ResetDesktopServices() { InstallDesktopServices(nullptr); }

bool CanHideToTray(const PlatformCapabilities& capabilities) noexcept {
    return capabilities.tray.IsAvailable();
}

DesktopRequestId DesktopServices::NewRequest(DesktopOperationKind kind) {
    const auto id = ++nextRequest_;
    pendingRequests_[id] = {id, kind, DesktopRequestState::Pending, {}, {}, generation_};
    return id;
}
DesktopServices::DesktopServices() {
    static atomic<uint64_t> generations{0};
    generation_ = ++generations;
}
void DesktopServices::CompleteRequest(DesktopRequestId id, CapabilityStatus status,
                                      map<int, wstring> triggers, bool cancelled) {
    auto found = pendingRequests_.find(id);
    if (found == pendingRequests_.end())
        return; // cancelled or stale callback
    auto result = std::move(found->second);
    pendingRequests_.erase(found);
    result.state = cancelled ? DesktopRequestState::Cancelled : DesktopRequestState::Completed;
    result.status = std::move(status);
    result.actualTriggers = std::move(triggers);
    completedRequests_.push_back(std::move(result));
}
DesktopRequestId DesktopServices::BeginOpenUri(const wstring& uri) {
    auto id = NewRequest(DesktopOperationKind::OpenUri);
    CompleteRequest(id, OpenUri(uri));
    return id;
}
DesktopRequestId DesktopServices::BeginOpenFolder(const NativeFs::path& path) {
    auto id = NewRequest(DesktopOperationKind::OpenFolder);
    CompleteRequest(id, OpenFolder(path));
    return id;
}
DesktopRequestId DesktopServices::BeginRevealInFolder(const NativeFs::path& folder,
                                                      const NativeFs::path& item) {
    auto id = NewRequest(DesktopOperationKind::Reveal);
    CompleteRequest(id, RevealInFolder(folder, item));
    return id;
}
DesktopRequestId DesktopServices::BeginConfigureHotkeys(const vector<GlobalHotkeyBinding>& bindings, bool) {
    auto id = NewRequest(DesktopOperationKind::Hotkeys);
    auto status = ConfigureGlobalHotkeys(bindings);
    map<int, wstring> actual;
    for (const auto& binding : HotkeyStates())
        if (binding.status.IsAvailable())
            actual[binding.id] = binding.trigger;
    CompleteRequest(id, std::move(status), std::move(actual));
    return id;
}
CapabilityStatus DesktopServices::EnsureTrayReachable() {
    auto status = SetTrayVisible(true);
    if (status.IsAvailable() && !TrayPresent())
        return CapabilityStatus::Failed(L"The tray service did not create a reachable icon.");
    return status;
}
DesktopRequestId DesktopServices::BeginRestart(const function<bool()>&) {
    auto id = NewRequest(DesktopOperationKind::Restart);
    CompleteRequest(id, RestartApplication());
    return id;
}
void DesktopServices::CancelRequest(DesktopRequestId id) {
    CompleteRequest(id, CapabilityStatus::PermissionRequired(L"The desktop request was cancelled."), {},
                    true);
}
void DesktopServices::Shutdown() {
    while (!pendingRequests_.empty())
        CancelRequest(pendingRequests_.begin()->first);
}
vector<DesktopOperationResult> DesktopServices::PollOperations() {
    vector<DesktopOperationResult> result;
    result.swap(completedRequests_);
    return result;
}
bool DesktopServices::HasPendingHotkeys() const {
    for (const auto& [id, operation] : pendingRequests_)
        if (operation.kind == DesktopOperationKind::Hotkeys)
            return true;
    return false;
}
DesktopRequestId DesktopServices::PendingHotkeyRequest() const {
    for (const auto& [id, operation] : pendingRequests_)
        if (operation.kind == DesktopOperationKind::Hotkeys)
            return id;
    return 0;
}
