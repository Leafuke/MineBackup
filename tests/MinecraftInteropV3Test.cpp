#include "MinecraftInterop.h"
#include "InteropTargetGuard.h"
#include "FolderRewindFormat.h"

#include <atomic>
#include <fstream>
#include <future>
#include <iostream>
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
    backend.configs = [cfg] { return std::map<int, Config>{{3, cfg}}; };
    backend.history = [](int, const Config&) { return std::vector<HistoryEntry>{}; };
    std::atomic<int> executed = 0;
    std::atomic<int> elapsed = 0;
    backend.backup = [&](const BackupRequest&, BackupExecutionOptions opts, std::stop_token) {
        ++executed;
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
        Require(targets.size() == 1, "Did not bind exact configured world");
        std::filesystem::create_directories(root / "unconfigured");
        auto other = match;
        other["worldRoot"] = PathUtf8(root / "unconfigured");
        Require(Request(api, "match", other).at("targets").empty(), "Picked unrelated active world");
        match["targetRef"] = targets[0].at("targetRef");
        auto bind = Request(api, "bind", match);
        submit = {{"operationId", op},
                  {"kind", "backup"},
                  {"targetRef", match.at("targetRef")},
                  {"options", Json::object()},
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
    backend.configs = [c] { return std::map<int, Config>{{0, c}}; };
    backend.history = [entry](int, const Config&) { return std::vector<HistoryEntry>{entry}; };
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
    auto ref = Request(api, "catalog", {{"view", "latest"}, {"targetRef", target}})["backupRef"];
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
    auto root = std::filesystem::temp_directory_path() / NewId();
    try {
        Lifecycle(root);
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
