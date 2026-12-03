#include "MinecraftInterop.h"
#include "InteropTargetGuard.h"
#include "FolderRewindFormat.h"

#include <atomic>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <thread>
using namespace minebackup::interop;
using namespace std::chrono_literals;

namespace {
void Require(bool yes, const char* msg) {
    if (!yes)
        throw std::runtime_error(msg);
}
Json Request(MinecraftInterop& api, const std::string& type, Json body, bool ok = true) {
    auto rid = NewId();
    auto r = Decode(api.Handle(
        Encode({{"v", 3}, {"rid", rid}, {"instanceId", api.Instance()}, {"type", type}, {"body", body}})));
    Require(r.at("rid") == rid && r.at("instanceId") == api.Instance(), "Wrong reply association");
    if (r.at("ok") != ok)
        throw std::runtime_error(type + " unexpected reply " + r.dump());
    return ok ? r.at("body") : r.at("error");
}
template <class F> Json Until(F test) {
    auto end = std::chrono::steady_clock::now() + 4s;
    do {
        if (auto result = test(); !result.is_null())
            return result;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < end);
    throw std::runtime_error("Expected state did not arrive");
}
void Lifecycle(const Path& root) {
    Config cfg;
    cfg.configId = L"game";
    cfg.name = "Test profile";
    cfg.saveRoot = (root / "save").wstring();
    cfg.backupPath = (root / "archive").wstring();
    cfg.worlds = {{L"world", L"World"}};
    const auto world = root / "save" / "world";
    std::filesystem::create_directories(world);
    Backend backend;
    backend.paths.stateRoot = root / "state";
    Config second = cfg;
    second.configId = L"daily";
    second.name = "Daily";
    second.backupPath = (root / "daily-archive").wstring();
    auto configs = std::map<int, Config>{{3, cfg}, {4, second}};
    backend.configs = [&configs] { return configs; };
    backend.history = [](int, const Config&) { return std::vector<HistoryEntry>{}; };
    std::atomic<int> executed = 0;
    std::atomic<int> elapsed = 0;
    backend.backup = [&](const BackupRequest& request, BackupExecutionOptions opts, std::stop_token) {
        ++executed;
        Require(request.config.configId == L"daily" && request.comment == L"city", "Submitted to the wrong project");
        Require(opts.coordinatedRead == true && opts.finishLiveRead(), "Continuous frozen world was required");
        elapsed.fetch_add(660); // input is sealed; an eleven-minute post-processing phase is valid.
        BackupResult r;
        r.code = OperationCode::NoChanges;
        r.outcome = BackupOutcome::NoChanges;
        return r;
    };
    std::string op = NewId(), session = NewId();
    Json submit;
    {
        MinecraftInterop api(backend, root / "common", {}, [&] {
            return std::chrono::steady_clock::now() + std::chrono::seconds(elapsed.load());
        });
        auto hello = Request(api, "hello", Json::object());
        Json match = {{"sessionId", session}, {"worldRoot", PathUtf8(world)}, {"environment", "integrated"}};
        auto targets = Request(api, "match", match).at("targets");
        Require(targets.size() == 2 && targets[0]["targetRef"] != targets[1]["targetRef"] && executed == 0,
                "Expected both projects and no operation before selecting");
        configs.at(4).backupPath = cfg.backupPath;
        Require(Request(api, "match", match, false).at("code") == "storage_conflict", "Shared archive was selectable");
        configs.at(4) = second;
        std::filesystem::create_directories(root / "unconfigured");
        auto other = match;
        other["worldRoot"] = PathUtf8(root / "unconfigured");
        Require(Request(api, "match", other).at("targets").empty(), "Picked unrelated active world");
        match["targetRef"] = targets[0].at("targetRef");
        auto original = Request(api, "bind", match);
        Request(api, "leave", {{"sessionId", session}, {"bindingId", original.at("bindingId")}});
        match["targetRef"] = targets[1].at("targetRef");
        auto bind = Request(api, "bind", match);
        submit = {{"operationId", op},
                  {"kind", "backup"},
                  {"targetRef", match.at("targetRef")},
                  {"options", {{"comment", "city"}}},
                  {"admissionRef", hello.at("admissionRef")},
                  {"sessionId", session},
                  {"bindingId", bind.at("bindingId")}};
        std::vector<std::future<Json>> retries;
        for (int i = 0; i < 4; ++i)
            retries.push_back(std::async(std::launch::async, [&] { return Request(api, "submit", submit); }));
        for (auto& retry : retries)
            Require(retry.get().at("operationId") == op, "Concurrent duplicate lost its reservation");
        auto altered = submit;
        altered["options"]["comment"] = "different";
        Require(Request(api, "submit", altered, false).at("code") == "request_conflict", "Intent conflict");
        std::string frozen;
        for (auto name : {"saveAndFreeze", "thaw"}) {
            auto step = Until([&]() -> Json {
                auto s = Request(api, "get", {{"operationId", op}, {"sessionId", session}});
                if (s.contains("step") && s["step"]["kind"] == name)
                    return s.at("step");
                return nullptr;
            });
            Json action = {
                {"operationId", op}, {"sessionId", session}, {"stepId", step.at("stepId")}, {"verb", "claim"}};
            Request(api, "step", action);
            action["verb"] = "ack";
            if (std::string_view(name) == "thaw") {
                Require(step.at("releasesStepId") == frozen, "Thaw targets wrong freeze");
                action["outcome"] = "thawed";
                action["continuous"] = true;
            } else {
                frozen = step.at("stepId");
                action["outcome"] = "frozen";
            }
            Request(api, "step", action);
        }
        auto terminal = Until([&]() -> Json {
            auto s = Request(api, "get", {{"operationId", op}});
            return s["state"] == "finished" ? s : Json(nullptr);
        });
        Require(terminal.at("result").at("effect") == "unchanged" && executed == 1,
                "Lost ACK initiated extra operation");
    }
    MinecraftInterop restarted(backend, root / "common");
    Require(Request(restarted, "get", {{"operationId", op}}).at("result").at("outcome") == "succeeded",
            "Durable terminal");
    submit["operationId"] = NewId();
    Require(Request(restarted, "submit", submit, false).at("code") == "submission_expired",
            "Old window allowed resubmission");

    const auto guards = root / "conflict";
    TargetGuard held(world, NewId(), restarted.Domain(), guards);
    bool blocked = false;
    try {
        TargetGuard nested(world.parent_path(), NewId(), restarted.Domain(), guards);
    } catch (const Error&) {
        blocked = true;
    }
    Require(blocked, "Ancestor restore escaped reservation");
}
void CompleteBackupSteps(MinecraftInterop& api, const std::string& op, const std::string& session) {
    std::string frozen;
    for (const std::string kind : {"saveAndFreeze", "thaw"}) {
        auto step = Until([&]() -> Json {
            const auto snapshot = Request(api, "get", {{"operationId", op}, {"sessionId", session}});
            return snapshot.contains("step") && snapshot.at("step").at("kind") == kind
                ? snapshot.at("step") : Json(nullptr);
        });
        Json action = {{"operationId", op}, {"sessionId", session},
                       {"stepId", step.at("stepId")}, {"verb", "claim"}};
        Request(api, "step", action);
        action["verb"] = "ack";
        if (kind == "saveAndFreeze") {
            frozen = step.at("stepId").get<std::string>();
            action["outcome"] = "frozen";
        } else {
            Require(step.at("releasesStepId") == frozen, "Thaw references the original freeze");
            action["outcome"] = "thawed";
            action["continuous"] = true;
        }
        Request(api, "step", action);
    }
}

void ScopedArchiveChecks(const Path& root) {
    Config primary;
    primary.configId = L"primary";
    primary.saveRoot = (root / "saves").wstring();
    primary.backupPath = (root / "archive").wstring();
    primary.worlds = {{L"shared", L"Shared"}, {L"new-world", L"New world"}};
    Config duplicate = primary;
    duplicate.configId = L"duplicate";
    duplicate.backupPath = (root / "duplicate-archive").wstring();
    duplicate.worlds = {{L"shared", L"Shared"}};
    Config obstructed = primary;
    obstructed.configId = L"obstructed";
    obstructed.backupPath = (root / "obstructed-archive").wstring();
    obstructed.worlds = {{L"blocked", L"Blocked"}};
    for (auto name : {"shared", "new-world", "blocked"})
        std::filesystem::create_directories(root / "saves" / name);
    std::filesystem::create_directory(primary.backupPath);
    std::filesystem::create_directory(duplicate.backupPath);

    std::map<int, Config> configs{{0, primary}, {1, duplicate}, {2, obstructed}};
    Backend backend;
    backend.paths.stateRoot = root / "state";
    backend.configs = [&] { return configs; };
    backend.history = [](int, const Config&) { return std::vector<HistoryEntry>{}; };
    std::atomic<int> runCount = 0;
    backend.backup = [&](const BackupRequest& request, BackupExecutionOptions options, std::stop_token) {
        Require(request.world.relativePath == L"new-world", "A blocked target reached the backup backend");
        if (options.finishLiveRead)
            Require(options.finishLiveRead(), "The healthy world was not thawed");
        ++runCount;
        BackupResult result;
        result.code = OperationCode::NoChanges;
        result.outcome = BackupOutcome::NoChanges;
        return result;
    };
    MinecraftInterop api(std::move(backend), root / "common");
    const auto session = NewId();
    auto match = [&](const char* name) {
        return Json{{"sessionId", session}, {"worldRoot", PathUtf8(root / "saves" / name)},
                    {"environment", "integrated"}};
    };
    auto shared = match("shared");
    const auto ref = Request(api, "match", shared).at("targets").at(0).at("targetRef");
    shared["targetRef"] = ref;
    const auto blockedRef = Request(api, "match", match("blocked")).at("targets").at(0).at("targetRef");
    configs.at(1).backupPath = primary.backupPath;
    {
        std::ofstream file{Path(obstructed.backupPath)};
        file << "regular file in place of an archive directory";
        Require(file.good(), "Could not create obstruction fixture");
    }

    Require(Request(api, "match", match("shared"), false).at("code") == "storage_conflict",
            "Two projects sharing a prospective directory must still conflict");
    Require(Request(api, "bind", shared, false).at("code") == "storage_conflict",
            "An old target reference must not bypass a conflict");
    Require(Request(api, "match", match("blocked"), false).at("code") == "target_unverified",
            "An unusable path was reported as a storage collision");
    Require(Request(api, "catalog", {{"view", "backups"}, {"targetRef", blockedRef}}, false).at("code") ==
                "target_unverified", "An unusable target was exposed in the backup catalog");
    const auto healthyItems = Request(api, "catalog", {{"view", "targets"}, {"configRef", "primary"}}).at("items");
    Require(healthyItems.size() == 1 && healthyItems.at(0).at("label") == "new-world",
            "A shared storage directory hid a healthy target in the same configuration");
    auto healthy = match("new-world");
    const auto matched = Request(api, "match", healthy).at("targets");
    Require(matched.size() == 1 && matched.at(0).at("targetRef") == healthyItems.at(0).at("targetRef"),
            "The world with a new archive could not be matched");
    healthy["targetRef"] = matched.at(0).at("targetRef");
    const auto binding = Request(api, "bind", healthy);
    const auto op = NewId();
    Json submit = {{"operationId", op}, {"kind", "backup"}, {"sessionId", session},
                   {"targetRef", healthy.at("targetRef")}, {"admissionRef", binding.at("admissionRef")},
                   {"bindingId", binding.at("bindingId")}, {"options", Json::object()}};
    auto rejected = submit;
    rejected["targetRef"] = ref;
    Require(Request(api, "submit", rejected, false).at("code") == "storage_conflict",
            "Submission to a shared archive was accepted");
    auto finished = [&](const std::string& id) {
        return Until([&]() -> Json {
            auto state = Request(api, "get", {{"operationId", id}});
            return state.at("state") == "finished" ? state.at("result") : Json(nullptr);
        });
    };
    Request(api, "submit", submit);
    CompleteBackupSteps(api, op, session);
    Require(finished(op).at("outcome") == "succeeded" && runCount == 1,
            "Unrelated archive problems blocked the healthy backup");
    Request(api, "leave", {{"sessionId", session}, {"bindingId", binding.at("bindingId")}});

    const auto batch = NewId();
    Request(api, "submit", {{"operationId", batch}, {"kind", "backupAll"}, {"sessionId", session},
                           {"targetRef", "primary"}, {"admissionRef", binding.at("admissionRef")},
                           {"options", {{"explicitTarget", true}}}});
    const auto result = finished(batch);
    Require(runCount == 2 && result.at("counts").at("failed") == 1 && result.at("counts").at("unchanged") == 1 &&
                result.at("failedTargets") == Json::array({ref}) && result.at("code") == "storage_conflict",
            "Batch did not isolate its storage conflict");
}

void CaptureReceipt(const Path& root, bool interrupted) {
    const auto op = NewId(), session = NewId();
    const auto world = root / "saves" / "world";
    std::filesystem::create_directories(world);
    Config config;
    config.configId = L"capture";
    config.saveRoot = world.parent_path().wstring();
    config.backupPath = (root / "backups").wstring();
    config.worlds = {{L"world", L"World"}};
    FolderRewindFormat::StoragePaths storage;
    Require(FolderRewindFormat::TryResolveStoragePaths(config.backupPath, L"world", world.wstring(), storage),
            "Capture receipt storage binding");
    std::filesystem::create_directories(storage.backupSubDir);
    HistoryEntry entry;
    entry.configId = config.configId;
    entry.worldPath = world.wstring();
    entry.worldName = storage.folderName;
    entry.backupType = L"Full";
    entry.backupFile = L"[Full]-capture.7z";
    entry.timestamp_str = FolderRewindFormat::MakeLocalHistoryTimestampString();
    const auto staged = root / "staged.7z", committed = storage.backupSubDir / entry.backupFile;
    const auto warningCodes = Json::array({"capture.source_size_drift"});
    const std::vector<Diagnostic> diagnostics{{"capture.source_size_drift", DiagnosticSeverity::Warning, {}}};

    Backend backend;
    backend.paths.stateRoot = root / "state";
    backend.configs = [config] { return std::map<int, Config>{{1, config}}; };
    std::vector<HistoryEntry> history;
    backend.history = [&](int, const Config&) { return history; };
    MinecraftInterop* current = nullptr;
    bool firstTerminalHadWarning = false;
    backend.backup = [&](const BackupRequest&, BackupExecutionOptions options, std::stop_token) {
        Require(options.finishLiveRead(), "Capture receipt requires expected thaw");
        std::ofstream(staged).put('x');
        options.beforeNewHistoryEntry(entry, staged, diagnostics);
        std::filesystem::rename(staged, committed);
        history.push_back(entry);
        if (interrupted) throw Error("result_unknown");
        BackupResult created;
        created.code = OperationCode::Success;
        created.outcome = BackupOutcome::Created;
        created.historyEntry = entry;
        created.archivePath = committed;
        created.diagnostics = diagnostics;
        options.onLocalCommit(created);
        const auto snapshot = Request(*current, "get", {{"operationId", op}});
        firstTerminalHadWarning = snapshot.value("warningCodes", Json::array()) == warningCodes;
        return created;
    };
    {
        MinecraftInterop api(backend, root / "discovery");
        current = &api;
        Json target = {{"sessionId", session}, {"worldRoot", PathUtf8(world)}, {"environment", "integrated"}};
        target["targetRef"] = Request(api, "match", target).at("targets").at(0).at("targetRef");
        auto binding = Request(api, "bind", target);
        Request(api, "submit", {{"operationId", op}, {"kind", "backup"}, {"targetRef", target.at("targetRef")},
                               {"sessionId", session}, {"bindingId", binding.at("bindingId")},
                               {"admissionRef", binding.at("admissionRef")}, {"options", Json::object()}});
        CompleteBackupSteps(api, op, session);
        Until([&]() -> Json {
            const auto snapshot = Request(api, "get", {{"operationId", op}});
            return snapshot.at("state") == (interrupted ? "unresolved" : "finished") ? snapshot : Json(nullptr);
        });
    }
    if (!interrupted)
        Require(firstTerminalHadWarning, "The first terminal backup snapshot includes capture warnings");
    MinecraftInterop restarted(backend, root / "discovery");
    const auto recovered = Request(restarted, "get", {{"operationId", op}});
    Require(recovered.at("result").at("outcome") == "succeeded"
            && recovered.at("result").at("effect") == "created"
            && recovered.at("warningCodes") == warningCodes,
            "Committed capture warning survives terminal receipt recovery");
}

void CancelledBackupThaws(const Path& root) {
    const auto world = root / "saves" / "world";
    std::filesystem::create_directories(world);
    Config config;
    config.configId = L"cancelled-read";
    config.saveRoot = world.parent_path().wstring();
    config.backupPath = (root / "backups").wstring();
    config.worlds = {{L"world", L"World"}};
    Backend backend;
    backend.paths.stateRoot = root / "state";
    backend.configs = [config] { return std::map<int, Config>{{1, config}}; };
    const auto session = NewId();
    std::promise<std::string> operation;
    auto operationId = operation.get_future();
    std::once_flag notified;
    MinecraftInterop api(backend, root / "discovery", [&](const std::string&, const std::string& frame) {
        std::call_once(notified, [&] {
            operation.set_value(Decode(frame).at("operationId").get<std::string>());
        });
    });
    Json target = {{"sessionId", session}, {"worldRoot", PathUtf8(world)}, {"environment", "integrated"}};
    target["targetRef"] = Request(api, "match", target).at("targets").at(0).at("targetRef");
    Request(api, "bind", target);
    BackupRequest request;
    request.config = config;
    request.world = {config.configId, L"world"};
    request.sourcePath = world;
    std::stop_source stop;
    auto backup = std::async(std::launch::async, [&] {
        return api.LocalBackup(request, [&](BackupExecutionOptions options) {
            Require(options.coordinatedRead == true, "Cancellation fixture acquired a freeze");
            stop.request_stop();
            BackupResult cancelled;
            cancelled.code = OperationCode::Cancelled;
            return cancelled;
        }, stop.get_token());
    });
    Require(operationId.wait_for(4s) == std::future_status::ready, "Local backup did not report its operation");
    const auto op = operationId.get();
    CompleteBackupSteps(api, op, session);
    const auto result = backup.get();
    Require(result && result->code == OperationCode::Cancelled
            && Request(api, "get", {{"operationId", op}}).at("result").at("outcome") == "cancelled",
            "Cancelled operation thawed without losing its cancellation result");
}

void CloudHistoryAndUpload(const Path& root) {
    Config config;
    config.configId = L"cloud"; config.name = "Cloud";
    config.saveRoot = (root / "saves").wstring(); config.backupPath = (root / "archives").wstring();
    config.worlds = {{L"level", L"Level"}}; config.cloudSyncEnabled = true; config.rcloneRemotePath = L"fixture:cloud";
    const auto world = root / "saves" / "level";
    std::filesystem::create_directories(world);
    FolderRewindFormat::StoragePaths storage;
    Require(FolderRewindFormat::TryResolveStoragePaths(config.backupPath, L"level", world.wstring(), storage), "Storage");
    std::filesystem::create_directories(storage.backupSubDir);
    std::ofstream(storage.backupSubDir / "one.7z").put('a');
    HistoryEntry entry;
    entry.configId = config.configId; entry.worldName = L"level"; entry.worldPath = world.wstring(); entry.backupFile = L"one.7z";
    Backend b;
    b.paths.stateRoot = root / "state";
    b.configs = [config] { return std::map<int,Config>{{0,config}}; };
    b.history = [entry](int,const Config&) { return std::vector<HistoryEntry>{entry}; };
    std::atomic<int> uploads{0};
    b.cloudUpload = [&](const Config&, int, const HistoryEntry& archive, std::stop_token) {
        Require(archive.backupFile == entry.backupFile, "Wrong backup");
        uploads++;
        CloudCommandResult r; r.success = true; r.metadataPresent = true; return r;
    };
    b.cloudHistoryPull = [](const Config&, int, std::stop_token) {
        CloudSyncResult r; r.success = true; r.importedHistoryCount = 4; r.duplicateHistoryCount = 1; return r;
    };
    MinecraftInterop api(b, root / "endpoint");
    auto session = NewId();
    Json info = {{"sessionId",session},{"worldRoot",PathUtf8(world)},{"environment","dedicated"}};
    const auto match = Request(api,"match",info).at("targets").at(0);
    Require(match.at("cloudUpload") && match.at("cloudHistoryPull"), "Configured target advertises both commands");
    info["targetRef"] = match.at("targetRef");
    auto bound = Request(api,"bind",info);
    auto ref = Request(api,"catalog",{{"view","latest"},{"targetRef",info["targetRef"]}}).at("backupRef");
    Json intent = {{"operationId",NewId()},{"kind","cloudUpload"},{"targetRef",info["targetRef"]},{"sessionId",session},
        {"bindingId",bound.at("bindingId")},{"admissionRef",bound.at("admissionRef")},{"options",{{"backupRef",ref}}}};
    auto run = [&] {
        Request(api,"submit",intent);
        return Until([&]() -> Json {
            auto s = Request(api,"get",{{"operationId",intent["operationId"]}});
            Require(!s.contains("step"), "Cloud tasks never request world actions");
            return s["state"] == "finished" ? s.at("result") : Json(nullptr);
        });
    };
    auto uploaded = run();
    Require(uploaded.at("backupRef") == ref && uploaded.at("archive") == "uploaded" && uploaded.at("metadata") == "partial"
        && uploaded.at("index") != "published", "Cloud publication outcomes are independent");
    Require(run() == uploaded && uploads == 1, "Duplicate upload is observed, not repeated");
    intent["operationId"] = NewId(); intent["options"]["backupRef"] = "missing";
    Require(Request(api,"submit",intent,false).at("code") == "stale_ref", "Missing archive rejected");
    intent["kind"] = "cloudHistoryPull"; intent["options"] = Json::object();
    auto pulled = run();
    Require(pulled.at("unit") == "records" && pulled.at("imported") == 4 && pulled.at("duplicates") == 1, "History pull counts");
}

void RestoreDecision(const Path& root, bool safeRollback) {
    Backend backend;
    backend.paths.stateRoot = root / "profile";
    Config c;
    c.configId = L"restore";
    c.name = "Restore";
    c.saveRoot = (root / "saves").wstring();
    c.backupPath = (root / "archives").wstring();
    c.worlds = {{L"level", L"Test"}};
    auto world = root / "saves" / "level";
    std::filesystem::create_directories(world);
    FolderRewindFormat::StoragePaths store;
    Require(FolderRewindFormat::TryResolveStoragePaths(c.backupPath, L"level", world.wstring(), store),
            "Storage binding");
    std::filesystem::create_directories(store.backupSubDir);
    std::ofstream(store.backupSubDir / "full.7z").put('x');
    HistoryEntry entry;
    entry.configId = c.configId;
    entry.worldPath = world.wstring();
    entry.worldName = L"level";
    entry.backupFile = L"full.7z";
    entry.timestamp_str = safeRollback ? L"2026-12-01_13-34-14" : L"2026-12-01T13:34:14";
    entry.comment = L"Edited & \u6CE8\u91CA";
    HistoryEntry older = entry;
    older.backupFile = L"legacy.7z";
    older.timestamp_str = L"2026-02-30T13:34:14";
    older.comment.assign(MessageLimit / 5, L'&');
    backend.configs = [c] { return std::map<int, Config>{{0, c}}; };
    backend.history = [entry, older](int, const Config&) { return std::vector<HistoryEntry>{older, entry}; };
    backend.restoreWhitelist = [] { return std::vector<std::wstring>{}; };
    backend.verify = [](const RestoreRequest&, std::stop_token) {
        RestorePlan p;
        p.code = OperationCode::Success;
        return p;
    };
    std::atomic<int> mutations = 0;
    backend.restore = [&](const RestoreRequest&, const RestorePlan&, std::stop_token) {
        ++mutations;
        RestoreResult r;
        r.rollbackAttempted = true;
        r.rollbackSucceeded = safeRollback;
        return r;
    };
    auto user = root / "common";
    MinecraftInterop api(backend, user);
    auto op = NewId(), session = NewId(), handoff = NewId();
    Json worldInfo = {{"sessionId", session}, {"worldRoot", PathUtf8(world)}, {"environment", "dedicated"}};
    auto target = Request(api, "match", worldInfo)["targets"][0]["targetRef"];
    worldInfo["targetRef"] = target;
    auto bind = Request(api, "bind", worldInfo);
    auto latest = Request(api, "catalog", {{"view", "latest"}, {"targetRef", target}});
    auto ref = latest.at("backupRef");
    const auto createdAt = latest.at("createdAt").get<std::string>();
    Require(createdAt.size() == 20 && createdAt.ends_with(":14Z"), "History time was not returned as UTC");
    Require(latest.at("label") == "full.7z" && latest.at("comment") == "Edited & \u6CE8\u91CA",
            "Original comment must be independent of the archive name");
    Json query = {{"view", "backups"}, {"targetRef", target}, {"limit", 1}};
    auto first = Request(api, "catalog", query);
    Require(first.at("items").size() == 1 && first.at("items").front() == latest,
            "Latest and list views disagree about archive metadata");
    query["cursor"] = first.at("nextCursor");
    auto secondPage = Request(api, "catalog", query);
    const auto& legacy = secondPage.at("items").front();
    Require(legacy.at("label") == "legacy.7z" && legacy.contains("backupRef") &&
                    !legacy.contains("createdAt") && !legacy.contains("comment") && !secondPage.contains("nextCursor"),
            "Invalid time or oversized comment must not discard the archive");
    Json intent = {{"operationId", op},
                   {"admissionRef", bind.at("admissionRef")},
                   {"sessionId", session},
                   {"bindingId", bind.at("bindingId")},
                   {"kind", "restore"},
                   {"targetRef", target},
                   {"options", {{"backupRef", ref}}}};
    Request(api, "submit", intent);
    auto get = [&] { return Request(api, "get", {{"operationId", op}, {"sessionId", session}}); };
    auto next = [&](const char* kind) {
        return Until([&]() -> Json {
            auto s = get();
            if (s.contains("step") && s.at("step").at("kind") == kind)
                return s.at("step");
            return nullptr;
        });
    };
    auto exited = next("saveAndExit");
    Json step = {{"operationId", op}, {"stepId", exited.at("stepId")}, {"sessionId", session}, {"verb", "claim"}};
    Request(api, "step", step);
    step["verb"] = "ack";
    step["outcome"] = "released";
    step["handoffId"] = handoff;
    Request(api, "step", step);
    if (safeRollback) {
        auto open = next("open");
        Json action = {{"operationId", op},
                       {"sessionId", session},
                       {"stepId", open["stepId"]},
                       {"verb", "claim"},
                       {"handoffId", handoff}};
        auto wrong = action;
        wrong["handoffId"] = NewId();
        Require(Request(api, "step", wrong, false)["code"] == "step_conflict", "Wrong sidecar claimed open");
        Request(api, "step", action);
        action["verb"] = "ack";
        action["outcome"] = "scriptStarted";
        Request(api, "step", action);
        Request(api, "step", action);
        auto result = Until([&]() -> Json {
            auto s = get();
            return s.value("followUp", std::string{}) == "scriptStarted" ? s : Json(nullptr);
        });
        Require(result["disk"] == "rolledBack" && result.at("result").at("outcome") == "failed",
                "File result independent of restart");
    } else {
        auto result = Until([&]() -> Json {
            auto s = get();
            return s["state"] == "unresolved" ? s : Json(nullptr);
        });
        Require(result["reopen"] == "blocked" && result["recoveryPending"] == true && !result.contains("step"),
                "Unproven rollback kept world stopped");
    }
    Require(mutations == 1, "Restore ran more than once");
    Require(std::filesystem::is_regular_file(user / "guards" / (op + ".json")),
            "Retain gate across unknown rollback or script handoff");
}
void ReadAdmission(const Path& dir) {
    const auto domain = NewId(), first = NewId(), other = NewId();
    const auto world = dir / "world", guards = dir / "guards";
    std::filesystem::create_directories(world);
    {
        TargetGuard read(world, first, domain, guards, true);
        TargetGuard concurrent(world, other, domain, guards, true);
        Require(ReadRecord(guards / (first + ".json")).at("access") == "read",
                "Read ownership was lost during shared admission");
        bool blocked = false;
        try {
            TargetGuard writer(world, NewId(), domain, guards);
        } catch (const Error&) {
            blocked = true;
        }
        Require(blocked, "A write overlapped live reads");
        read.Retain(); // Simulate the durable record remaining after process teardown.
    }
    {
        TargetGuard writer(world, NewId(), domain, guards);
    }
    Require(!std::filesystem::exists(guards / (first + ".json")), "Old read remained despite proof of release");
    {
        TargetGuard uncertain(world, first, domain, guards);
        uncertain.Retain();
    }
    bool blocked = false;
    try {
        TargetGuard reader(world, NewId(), domain, guards, true);
    } catch (const Error&) {
        blocked = true;
    }
    Require(blocked && std::filesystem::exists(guards / (first + ".json")),
            "Uncertain writes must survive process teardown");
}
void Capacity(const Path& dir) {
    Receipts receipts(dir, 1);
    auto id = NewId();
    Json intent = {{"operationId", id}, {"kind", "backup"}};
    Json snap = {{"operationId", id}, {"state", "queued"}, {"kind", "backup"}, {"rev", 1}};
    Require(receipts.Reserve(intent, snap).second, "First reservation");
    Require(!receipts.Reserve(intent, snap).second, "Duplicate should bypass capacity");
    auto another = intent;
    another["operationId"] = NewId();
    bool busy = false;
    try {
        receipts.Reserve(another, snap);
    } catch (const Error& e) {
        busy = std::string(e.what()) == "busy";
    }
    Require(busy && receipts.Get(id) == snap, "Capacity must preserve accepted record");
    Receipts recovered(dir, 1);
    Require(recovered.Get(id)["state"] == "unresolved", "Interrupted operation replayed or reported failed");
}

} // namespace
int main() {
    // The system temporary path can pass through a link, such as /var on macOS.
    const auto root = std::filesystem::canonical(std::filesystem::temp_directory_path()) / NewId();
    try {
        Lifecycle(root);
        CloudHistoryAndUpload(root / "cloud");
        ScopedArchiveChecks(root / "scoped-archive-checks");
        CaptureReceipt(root / "capture-terminal", false);
        CaptureReceipt(root / "capture-recovery", true);
        CancelledBackupThaws(root / "cancelled-backup");
        ReadAdmission(root / "guard-admission");
        Capacity(root / "capacity");
        RestoreDecision(root / "unsafe", false);
        RestoreDecision(root / "rollback", true);
        std::filesystem::remove_all(root);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        std::filesystem::remove_all(root);
        return 1;
    }
}
