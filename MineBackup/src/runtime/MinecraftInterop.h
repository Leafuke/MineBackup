#pragma once

#include "InteropReceipts.h"
#include "BackupService.h"
#include "RestoreService.h"
#include "HistoryRepository.h"
#include <condition_variable>
#include <deque>
#include <thread>

namespace minebackup::interop {
struct Backend {
    AppPaths paths;
    std::function<std::map<int, Config>()> configs;
    std::function<std::vector<HistoryEntry>(int, const Config&)> history;
    std::function<BackupResult(const BackupRequest&, BackupExecutionOptions, std::stop_token)> backup;
    std::function<RestorePlan(const RestoreRequest&, std::stop_token)> verify;
    std::function<RestoreResult(const RestoreRequest&, const RestorePlan&, std::stop_token)> restore;
    std::function<ImportanceResult(const Config&, const std::wstring&, const std::wstring&, bool)> setImportance;
    std::function<std::vector<std::wstring>()> restoreWhitelist;
    std::function<CloudCommandResult(const Config&, int, const HistoryEntry&, std::stop_token)> cloudUpload;
    std::function<CloudSyncResult(const Config&, int, std::stop_token)> cloudHistoryPull;
};
struct Target {
    enum class ArchiveState { DirectoryOrMissing, Obstructed, Unverified };
    int index;
    Config config;
    std::wstring world;
    Path root;
    std::string ref;
    Path archiveDirectory;
    ArchiveState archiveState;
};
class MinecraftInterop {
  public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;
    using Notify = std::function<void(const std::string&, const std::string&)>;
    MinecraftInterop(Backend backend, Path userDir, Notify notify = {}, Now now = Clock::now);
    ~MinecraftInterop();
    const std::string& Instance() const { return instance_; }
    const std::string& Domain() const { return receipts_.Domain(); }
    std::string Handle(std::string_view payload);
    Json Status(bool detailed = false) const;
    void Stop();
    bool HasBinding(const Path& target) const;
    using BackupRun = std::function<BackupResult(BackupExecutionOptions)>;
    std::optional<BackupResult> LocalBackup(const BackupRequest&, const BackupRun&, std::stop_token);
    using RestoreRun = std::function<RestoreResult(const RestorePlan&)>;
    std::optional<RestoreResult> LocalRestore(const RestoreRequest&, const RestoreRun&, std::stop_token);

  private:
    struct Binding {
        std::string session, id, target, environment;
        Path root;
        std::optional<RestoreTree::ObjectIdentity> physical;
    };
    struct Step {
        Json value;
        Clock::time_point deadline;
        std::string owner;
        std::optional<Json> ack;
        std::string handoff;
        Clock::time_point claimDeadline{};
        std::optional<RestoreTree::ObjectIdentity> expectedWorld;
    };
    struct Work {
        Json intent;
        std::vector<Target> targets;
        std::optional<HistoryEntry> archive;
        const BackupRequest* originalBackup = nullptr;
        const RestoreRequest* originalRestore = nullptr;
        BackupRun runBackup;
        RestoreRun runRestore;
    };
    Backend backend_;
    Path userDir_;
    Receipts receipts_;
    std::string instance_ = NewId(), window_ = NewId();
    Now now_;
    Clock::time_point windowEnd_;
    Notify notify_;
    std::mutex admissionMutex_;
    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::map<std::string, Binding> bindings_;
    std::map<std::string, Step> steps_;
    std::deque<Work> queue_;
    bool stopping_ = false;
    std::jthread worker_;
    std::vector<Target> Targets() const;
    Target LocalTarget(const Config&, const std::wstring& world, const Path& source) const;
    static const char* StorageProblem(const Target&, const std::vector<Target>&);
    void ReconcileBackups();
    static std::string ArchiveRef(const Target&, const HistoryEntry&, const Path& archive, bool local);
    std::vector<std::pair<Json, HistoryEntry>> Archives(const Target&) const;
    Json Dispatch(const std::string& type, const Json& body);
    Json Match(const Json& body, bool bind);
    Json Catalog(const Json& body);
    Json Submit(const Json& body);
    Json GameStep(const Json& body);
    Json Ask(const std::string& op, const std::string& session, const std::string& ref, const std::string& kind,
             std::stop_token stop, const std::string& release = {}, const std::string& handoff = {});
    Json Update(const std::string& op, const std::string& session, const std::function<void(Json&)>& change);
    void Changed(const std::string& op, const std::string& session, const Json& snapshot) const;
    void Execute(const Work& work, std::stop_token stop);
    void Run(std::stop_token stop);
};
} // namespace minebackup::interop
