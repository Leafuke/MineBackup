#include "MacDesktopBridge.h"
#include <CoreFoundation/CoreFoundation.h>
#include <chrono>
#include <iostream>
#include <vector>
using namespace std;
namespace
{
bool Until(const function<bool()> &predicate)
{
    auto deadline = chrono::steady_clock::now() + chrono::seconds(2);
    while (chrono::steady_clock::now() < deadline)
    {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, true);
        if (predicate())
            return true;
    }
    return false;
}
} // namespace
int main()
{
    int failures = 0;
    auto expect = [&](bool value, const char *text) {
        if (!value)
        {
            ++failures;
            cerr << "[FAIL] " << text << '\n';
        }
    };
    MacRecordLaunchEvent(0x6f617070, 0x6c676974);
    expect(MacLaunchedAtLogin(), "login launch event is recognized");
    MacRecordLaunchEvent(0x6f617070, 0);
    expect(!MacLaunchedAtLogin(), "normal Finder launch clears login origin");
    MacRecordLaunchEvent(0, 0);
    expect(!MacLaunchedAtLogin(), "missing launch marker does not imply autostart");
    MacNotificationBackend::Completion query, authorize;
    vector<wstring> delivered;
    auto now = chrono::steady_clock::now();
    int queries = 0;
    MacInstallNotificationBackendForTests(
        {[&](auto done) {
             ++queries;
             query = std::move(done);
         },
         [&](auto done) { authorize = std::move(done); },
         [&](const auto &title, const auto &) { delivered.push_back(title); }, [&] { return now; }});
    for (int i = 0; i < 9; ++i)
        (void)MacNotify(to_wstring(i), L"body");
    expect(query && delivered.empty(), "querying queues the first notification without calling native UI");
    query(MacNotificationAuthorization::NotDetermined);
    expect(Until([&] { return static_cast<bool>(authorize); }),
           "first permission request has a controlled completion");
    MacRefreshDesktopBridge();
    expect(queries == 1,
           "refresh cannot race a permission query against an outstanding authorization dialog");
    authorize(MacNotificationAuthorization::Authorized);
    expect(Until([&] { return delivered.size() == 8; }) && delivered.front() == L"1",
           "authorization flushes the bounded queue in order");
    (void)MacNotify(L"denied", L"body");
    query(MacNotificationAuthorization::Denied);
    expect(Until([] { return !MacNotificationCapability().IsAvailable(); }),
           "permission revocation refreshes cached capability");
    MacRefreshDesktopBridge();
    query(MacNotificationAuthorization::Authorized);
    expect(Until([] { return MacNotificationCapability().IsAvailable(); }) && delivered.size() == 8,
           "re-authorization never replays denied notifications");
    (void)MacNotify(L"expired", L"body");
    now += chrono::seconds(61);
    query(MacNotificationAuthorization::Authorized);
    for (int i = 0; i < 10; ++i)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, true);
    expect(delivered.size() == 8, "permission refresh discards notifications older than sixty seconds");
    (void)MacNotify(L"late", L"body");
    auto late = query;
    MacShutdownDesktopBridge();
    late(MacNotificationAuthorization::Authorized);
    for (int i = 0; i < 10; ++i)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, true);
    expect(delivered.size() == 8, "late callback cannot deliver after bridge shutdown");
    MacInstallNotificationBackendForTests({});
    MacShutdownDesktopBridge();
    return failures ? 1 : 0;
}
