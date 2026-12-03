#include "RuntimeRetentionService.h"
#include "RetentionTransaction.h"
#include "FolderRewindMetadataStore.h"
#include "PathIdentity.h"
#include "NativePath.h"
#include "WorldIdentity.h"
#include "Logging.h"
#include "Sha256.h"
#include "text_to_text.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

using namespace std;
using nlohmann::json;
namespace fs = std::filesystem;
namespace {
using retention::Source;
mutex maintenanceMutex;
mutex queueMutex;
struct IdleCheck {
    weak_ptr<const HistorySnapshot> history;
    map<int, Config> configs;
    chrono::steady_clock::time_point next;
    uint64_t demand = 0;
};
mutex idleMutex;
IdleCheck idle;
atomic<uint64_t> demandRevision = 0;
mutex admissionMutex;
condition_variable admissionChanged;
size_t foregroundCount = 0;
optional<stop_source> activeAutomatic;
long long Now() {
    return chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count();
}
string Key(const Source &s) {
    auto identity = wstring_to_utf8(s.config.configId) + "\n" +
                    wstring_to_utf8(PathIdentity::BuildPathIdentityKey(s.path)) + "\n" +
                    wstring_to_utf8(PathIdentity::BuildPathIdentityKey(s.storage.backupSubDir));
    Sha256 hash;
    hash.Update(identity.data(), identity.size());
    return hash.FinalHex();
}
fs::path RowFile(const AppPaths &paths, const Source &s) {
    return paths.stateRoot / "retention" / (Key(s) + ".json");
}
json ReadRow(const fs::path &file) {
    if (!fs::exists(file))
        return json::object();
    // This file schedules work; corrupted display state never authorizes physical deletion.
    if (fs::file_size(file) > 16u * 1024u * 1024u)
        return {{"pending", true}};
    NativeFs::ifstream in(file, ios::binary);
    auto row = json::parse(in, nullptr, false);
    if (!row.is_object() || !row.value("report", json::object()).is_object() ||
        (row.contains("pending") && !row["pending"].is_boolean()) ||
        (row.contains("generation") && !row["generation"].is_number_unsigned()) ||
        (row.contains("lastAttempt") && !row["lastAttempt"].is_number_integer()) ||
        (row.contains("retryAt") && !row["retryAt"].is_number_integer()) ||
        (row.contains("failures") && !row["failures"].is_number_integer()) ||
        (row.contains("signature") && !row["signature"].is_string()) ||
        (row.contains("auxiliarySource") && !row["auxiliarySource"].is_boolean()))
        return {{"pending", true}};
    return row;
}
void WriteRow(const fs::path &file, const json &row) {
    if (!AtomicFileWriter::WriteText(file, row.dump(), {.keepBackup = false}).IsDurable())
        throw runtime_error("Cannot save retention maintenance state");
}
string Signature(const Source &s, const vector<HistoryEntry> &rows) {
    Sha256 hash;
    const auto policy = to_string(s.config.keepCount) + "/" + to_string(s.config.backupMode);
    hash.Update(policy.data(), policy.size());
    for (const auto &e : rows) {
        if (!e.worldPath.empty() ? !PathIdentity::PathsEqual(s.path, e.worldPath)
                                 : e.worldName != s.storage.folderName)
            continue;
        auto data =
            wstring_to_utf8(e.backupFile) + (e.isImportant ? "!" : ".") + (retention::CloudCopy(e) ? "c" : ".");
        hash.Update(data.data(), data.size());
    }
    return hash.FinalHex();
}
// Configured worlds already reject colliding stores. Independent auxiliary Full snapshots
// can share a folder name: prove ownership file by file before admitting either source.
set<wstring> ForeignArchives(const Source &source, const vector<Source> &group,
                             const HistoryRepository &history) {
    set<wstring> files;
    if (group.size() == 1)
        return files;
    for (const auto &peer : group) {
        if (!source.auxiliary || !peer.auxiliary)
            throw runtime_error("shared_archive_storage");
        if (peer.config.configId == source.config.configId && PathIdentity::PathsEqual(peer.path, source.path))
            continue;
        const auto entries = history.EntriesForConfig(peer.config.configId);
        for (const auto &entry : *entries) {
            if (entry.worldPath.empty() || !PathIdentity::PathsEqual(entry.worldPath, peer.path))
                continue;
            if (!FolderRewindFormat::IsSafeSinglePathSegment(entry.backupFile))
                throw runtime_error("ambiguous_history");
            if (!fs::exists(peer.storage.backupSubDir / entry.backupFile))
                continue;
            FolderRewindFormat::ChangeRecord record;
            if (!FolderRewindMetadataStore::LoadRecord(peer.storage.metadataDir, entry.backupFile, record) ||
                record.archiveFileName != entry.backupFile ||
                !FolderRewindFormat::IsFullLikeBackupType(record.backupType) ||
                !record.previousBackupFileName.empty() ||
                (!record.basedOnFullBackup.empty() && record.basedOnFullBackup != entry.backupFile))
                throw runtime_error("shared_archive_dependency");
            files.insert(entry.backupFile);
        }
    }
    return files;
}
json EmptyReport(const Source &s) {
    return {{"source", wstring_to_utf8(s.world)},
            {"sourcePath", wstring_to_utf8(s.path)},
            {"status", "idle"},
            {"targetCount", !s.auxiliary && s.config.backupMode == 3 ? 1 : s.config.keepCount},
            {"healthyCount", 0},
            {"deletedCount", 0},
            {"rewrittenCount", 0},
            {"reclaimedBytes", 0},
            {"createdBytes", 0},
            {"netReleasedBytes", 0},
            {"reasons", json::object()},
            {"candidates", json::array()}};
}
} // namespace
RuntimeRetentionService::RuntimeRetentionService(HistoryRepository &history, fs::path file,
                                                 map<int, Config> configs, AppPaths paths,
                                                 ArchiveRunner::ProcessExecutor executor, ToolResolver resolver,
                                                 ConfigSnapshot liveConfigs)
    : history_(history), historyFile_(std::move(file)), configs_(std::move(configs)), paths_(std::move(paths)),
      processExecutor_(std::move(executor)),
      toolResolver_(resolver ? std::move(resolver) : ExternalToolManager::ResolveSevenZip),
      liveConfigs_(std::move(liveConfigs)) {
    if (paths_.stateRoot.empty())
        paths_.stateRoot = historyFile_.parent_path() / "state";
}
shared_ptr<void> RuntimeRetentionService::Foreground() {
    unique_lock lock(admissionMutex);
    ++foregroundCount;
    if (activeAutomatic)
        activeAutomatic->request_stop();
    admissionChanged.wait(lock, [] { return !activeAutomatic; });
    return shared_ptr<void>(nullptr, [](void *) {
        lock_guard lock(admissionMutex);
        --foregroundCount;
    });
}
void RuntimeRetentionService::Request(const BackupRequest &request, const HistoryEntry &created) {
    if (FolderRewindFormat::IsPartialBackupType(created.backupFile) ||
        FolderRewindFormat::IsPartialBackupType(created.backupType))
        return;
    if (request.config.keepCount <= 0 && (request.auxiliarySource || request.config.backupMode != 3))
        return;
    Source source{request.config, request.world.relativePath, request.sourcePath.wstring(),
                  request.auxiliarySource};
    if (!FolderRewindFormat::TryResolveStoragePaths(request.config.backupPath, created.worldName,
                                                    created.worldPath, source.storage))
        return;
    lock_guard lock(queueMutex);
    auto file = RowFile(paths_, source);
    auto row = ReadRow(file);
    row["generation"] = row.value("generation", 0ULL) + 1;
    row["pending"] = true;
    if (request.auxiliarySource)
        row["auxiliarySource"] = true;
    WriteRow(file, row);
    ++demandRevision;
}
void RuntimeRetentionService::Enforce(const BackupRequest &request, const HistoryEntry &entry,
                                      stop_token token) {
    Request(request, entry);
    Pump(token);
}
void RuntimeRetentionService::Recover(bool reopen) {
    lock_guard operation(HistoryRepository::ArchiveMutationMutex());
    for (const auto &[index, cfg] : configs_) {
        if (cfg.pendingLocalBinding)
            continue;
        for (const auto &s : retention::Sources(cfg, *history_.EntriesForConfig(cfg.configId))) {
            try {
                retention::Recover(s, history_, historyFile_, configs_, paths_);
                if (reopen) {
                    lock_guard lock(queueMutex);
                    const auto file = RowFile(paths_, s);
                    auto row = ReadRow(file);
                    if (row.value("failures", 0) >= 3) {
                        row["failures"] = 0;
                        row["retryAt"] = 0;
                        row["pending"] = true;
                        WriteRow(file, row);
                    }
                }
            } catch (const exception &error) {
                // The on-volume marker continues to gate operations on this specific source.
                MB_LOG_WARNING(minebackup::logging::LogCategory::Backup, "retention.recovery_required", "{}",
                               error.what());
                lock_guard lock(queueMutex);
                auto report = EmptyReport(s);
                report["status"] = "failed";
                report["detail"] = error.what();
                report["recoveryPath"] = wstring_to_utf8(s.storage.backupSubDir.wstring());
                WriteRow(RowFile(paths_, s), {{"pending", true}, {"report", report}});
            }
        }
    }
}
json RuntimeRetentionService::Status(const wstring &config, const wstring &world) const {
    json rows = json::array();
    lock_guard lock(queueMutex);
    for (const auto &[index, cfg] : configs_) {
        if (cfg.configId != config)
            continue;
        for (const auto &s : retention::Sources(cfg, *history_.EntriesForConfig(config), world)) {
            auto saved = ReadRow(RowFile(paths_, s));
            auto row = saved.value("report", EmptyReport(s));
            row["pending"] = saved.value("pending", false);
            row["retryAt"] = saved.value("retryAt", 0LL);
            row["failures"] = saved.value("failures", 0);
            rows.push_back(std::move(row));
        }
    }
    return {{"sources", rows}};
}
json RuntimeRetentionService::Run(const wstring &config, const wstring &world, RetentionOptions options,
                                  stop_token token) {
    auto foreground = options.automatic ? shared_ptr<void>{} : Foreground();
    unique_lock maintenance(maintenanceMutex, defer_lock);
    if (options.automatic) {
        if (!maintenance.try_lock())
            return {{"sources", json::array()}};
    } else
        maintenance.lock();
    stop_source cancel;
    stop_callback forwardStop(token, [&] { cancel.request_stop(); });
    shared_ptr<void> automatic;
    if (options.automatic) {
        lock_guard admission(admissionMutex);
        if (foregroundCount)
            return {{"sources", json::array()}};
        activeAutomatic = cancel;
        automatic = shared_ptr<void>(nullptr, [](void *) {
            lock_guard lock(admissionMutex);
            activeAutomatic.reset();
            admissionChanged.notify_all();
        });
        token = cancel.get_token();
    }
    struct Work {
        Source source;
        long long last;
    };
    vector<Work> work;
    map<wstring, vector<Source>> owners;
    for (const auto &[index, cfg] : configs_) {
        auto rows = history_.EntriesForConfig(cfg.configId);
        for (const auto &s : retention::Sources(cfg, *rows)) {
            owners[PathIdentity::BuildPathIdentityKey(s.storage.backupSubDir)].push_back(s);
            if ((!config.empty() && config != cfg.configId) || (!world.empty() && world != s.world))
                continue;
            long long last = 0;
            if (options.automatic) {
                if (cfg.pendingLocalBinding || (cfg.keepCount <= 0 && (cfg.backupMode != 3 || s.auxiliary)))
                    continue;
                lock_guard lock(queueMutex);
                auto row = ReadRow(RowFile(paths_, s));
                auto signature = Signature(s, *rows);
                const bool changed = row.value("signature", string()) != signature;
                if (!changed && (!row.value("pending", false) || row.value("retryAt", 0LL) > Now() ||
                                 row.value("failures", 0) >= 3))
                    continue;
                last = row.value("lastAttempt", 0LL);
            }
            work.push_back({s, last});
        }
    }
    stable_sort(work.begin(), work.end(), [](const auto &a, const auto &b) { return a.last < b.last; });
    json reports = json::array();
    size_t visited = 0;
    map<string, set<wstring>> attemptedPromotions;
    map<string, pair<uintmax_t, uintmax_t>> byteTotals;
    map<string, pair<size_t, size_t>> countTotals;
    map<string, size_t> reportIndex;
    for (size_t workIndex = 0; workIndex < work.size(); ++workIndex) {
        const auto item = work[workIndex];
        if (options.automatic && ++visited > 8)
            break;
        if (token.stop_requested() || (options.automatic && options.budget == 0))
            break;
        const auto &s = item.source;
        auto report = EmptyReport(s);
        const auto file = RowFile(paths_, s);
        unsigned long long generation;
        {
            lock_guard lock(queueMutex);
            generation = ReadRow(file).value("generation", 0ULL);
        }
        const auto sourceKey = Key(s);
        bool pending = false;
        string signature;
        try {
            auto snapshot = history_.Snapshot();
            auto entries = history_.EntriesForConfig(s.config.configId);
            signature = Signature(s, *entries);
            if (s.auxiliary) {
                lock_guard lock(queueMutex);
                if (!ReadRow(file).value("auxiliarySource", false))
                    throw runtime_error("unconfirmed_auxiliary_source");
            }
            const auto foreign = ForeignArchives(
                s, owners.at(PathIdentity::BuildPathIdentityKey(s.storage.backupSubDir)), history_);
            if (retention::Pending(s, paths_)) {
                if (options.preview)
                    throw runtime_error("recovery_required");
                lock_guard archive(HistoryRepository::ArchiveMutationMutex());
                retention::Recover(s, history_, historyFile_, configs_, paths_);
                snapshot = history_.Snapshot();
                entries = history_.EntriesForConfig(s.config.configId);
            }
            ArchiveRunner runner(toolResolver_(s.config.zipPath, paths_, token), token, processExecutor_);
            auto plan =
                retention::Analyze(s, *entries, runner, paths_, token, options.compact,
                                   options.automatic ? options.budget : numeric_limits<size_t>::max(), foreign);
            report["healthyCount"] = plan.healthy;
            report["directoryScans"] = plan.directoryScans;
            report["checkedArchives"] = plan.checkedArchives;
            report["verificationCacheHits"] = plan.cacheHits;
            for (const auto &[name, reason] : plan.reasons)
                report["reasons"][wstring_to_utf8(name)] = reason;
            if (plan.blocked)
                throw runtime_error(plan.detail);
            pending = plan.moreDeletions ||
                      any_of(plan.reasons.begin(), plan.reasons.end(),
                             [](const auto &item) { return item.second == "active_operation"; });
            auto selected = plan.deletions;
            if (options.automatic && selected.size() > options.budget) {
                selected.resize(options.budget);
                pending = true;
            }
            wstring promote;
            if (options.compact) {
                for (const auto &candidate : plan.promotions) {
                    if (!attemptedPromotions[sourceKey].contains(candidate)) {
                        promote = candidate;
                        break;
                    }
                }
            }
            uintmax_t estimate = 0;
            for (const auto &name : selected) {
                report["candidates"].push_back(wstring_to_utf8(name));
                estimate += fs::file_size(s.storage.backupSubDir / name);
            }
            uintmax_t estimatedCreated = 0;
            if (!promote.empty()) {
                const auto &keep = plan.promotionKeeps.at(promote);
                for (const auto &name : plan.protectedFiles)
                    if (!keep.contains(name) || name == promote)
                        estimate += fs::file_size(s.storage.backupSubDir / name);
                // Uncompressed logical bytes provide a conservative sizing estimate, distinct from the measured
                // result.
                estimatedCreated = plan.replacementEstimates.at(promote);
            }
            report["estimatedCreatedBytes"] = estimatedCreated;
            report["estimatedReclaimableBytes"] = estimate;
            report["estimatedNetReleasedBytes"] =
                static_cast<int64_t>(estimate) - static_cast<int64_t>(estimatedCreated);
            if (!promote.empty())
                report["promote"] = wstring_to_utf8(promote);
            const bool attention =
                !plan.invalid.empty() || any_of(plan.reasons.begin(), plan.reasons.end(),
                                                [](const auto &pair) { return pair.second == "missing"; });
            const bool needsRewrite = !plan.promotions.empty();
            const auto retainedStatus = [&]() -> string {
                if (plan.unlimited)
                    return "unlimited";
                if (attention)
                    return "needs_attention";
                if (needsRewrite)
                    return s.config.maxSmartBackupsPerFull > 0 ? "waiting_full" : "needs_compaction";
                if (plan.protectedFiles.size() > report.at("targetCount").get<size_t>())
                    return "protected";
                return "complete";
            };
            report["localCount"] = plan.entries.size();
            report["protectedCount"] = plan.protectedFiles.size();
            report["status"] = retainedStatus();
            if ((!selected.empty() || !promote.empty()) && !options.preview) {
                unique_lock lock(HistoryRepository::ArchiveMutationMutex(), defer_lock);
                if (!options.automatic)
                    lock.lock();
                if (options.automatic && !lock.try_lock()) {
                    pending = true;
                    report["status"] = "deferred";
                } else if (history_.Snapshot()->revision != snapshot->revision ||
                           (liveConfigs_ && liveConfigs_() != configs_)) {
                    pending = true;
                    report["status"] = "deferred";
                } else {
                    auto result = retention::Execute(plan, selected, promote, !options.countFirst, runner,
                                                     paths_, history_, historyFile_, configs_, token);
                    if (result.noBenefit && !selected.empty()) {
                        result = retention::Execute(plan, selected, {}, true, runner, paths_, history_,
                                                    historyFile_, configs_, token);
                        result.noBenefit = true;
                    }
                    report["status"] = result.noBenefit   ? "no_space_benefit"
                                       : pending          ? "pending"
                                       : result.rewritten ? (attention ? "needs_attention" : "complete")
                                                          : retainedStatus();
                    report["deletedCount"] = result.deleted;
                    report["rewrittenCount"] = result.rewritten;
                    report["peakTemporaryPayloadBytes"] = result.peakTemporaryBytes;
                    report["createdBytes"] = result.created;
                    report["reclaimedBytes"] = result.retired;
                    report["netReleasedBytes"] =
                        static_cast<int64_t>(result.retired) - static_cast<int64_t>(result.created);
                    if (options.automatic)
                        options.budget -= result.deleted;
                    if (!promote.empty() && !options.automatic) {
                        attemptedPromotions[sourceKey].insert(promote);
                        if (any_of(plan.promotions.begin(), plan.promotions.end(),
                                   [&](const auto &n) { return !attemptedPromotions[sourceKey].contains(n); }))
                            work.push_back(item);
                    }
                    signature = Signature(s, *history_.EntriesForConfig(s.config.configId));
                }
            }
        } catch (const exception &e) {
            report["status"] = token.stop_requested() ? "cancelled" : "failed";
            report["detail"] = e.what();
            pending = true;
            if (retention::Pending(s, paths_))
                report["recoveryPath"] = wstring_to_utf8(s.storage.backupSubDir.wstring());
        }
        auto &bytes = byteTotals[sourceKey];
        bytes.first += report.at("reclaimedBytes").get<uintmax_t>();
        bytes.second += report.at("createdBytes").get<uintmax_t>();
        auto &counts = countTotals[sourceKey];
        counts.first += report.at("deletedCount").get<size_t>();
        counts.second += report.at("rewrittenCount").get<size_t>();
        report["reclaimedBytes"] = bytes.first;
        report["createdBytes"] = bytes.second;
        report["netReleasedBytes"] = static_cast<int64_t>(bytes.first) - static_cast<int64_t>(bytes.second);
        report["deletedCount"] = counts.first;
        report["rewrittenCount"] = counts.second;
        if (!options.preview)
            try {
                lock_guard lock(queueMutex);
                auto row = ReadRow(file);
                int failures = report["status"] == "failed" ? 1 + row.value("failures", 0) : 0;
                row["report"] = report;
                row["failures"] = failures;
                row["lastAttempt"] =
                    chrono::duration_cast<chrono::milliseconds>(chrono::system_clock::now().time_since_epoch())
                        .count();
                row["retryAt"] = Now() + (failures == 1 ? 60 : failures == 2 ? 300 : 0);
                row["pending"] = pending || row.value("generation", 0ULL) != generation;
                row["signature"] = signature;
                WriteRow(file, row);
            } catch (const exception &error) {
                report["status"] = "failed";
                report["detail"] = string("maintenance_state: ") + error.what();
            }
        auto [pos, inserted] = reportIndex.emplace(sourceKey, reports.size());
        if (inserted)
            reports.push_back(std::move(report));
        else
            reports.at(pos->second) = std::move(report);
    }
    return {{"sources", reports}, {"preview", options.preview}, {"cancelled", token.stop_requested()}};
}
void RuntimeRetentionService::Pump(stop_token token) noexcept {
    try {
        const auto snapshot = history_.Snapshot();
        const auto generation = demandRevision.load();
        {
            lock_guard lock(idleMutex);
            if (idle.history.lock() == snapshot && idle.configs == configs_ && idle.demand == generation &&
                chrono::steady_clock::now() < idle.next)
                return;
        }
        const auto report = Run({}, {}, {.automatic = true}, token);
        if (!token.stop_requested() && report.contains("cancelled") && report.at("sources").empty()) {
            lock_guard lock(idleMutex);
            idle = {snapshot, configs_, chrono::steady_clock::now() + chrono::seconds(45), generation};
        }
    } catch (const exception &e) {
        MB_LOG_WARNING(minebackup::logging::LogCategory::Backup, "backup.retention.warning", "{}", e.what());
    }
}
