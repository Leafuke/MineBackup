#include "MinecraftInterop.h"
#include "InteropTargetGuard.h"
#include "Logging.h"
#include "NativePath.h"
#include "PathIdentity.h"
#include "RuntimeFileLock.h"
#include "text_to_text.h"

namespace minebackup::interop {
using namespace std::chrono_literals;
namespace {
std::wstring W(const Json& j) { return utf8_to_wstring(j.get<std::string>()); }
void AppendBackupWarnings(Json& codes, const std::vector<Diagnostic>& diagnostics, bool coordinationLost) {
    auto append = [&](const std::string& code) {
        if (std::find(codes.begin(), codes.end(), code) == codes.end())
            codes.push_back(code);
    };
    if (coordinationLost) append("coordination_lost");
    for (const auto& diagnostic : diagnostics) {
        if (diagnostic.severity == DiagnosticSeverity::Warning)
            append(diagnostic.eventId == "backup.coordination_lost" ? "coordination_lost" : diagnostic.eventId);
    }
}

BackupRequest BuildBackup(const Target& t, const Json& opts) {
    BackupRequest b;
    b.config = t.config;
    b.world = {t.config.configId, t.world};
    b.sourcePath = t.root;
    b.displayName = t.world;
    b.legacyConfigIndex = t.index;
    b.comment = utf8_to_wstring(opts.value("comment", std::string{}));
    b.protect = opts.value("protect", false);
    if (opts.contains("mode"))
        b.config.backupMode = opts.at("mode") == "full" ? 1 : 2;
    if (opts.contains("compression")) {
        auto& c = opts.at("compression");
        b.config.zipMethod = W(c.at("method"));
        b.config.zipLevel = c.at("level").get<int>();
    }
    for (auto key : {"blacklist", "whitelist"})
        if (opts.contains(key)) {
            auto& rules = key == std::string_view("whitelist") ? b.backupWhitelist : b.config.blacklist;
            for (auto& v : opts.at(key)) {
                auto value = W(v);
                if (std::find(rules.begin(), rules.end(), value) == rules.end())
                    rules.push_back(value);
            }
        }
    if (opts.contains("scope")) {
        auto& s = opts.at("scope");
        b.backupScope = s.at("kind") == "full" ? L"full" : L"selected-regions";
        if (s.contains("dimensions"))
            for (auto& d : s.at("dimensions")) {
                if (!b.scopeDimensions.empty())
                    b.scopeDimensions += L",";
                b.scopeDimensions += W(d);
            }
        if (s.contains("areas"))
            for (auto& a : s.at("areas")) {
                if (!b.scopeAreas.empty())
                    b.scopeAreas += L"\n";
                for (std::size_t i = 0; i < a.size(); ++i) {
                    if (i)
                        b.scopeAreas += L",";
                    b.scopeAreas += std::to_wstring(a[i].get<int>());
                }
            }
    }
    return b;
}
} // namespace
Json MinecraftInterop::Ask(const std::string& op, const std::string& session, const std::string& ref,
                           const std::string& kind, std::stop_token token, const std::string& release,
                           const std::string& handoff) {
    const auto stepId = NewId();
    Json step = {{"stepId", stepId}, {"kind", kind},        {"sessionId", session},
                 {"targetRef", ref}, {"status", "pending"}, {"remainingMs", 5000}};
    if (!release.empty())
        step["releasesStepId"] = release;
    Json snap;
    {
        std::lock_guard lock(mutex_);
        if (!bindings_.contains(session) || bindings_.at(session).target != ref)
            throw Error("stale_binding");
        steps_[op] = {step, now_() + 5s, session, {}, handoff};
        if (kind == "open") {
            auto identity = RestoreTree::Identity(bindings_.at(session).root);
            if (!identity) {
                steps_.erase(op);
                throw Error("target_unverified");
            }
            steps_.at(op).expectedWorld = identity;
        }
        snap = receipts_.Update(op, [&](Json& s) {
            s["step"] = step;
            if (s["state"] != "finished")
                s["phase"] = "waitingGame";
        });
    }
    Changed(op, session, snap);
    std::unique_lock lock(mutex_);
    for (;;) {
        auto& action = steps_.at(op);
        if (action.ack) {
            auto answer = *action.ack;

            steps_.erase(op);
            auto done = receipts_.Get(op);
            lock.unlock();
            Changed(op, session, done);
            const auto outcome = Text(answer, "outcome");
            if (kind != "open" && (outcome == "failed" || outcome == "abandoned"))
                throw Error("operation_failed");
            return answer;
        }
        if (stopping_ || token.stop_requested() || !bindings_.contains(session) || now_() >= action.deadline) {
            steps_.erase(op);
            receipts_.Update(op, [](Json& s) { s.erase("step"); });
            throw Error("step_expired");
        }
        auto until = std::min(action.deadline, now_() + 1s);
        cv_.wait_for(lock, until - now_());
        if (steps_.at(op).value.at("status") == "pending") {
            lock.unlock();
            Changed(op, session, snap);
            lock.lock();
        }
    }
}
Json MinecraftInterop::GameStep(const Json& b) {
    Fields(b, {"operationId", "sessionId", "stepId", "verb", "outcome", "handoffId", "continuous"});
    auto op = Id(b, "operationId"), s = Id(b, "sessionId"), step = Id(b, "stepId"), verb = Text(b, "verb");
    std::lock_guard lock(mutex_);
    if (auto saved = receipts_.PreviousAck(op, b))
        return *saved;
    auto it = steps_.find(op);
    if (it == steps_.end() || it->second.owner != s || it->second.value.at("stepId") != step ||
        now_() >= it->second.deadline)
        throw Error("step_expired");
    auto& a = it->second;
    if (!a.handoff.empty() && b.value("handoffId", std::string{}) != a.handoff)
        throw Error("step_conflict");
    auto k = Text(a.value, "kind");
    if (verb == "claim") {
        if (b.contains("outcome") || b.contains("continuous"))
            throw Error("invalid_message");
        if (!bindings_.contains(s) || a.value.at("targetRef") != bindings_.at(s).target)
            throw Error("stale_binding");
        if (k == "open" && a.value.at("status") == "pending") {
            const auto& root = bindings_.at(s).root;
            if (!a.expectedWorld || RestoreTree::Identity(root) != a.expectedWorld ||
                !ProbeRuntimeWorldUse(root).IsFree())
                throw Error("world_in_use");
        }
        if (a.value["status"] == "claimed" && now_() >= a.claimDeadline)
            throw Error("step_expired");
        if (a.value["status"] == "pending") {
            auto deadline = now_() + (k == "open" ? 5s : 30s);
            receipts_.Update(op, [&](Json& snapshot) { snapshot["step"]["status"] = "claimed"; });
            a.value["status"] = "claimed";
            a.deadline = k == "open" ? now_() + 30s : deadline;
            a.claimDeadline = deadline;
            cv_.notify_all();
        }
        return {{"kind", k},
                {"stepId", step},
                {"remainingMs",
                 std::max<std::int64_t>(
                     0, std::chrono::duration_cast<std::chrono::milliseconds>(a.claimDeadline - now_()).count())}};
    }
    if (verb != "ack" || a.value.at("status") != "claimed")
        throw Error("step_conflict");
    auto outcome = Text(b, "outcome");
    bool ok = outcome == "failed" || outcome == "abandoned" || (k == "saveAndFreeze" && outcome == "frozen") ||
              (k == "thaw" && outcome == "thawed") || (k == "saveAndExit" && outcome == "released") ||
              (k == "open" && (outcome == (a.handoff.empty() ? "opened" : "scriptStarted")));
    if (!ok)
        throw Error("step_conflict");
    if (k == "thaw" && outcome == "thawed" && (!b.contains("continuous") || !b.at("continuous").is_boolean()))
        throw Error("invalid_message");
    if (k == "saveAndExit" && outcome == "released" && bindings_.at(s).environment == "dedicated")
        Id(b, "handoffId");
    if (a.ack && *a.ack != b)
        throw Error("step_conflict");
    receipts_.RecordAck(op, b);
    a.ack = b;
    if (k == "open" && outcome == "opened" && a.expectedWorld &&
        RestoreTree::Identity(bindings_.at(s).root) == a.expectedWorld)
        bindings_.at(s).physical = a.expectedWorld;
    cv_.notify_all();
    return receipts_.Get(op);
}
void MinecraftInterop::Run(std::stop_token stop) {
    for (;;) {
        Work w;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, stop, [&] { return !queue_.empty() || stopping_; });
            if (queue_.empty() && (stopping_ || stop.stop_requested()))
                return;
            if (queue_.empty())
                continue;
            w = std::move(queue_.front());
            queue_.pop_front();
        }
        const auto op = Text(w.intent, "operationId"), origin = Text(w.intent, "sessionId");
        try {
            if (stop.stop_requested()) {
                Update(op, origin, [](Json& s) {
                    s["state"] = "finished";
                    s["result"] = {{"outcome", "cancelled"}};
                });
            } else
                Execute(w, stop);
        } catch (const std::exception& e) {
            try {
                auto previous = receipts_.Get(op);
                if (previous.at("state") != "finished" && previous.at("state") != "unresolved") {
                    const auto error = dynamic_cast<const Error*>(&e);
                    const bool uncertain = error && std::string_view(error->what()) == "result_unknown";
                    Update(op, origin, [&](Json& s) {
                        if (uncertain) {
                            s["state"] = "unresolved";
                            s.erase("step");
                            s["warningCodes"] = {"result_unknown"};
                            return;
                        }
                        s["state"] = "finished";
                        s.erase("step");
                        s["result"] = {{"outcome", "failed"},
                                       {"code", error ? error->what() : "operation_failed"}};
                        if (s.at("kind") == "restore")
                            s["result"]["backupRef"] = w.intent.at("options").at("backupRef");
                    });
                }
            } catch (...) {
            }
        }
        MB_LOG_INFO(logging::LogCategory::KnotLink, "interop.work.settled", "Settled interop operation {}", op);
    }
}
std::optional<BackupResult> MinecraftInterop::LocalBackup(const BackupRequest& r, const BackupRun& run,
                                                          std::stop_token stop) {
    if (!HasBinding(r.sourcePath))
        return std::nullopt;
    BackupResult result;
    Work w;
    w.targets.push_back(LocalTarget(r.config, r.world.relativePath, r.sourcePath));
    auto ref = w.targets[0].ref, op = NewId();
    std::string session;
    {
        std::lock_guard lock(mutex_);
        for (auto& [id, b] : bindings_)
            if (b.target == ref) {
                if (!session.empty())
                    throw Error("target_ambiguous");
                session = id;
            }
        if (session.empty() || stopping_)
            throw Error("stale_binding");
    }
    w.intent = {{"operationId", op},
                {"kind", "backup"},
                {"sessionId", session},
                {"targetRef", ref},
                {"options", {{"protect", r.protect}}},
                {"initiator", "software"}};
    w.originalBackup = &r;
    w.runBackup = [&](BackupExecutionOptions opts) {
        result = run(std::move(opts));
        return result;
    };
    auto saved = receipts_.Reserve(
        w.intent, {{"operationId", op}, {"kind", "backup"}, {"targetRef", ref}, {"rev", 1}, {"state", "queued"}});
    if (!saved.second)
        throw Error("request_conflict");
    try {
        Execute(w, stop);
    } catch (const std::exception& error) {
        auto s = receipts_.Get(op);
        if (s.at("state") != "finished" && s.at("state") != "unresolved")
            Update(op, session, [&](Json& x) {
                if (dynamic_cast<const Error*>(&error) && std::string_view(error.what()) == "result_unknown") {
                    x["state"] = "unresolved";
                    x["warningCodes"] = {"result_unknown"};
                    return;
                }
                x["state"] = "finished";
                x["result"] = {{"outcome", "failed"}, {"code", "operation_failed"}};
            });
        throw;
    }
    return result;
}
std::optional<RestoreResult> MinecraftInterop::LocalRestore(const RestoreRequest& r, const RestoreRun& run,
                                                            std::stop_token stop) {
    auto root = Path(r.config.saveRoot) / r.world.relativePath;
    if (!HasBinding(root))
        return std::nullopt;
    Work w;
    w.targets.push_back(LocalTarget(r.config, r.world.relativePath, root));
    auto ref = w.targets[0].ref, op = NewId();
    std::string session;
    {
        std::lock_guard lock(mutex_);
        for (auto& [id, b] : bindings_)
            if (b.target == ref) {
                if (!session.empty())
                    throw Error("target_ambiguous");
                session = id;
            }
        if (session.empty() || stopping_)
            throw Error("stale_binding");
    }
    std::string backupRef;
    for (auto& [item, e] : Archives(w.targets[0]))
        if (e.backupFile == r.archive.filename().wstring() && item.at("local") == true) {
            if (w.archive)
                throw Error("stale_ref");
            w.archive = e;
            backupRef = Text(item, "backupRef");
        }
    if (!w.archive)
        throw Error("stale_ref");
    const std::string mode = r.mode == RestoreMode::Clean ? "clean" : "overwrite";
    w.intent = {{"operationId", op},
                {"kind", "restore"},
                {"sessionId", session},
                {"targetRef", ref},
                {"options", {{"backupRef", backupRef}, {"mode", mode}}},
                {"initiator", "software"}};
    RestoreResult result;
    w.originalRestore = &r;
    w.runRestore = [&](const RestorePlan& p) {
        result = run(p);
        return result;
    };
    auto saved = receipts_.Reserve(w.intent, {{"operationId", op},
                                              {"kind", "restore"},
                                              {"targetRef", ref},
                                              {"rev", 1},
                                              {"state", "queued"},
                                              {"disk", "untouched"},
                                              {"reopen", "blocked"},
                                              {"recoveryPending", false},
                                              {"effectiveMode", mode}});
    if (!saved.second)
        throw Error("request_conflict");
    try {
        Execute(w, stop);
    } catch (...) {
        auto s = receipts_.Get(op);
        if (s.at("state") != "finished" && s.at("state") != "unresolved")
            Update(op, session, [&](Json& x) {
                x["state"] = "finished";
                x["result"] = {{"outcome", "failed"}, {"code", "operation_failed"}, {"backupRef", backupRef}};
            });
        throw;
    }
    return result;
}
void MinecraftInterop::Execute(const Work& w, std::stop_token stop) {
    const auto op = Text(w.intent, "operationId"), origin = Text(w.intent, "sessionId"),
               kind = Text(w.intent, "kind");
    const auto& opts = w.intent.at("options");
    Update(op, origin, [](Json& s) {
        s["state"] = "running";
        s["phase"] = "preflight";
    });
    Json counts = {{"created", 0}, {"unchanged", 0}, {"failed", 0}, {"cancelled", 0}};
    Json batchWarnings = Json::array();
    Json failures = Json::array();
    std::string batchFailureCode;
    auto recordBatchFailure = [&](const Target& target, std::string_view code) {
        if (failures.size() < 32)
            failures.push_back(target.ref);
        if (batchFailureCode.empty())
            batchFailureCode = code;
        else if (batchFailureCode != code)
            batchFailureCode = "operation_failed";
    };
    for (const auto& t : w.targets) {
        if (kind == "backupAll" && stop.stop_requested()) {
            counts["cancelled"] = counts["cancelled"].get<int>() + 1;
            continue;
        }
        try {
            // Recheck the approved target and exact archive after waiting in the queue.
            const auto current = Targets();
            const auto selected = std::find_if(current.begin(), current.end(), [&](const auto& target) {
                return target.ref == t.ref;
            });
            if (selected == current.end())
                throw Error("stale_binding");
            if (const auto problem = StorageProblem(*selected, current))
                throw Error(problem);
            if (t.archiveDirectory.empty())
                throw Error("target_unverified");
            const auto archive = PathIdentity::Compare(t.archiveDirectory, selected->archiveDirectory, true);
            if (archive.relation == PathIdentity::Relation::Unknown)
                throw Error("target_unverified");
            if (archive.relation == PathIdentity::Relation::Different)
                throw Error("stale_binding");
            std::optional<Binding> actor;
            {
                std::lock_guard lock(mutex_);
                for (auto& [sid, b] : bindings_)
                    if (b.target == t.ref) {
                        if (actor)
                            throw Error("target_ambiguous");
                        actor = b;
                    }
            }
            if (!opts.value("explicitTarget", false) && (!actor || actor->session != origin))
                throw Error("stale_binding");
            if (!actor && kind == "backup" && opts.value("protect", false) &&
                !ProbeRuntimeWorldUse(t.root).IsFree())
                throw Error("world_in_use");
            if (actor && (!RestoreTree::Identity(t.root) || actor->physical != RestoreTree::Identity(t.root)))
                throw Error("stale_binding");
            TargetGuard guard(t.root, op, Domain(), userDir_ / "guards", kind != "restore");
            if (w.archive) {
                bool valid = false;
                for (auto& [item, e] : Archives(t))
                    if (item.at("local") == true && item.at("backupRef") == opts.at("backupRef"))
                        valid = true;
                if (!valid)
                    throw Error("stale_ref");
            }
            if (kind == "cloudUpload" || kind == "cloudHistoryPull") {
                if (stop.stop_requested() || selected->index != t.index || !selected->config.cloudSyncEnabled ||
                    selected->config.rcloneRemotePath != t.config.rcloneRemotePath || selected->config.rclonePath != t.config.rclonePath ||
                    selected->config.cloudWorkingDirectory != t.config.cloudWorkingDirectory)
                    throw Error("stale_binding");
                Json result;
                bool success;
                if (kind == "cloudUpload") {
                    const auto r = backend_.cloudUpload(t.config, t.index, *w.archive, stop);
                    success = r.success;
                    result = {{"backupRef", opts.at("backupRef")}, {"archive", success ? "uploaded" : "unconfirmed"},
                              {"metadata", !success ? "unconfirmed" : !r.metadataPresent ? "absent" : r.metadataComplete ? "published" : "partial"},
                              {"index", r.indexPublished ? "published" : t.config.cloudSyncHistoryAfterUpload ? "unconfirmed" : "disabled"}};
                } else {
                    const auto r = backend_.cloudHistoryPull(t.config, t.index, stop);
                    success = r.success;
                    result = {{"unit", "records"}, {"imported", r.importedHistoryCount}, {"duplicates", r.duplicateHistoryCount},
                              {"unmatched", r.analysis.unmappedEntries}, {"conflicts", r.analysis.ambiguousEntries}};
                }
                result["outcome"] = success ? "succeeded" : "failed";
                if (!success) result["code"] = "cloud_operation_failed";
                Update(op, origin, [&](Json& s) { s["state"] = "finished"; s["result"] = result; });
                continue;
            }
            if (kind == "setImportance") {
                auto r = backend_.setImportance(t.config, t.world, w.archive->backupFile,
                                                opts.at("important").get<bool>());
                if (!r.success)
                    throw Error("operation_failed");
                Update(op, origin, [&](Json& s) {
                    s["state"] = "finished";
                    s["result"] = {
                        {"outcome", "succeeded"}, {"important", r.important}, {"backupRef", opts.at("backupRef")}};
                });
                continue;
            }
            if (kind == "restore") {
                RestoreRequest r;
                r.config = t.config;
                r.world = {t.config.configId, t.world};
                r.archive = w.archive->backupFile;
                r.mode = opts.value("mode", std::string("clean")) == "clean" ? RestoreMode::Clean
                                                                             : RestoreMode::Overwrite;
                r.preservePlayerData = opts.value("preservePlayerData", false);
                r.confirmPartialClean = opts.value("confirmPartialClean", false);
                r.restorePreserve = backend_.restoreWhitelist();
                if (opts.contains("preservePaths"))
                    for (auto& v : opts.at("preservePaths"))
                        r.restorePreservePaths.push_back(W(v));
                if (opts.contains("whitelist"))
                    for (auto& v : opts.at("whitelist"))
                        r.restorePreserve.push_back(W(v));
                if (w.originalRestore)
                    r = *w.originalRestore;
                auto plan = backend_.verify(r, stop);
                if (!IsSuccessful(plan.code))
                    throw Error("operation_failed");
                std::string handoff;
                if (actor) {
                    auto ack = Ask(op, actor->session, t.ref, "saveAndExit", stop);
                    handoff = ack.value("handoffId", std::string{});
                }
                if (!ProbeRuntimeWorldUse(t.root).IsFree())
                    throw Error("world_in_use");
                Update(op, origin, [](Json& s) {
                    s["disk"] = "unknown";
                    s["phase"] = "committing";
                    s["recoveryPending"] = true;
                });
                RestoreResult restored;
                try {
                    restored = w.runRestore ? w.runRestore(plan) : backend_.restore(r, plan, stop);
                } catch (...) {
                    guard.Retain();
                    Update(op, origin, [](Json& s) {
                        s["state"] = "unresolved";
                        s["phase"] = "recovering";
                        s["reopen"] = "blocked";
                    });
                    return;
                }
                bool recovery = restored.rollbackAttempted && !restored.rollbackSucceeded;
                if (recovery)
                    guard.Retain();
                const bool committed = IsSuccessful(restored.code);
                Update(op, origin, [&](Json& s) {
                    s["disk"] = committed                    ? "committed"
                                : restored.rollbackSucceeded ? "rolledBack"
                                : recovery                   ? "unknown"
                                                             : "untouched";
                    s["recoveryPending"] = recovery;
                    s["reopen"] = recovery ? "blocked" : actor ? "eligible" : "notRequested";
                    s["state"] = recovery ? "unresolved" : "finished";
                    if (recovery) {
                        s["phase"] = "recovering";
                        s["warningCodes"] = {"recovery_required"};
                    } else {
                        s["result"] = {{"outcome", committed                                   ? "succeeded"
                                                   : restored.code == OperationCode::Cancelled ? "cancelled"
                                                                                               : "failed"},
                                       {"backupRef", opts.at("backupRef")}};
                        if (!committed)
                            s["result"]["code"] = "operation_failed";
                        if (actor)
                            s["followUp"] = "waiting";
                    }
                });
                if (actor && !recovery) {
                    try {
                        std::error_code identityError;
                        if (!NativeFs::equivalent(actor->root, t.root, identityError) || identityError)
                            throw Error("target_unverified");
                        if (!ProbeRuntimeWorldUse(t.root).IsFree())
                            throw Error("world_in_use");
                        if (!handoff.empty()) {
                            const auto identity = RestoreTree::Identity(t.root);
                            if (!identity)
                                throw Error("target_unverified");
                            receipts_.RememberOpen(op, handoff, *identity);
                        }
                        auto outcome = Ask(op, actor->session, t.ref, "open", stop, {}, handoff).at("outcome");
                        if (outcome == "scriptStarted")
                            guard.Retain();
                        Update(op, origin, [&](Json& s) {
                            s["reopen"] = "blocked";
                            s["followUp"] = outcome == "failed" ? Json("openFailed") : outcome;
                        });
                    } catch (...) {
                        guard.Retain();
                        Update(op, origin, [&](Json& s) {
                            s["reopen"] = "blocked";
                            s["followUp"] = "unconfirmed";
                        });
                    }
                }
                continue;
            }
            auto request = w.originalBackup ? *w.originalBackup : BuildBackup(t, opts);
            std::string frozen;
            auto end = Clock::time_point::max();
            bool released = false, continuous = false;
            auto thaw = [&]() {
                if (released)
                    return continuous;
                released = true;
                if (frozen.empty())
                    return !actor;
                try {
                    const auto finished = now_();
                    // Cleanup uses the existing finite step budgets even after an operation is cancelled.
                    const auto ack = Ask(op, actor->session, t.ref, "thaw", {}, frozen);
                    continuous = ack.at("continuous") == true && finished < end;
                } catch (...) {
                    continuous = false;
                }
                return continuous;
            };
            BackupExecutionOptions options;
            if (actor) {
                end = now_() + 150s;
                try {
                    frozen = Text(Ask(op, actor->session, t.ref, "saveAndFreeze", stop), "stepId");
                } catch (...) {
                    if (request.protect)
                        throw;
                }
                options.coordinatedRead = !frozen.empty();
                options.finishLiveRead = [&] {
                    const bool sealed = thaw();
                    try {
                        Update(op, origin, [](Json& s) { s["phase"] = "processing"; });
                    } catch (const std::exception& error) {
                        MB_LOG_WARNING(logging::LogCategory::KnotLink, "interop.backup.phase_update_failed",
                                       "Could not publish the processing phase for {}: {}", op, error.what());
                    }
                    return sealed;
                };
            }
            if (kind == "backup")
                options.beforeNewHistoryEntry = [&](const HistoryEntry& e, const Path& p,
                                                    const std::vector<Diagnostic>& diagnostics) {
                    Json candidate = {{"targetRef", t.ref}, {"backupRef", ArchiveRef(t, e, p, true)},
                                      {"protect", request.protect}};
                    Json warnings = Json::array();
                    AppendBackupWarnings(warnings, diagnostics, actor.has_value() && !continuous);
                    if (!warnings.empty()) candidate["warningCodes"] = std::move(warnings);
                    receipts_.RememberBackup(op, std::move(candidate));
                };
            Update(op, origin, [](Json& s) { s["phase"] = "reading"; });
            options.onLocalCommit = [&](const BackupResult& r) {
                if (kind != "backup")
                    return;
                Json result = {{"outcome", "succeeded"},
                               {"effect", r.outcome == BackupOutcome::Created ? "created"
                                          : request.protect                   ? "reused"
                                                                              : "unchanged"}};
                if (r.historyEntry) {
                    for (auto& [item, e] : Archives(t))
                        if (e.backupFile == r.historyEntry->backupFile &&
                            e.timestamp_str == r.historyEntry->timestamp_str) {
                            result["backupRef"] = item.at("backupRef");
                            break;
                        }
                    if (request.protect)
                        result["important"] = r.historyEntry->isImportant;
                }
                if ((request.protect || r.outcome == BackupOutcome::Created) && !result.contains("backupRef"))
                    throw Error("result_unknown");
                Json warnings = Json::array();
                AppendBackupWarnings(warnings, r.diagnostics, actor.has_value() && !continuous);
                Update(op, origin, [&](Json& s) {
                    s["state"] = "finished";
                    s["result"] = result;
                    if (!warnings.empty()) s["warningCodes"] = warnings;
                });
            };
            BackupResult r;
            try {
                r = w.runBackup ? w.runBackup(options) : backend_.backup(request, options, stop);
            } catch (...) {
                thaw();
                throw;
            }
            thaw();
            if (kind == "backup") {
                const auto saved = receipts_.Get(op);
                if (saved.at("state") == "finished") {
                    const auto previous = saved.value("warningCodes", Json::array());
                    auto warnings = previous;
                    AppendBackupWarnings(warnings, r.diagnostics, actor.has_value() && !continuous);
                    if (warnings != previous)
                        Update(op, origin, [&](Json& s) { s["warningCodes"] = warnings; });
                } else if (!IsSuccessful(r.code)) {
                    Update(op, origin, [&](Json& s) {
                        s["state"] = "finished";
                        s["result"] = {{"outcome", r.code == OperationCode::Cancelled ? "cancelled" : "failed"},
                                       {"code", "operation_failed"}};
                        if (!r.diagnostics.empty()) {
                            s["result"]["detailCode"] = r.diagnostics.front().eventId;
                            MB_LOG_WARNING(logging::LogCategory::KnotLink, "interop.backup.failed",
                                           "Backup {}: {}", op, r.diagnostics.front().eventId);
                        }
                    });
                } else
                    options.onLocalCommit(r);
            } else if (kind == "backupAll") {
                const char* key = r.code == OperationCode::Cancelled    ? "cancelled"
                                  : !IsSuccessful(r.code)               ? "failed"
                                  : r.outcome == BackupOutcome::Created ? "created"
                                                                        : "unchanged";
                counts[key] = counts[key].get<int>() + 1;
                if (r.code != OperationCode::Cancelled && !IsSuccessful(r.code))
                    recordBatchFailure(t, "operation_failed");
                if (IsSuccessful(r.code))
                    AppendBackupWarnings(batchWarnings, r.diagnostics, actor.has_value() && !continuous);
            }
        } catch (const std::exception& error) {
            if (kind != "backupAll")
                throw;
            counts["failed"] = counts["failed"].get<int>() + 1;
            const auto* rejection = dynamic_cast<const Error*>(&error);
            const std::string_view code = rejection ? rejection->what() : "operation_failed";
            recordBatchFailure(t, code == "storage_conflict" || code == "target_unverified" ? code : "operation_failed");
        }
    }
    if (kind == "backupAll")
        Update(op, origin, [&](Json& s) {
            s["state"] = "finished";
            s["result"] = {{"outcome", counts["failed"] != 0      ? "failed"
                                       : counts["cancelled"] != 0 ? "cancelled"
                                                                  : "succeeded"},
                           {"counts", counts},
                           {"failedTargets", failures}};
            if (!batchFailureCode.empty())
                s["result"]["code"] = batchFailureCode;
            if (!batchWarnings.empty())
                s["warningCodes"] = batchWarnings;
        });
}
} // namespace minebackup::interop
