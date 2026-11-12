#include "ApplicationEventRouter.h"
#include "DesktopIntegrationState.h"
#include "DesktopRestart.h"
#include "DesktopServices.h"
#include "LaunchOptions.h"
#include "NativeDesktopServices.h"
#include "SingleInstanceService.h"
#include "TaskCoordinator.h"
#include "TestSupport.h"
#include "text_to_text.h"
#include <atomic>
#include <barrier>
#include <future>
#include <thread>
#ifdef _WIN32
// clang-format off: shellapi requires Windows SDK types.
#include <windows.h>
#include <shellapi.h>
// clang-format on
#endif
using namespace std;
namespace fs = std::filesystem;
namespace
{
class RequestDesktop final : public DesktopServices
{
  public:
    bool trayCreated = false, trayAvailable = true;
    bool diagnoseOnDestroy = false;
    ~RequestDesktop() override
    {
        if (diagnoseOnDestroy)
            PostDesktopNotice({L"shutdown", L"backend stopped"});
    }
    thread::id revealThread;
    fs::path revealed;
    bool TrayPresent() const override
    {
        return trayCreated;
    }
    PlatformCapabilities Capabilities() const override
    {
        return {};
    }
    void SetNativeWindow(void *) override
    {
    }
    DesktopPathResult SelectFile() override
    {
        return {};
    }
    DesktopPathResult SelectFolder() override
    {
        return {};
    }
    DesktopPathResult SelectSaveFile(const wstring &, const wstring &) override
    {
        return {};
    }
    CapabilityStatus OpenUri(const wstring &) override
    {
        return CapabilityStatus::Ready();
    }
    CapabilityStatus OpenFolder(const fs::path &) override
    {
        return CapabilityStatus::Ready();
    }
    CapabilityStatus RevealInFolder(const fs::path &, const fs::path &item) override
    {
        revealThread = this_thread::get_id();
        revealed = item;
        return CapabilityStatus::Ready();
    }
    CapabilityStatus Notify(const wstring &, const wstring &) override
    {
        return {};
    }
    CapabilityStatus SetTrayVisible(bool) override
    {
        return trayAvailable ? CapabilityStatus::Ready() : CapabilityStatus::Failed(L"Host unavailable");
    }
    CapabilityStatus ConfigureGlobalHotkeys(const vector<GlobalHotkeyBinding> &) override
    {
        return {};
    }
    CapabilityStatus SetAutostart(bool) override
    {
        return {};
    }
    CapabilityStatus OpenAutostartSettings() override
    {
        return {};
    }
    CapabilityStatus ActivateWindow() override
    {
        return {};
    }
    CapabilityStatus RestartApplication() override
    {
        return {};
    }
    DesktopRequestId Delay()
    {
        return NewRequest(DesktopOperationKind::Hotkeys);
    }
    void Deliver(DesktopRequestId id)
    {
        CompleteRequest(id, CapabilityStatus::Ready(), {{1, L"Control+Alt+S"}});
    }
};
void Models(TestContext &test, const fs::path &root)
{
    auto file = root / "desktop-integrations.json";
    DesktopIntegrationState fresh(file);
    test.Expect(fresh.AllowsAutomatic(1) && fresh.AllowsAutomatic(2),
                "missing state allows first visible authorization");
    fresh.Suppress({2});
    DesktopIntegrationState loaded(file);
    test.Expect(loaded.AllowsAutomatic(1) && !loaded.AllowsAutomatic(2),
                "denial is persisted per shortcut and Profile");
    loaded.Granted({2});
    DesktopIntegrationState granted(file);
    test.Expect(granted.AllowsAutomatic(2), "manual grant clears only its suppression");
    ofstream(file) << "{\"schemaVersion\":99}";
    DesktopIntegrationState future(file);
    future.Granted({1});
    future.Suppress({2});
    test.Expect(!future.AllowsAutomatic(1) && !future.Diagnostic().empty(),
                "unknown state version disables automatic dialogs");
    ifstream preserved(file);
    string content((istreambuf_iterator<char>(preserved)), {});
    preserved.close();
    test.Expect(content == "{\"schemaVersion\":99}", "unsupported state is never overwritten");
    ofstream(file) << "invalid";
    DesktopIntegrationState corrupt(file);
    test.Expect(!corrupt.AllowsAutomatic(2),
                "corrupt state still permits an explicit retry but prevents automatic prompts");
    RequestDesktop service;
    auto old = service.Delay();
    service.CancelRequest(old);
    auto current = service.Delay();
    service.Deliver(old);
    service.Deliver(current);
    auto events = service.PollOperations();
    test.Expect(events.size() == 2 && events[0].state == DesktopRequestState::Cancelled &&
                    events[1].id == current && events[1].actualTriggers.size() == 1,
                "cancelled late completion cannot overwrite a newer partial result");
    auto pending = service.Delay();
    test.Expect(service.PendingHotkeyRequest() == pending,
                "automatic requests can also be cancelled by the UI");
    service.Shutdown();
    service.Deliver(pending);
    events = service.PollOperations();
    test.Expect(events.size() == 1 && events[0].state == DesktopRequestState::Cancelled,
                "shutdown cancels pending callbacks exactly once");
    const auto oldGeneration = events[0].serviceGeneration;
    RequestDesktop replacement;
    replacement.BeginOpenUri(L"https://example.com");
    auto replaced = replacement.PollOperations();
    test.Expect(replaced.size() == 1 && replaced[0].serviceGeneration != oldGeneration,
                "replacement services use different callback generations even when request numbers repeat");
    test.Expect(!service.EnsureTrayReachable().IsAvailable(),
                "all hide entrances reject capability success without an actual tray resource");
    service.trayCreated = true;
    test.Expect(service.EnsureTrayReachable().IsAvailable(), "successful tray creation permits hiding");
    service.trayAvailable = false;
    test.Expect(!service.EnsureTrayReachable().IsAvailable(),
                "tray creation failure keeps the window reachable");
    auto dispatched = make_shared<RequestDesktop>();
    InstallDesktopServices(dispatched);
    const auto item = root / "export.zip";
    thread producer([&] { TaskCoordinator::Instance().PostEvent({L"desktop-reveal", item.wstring()}); });
    producer.join();
    test.Expect(dispatched->revealed.empty(), "background exports do not mutate desktop requests directly");
    ApplicationEventRouter().Dispatch(TaskCoordinator::Instance().PollEvents());
    test.Expect(dispatched->revealed == item && dispatched->revealThread == this_thread::get_id() &&
                    dispatched->PollOperations().size() == 1,
                "background reveal is dispatched on the main thread through the shared result channel");
    ResetDesktopServices();
    auto retiring = make_shared<RequestDesktop>();
    retiring->diagnoseOnDestroy = true;
    InstallDesktopServices(retiring);
    retiring.reset();
    ResetDesktopServices();
    test.Expect(!PollDesktopNotices().empty(),
                "service retirement can post diagnostics without a registry deadlock");
    map<int, int> actual{{1, 'S'}, {2, 'Z'}};
    auto applied = ApplyDesktopHotkeys(
        actual, {{1, 'B', L"Backup"}, {2, 'R', L"Restore"}},
        [](int id, int key) { return id == 1 || key == 'Z'; }, [](int) {});
    test.Expect(!applied.IsAvailable() && actual.at(1) == 'B' && actual.at(2) == 'Z',
                "a failed shortcut preserves successful peers and records a recovered old binding");
    applied = ApplyDesktopHotkeys(
        actual, {{1, 'S', L"Backup"}, {2, 'R', L"Restore"}}, [](int id, int) { return id == 1; }, [](int) {});
    test.Expect(!applied.IsAvailable() && actual.size() == 1 && actual.at(1) == 'S',
                "failed recovery never falsely reports the previous binding as active");
    auto now = TrayReachability::Clock::now();
    TrayReachability tray;
    test.Expect(!tray.Tick(true, false, false, now) &&
                    !tray.Tick(true, false, false, now + chrono::seconds(2)),
                "tray recovery has a three-second grace period");
    test.Expect(tray.Tick(true, false, false, now + chrono::seconds(3)),
                "missing tray requests a reachable window at the deadline");
    test.Expect(!tray.Tick(false, true, false, now + chrono::seconds(4)),
                "recovered tray never automatically hides a visible window");
    test.Expect(!tray.Tick(true, false, true, now + chrono::seconds(9)), "exit cannot resurrect the window");
    TrayReachability recovered;
    recovered.Tick(true, false, false, now);
    test.Expect(!recovered.Tick(true, true, false, now + chrono::seconds(2)) &&
                    !recovered.Tick(true, false, false, now + chrono::seconds(3)),
                "successful recovery resets the deadline");
    NotificationQueue queue;
    for (int i = 0; i < 8; ++i)
        test.Expect(!queue.Push(to_wstring(i), L"body", now), "queue accepts eight pending notifications");
    test.Expect(queue.Push(L"last", L"body", now), "queue reports dropped oldest notification");
    auto items = queue.Take(now + chrono::seconds(5));
    test.Expect(items.size() == 8 && items.front().title == L"1" && items.back().title == L"last",
                "queue preserves bounded order");
    queue.Push(L"expired", L"body", now);
    test.Expect(queue.Take(now + chrono::seconds(61)).empty(),
                "stale notifications are not replayed after permission changes");
    AppPaths paths;
    wstring error;
    auto absent = root / "readonly-preflight";
    test.Expect(ResolveAppPaths({absent}, GetExecutablePath(), paths, error, false) && !fs::exists(absent),
                "restart preflight does not create or write Profile directories");
}
void RestartGate(TestContext &test)
{
    auto &tasks = TaskCoordinator::Instance();
    promise<void> release;
    auto wait = release.get_future().share();
    test.Expect(tasks.Submit(
                    L"observer", {}, [wait](stop_token) { wait.wait(); }, TaskKind::Observer),
                "observer task starts");
    test.Expect(tasks.TryBeginRestart(), "long-lived observer does not block restart");
    test.Expect(!tasks.Submit(L"new-business", {}, [](stop_token) {}),
                "restart gate atomically rejects new business tasks");
    test.Expect(!tasks.TryBeginRestart(), "duplicate restart is rejected");
    tasks.CancelRestart();
    promise<void> businessRelease;
    auto business = businessRelease.get_future().share();
    tasks.Submit(L"business", {L"shared"}, [business](stop_token) { business.wait(); });
    tasks.Submit(L"queued", {L"shared"}, [](stop_token) {});
    test.Expect(!tasks.TryBeginRestart(), "running and queued business work blocks restart");
    businessRelease.set_value();
    release.set_value();
    while (tasks.ActiveTaskCount())
        this_thread::yield();
    test.Expect(tasks.TryBeginRestart(), "idle coordinator can acquire restart gate");
    tasks.CancelRestart();
    test.Expect(tasks.Submit(L"after-save-failure", {}, [](stop_token) {}),
                "releasing gate after failure restores admission");
    while (tasks.ActiveTaskCount())
        this_thread::yield();
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        barrier start(2);
        atomic<bool> gate = false, submitted = false;
        promise<void> done;
        auto hold = done.get_future().share();
        thread submit([&] {
            start.arrive_and_wait();
            submitted = tasks.Submit(L"racing", {}, [hold](stop_token) { hold.wait(); });
        });
        start.arrive_and_wait();
        gate = tasks.TryBeginRestart();
        submit.join();
        test.Expect(!(gate && submitted), "Submit and restart gate cannot both win the same race");
        if (gate)
            tasks.CancelRestart();
        done.set_value();
        while (tasks.ActiveTaskCount())
            this_thread::yield();
    }
}
#ifdef _WIN32
int Bootstrap(const vector<wstring> &args)
{
    LaunchOptions options;
    wstring error;
    if (!ParseLaunchOptions(args, options, error) || options.restartChannel.empty())
        return 2;
    if (!options.selectConfigId.empty() && options.selectConfigId != L"quoted \"ID\" \\ tail\\")
        return 8;
    if (!DesktopRestart::Accept(options.restartChannel, {options.dataDirectory}, GetExecutablePath(), error,
                                chrono::seconds(3)))
        return 3;
    AppPaths paths;
    if (!ResolveAppPaths({options.dataDirectory}, GetExecutablePath(), paths, error))
        return 4;
    SingleInstanceService instance;
    if (instance.Acquire(paths.profileIdentity, paths.runtimeRoot, error) != InstanceAcquireResult::Acquired)
        return 5;
    ofstream(paths.stateRoot / "replacement-ready.txt") << wstring_to_utf8(paths.profileIdentity);
    return 0;
}
int Parent(const fs::path &root)
{
    AppPaths paths;
    wstring error;
    if (!ResolveAppPaths({root}, GetExecutablePath(), paths, error))
        return 2;
    SingleInstanceService instance;
    if (instance.Acquire(paths.profileIdentity, paths.runtimeRoot, error) != InstanceAcquireResult::Acquired)
        return 3;
    DesktopRestart restart;
    if (!restart.Start(GetExecutablePath(),
                       {L"--data-dir", root.wstring(), L"--select-config", L"quoted \"ID\" \\ tail\\"}, paths,
                       error))
        return 4;
    for (;;)
    {
        auto state = restart.Poll(error);
        if (state == RestartProgress::Failed)
            return 5;
        if (state == RestartProgress::Ready)
            return restart.Commit(error) ? 0 : 6;
        this_thread::sleep_for(chrono::milliseconds(5));
    }
}
void Processes(TestContext &test, const fs::path &root)
{
    {
        auto desktop = CreateNativeDesktopServices({});
        bool saved = false;
        auto request = desktop->BeginRestart([&] {
            saved = true;
            return false;
        });
        auto events = desktop->PollOperations();
        test.Expect(saved && events.size() == 1 && events[0].id == request && !events[0].status.IsAvailable(),
                    "native restart reports save failure without closing the application");
        test.Expect(TaskCoordinator::Instance().TryBeginRestart(), "save failure releases the restart gate");
        TaskCoordinator::Instance().CancelRestart();
        desktop->BeginRestart([]() -> bool { throw std::runtime_error("synthetic save exception"); });
        events = desktop->PollOperations();
        test.Expect(events.size() == 1 && !events[0].status.IsAvailable() &&
                        TaskCoordinator::Instance().TryBeginRestart(),
                    "save exception also releases the gate");
        TaskCoordinator::Instance().CancelRestart();
        desktop->Shutdown();
    }
    AppPaths paths;
    wstring error;
    ResolveAppPaths({root / "timeouts"}, GetExecutablePath(), paths, error);
    {
        DesktopRestart missing;
        test.Expect(!missing.Start(root / L"missing.exe", {}, paths, error),
                    "launch failure keeps the original instance alive");
    }
    {
        DesktopRestart rejected;
        test.Expect(rejected.Start(GetExecutablePath(), {L"--data-dir", (root / "wrong-profile").wstring()},
                                   paths, error),
                    "replacement bootstrap launches without a GUI");
        auto state = RestartProgress::Waiting;
        while (state == RestartProgress::Waiting)
        {
            state = rejected.Poll(error);
            this_thread::sleep_for(chrono::milliseconds(2));
        }
        test.Expect(state == RestartProgress::Failed && !error.empty(),
                    "Profile mismatch fails before the old process exits");
    }
    {
        DesktopRestart timeout;
        test.Expect(
            timeout.Start(GetExecutablePath(), {L"--unresponsive"}, paths, error, chrono::milliseconds(30)),
            "nonresponding bootstrap launches");
        auto state = RestartProgress::Waiting;
        while (state == RestartProgress::Waiting)
        {
            state = timeout.Poll(error);
            this_thread::sleep_for(chrono::milliseconds(2));
        }
        test.Expect(state == RestartProgress::Failed, "ready wait has a bounded deadline");
    }
    test.Expect(!DesktopRestart::Accept(L"1,2,3", {}, GetExecutablePath(), error, chrono::milliseconds(1)),
                "forged GUI-internal channel is rejected");
    auto profile = root / L"Profile 中文 spaces";
    wstring command = L"\"" + GetExecutablePath().wstring() + L"\" --parent \"" + profile.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    bool started = CreateProcessW(GetExecutablePath().c_str(), command.data(), nullptr, nullptr, FALSE,
                                  CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE;
    test.Expect(started, "independent non-GUI restart parent starts");
    if (started)
    {
        CloseHandle(process.hThread);
        test.Expect(WaitForSingleObject(process.hProcess, 15000) == WAIT_OBJECT_0,
                    "parent completes a real handoff");
        DWORD exit = 99;
        GetExitCodeProcess(process.hProcess, &exit);
        test.Expect(exit == 0, "parent commits only after child preflight");
        CloseHandle(process.hProcess);
    }
    const auto marker = profile / "state" / "replacement-ready.txt";
    const auto deadline = chrono::steady_clock::now() + chrono::seconds(5);
    while (!fs::exists(marker) && chrono::steady_clock::now() < deadline)
        this_thread::sleep_for(chrono::milliseconds(5));
    test.Expect(
        fs::exists(marker),
        "replacement exclusively acquires the same Unicode/space Profile after the parent actually exits");
}
#endif
} // namespace
int main(int argc, char **argv)
{
    vector<wstring> arguments;
#ifdef _WIN32
    int count = 0;
    auto *wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (wide)
    {
        arguments.assign(wide, wide + count);
        LocalFree(wide);
    }
    if (arguments.size() > 1 && arguments[1] == L"--parent")
        return Parent(arguments.at(2));
    if (arguments.size() > 1 && arguments[1] == L"--unresponsive")
    {
        this_thread::sleep_for(chrono::milliseconds(200));
        return 0;
    }
    for (const auto &arg : arguments)
        if (arg == L"--restart-channel")
            return Bootstrap(arguments);
#endif
    TestContext test;
    TemporaryDirectory root;
    Models(test, root.path);
    RestartGate(test);
#ifdef _WIN32
    Processes(test, root.path);
#endif
    TaskCoordinator::Instance().StopAndJoin();
    if (!test.failures)
        cout << "[PASS] Desktop lifecycle, local policy and restart contracts\n";
    return test.failures ? 1 : 0;
}
