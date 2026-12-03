#include "MacDesktopBridge.h"
#include "DesktopIntegrationState.h"
#include "Logging.h"
#import <Carbon/Carbon.h>

#include "i18n.h"
#include "text_to_text.h"

#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <CoreFoundation/CoreFoundation.h>
#import <ServiceManagement/ServiceManagement.h>
#import <UserNotifications/UserNotifications.h>

#include <mutex>

using namespace std;
namespace fs = std::filesystem;

@interface MBNotificationDelegate : NSObject <UNUserNotificationCenterDelegate>
@end

@implementation MBNotificationDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
       willPresentNotification:(UNNotification*)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions options))completionHandler {
    (void)center;
    (void)notification;
    completionHandler(UNNotificationPresentationOptionBanner
        | UNNotificationPresentationOptionList
        | UNNotificationPresentationOptionSound);
}
@end

namespace {
MacNotificationBackend g_notificationBackend;
bool g_injectedNotificationBackend = false;
bool g_bridgeStopped = false;
uint64_t g_bridgeGeneration = 1;

NotificationQueue::Clock::time_point NotificationNow() {
    return g_injectedNotificationBackend && g_notificationBackend.now
        ? g_notificationBackend.now() : NotificationQueue::Clock::now();
}

NSString* NativeString(const wstring& value) {
    const string utf8 = wstring_to_utf8(value);
    return [[NSString alloc] initWithBytes:utf8.data()
        length:utf8.size() encoding:NSUTF8StringEncoding];
}

NSString* NativeString(const string& value) {
    return [[NSString alloc] initWithBytes:value.data()
        length:value.size() encoding:NSUTF8StringEncoding];
}

NSString* NativePath(const fs::path& value) {
    const string& native = value.native();
    return [[NSString alloc] initWithBytes:native.data()
        length:native.size() encoding:NSUTF8StringEncoding];
}

fs::path FileSystemPath(NSString* value) {
    if (!value) return {};
    const char* native = value.fileSystemRepresentation;
    return native ? fs::path(native) : fs::path();
}

wstring WideString(NSString* value) {
    return value ? utf8_to_wstring(value.UTF8String ?: "") : wstring();
}

bool IsPackagedApplication() {
    if (g_injectedNotificationBackend) return true;
    NSBundle* bundle = [NSBundle mainBundle];
    return bundle.bundleIdentifier.length > 0
        && [bundle.bundlePath.pathExtension caseInsensitiveCompare:@"app"] == NSOrderedSame;
}

bool IsInApplicationsFolder() {
    NSString* bundlePath = [[NSBundle mainBundle].bundlePath stringByStandardizingPath];
    NSString* userApplications = [NSHomeDirectory()
        stringByAppendingPathComponent:@"Applications"].stringByStandardizingPath;
    return [bundlePath hasPrefix:@"/Applications/"]
        || [bundlePath isEqualToString:@"/Applications"]
        || [bundlePath hasPrefix:[userApplications stringByAppendingString:@"/"]]
        || [bundlePath isEqualToString:userApplications];
}

wstring NativeError(NSError* error, const wchar_t* fallback) {
    if (!error) return fallback;
    const wstring detail = WideString(error.localizedDescription);
    return detail.empty() ? wstring(fallback) : detail;
}

template <typename Function>
auto OnMainThread(Function&& function) -> decltype(function()) {
    using Result = decltype(function());
    if ([NSThread isMainThread]) return function();
    __block Result result{};
    dispatch_sync(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            result = function();
        }
    });
    return result;
}

DesktopPathResult OpenPanel(bool folders) {
    return OnMainThread([folders]() {
        @autoreleasepool {
            [NSApplication sharedApplication];
            NSOpenPanel* panel = [NSOpenPanel openPanel];
            panel.canChooseFiles = folders ? NO : YES;
            panel.canChooseDirectories = folders ? YES : NO;
            panel.allowsMultipleSelection = NO;
            panel.resolvesAliases = YES;
            panel.canCreateDirectories = folders ? YES : NO;
            panel.title = NativeString(folders
                ? L("DIALOG_SELECT_FOLDER_TITLE") : L("DIALOG_SELECT_FILE_TITLE"));
            panel.message = NativeString(folders
                ? L("DIALOG_SELECT_FOLDER_MESSAGE") : L("DIALOG_SELECT_FILE_MESSAGE"));
            panel.prompt = NativeString(L("BUTTON_SELECT"));
            [NSApp activateIgnoringOtherApps:YES];
            if ([panel runModal] != NSModalResponseOK || panel.URL == nil) {
                return DesktopPathResult{CapabilityStatus::Ready(), {}, true};
            }
            return DesktopPathResult{CapabilityStatus::Ready(
                L"The selection was provided by the native macOS Open Panel."),
                FileSystemPath(panel.URL.path), false};
        }
    });
}

enum class NotificationState { Unknown, Querying, NotDetermined, Authorized, Denied, Failed };

mutex g_notificationMutex;
NotificationState g_notificationState = NotificationState::Unknown;
wstring g_notificationDiagnostic;

id<UNUserNotificationCenterDelegate> g_notificationDelegate = nil;

void SetNotificationState(NotificationState state, wstring diagnostic = {}) {
    lock_guard lock(g_notificationMutex);
    g_notificationState = state;
    g_notificationDiagnostic = std::move(diagnostic);
}

void InstallNotificationDelegate() {
    const auto generation = g_bridgeGeneration;
    void (^install)(void) = ^{
      if (g_bridgeStopped || generation != g_bridgeGeneration)
          return;
      if (!g_notificationDelegate) {
          g_notificationDelegate = [[MBNotificationDelegate alloc] init];
          [UNUserNotificationCenter currentNotificationCenter].delegate = g_notificationDelegate;
      }
    };
    if ([NSThread isMainThread])
        install();
    else
        dispatch_async(dispatch_get_main_queue(), install);
}

void ApplyNotificationSettings(UNNotificationSettings* settings) {
    switch (settings.authorizationStatus) {
    case UNAuthorizationStatusAuthorized:
    case UNAuthorizationStatusProvisional:
        SetNotificationState(NotificationState::Authorized, L"Native macOS notifications are authorized.");
        break;
    case UNAuthorizationStatusDenied:
        SetNotificationState(NotificationState::Denied,
                             L"Notifications are disabled for MineBackup in System Settings.");
        break;
    case UNAuthorizationStatusNotDetermined:
        SetNotificationState(NotificationState::NotDetermined,
                             L"macOS will request notification permission when MineBackup first needs it.");
        break;
    default:
        SetNotificationState(NotificationState::Failed,
                             L"macOS returned an unknown notification authorization state.");
        break;
    }
}

id g_launchObserver = nil;
id g_activeObserver = nil;
bool g_launchedAtLogin = false;
bool g_notificationQuerying = false;
bool g_notificationDirty = true;
bool g_authorizationPending = false;
bool g_authorizeOnDemand = false;
NotificationQueue g_pendingNotifications;
void QueueNotification(const wstring& title, const wstring& message);
void ApplyInjectedNotificationState(MacNotificationAuthorization state) {
    SetNotificationState(state == MacNotificationAuthorization::Authorized ? NotificationState::Authorized
                         : state == MacNotificationAuthorization::Denied   ? NotificationState::Denied
                         : state == MacNotificationAuthorization::NotDetermined
                             ? NotificationState::NotDetermined
                             : NotificationState::Failed);
}
void DeliverPendingNotifications() {
    if (g_notificationState == NotificationState::Authorized) {
        for (const auto& item : g_pendingNotifications.Take(NotificationNow()))
            QueueNotification(item.title, item.message);
        g_authorizeOnDemand = false;
    } else if (g_notificationState == NotificationState::Denied ||
               g_notificationState == NotificationState::Failed) {
        g_pendingNotifications.Clear();
        g_authorizeOnDemand = false;
    } else if (g_notificationState == NotificationState::NotDetermined && g_authorizeOnDemand &&
               !g_authorizationPending) {
        g_authorizationPending = true;
        const auto generation = g_bridgeGeneration;
        if (g_injectedNotificationBackend && g_notificationBackend.authorize) {
            g_notificationBackend.authorize([generation](MacNotificationAuthorization state) {
                dispatch_async(dispatch_get_main_queue(), ^{
                  if (g_bridgeStopped || generation != g_bridgeGeneration)
                      return;
                  g_authorizationPending = false;
                  ApplyInjectedNotificationState(state);
                  DeliverPendingNotifications();
                });
            });
            return;
        }
        [[UNUserNotificationCenter currentNotificationCenter]
            requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound)
                          completionHandler:^(BOOL granted, NSError* error) {
                            dispatch_async(dispatch_get_main_queue(), ^{
                              if (g_bridgeStopped || generation != g_bridgeGeneration)
                                  return;
                              g_authorizationPending = false;
                              SetNotificationState(
                                  error     ? NotificationState::Failed
                                  : granted ? NotificationState::Authorized
                                            : NotificationState::Denied,
                                  error     ? NativeError(error, L"Notification authorization failed.")
                                  : granted ? L"Native notifications are authorized."
                                            : L"Notification permission was denied.");
                              DeliverPendingNotifications();
                            });
                          }];
    }
}
void RefreshNotificationSettings() {
    if (g_bridgeStopped || g_notificationQuerying || g_authorizationPending || !g_notificationDirty || !IsPackagedApplication())
        return;
    g_notificationDirty = false;
    g_notificationQuerying = true;
    const auto generation = g_bridgeGeneration;
    if (g_injectedNotificationBackend && g_notificationBackend.query) {
        g_notificationBackend.query([generation](MacNotificationAuthorization state) {
            dispatch_async(dispatch_get_main_queue(), ^{
              if (g_bridgeStopped || generation != g_bridgeGeneration)
                  return;
              g_notificationQuerying = false;
              ApplyInjectedNotificationState(state);
              DeliverPendingNotifications();
            });
        });
        return;
    }
    InstallNotificationDelegate();
    [[UNUserNotificationCenter currentNotificationCenter]
        getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings* settings) {
          dispatch_async(dispatch_get_main_queue(), ^{
            if (g_bridgeStopped || generation != g_bridgeGeneration)
                return;
            g_notificationQuerying = false;
            ApplyNotificationSettings(settings);
            DeliverPendingNotifications();
          });
        }];
}

CapabilityStatus CurrentNotificationStatus() {
    lock_guard lock(g_notificationMutex);
    switch (g_notificationState) {
    case NotificationState::Authorized:
        return CapabilityStatus::Ready(g_notificationDiagnostic);
    case NotificationState::Denied:
    case NotificationState::NotDetermined:
    case NotificationState::Querying:
        return CapabilityStatus::PermissionRequired(g_notificationDiagnostic);
    case NotificationState::Failed:
        return CapabilityStatus::Failed(g_notificationDiagnostic);
    case NotificationState::Unknown:
        return CapabilityStatus::PermissionRequired(L"Checking native notification permission.");
    }
    return CapabilityStatus::Failed(L"Unknown notification capability state.");
}

void QueueNotification(const wstring& title, const wstring& message) {
    if (g_injectedNotificationBackend && g_notificationBackend.deliver) {
        g_notificationBackend.deliver(title, message);
        return;
    }
    UNMutableNotificationContent* content = [[UNMutableNotificationContent alloc] init];
    content.title = NativeString(title);
    content.body = NativeString(message);
    content.sound = [UNNotificationSound defaultSound];
    content.threadIdentifier = @"MineBackup";
    NSString* identifier = [@"MineBackup-" stringByAppendingString:[NSUUID UUID].UUIDString];
    UNNotificationRequest* request = [UNNotificationRequest requestWithIdentifier:identifier
                                                                          content:content
                                                                          trigger:nil];
    const auto generation = g_bridgeGeneration;
    [[UNUserNotificationCenter currentNotificationCenter]
        addNotificationRequest:request
         withCompletionHandler:^(NSError* error) {
           dispatch_async(dispatch_get_main_queue(), ^{
             if (error && !g_bridgeStopped && generation == g_bridgeGeneration)
                 SetNotificationState(NotificationState::Failed,
                                      NativeError(error, L"macOS rejected the notification request."));
           });
         }];
}

CapabilityStatus LoginItemStatus() {
    if (!IsPackagedApplication()) {
        return CapabilityStatus::Unavailable(
            L"Login-item integration requires a packaged MineBackup.app bundle.");
    }
    if (!IsInApplicationsFolder()) {
        return CapabilityStatus::PermissionRequired(
            L"Move MineBackup.app to /Applications or ~/Applications before enabling launch at login.");
    }
    switch ([SMAppService mainAppService].status) {
    case SMAppServiceStatusEnabled:
        return CapabilityStatus::Ready(L"MineBackup is enabled in Login Items.");
    case SMAppServiceStatusNotRegistered:
        return CapabilityStatus::Ready(L"MineBackup can be registered in Login Items.");
    case SMAppServiceStatusRequiresApproval:
        return CapabilityStatus::PermissionRequired(
            L"MineBackup is registered but requires approval in System Settings > General > Login Items.");
    case SMAppServiceStatusNotFound:
        return CapabilityStatus::Failed(L"ServiceManagement could not find the main application login item.");
    }
    return CapabilityStatus::Failed(L"ServiceManagement returned an unknown login-item state.");
}

} // namespace

DesktopPathResult MacSelectFile() {
    return OpenPanel(false);
}

DesktopPathResult MacSelectFolder() {
    return OpenPanel(true);
}

DesktopPathResult MacSelectSaveFile(const SaveFileOptions& options) {
    const auto& defaultFileName=options.defaultName;
    return OnMainThread([&]() {
        @autoreleasepool {
            [NSApplication sharedApplication];
            NSSavePanel* panel = [NSSavePanel savePanel];
            panel.canCreateDirectories = YES;
            NSMutableArray<UTType*>* types=[NSMutableArray array];
            for(const auto& type:options.types)for(const auto& extension:type.extensions) {
                UTType* item=[UTType typeWithFilenameExtension:NativeString(extension)];if(item)[types addObject:item];
            }
            if(types.count) panel.allowedContentTypes=types;
            panel.allowsOtherFileTypes=NO;
            panel.title = NativeString(L("DIALOG_SAVE_FILE_TITLE"));
            panel.message = NativeString(L("DIALOG_SAVE_FILE_MESSAGE"));
            panel.prompt = NativeString(L("BUTTON_SAVE"));
            if (!defaultFileName.empty()) panel.nameFieldStringValue = NativeString(defaultFileName);
            [NSApp activateIgnoringOtherApps:YES];
            if ([panel runModal] != NSModalResponseOK || panel.URL == nil) {
                return DesktopPathResult{CapabilityStatus::Ready(), {}, true};
            }
            return DesktopPathResult{CapabilityStatus::Ready(
                L"The destination was provided by the native macOS Save Panel."),
                FileSystemPath(panel.URL.path), false};
        }
    });
}

CapabilityStatus MacOpenUri(const wstring& uri) {
    if (uri.empty()) return CapabilityStatus::Failed(L"The URI must not be empty.");
    return OnMainThread([&uri]() {
        NSURL* url = [NSURL URLWithString:NativeString(uri)];
        if (!url || url.scheme.length == 0) {
            return CapabilityStatus::Failed(L"The URI is not valid.");
        }
        return [[NSWorkspace sharedWorkspace] openURL:url]
            ? CapabilityStatus::Ready()
            : CapabilityStatus::Failed(L"NSWorkspace could not open the URI.");
    });
}

CapabilityStatus MacOpenFolder(const fs::path& folder) {
    if (folder.empty()) return CapabilityStatus::Failed(L"The folder path must not be empty.");
    return OnMainThread([&folder]() {
        error_code error;
        if (!fs::is_directory(folder, error)) {
            return CapabilityStatus::Failed(error
                ? L"The folder could not be inspected."
                : L"The folder does not exist.");
        }
        NSURL* url = [NSURL fileURLWithPath:NativePath(folder) isDirectory:YES];
        return [[NSWorkspace sharedWorkspace] openURL:url]
            ? CapabilityStatus::Ready()
            : CapabilityStatus::Failed(L"NSWorkspace could not open the folder.");
    });
}

CapabilityStatus MacRevealInFolder(const fs::path& folder, const fs::path& item) {
    if (folder.empty()) return CapabilityStatus::Failed(L"The folder path must not be empty.");
    return OnMainThread([&folder, &item]() {
        const fs::path target = item.empty() ? folder : item;
        error_code error;
        if (!fs::exists(target, error)) {
            return CapabilityStatus::Failed(error
                ? L"The item could not be inspected."
                : L"The item to reveal does not exist.");
        }
        NSURL* url = [NSURL fileURLWithPath:NativePath(target)];
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[url]];
        return CapabilityStatus::Ready();
    });
}

CapabilityStatus MacNotificationCapability() {
    if (!IsPackagedApplication()) {
        return CapabilityStatus::Unavailable(
            L"Native notifications require a packaged MineBackup.app bundle.");
    }
    return CurrentNotificationStatus();
}

CapabilityStatus MacNotify(const wstring& title, const wstring& message) {
    if (title.empty() || message.empty())
        return CapabilityStatus::Failed(L"Notification title and message must not be empty.");
    if (!IsPackagedApplication())
        return CapabilityStatus::Unavailable(L"Native notifications require a packaged application.");
    return OnMainThread([title, message]() {
        if (g_bridgeStopped)
            return CapabilityStatus::Unavailable(L"The desktop bridge has stopped.");
        if (g_pendingNotifications.Push(title, message, NotificationNow()))
            MB_LOG_WARNING(minebackup::logging::LogCategory::Platform, "platform.notification.queue_full",
                           "The oldest queued desktop notification was discarded.");
        g_authorizeOnDemand = true;
        g_notificationDirty = true;
        RefreshNotificationSettings();
        return CapabilityStatus::PermissionRequired(
            L"Checking notification permission; the notification is queued for up to 60 seconds.");
    });
}

void MacPrepareLaunchObservation() {
    g_bridgeStopped = false;
    g_launchedAtLogin = false;
    if (g_launchObserver)
        [[NSNotificationCenter defaultCenter] removeObserver:g_launchObserver];
    g_launchObserver = [[NSNotificationCenter defaultCenter]
        addObserverForName:NSApplicationDidFinishLaunchingNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification*) {
                  NSAppleEventDescriptor* event =
                      [NSAppleEventManager sharedAppleEventManager].currentAppleEvent;
                  MacRecordLaunchEvent(event.eventID,
                                       [event paramDescriptorForKeyword:keyAEPropData].enumCodeValue);
                }];
}
bool MacLaunchedAtLogin() { return g_launchedAtLogin; }
void MacRecordLaunchEvent(uint32_t eventId, uint32_t launchKind) {
    g_launchedAtLogin = eventId == kAEOpenApplication && launchKind == keyAELaunchedAsLogInItem;
}
void MacPumpDesktopBridge() {
    if (g_bridgeStopped)
        return;
    if (!g_activeObserver)
        g_activeObserver =
            [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidBecomeActiveNotification
                                                              object:nil
                                                               queue:nil
                                                          usingBlock:^(NSNotification*) {
                                                            g_notificationDirty = true;
                                                          }];
    RefreshNotificationSettings();
}
void MacRefreshDesktopBridge() {
    g_notificationDirty = true;
    RefreshNotificationSettings();
}
void MacShutdownDesktopBridge() {
    g_bridgeStopped = true;
    ++g_bridgeGeneration;
    g_notificationQuerying = false;
    g_authorizationPending = false;
    g_authorizeOnDemand = false;
    g_pendingNotifications.Clear();
    if (g_activeObserver)
        [[NSNotificationCenter defaultCenter] removeObserver:g_activeObserver];
    if (g_launchObserver)
        [[NSNotificationCenter defaultCenter] removeObserver:g_launchObserver];
    g_activeObserver = nil;
    g_launchObserver = nil;
}
void MacInstallNotificationBackendForTests(MacNotificationBackend backend) {
    MacShutdownDesktopBridge();
    g_notificationBackend = std::move(backend);
    g_injectedNotificationBackend = static_cast<bool>(g_notificationBackend.query);
    g_bridgeStopped = false;
    g_notificationDirty = true;
    SetNotificationState(NotificationState::Unknown);
}

CapabilityStatus MacAutostartCapability() {
    return OnMainThread([]() { return LoginItemStatus(); });
}

CapabilityStatus MacSetAutostart(bool enabled) {
    return OnMainThread([enabled]() {
        if (!IsPackagedApplication()) {
            return CapabilityStatus::Unavailable(
                L"Login-item integration requires a packaged MineBackup.app bundle.");
        }
        if (enabled && !IsInApplicationsFolder()) {
            return CapabilityStatus::PermissionRequired(
                L"Move MineBackup.app to /Applications or ~/Applications before enabling launch at login.");
        }
        SMAppService* service = [SMAppService mainAppService];
        if (enabled && service.status == SMAppServiceStatusEnabled)
            return LoginItemStatus();
        if (!enabled && service.status == SMAppServiceStatusNotRegistered) {
            return CapabilityStatus::Ready(L"MineBackup is not registered in Login Items.");
        }
        NSError* error = nil;
        const BOOL changed = enabled
            ? [service registerAndReturnError:&error]
            : [service unregisterAndReturnError:&error];
        if (!changed) {
            if (service.status == SMAppServiceStatusRequiresApproval) {
                return CapabilityStatus::PermissionRequired(
                    L"Approve MineBackup in System Settings > General > Login Items.");
            }
            return CapabilityStatus::Failed(NativeError(error,
                enabled ? L"MineBackup could not be registered as a login item."
                        : L"MineBackup could not be removed from Login Items."));
        }
        return LoginItemStatus();
    });
}

CapabilityStatus MacOpenAutostartSettings() {
    return OnMainThread([]() {
        if (!IsInApplicationsFolder()) {
            NSURL* applications = [NSURL fileURLWithPath:@"/Applications" isDirectory:YES];
            if (![[NSWorkspace sharedWorkspace] openURL:applications]) {
                return CapabilityStatus::Failed(L"The Applications folder could not be opened.");
            }
            return CapabilityStatus::Ready(
                L"Move MineBackup.app into the Applications folder, then enable launch at login.");
        }
        [SMAppService openSystemSettingsLoginItems];
        return CapabilityStatus::Ready(L"Opened Login Items in System Settings.");
    });
}

CapabilityStatus MacActivateApplication() {
    return OnMainThread([]() {
        [NSApplication sharedApplication];
        [NSApp activateIgnoringOtherApps:YES];
        return CapabilityStatus::Ready();
    });
}

namespace {

bool ApplicationFinishedLaunching() {
    return [[NSRunningApplication currentApplication] isFinishedLaunching];
}

CFStringRef CreateNativeString(const string& value) {
    return CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(value.data()), static_cast<CFIndex>(value.size()),
        kCFStringEncodingUTF8, false);
}

void ShowPrelaunchAlert(const string& title, const string& message, int iconType) {
    CFStringRef titleText = CreateNativeString(title);
    CFStringRef messageText = CreateNativeString(message);
    const CFOptionFlags level = iconType == 2 ? kCFUserNotificationStopAlertLevel
        : iconType == 1 ? kCFUserNotificationCautionAlertLevel
                        : kCFUserNotificationNoteAlertLevel;
    CFOptionFlags response = 0;
    CFStringRef okText = CreateNativeString(L("BUTTON_OK"));
    CFUserNotificationDisplayAlert(0, level, nullptr, nullptr, nullptr,
        titleText, messageText, okText, nullptr, nullptr, &response);
    if (titleText) CFRelease(titleText);
    if (messageText) CFRelease(messageText);
    if (okText) CFRelease(okText);
}

bool ConfirmPrelaunchAlert(const string& title, const string& message) {
    CFStringRef titleText = CreateNativeString(title);
    CFStringRef messageText = CreateNativeString(message);
    CFStringRef confirmText = CreateNativeString(L("BUTTON_CONFIRM"));
    CFStringRef cancelText = CreateNativeString(L("BUTTON_CANCEL"));
    CFOptionFlags response = 1;
    const SInt32 status = CFUserNotificationDisplayAlert(0,
        kCFUserNotificationCautionAlertLevel, nullptr, nullptr, nullptr,
        titleText, messageText, confirmText, cancelText, nullptr,
        &response);
    if (titleText) CFRelease(titleText);
    if (messageText) CFRelease(messageText);
    if (confirmText) CFRelease(confirmText);
    if (cancelText) CFRelease(cancelText);
    return status == 0 && response == kCFUserNotificationDefaultResponse;
}

} // namespace

void MacShowAlert(const string& title, const string& message, int iconType) {
    if (!ApplicationFinishedLaunching()) {
        ShowPrelaunchAlert(title, message, iconType);
        return;
    }
    OnMainThread([&title, &message, iconType]() {
        [NSApplication sharedApplication];
        NSAlert* alert = [[NSAlert alloc] init];
        alert.messageText = NativeString(title);
        alert.informativeText = NativeString(message);
        alert.alertStyle = iconType == 2 ? NSAlertStyleCritical
            : iconType == 1 ? NSAlertStyleWarning : NSAlertStyleInformational;
        [alert addButtonWithTitle:NativeString(L("BUTTON_OK"))];
        [NSApp activateIgnoringOtherApps:YES];
        [alert runModal];
        return true;
    });
}

bool MacConfirmAlert(const string& title, const string& message) {
    if (!ApplicationFinishedLaunching()) {
        return ConfirmPrelaunchAlert(title, message);
    }
    return OnMainThread([&title, &message]() {
        [NSApplication sharedApplication];
        NSAlert* alert = [[NSAlert alloc] init];
        alert.messageText = NativeString(title);
        alert.informativeText = NativeString(message);
        alert.alertStyle = NSAlertStyleWarning;
        [alert addButtonWithTitle:NativeString(L("BUTTON_CONFIRM"))];
        [alert addButtonWithTitle:NativeString(L("BUTTON_CANCEL"))];
        [NSApp activateIgnoringOtherApps:YES];
        return [alert runModal] == NSAlertFirstButtonReturn;
    });
}
