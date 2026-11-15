#include "NativePath.h"
#include "DesktopFeatures.h"
#include "text_to_text.h"
#include "i18n.h"
#include "NativeDesktopServices.h"

#include "DesktopPlatform.h"
#include "DesktopIntegrationState.h"
#include "DesktopRestart.h"
#include "AppPaths.h"
#include "TaskCoordinator.h"
#ifdef __linux__
#include "LinuxDesktopPortal.h"
#elif defined(__APPLE__)
#include "MacDesktopBridge.h"
#endif

#include <GLFW/glfw3.h>
#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#include <shellapi.h>
#include <shlobj.h>
#endif

#include <cstdlib>
#include <cctype>
#include <map>
#include <set>
#include <utility>
#include <vector>

using namespace std;
namespace fs = NativeFs;

namespace {

CapabilityStatus InvalidArgument(const wchar_t* subject) {
    return CapabilityStatus::Failed(wstring(subject) + L" must not be empty.");
}

#ifdef _WIN32
CapabilityStatus ConfigureWindowsAutostart(const fs::path& executablePath, bool enabled) {
    if (executablePath.empty()) return InvalidArgument(L"The application path");

    HKEY key = nullptr;
    const auto openStatus = RegCreateKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr,
        &key, nullptr);
    if (openStatus != ERROR_SUCCESS) {
        return CapabilityStatus::Failed(
            L"MineBackup could not open the current-user startup registry key (error "
            + to_wstring(openStatus) + L").");
    }

    DWORD existingType = REG_NONE;
    DWORD existingBytes = 0;
    LSTATUS queryStatus = RegQueryValueExW(key, L"MineBackup", nullptr,
        &existingType, nullptr, &existingBytes);
    bool existingValue = queryStatus == ERROR_SUCCESS;
    wstring existingCommand;
    if (existingValue) {
        vector<wchar_t> value(existingBytes / sizeof(wchar_t) + 1, L'\0');
        queryStatus = RegQueryValueExW(key, L"MineBackup", nullptr,
            &existingType, reinterpret_cast<BYTE*>(value.data()), &existingBytes);
        if (queryStatus != ERROR_SUCCESS) {
            RegCloseKey(key);
            return CapabilityStatus::Failed(
                L"MineBackup could not read its existing startup entry (error "
                + to_wstring(queryStatus) + L").");
        }
        const size_t characterCount = existingBytes / sizeof(wchar_t);
        existingCommand.assign(value.data(), characterCount);
        while (!existingCommand.empty() && existingCommand.back() == L'\0') {
            existingCommand.pop_back();
        }
    }
    else if (queryStatus != ERROR_FILE_NOT_FOUND) {
        RegCloseKey(key);
        return CapabilityStatus::Failed(
            L"MineBackup could not inspect its existing startup entry (error "
            + to_wstring(queryStatus) + L").");
    }

    vector<wstring> legacyValues;
    DWORD index = 0;
    for (;;) {
        wchar_t valueName[16384] = {};
        DWORD valueNameLength = static_cast<DWORD>(size(valueName));
        const auto enumStatus = RegEnumValueW(key, index, valueName, &valueNameLength,
            nullptr, nullptr, nullptr, nullptr);
        if (enumStatus == ERROR_NO_MORE_ITEMS) break;
        if (enumStatus != ERROR_SUCCESS) {
            RegCloseKey(key);
            return CapabilityStatus::Failed(
                L"MineBackup could not inspect existing startup entries (error "
                + to_wstring(enumStatus) + L").");
        }
        const wstring name(valueName, valueNameLength);
        if (name.rfind(L"MineBackup_AutoTask_", 0) == 0) legacyValues.push_back(name);
        ++index;
    }

    for (const auto& name : legacyValues) {
        const auto deleteStatus = RegDeleteValueW(key, name.c_str());
        if (deleteStatus != ERROR_SUCCESS && deleteStatus != ERROR_FILE_NOT_FOUND) {
            RegCloseKey(key);
            return CapabilityStatus::Failed(
                L"MineBackup could not remove a legacy startup entry (error "
                + to_wstring(deleteStatus) + L").");
        }
    }

    LSTATUS writeStatus = ERROR_SUCCESS;
    wstring diagnostic;
    if (enabled) {
        // --autostart 是 GUI 登录启动的内部标记；特殊任务由 CLI 的
        // Job 由外部调度器调用 CLI；GUI 登录启动项不携带任务配置。
        const wstring command = L"\"" + executablePath.wstring() + L"\" --autostart";
        const bool unchanged = existingValue && existingType == REG_SZ
            && existingCommand.size() == command.size()
            && _wcsicmp(existingCommand.c_str(), command.c_str()) == 0;
        if (!unchanged) {
            writeStatus = RegSetValueExW(key, L"MineBackup", 0, REG_SZ,
                reinterpret_cast<const BYTE*>(command.c_str()),
                static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
            diagnostic = existingValue
                ? L"MineBackup repaired its current-user startup entry after the application path or arguments changed."
                : L"MineBackup created its current-user startup entry.";
        }
    }
    else {
        if (existingValue) {
            writeStatus = RegDeleteValueW(key, L"MineBackup");
            if (writeStatus == ERROR_FILE_NOT_FOUND) writeStatus = ERROR_SUCCESS;
            if (writeStatus == ERROR_SUCCESS) {
                diagnostic = L"MineBackup removed its obsolete current-user startup entry.";
            }
        }
    }
    RegCloseKey(key);
    if (writeStatus != ERROR_SUCCESS) {
        return CapabilityStatus::Failed(
            L"MineBackup could not update its startup entry (error "
            + to_wstring(writeStatus) + L").");
    }
    if (!legacyValues.empty()) {
        if (!diagnostic.empty()) diagnostic += L" ";
        diagnostic += L"Legacy per-task startup entries were removed.";
    }
    return CapabilityStatus::Ready(std::move(diagnostic));
}
#endif

class NativeDesktopServices final : public DesktopServices {
public:
    explicit NativeDesktopServices(NativeDesktopContext context) : context_(std::move(context)), policy_(context_.interactionStateFile) {
        cached_ = ReadCapabilities();
        if(!policy_.Diagnostic().empty())PostDesktopNotice({L"MineBackup",policy_.Diagnostic()});
    }

    ~NativeDesktopServices() override {
        Shutdown();
        if (trayVisible_) ::RemoveTrayIcon();
        for (const auto& [hotkeyId, key] : registeredHotkeys_) {
            (void)key;
#ifdef _WIN32
            ::UnregisterHotKey(static_cast<HWND>(context_.messageWindow), hotkeyId);
#else
            ::UnregisterHotkeys(hotkeyId);
#endif
        }
        registeredHotkeys_.clear();
#ifdef __linux__
        ShutdownLinuxDesktopPortal();
#endif
    }

    PlatformCapabilities Capabilities() const override { return cached_; }
    PlatformCapabilities ReadCapabilities() const {
        PlatformCapabilities result;
#ifdef _WIN32
        result.fileDialogs = CapabilityStatus::Ready();
        result.openUri = CapabilityStatus::Ready();
        result.notifications =
            context_.messageWindow
                ? CapabilityStatus::Ready(L"Notifications use the native Windows tray balloon service.")
                : CapabilityStatus::Failed(L"The Windows notification message window is unavailable.");
        result.tray = context_.messageWindow && context_.nativeInstance
                          ? CapabilityStatus::Ready()
                          : CapabilityStatus::Failed(L"The Windows tray message window is unavailable.");
        result.globalHotkeys =
            context_.messageWindow
                ? CapabilityStatus::Ready()
                : CapabilityStatus::Failed(L"The Windows hotkey message window is unavailable.");
        result.autostart = context_.autostartAllowed
                               ? CapabilityStatus::Ready()
                               : CapabilityStatus::Unavailable(
                                     L"Autostart is unavailable for an explicit --data-dir profile because "
                                     L"the startup entry intentionally contains only --autostart.");
#elif defined(__APPLE__)
        result.fileDialogs =
            CapabilityStatus::Ready(L"File dialogs use native NSOpenPanel and NSSavePanel services.");
        result.openUri = CapabilityStatus::Ready(L"Links and files use the native NSWorkspace service.");
        result.notifications = MacNotificationCapability();
        result.tray = CapabilityStatus::Ready(L"The menu-bar item uses NSStatusItem.");
        result.globalHotkeys =
            CapabilityStatus::Ready(L"Global hotkeys use the isolated macOS EventHotKey bridge.");
        result.autostart =
            context_.autostartAllowed
                ? MacAutostartCapability()
                : CapabilityStatus::Unavailable(L"Autostart is unavailable for an explicit --data-dir "
                                                L"profile because the login item opens the default profile.");
#else
#ifdef MB_HAVE_GTK
        result.fileDialogs = CapabilityStatus::Ready(
            L"File dialogs use GtkFileChooserNative and the desktop portal when required.");
#else
        result.fileDialogs =
            CapabilityStatus::Unavailable(L"This build does not include GTK3 native file-dialog support.");
#endif
        result.openUri = ProbeLinuxPortalInterface("org.freedesktop.portal.OpenURI");
        result.notifications = ProbeLinuxPortalInterface("org.freedesktop.portal.Notification");
#ifdef MB_HAVE_APPINDICATOR
        result.tray = ProbeLinuxStatusNotifierHost();
#else
        result.tray =
            CapabilityStatus::Unavailable(L"This build does not include Ayatana AppIndicator support.");
#endif
        if (!context_.appWindow) {
            result.globalHotkeys =
                CapabilityStatus::Unavailable(L"The GLFW desktop backend has not been selected yet.");
        } else if (glfwGetPlatform() == GLFW_PLATFORM_X11) {
            result.globalHotkeys =
                CapabilityStatus::Ready(L"Global hotkeys use the X11 backend selected by GLFW.");
        } else if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) {
            result.globalHotkeys = !LinuxPortalActualTriggers().empty()
                                       ? CapabilityStatus::Ready(
                                             L"See the individual shortcut bindings for actual availability.")
                                   : portalHotkeyStatus_.diagnostic.empty()
                                       ? ProbeLinuxPortalInterface("org.freedesktop.portal.GlobalShortcuts")
                                       : portalHotkeyStatus_;
        } else {
            result.globalHotkeys = CapabilityStatus::Unavailable(
                L"Global hotkeys are unavailable on the selected GLFW backend.");
        }
        result.autostart = context_.autostartAllowed && !LinuxAutostart::EntryPath().empty()
            ? linuxAutostartStatus_ : CapabilityStatus::Unavailable(L"Login startup requires a default or portable Profile and an absolute XDG directory.");
#endif
        result.windowActivation =
            context_.appWindow
                ? CapabilityStatus::Ready()
                : CapabilityStatus::Unavailable(L"The application window has not been created yet.");
        return result;
    }

    void Shutdown() override {
        if (!*alive_)
            return;
        recordDenial_ = false;
        DesktopServices::Shutdown();
        restart_.reset();
        if (restartGate_) {
            TaskCoordinator::Instance().CancelRestart();
            restartGate_ = false;
        }
#ifdef __linux__
        ShutdownLinuxDesktopPortal();
#elif defined(__APPLE__)
        MacShutdownDesktopBridge();
#endif
        *alive_ = false;
    }

    bool TrayPresent() const override {
#ifdef _WIN32
        return trayVisible_ && ::IsTrayIconPresent();
#elif defined(__linux__)
        return trayVisible_ && ProbeLinuxStatusNotifierHost().IsAvailable();
#else
        return trayVisible_;
#endif
    }
    void RefreshCapabilities() override {
#ifdef __linux__
        RefreshLinuxDesktopPortal();
#elif defined(__APPLE__)
        MacRefreshDesktopBridge();
#endif
    }

    void Pump(bool visible, bool onboarding) override {
        if (!*alive_)
            return;
        visible_ = visible;
        onboarding_ = onboarding;
#ifdef __linux__
        PumpLinuxDesktopPortal();
        if (lastPortalGeneration_ != LinuxDesktopPortalGeneration()) {
            lastPortalGeneration_ = LinuxDesktopPortalGeneration();
            automaticAttempted_ = false;
        }
        const bool trayChanged = lastTrayGeneration_ != LinuxDesktopTrayGeneration();
        lastTrayGeneration_ = LinuxDesktopTrayGeneration();
        const bool available =
            ProbeLinuxPortalInterface("org.freedesktop.portal.GlobalShortcuts").IsAvailable();
        const auto effective = LinuxPortalActualTriggers();
        if (!lastPortalTriggers_.empty() && effective.empty())
            automaticAttempted_ = false;
        lastPortalTriggers_ = effective;
        if (!available && portalWasAvailable_)
            automaticAttempted_ = false;
        portalWasAvailable_ = available;
        if ((trayChanged || !ProbeLinuxStatusNotifierHost().IsAvailable()) && trayVisible_) {
            ::RemoveTrayIcon();
            trayVisible_ = false;
        }
#elif defined(__APPLE__)
        MacPumpDesktopBridge();
#endif
        cached_ = ReadCapabilities();
        if (restart_) {
            wstring error;
            auto progress = restart_->Poll(error);
            if (progress == RestartProgress::Ready) {
                const bool committed = restart_->Commit(error);
                CompleteRequest(restartRequest_,
                                committed ? CapabilityStatus::Ready() : CapabilityStatus::Failed(error));
                restart_.reset();
                if (!committed) {
                    TaskCoordinator::Instance().CancelRestart();
                    restartGate_ = false;
                }
            } else if (progress == RestartProgress::Failed) {
                CompleteRequest(restartRequest_, CapabilityStatus::Failed(error));
                restart_.reset();
                TaskCoordinator::Instance().CancelRestart();
                restartGate_ = false;
            }
        }
        const auto now = chrono::steady_clock::now();
        if (!TrayPresent() && now >= trayRetry_) {
            trayRetry_ = now + chrono::seconds(1);
            (void)SetTrayVisible(true);
        }
#ifdef __linux__
        if (context_.appWindow && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND && visible && !onboarding &&
            available && !automaticAttempted_ && !HasPendingHotkeys() && !desiredBindings_.empty())
            (void)BeginConfigureHotkeys(desiredBindings_, false);
#endif
    }

    DesktopRequestId BeginOpenUri(const wstring& uri) override {
#ifdef __linux__
        const auto id = NewRequest(DesktopOperationKind::OpenUri);
        BeginLinuxPortalUri(id, uri,
                            [this, id, life = weak_ptr<bool>(alive_)](CapabilityStatus status, bool cancel) {
                                if (auto alive = life.lock(); alive && *alive)
                                    CompleteRequest(id, std::move(status), {}, cancel);
                            });
        return id;
#else
        return DesktopServices::BeginOpenUri(uri);
#endif
    }
    DesktopRequestId BeginRestart(const function<bool()>& save) override {
#ifdef _WIN32
        auto id = NewRequest(DesktopOperationKind::Restart);
        if (restart_ || !TaskCoordinator::Instance().TryBeginRestart()) {
            CompleteRequest(
                id, CapabilityStatus::Failed(
                        L"A business operation is running or queued. Retry restart after it finishes."));
            return id;
        }
        restartGate_ = true;
        auto fail = [&](wstring error) {
            TaskCoordinator::Instance().CancelRestart();
            restartGate_ = false;
            restart_.reset();
            CompleteRequest(id, CapabilityStatus::Failed(std::move(error)));
            return id;
        };
        try {
            if (!save || !save())
                return fail(L"Settings could not be saved. The current instance remains open.");
        } catch (...) {
            return fail(L"Settings saving failed unexpectedly. The current instance remains open.");
        }
        const auto& paths = GetAppPaths();
        vector<wstring> arguments;
        if (paths.mode == AppPathMode::Explicit) {
            arguments.push_back(L"--data-dir");
            arguments.push_back(paths.configRoot.parent_path().wstring());
        }
        if (!visible_)
            arguments.push_back(L"--silent-startup");
        restart_ = make_unique<DesktopRestart>();
        wstring error;
        if (!restart_->Start(context_.executablePath, arguments, paths, error))
            return fail(std::move(error));
        restartRequest_ = id;
        return id;
#else
        return DesktopServices::BeginRestart(save);
#endif
    }
    DesktopRequestId BeginOpenFolder(const fs::path& path) override {
#ifdef __linux__
        return BeginPath(path, false);
#else
        return DesktopServices::BeginOpenFolder(path);
#endif
    }
    DesktopRequestId BeginRevealInFolder(const fs::path& folder, const fs::path& item) override {
#ifdef __linux__
        return BeginPath(item.empty() ? folder : item, true);
#else
        return DesktopServices::BeginRevealInFolder(folder, item);
#endif
    }
    DesktopRequestId BeginPath(const fs::path& path, bool reveal) {
        const auto id = NewRequest(reveal ? DesktopOperationKind::Reveal : DesktopOperationKind::OpenFolder);
#ifdef __linux__
        BeginLinuxPortalPath(id, path, reveal,
                             [this, id, life = weak_ptr<bool>(alive_)](CapabilityStatus status, bool cancel) {
                                 if (auto alive = life.lock(); alive && *alive)
                                     CompleteRequest(id, std::move(status), {}, cancel);
                             });
#endif
        return id;
    }
    DesktopRequestId BeginConfigureHotkeys(const vector<GlobalHotkeyBinding>& bindings,
                                           bool manual) override {
        desiredBindings_ = bindings;
#ifdef __linux__
        if (context_.appWindow && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) {
            if (!visible_ || onboarding_)
                return 0;
            if (!manual && (!portalWasAvailable_ || automaticAttempted_))
                return 0;
            if (hotkeyRequest_) {
                recordDenial_ = false;
                CancelRequest(hotkeyRequest_);
                recordDenial_ = true;
            }
            automaticAttempted_ = true;
            vector<LinuxPortalShortcutBinding> requested;
            for (const auto& b : bindings)
                if (manual || policy_.AllowsAutomatic(b.hotkeyId)) {
                    string trigger = "CTRL+ALT+";
                    trigger.push_back(static_cast<char>(tolower(static_cast<unsigned char>(b.key))));
                    requested.push_back(
                        {b.hotkeyId, b.hotkeyId == 1 ? "backup" : "restore", b.description, trigger});
                }
            if (requested.empty())
                return 0;
            const auto id = NewRequest(DesktopOperationKind::Hotkeys);
            hotkeyRequest_ = id;
            BeginLinuxPortalShortcuts(
                id, requested,
                [](int key) {
                    if (key == 1)
                        TriggerHotkeyBackup();
                    else if (key == 2)
                        TriggerHotkeyRestore();
                },
                [this, id, requested, life = weak_ptr<bool>(alive_)](LinuxPortalShortcutResult result) {
                    if (auto alive = life.lock(); !alive || !*alive)
                        return;
                    vector<int> granted, denied;
                    for (const auto& binding : requested) {
                        if (result.actualTriggers.contains(binding.hotkeyId))
                            granted.push_back(binding.hotkeyId);
                        else if (recordDenial_ && (result.denied || result.status.IsAvailable()))
                            denied.push_back(binding.hotkeyId);
                    }
                    if (!granted.empty())
                        policy_.Granted(granted);
                    if (!denied.empty())
                        policy_.Suppress(denied);
                    if (!policy_.Diagnostic().empty())
                        PostDesktopNotice({L"MineBackup", policy_.Diagnostic()});
                    portalHotkeyStatus_ = result.status;
                    if (hotkeyRequest_ == id)
                        hotkeyRequest_ = 0;
                    CompleteRequest(id, result.status, std::move(result.actualTriggers), result.cancelled);
                });
            return id;
        }
#endif
        return DesktopServices::BeginConfigureHotkeys(bindings, manual);
    }
    void CancelRequest(DesktopRequestId id) override {
        if (restart_ && restartRequest_ == id) {
            restart_.reset();
            TaskCoordinator::Instance().CancelRestart();
            restartGate_ = false;
        }
#ifdef __linux__
        CancelLinuxPortalRequest(id);
#endif
        DesktopServices::CancelRequest(id);
        if (hotkeyRequest_ == id)
            hotkeyRequest_ = 0;
    }
    vector<DesktopHotkeyState> HotkeyStates() const override {
        vector<DesktopHotkeyState> result;
        map<int, wstring> effective;
#ifdef __linux__
        if (context_.appWindow && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND)
            effective = LinuxPortalActualTriggers();
        else
#endif
            for (const auto& [id, key] : registeredHotkeys_)
                effective[id] = L"Ctrl+Alt+" + wstring(1, static_cast<wchar_t>(key));
        for (const auto& binding : desiredBindings_) {
            auto status =
                effective.contains(binding.hotkeyId)
                    ? CapabilityStatus::Ready()
                    : CapabilityStatus::PermissionRequired(
                          policy_.Diagnostic().empty() ? L"Not active; retry authorization is available."
                                                       : policy_.Diagnostic());
            result.push_back({binding.hotkeyId, std::move(status), effective[binding.hotkeyId]});
        }
        return result;
    }

    void SetNativeWindow(void* nativeWindow) override {
        context_.appWindow = nativeWindow;
        cached_ = ReadCapabilities();
    }

    DesktopPathResult ReportSelection(DesktopPathResult result) {
        if (!result.cancelled && !result.status.IsAvailable())
            PostDesktopNotice({L"MineBackup", result.status.diagnostic});
        return result;
    }
    DesktopPathResult SelectFile() override {
#ifdef _WIN32
        return ReportSelection(SelectWindowsPathDialog(
            WindowsPathDialog::File, {},
            context_.appWindow ? glfwGetWin32Window(static_cast<GLFWwindow*>(context_.appWindow)) : nullptr));
#elif defined(__APPLE__)
        return ReportSelection(MacSelectFile());
#else
        return ReportSelection(SelectLinuxPathDialog(LinuxPathDialog::File));
#endif
    }
    DesktopPathResult SelectFolder() override {
#ifdef _WIN32
        return ReportSelection(SelectWindowsPathDialog(
            WindowsPathDialog::Folder, {},
            context_.appWindow ? glfwGetWin32Window(static_cast<GLFWwindow*>(context_.appWindow)) : nullptr));
#elif defined(__APPLE__)
        return ReportSelection(MacSelectFolder());
#else
        return ReportSelection(SelectLinuxPathDialog(LinuxPathDialog::Folder));
#endif
    }
    DesktopPathResult SelectSaveFile(const SaveFileOptions& requested) override {
        auto options=requested;
        for(;;) {
            DesktopPathResult selected;
#ifdef _WIN32
            selected=SelectWindowsPathDialog(WindowsPathDialog::Save,options.defaultName,
                static_cast<HWND>(context_.messageWindow),&options);
#elif defined(__APPLE__)
            selected=MacSelectSaveFile(options);
#else
            selected=SelectLinuxPathDialog(LinuxPathDialog::Save,options.defaultName,&options);
#endif
            if(selected.cancelled || !selected.status.IsAvailable()) return ReportSelection(selected);
            auto finalPath=selected.path;wstring error;
            if(!ValidateSavePath(options,finalPath,error)) {
                options.defaultName=selected.path.filename().wstring();
                if(ConfirmMessageBox("MineBackup",wstring_to_utf8(error)+"\n"+L("SAVE_RETRY"))) continue;
                return {CapabilityStatus::Ready(),{},true};
            }
            if(finalPath!=selected.path && NativeFs::exists(finalPath)
                && !ConfirmMessageBox("MineBackup",L("SAVE_OVERWRITE"))) return {CapabilityStatus::Ready(),{},true};
            selected.path=finalPath;return selected;
        }
    }

    CapabilityStatus OpenUri(const wstring& uri) override {
        const auto status = Capabilities().openUri;
        if (!status.IsAvailable()) return status;
        if (uri.empty()) return InvalidArgument(L"The URI");
#ifdef __linux__
        return CapabilityStatus::Failed(L"Use the asynchronous desktop request interface.");
#elif defined(__APPLE__)
        return MacOpenUri(uri);
#else
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr,L"open",uri.c_str(),nullptr,nullptr,SW_SHOWNORMAL))>32
            ?status:CapabilityStatus::Failed(L"Windows could not open the requested URI.");
#endif
    }

    CapabilityStatus OpenFolder(const fs::path& folder) override {
        const auto status = Capabilities().openUri;
        if (!status.IsAvailable()) return status;
        if (folder.empty()) return InvalidArgument(L"The folder path");
#ifdef __linux__
        return CapabilityStatus::Failed(L"Use the asynchronous desktop request interface.");
#elif defined(__APPLE__)
        return MacOpenFolder(folder);
#else
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr,L"open",NativePath::Logical(folder).c_str(),nullptr,nullptr,SW_SHOWNORMAL))>32
            ?status:CapabilityStatus::Failed(L"The shell could not open this folder. File I/O and shell path support may differ.");
#endif
    }

    CapabilityStatus RevealInFolder(const fs::path& folder, const fs::path& item) override {
        const auto status = Capabilities().openUri;
        if (!status.IsAvailable()) return status;
        if (folder.empty()) return InvalidArgument(L"The folder path");
#if defined(__linux__)
        return CapabilityStatus::Failed(L"Use the asynchronous desktop request interface.");
#elif defined(_WIN32)
        PIDLIST_ABSOLUTE id=nullptr;
        const auto selected=item.empty()?folder:item;
        HRESULT result=SHParseDisplayName(NativePath::Logical(selected).c_str(),nullptr,&id,0,nullptr);
        if(SUCCEEDED(result))result=SHOpenFolderAndSelectItems(id,0,nullptr,0);
        if(id)CoTaskMemFree(id);
        return SUCCEEDED(result)?status:CapabilityStatus::Failed(L"The shell could not reveal this path.");
#elif defined(__APPLE__)
        return MacRevealInFolder(folder, item);
#else
        ::OpenFolderWithFocus(folder.wstring(), item.wstring());
#endif
        return status;
    }

    CapabilityStatus Notify(const wstring& title, const wstring& message) override {
#ifdef __linux__
        return NotifyWithLinuxPortal(title, message);
#elif defined(__APPLE__)
        return MacNotify(title, message);
#elif defined(_WIN32)
        const auto status = Capabilities().notifications;
        if (!status.IsAvailable()) return status;
        if (title.empty() || message.empty()) {
            return CapabilityStatus::Failed(
                L"Notification title and message must not be empty.");
        }
        return ::ShowTrayNotification(title, message)
            ? status
            : CapabilityStatus::Failed(
                L"Windows could not display the tray notification. Ensure the tray icon is available.");
#else
        (void)title;
        (void)message;
        return Capabilities().notifications;
#endif
    }

    CapabilityStatus SetTrayVisible(bool visible) override {
        const auto status = Capabilities().tray;
        if (!visible) {
            if (!trayVisible_) return status;
            ::RemoveTrayIcon();
            trayVisible_ = false;
            return CapabilityStatus::Ready();
        }
        if (!status.IsAvailable()) return status;
        if (TrayPresent()) return status;
#ifdef _WIN32
        if (!::CreateTrayIcon(static_cast<HWND>(context_.messageWindow),
                static_cast<HINSTANCE>(context_.nativeInstance))) {
            return CapabilityStatus::Failed(
                L"The native Windows tray icon could not be created.");
        }
#elif defined(__APPLE__)
        if (!::CreateTrayIcon()) {
            return CapabilityStatus::Failed(
                L"The native macOS menu-bar item could not be created.");
        }
#else
        if (!::CreateTrayIcon()) {
            return CapabilityStatus::Failed(
                L"Ayatana AppIndicator could not initialize in this desktop session.");
        }
#endif
        trayVisible_ = true;
        return status;
    }

    CapabilityStatus ConfigureGlobalHotkeys(
        const vector<GlobalHotkeyBinding>& bindings) override {
        set<int> hotkeyIds;
        set<int> keys;
        for (const auto& binding : bindings) {
            if (binding.hotkeyId <= 0 || binding.key <= 0) {
                return CapabilityStatus::Failed(
                    L"Every global hotkey must have a valid identifier and key code.");
            }
            if (!hotkeyIds.insert(binding.hotkeyId).second) {
                return CapabilityStatus::Failed(
                    L"Global hotkey identifiers must be unique.");
            }
            if (!keys.insert(binding.key).second) {
                return CapabilityStatus::Failed(
                    L"Each action must use a different global hotkey.");
            }
        }
#ifdef __linux__
        if (context_.appWindow && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND)
            return CapabilityStatus::Failed(L"Use the asynchronous shortcut request interface.");
#endif

        const auto status = Capabilities().globalHotkeys;
        if (!bindings.empty() && !status.IsAvailable()) return status;

        return ApplyDesktopHotkeys(registeredHotkeys_, bindings,
            [this](int id, int key) {
#ifdef _WIN32
                return ::RegisterHotKey(static_cast<HWND>(context_.messageWindow), id,
                    MOD_ALT | MOD_CONTROL, static_cast<UINT>(key)) != FALSE;
#elif defined(__linux__) || defined(__APPLE__)
                return ::RegisterHotkeys(id, key);
#else
                return false;
#endif
            }, [this](int id) {
#ifdef _WIN32
                ::UnregisterHotKey(static_cast<HWND>(context_.messageWindow), id);
#else
                ::UnregisterHotkeys(id);
#endif
            });
    }

    CapabilityStatus SetAutostart(bool enabled) override {
#ifdef __APPLE__
        if (!context_.autostartAllowed) return Capabilities().autostart;
        return MacSetAutostart(enabled);
#else
        const auto status = Capabilities().autostart;
        if (status.state==CapabilityState::Unavailable) return status;
#ifdef _WIN32
        return ConfigureWindowsAutostart(context_.executablePath, enabled);
#else
        auto result=LinuxAutostart::Update(LinuxAutostart::EntryPath(),LinuxAutostart::Executable(context_.executablePath),enabled,true);
        linuxAutostartStatus_=result;cached_.autostart=result;return result;
#endif
#endif
    }

    CapabilityStatus ReconcileAutostart(bool enabled) override {
#ifdef __linux__
        if(!context_.autostartAllowed) return Capabilities().autostart;
        auto result=LinuxAutostart::Update(LinuxAutostart::EntryPath(),LinuxAutostart::Executable(context_.executablePath),enabled,false);
        linuxAutostartStatus_=result;cached_.autostart=result;return result;
#else
        return SetAutostart(enabled);
#endif
    }
    CapabilityStatus OpenAutostartSettings() override {
#ifdef __APPLE__
        return MacOpenAutostartSettings();
#else
        return CapabilityStatus::Unavailable(
            L"This platform does not provide a separate autostart settings entry.");
#endif
    }

    CapabilityStatus ActivateWindow() override {
        const auto status = Capabilities().windowActivation;
        if (!status.IsAvailable())
            return status;
#ifdef __APPLE__
        const auto activation = MacActivateApplication();
        if (!activation.IsAvailable())
            return activation;
#endif
        auto* window = static_cast<GLFWwindow*>(context_.appWindow);
        glfwShowWindow(window);
        glfwRestoreWindow(window);
        glfwFocusWindow(window);
        glfwPostEmptyEvent();
        return status;
    }

    CapabilityStatus RestartApplication() override {
#ifdef _WIN32
        return CapabilityStatus::Failed(L"Use the coordinated restart request interface.");
#elif defined(__APPLE__)
        ::ReStartApplication();
        return CapabilityStatus::PermissionRequired(
            L"Close and reopen MineBackup to finish switching modes.");
#else
        return CapabilityStatus::Unavailable(
            L"Automatic application restart is not available on this desktop.");
#endif
    }

  private:
    CapabilityStatus linuxAutostartStatus_=CapabilityStatus::Ready();
    NativeDesktopContext context_;
    DesktopIntegrationState policy_;
    PlatformCapabilities cached_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    std::vector<GlobalHotkeyBinding> desiredBindings_;
    DesktopRequestId hotkeyRequest_ = 0;
    bool visible_ = false, onboarding_ = false, automaticAttempted_ = false, portalWasAvailable_ = false;
    std::unique_ptr<DesktopRestart> restart_;
    DesktopRequestId restartRequest_ = 0;
    bool restartGate_ = false;
    bool recordDenial_ = true;
    std::chrono::steady_clock::time_point trayRetry_{};

    bool trayVisible_ = false;
    map<int, int> registeredHotkeys_;
    CapabilityStatus portalHotkeyStatus_;
    std::map<int, std::wstring> lastPortalTriggers_;
    std::uint64_t lastPortalGeneration_ = 0, lastTrayGeneration_ = 0;
};

} // namespace

shared_ptr<DesktopServices> CreateNativeDesktopServices(NativeDesktopContext context) {
    return make_shared<NativeDesktopServices>(std::move(context));
}
