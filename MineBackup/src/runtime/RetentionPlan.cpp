#include "RetentionPlan.h"
#include "ChainSafeRetention.h"
#include "FolderRewindMetadataStore.h"
#include "PathIdentity.h"
#include "WorldIdentity.h"
#include "Sha256.h"
#include "NativePath.h"
#include <algorithm>
#include <array>
#include <mutex>

using namespace std;
namespace fs = std::filesystem;
namespace retention {
namespace {
mutex holdsMutex;
map<Name, size_t> holds;
bool Smart(const Name &type) {
    return FolderRewindFormat::IsSmartBackupType(type);
}
bool Partial(const HistoryEntry &e) {
    return FolderRewindFormat::IsPartialBackupType(e.backupType) ||
           FolderRewindFormat::IsPartialBackupType(e.backupFile);
}
set<Name> Closure(const Plan &p, const set<Name> &seeds, const Name &cut = {}) {
    set<Name> result;
    vector<Name> todo(seeds.begin(), seeds.end());
    while (!todo.empty()) {
        auto name = std::move(todo.back());
        todo.pop_back();
        if (!result.insert(name).second || name == cut)
            continue;
        auto edges = p.parents.find(name);
        if (edges != p.parents.end())
            todo.insert(todo.end(), edges->second.begin(), edges->second.end());
    }
    return result;
}
} // namespace
bool CloudCopy(const HistoryEntry &e) {
    return e.isCloudArchived && !e.cloudArchiveRemotePath.empty();
}
shared_ptr<void> Hold(const fs::path &file) {
    lock_guard guard(HistoryRepository::ArchiveMutationMutex());
    const auto key = PathIdentity::BuildPathIdentityKey(file);
    lock_guard lock(holdsMutex);
    ++holds[key];
    return shared_ptr<void>(nullptr, [key](void *) {
        lock_guard lock(holdsMutex);
        if (--holds.at(key) == 0)
            holds.erase(key);
    });
}
bool Held(const fs::path &file) {
    lock_guard lock(holdsMutex);
    return holds.contains(PathIdentity::BuildPathIdentityKey(file));
}
string Digest(const fs::path &path, stop_token token) {
    NativeFs::ifstream input(path, ios::binary);
    if (!input)
        throw runtime_error("Cannot read retention evidence");
    Sha256 hash;
    array<char, 65536> buffer;
    while (input) {
        if (token.stop_requested())
            throw runtime_error("Retention cancelled");
        input.read(buffer.data(), buffer.size());
        hash.Update(buffer.data(), static_cast<size_t>(input.gcount()));
    }
    if (!input.eof())
        throw runtime_error("Cannot finish reading retention evidence");
    return hash.FinalHex();
}
vector<Source> Sources(const Config &cfg, const vector<HistoryEntry> &history, const Name &world) {
    vector<Source> result;
    auto add = [&](const Name &name, const Name &path, bool auxiliary) {
        if (!world.empty() && name != world)
            return;
        Source s{cfg, name, path, auxiliary};
        if (FolderRewindFormat::TryResolveStoragePaths(cfg.backupPath, name, path, s.storage))
            result.push_back(std::move(s));
    };
    for (const auto &[name, label] : cfg.worlds)
        add(name, (fs::path(cfg.saveRoot) / name).wstring(), false);
    for (const auto &e : history) {
        if (e.worldPath.empty() || !fs::path(e.worldPath).is_absolute() || Partial(e))
            continue;
        if (any_of(result.begin(), result.end(),
                   [&](const auto &s) { return PathIdentity::PathsEqual(s.path, e.worldPath); }))
            continue;
        WorldIdentity::Value id;
        if (!WorldIdentity::TryResolveHistory(cfg, e, id) &&
            FolderRewindFormat::IsFullLikeBackupType(e.backupType))
            add(e.worldName, e.worldPath, true);
    }
    return result;
}

Plan Analyze(const Source &source, const vector<HistoryEntry> &history, ArchiveRunner &runner,
             const AppPaths &paths, stop_token token, bool prepareCompaction, size_t deleteBudget,
             const set<Name> &otherIndependentArchives) {
    Plan p;
    p.source = source;
    const auto &storage = source.storage;
    const bool overwrite = !source.auxiliary && source.config.backupMode == 3;
    const int limit = overwrite ? 1 : source.config.keepCount;
    p.unlimited = limit <= 0;
    if (p.unlimited)
        return p;
    auto block = [&](string reason) {
        p.blocked = true;
        p.detail = std::move(reason);
    };
    if (source.config.pendingLocalBinding) {
        block("local_binding_required");
        return p;
    }
    if (!fs::exists(storage.backupSubDir))
        return p;
    set<Name> managed;
    map<Name, HistoryEntry> owned;
    HistoryEntry identity;
    identity.configId = source.config.configId;
    identity.worldName = source.world;
    identity.worldPath = source.path;
    for (const auto &e : history) {
        if (Partial(e))
            continue;
        bool match = source.auxiliary ? ChainSafeRetention::SameAuxiliarySource(source.config, identity, e)
                                      : WorldIdentity::Matches(source.config, source.world, e);
        if (!match)
            continue;
        if (!FolderRewindFormat::IsSafeSinglePathSegment(e.backupFile)) {
            block("unsafe_archive_name");
            return p;
        }
        if (!managed.insert(e.backupFile).second) {
            block("ambiguous_history");
            return p;
        }
        owned.emplace(e.backupFile, e);
        if (!fs::is_regular_file(storage.backupSubDir / e.backupFile)) {
            if (!CloudCopy(e))
                p.reasons[e.backupFile] = "missing";
            continue;
        }
        p.entries.emplace(e.backupFile, e);
        p.newestFirst.push_back(e.backupFile);
    }
    if (p.entries.empty())
        return p;
    // A managed-looking archive outside this history may still own a dependency.
    ++p.directoryScans;
    for (const auto &file : NativeFs::directory_iterator(storage.backupSubDir)) {
        if (!file.is_regular_file())
            continue;
        auto name = file.path().filename().wstring();
        if (!managed.contains(name) && !otherIndependentArchives.contains(name) &&
            (Smart(name) || FolderRewindFormat::IsFullLikeBackupType(name))) {
            block("unknown_archive_owner");
            return p;
        }
    }
    stable_sort(p.newestFirst.begin(), p.newestFirst.end(), [&](const Name &a, const Name &b) {
        return p.entries.at(a).timestamp_str < p.entries.at(b).timestamp_str;
    });
    reverse(p.newestFirst.begin(), p.newestFirst.end());
    for (const auto &[name, e] : p.entries) {
        const auto recordPath = FolderRewindMetadataStore::TryGetRecordPath(storage.metadataDir, name).value();
        if (fs::exists(recordPath))
            p.recordDigests[name] = Digest(recordPath, token);
        FolderRewindFormat::ChangeRecord record;
        if (!FolderRewindMetadataStore::LoadRecord(storage.metadataDir, name, record) ||
            record.archiveFileName != name) {
            block("missing_or_invalid_record");
            return p;
        }
        if (Smart(record.backupType) != Smart(e.backupType) || Smart(name) != Smart(record.backupType)) {
            block("archive_type_mismatch");
            return p;
        }
        if (Smart(record.backupType)) {
            if (source.auxiliary || record.previousBackupFileName.empty() || record.basedOnFullBackup.empty()) {
                block("unknown_dependency");
                return p;
            }
            p.parents[name] = {record.previousBackupFileName, record.basedOnFullBackup};
        } else if (!FolderRewindFormat::IsFullLikeBackupType(record.backupType) ||
                   !record.previousBackupFileName.empty() ||
                   (!record.basedOnFullBackup.empty() && record.basedOnFullBackup != name)) {
            block("unknown_dependency");
            return p;
        }
        p.records.emplace(name, std::move(record));
        const bool shared =
            otherIndependentArchives.contains(name) || fs::hard_link_count(storage.backupSubDir / name) > 1;
        if (e.isImportant || shared || Held(storage.backupSubDir / name) ||
            (overwrite && !name.starts_with(L"[Overwrite]"))) {
            p.roots.insert(name);
            p.reasons[name] = e.isImportant                       ? "important"
                              : shared                            ? "shared_archive"
                              : Held(storage.backupSubDir / name) ? "active_operation"
                                                                  : "other_mode";
        }
    }
    // A remote Smart may still need a parent available only on this device.
    for (const auto &[name, e] : owned) {
        if (!CloudCopy(e) || !Smart(e.backupType))
            continue;
        Name cursor = name;
        set<Name> seen;
        while (owned.contains(cursor) && Smart(owned.at(cursor).backupType)) {
            FolderRewindFormat::ChangeRecord record;
            if (!seen.insert(cursor).second ||
                !FolderRewindMetadataStore::LoadRecord(storage.metadataDir, cursor, record) ||
                !owned.contains(record.previousBackupFileName)) {
                block("unknown_cloud_dependency");
                return p;
            }
            cursor = record.previousBackupFileName;
            if (!CloudCopy(owned.at(cursor))) {
                p.roots.insert(cursor);
                p.reasons[cursor] = "cloud_dependency";
            }
        }
    }
    FolderRewindFormat::MetadataState state;
    if (fs::exists(storage.statePath)) {
        p.stateDigest = Digest(storage.statePath, token);
        if (!FolderRewindMetadataStore::LoadState(storage.metadataDir, state)) {
            block("invalid_baseline");
            return p;
        }
        if (!state.lastBackupFileName.empty() && (managed.contains(state.lastBackupFileName) ||
                                                  !otherIndependentArchives.contains(state.lastBackupFileName)))
            p.roots.insert(state.lastBackupFileName);
        if (!state.basedOnFullBackup.empty() && (managed.contains(state.basedOnFullBackup) ||
                                                 !otherIndependentArchives.contains(state.basedOnFullBackup)))
            p.roots.insert(state.basedOnFullBackup);
    }
    // Only accept complete, unambiguous v3 chains. Never infer a missing parent by date.
    map<Name, Name> knownBase;
    for (const auto &[name, parents] : p.parents) {
        Name cursor = name;
        set<Name> seen;
        vector<Name> path;
        while (p.parents.contains(cursor) && !knownBase.contains(cursor)) {
            if (!seen.insert(cursor).second) {
                block("dependency_cycle");
                return p;
            }
            path.push_back(cursor);
            cursor = p.records.at(cursor).previousBackupFileName;
        }
        const Name base = knownBase.contains(cursor) ? knownBase.at(cursor) : cursor;
        if (!p.entries.contains(base)) {
            block("missing_or_inconsistent_base");
            return p;
        }
        for (const auto &child : path) {
            if (p.records.at(child).basedOnFullBackup != base) {
                block("missing_or_inconsistent_base");
                return p;
            }
            knownBase.emplace(child, base);
        }
    }
    RestoreServiceDependencies deps;
    deps.paths = paths;
    deps.archiveRunnerFactory = [&runner](const auto &, const auto &, auto) { return runner; };
    deps.verificationCache = std::make_shared<RestoreVerificationCache>();
    auto cache = deps.verificationCache;
    RestoreService verifier(std::move(deps));
    for (const auto &name : p.newestFirst) {
        if (token.stop_requested())
            throw runtime_error("Retention cancelled");
        if (overwrite && !name.starts_with(L"[Overwrite]"))
            continue;
        if (p.healthy == limit)
            break;
        bool verified = false;
        if (source.auxiliary || !FolderRewindFormat::IsFullLikeBackupType(name) && !Smart(name)) {
            ++p.checkedArchives;
            verified = runner.Execute({L"t", (storage.backupSubDir / name).wstring()}, {}, true).status ==
                           ProcessStatus::Succeeded &&
                       runner.InspectMembers(storage.backupSubDir / name, true).IsValid();
        } else {
            RestoreRequest request;
            request.config = source.config;
            request.config.useLowPriority = true;
            request.world = {source.config.configId, source.world};
            request.archive = name;
            auto result = verifier.Verify(request, token);
            verified = result.code == OperationCode::Success;
            if (verified && Smart(p.entries.at(name).backupType)) {
                uintmax_t total = 0;
                for (const auto &[member, info] : result.expectedTree)
                    total += info.size;
                p.replacementEstimates[name] = total;
            }
        }
        p.roots.insert(name);
        if (verified) {
            ++p.healthy;
            p.reasons.try_emplace(name, "keep_count");
        } else {
            p.invalid.insert(name);
            p.reasons[name] = "verification_failed";
        }
    }
    p.checkedArchives += cache->archives.size();
    p.cacheHits = cache->hits;
    p.protectedFiles = Closure(p, p.roots);
    for (const auto &name : p.protectedFiles) {
        if (!p.entries.contains(name)) {
            block("missing_protected_archive");
            return p;
        }
        p.reasons.try_emplace(name, "chain_dependency");
    }
    // Topological removal, with stable ordering for independent leaves.
    map<Name, size_t> children;
    for (const auto &[child, parents] : p.parents)
        for (const auto &parent : parents)
            ++children[parent];
    vector<Name> ready;
    for (const auto &name : p.newestFirst)
        if (!p.protectedFiles.contains(name) && !children[name])
            ready.push_back(name);
    for (size_t i = 0; i < ready.size(); ++i) {
        const auto name = ready[i];
        if (p.protectedFiles.contains(name))
            continue;
        if (p.deletions.size() == deleteBudget) {
            p.moreDeletions = true;
            break;
        }
        const auto archive = storage.backupSubDir / name;
        if (!cache->archives.contains(archive)) {
            ++p.checkedArchives;
            if (runner.Execute({L"t", archive.wstring()}, {}, true).status != ProcessStatus::Succeeded ||
                !runner.InspectMembers(archive, true).IsValid()) {
                if (token.stop_requested())
                    throw runtime_error("Retention cancelled");
                p.invalid.insert(name);
                p.reasons[name] = "verification_failed";
                p.roots.insert(name);
                const auto closure = Closure(p, {name});
                for (const auto &dependency : closure) {
                    p.protectedFiles.insert(dependency);
                    p.reasons.try_emplace(dependency, "chain_dependency");
                }
                continue;
            }
        }
        p.deletions.push_back(name);
        for (const auto &parent : p.parents[name])
            if (--children[parent] == 0 && !p.protectedFiles.contains(parent))
                ready.push_back(parent);
    }
    for (auto it = p.newestFirst.rbegin(); it != p.newestFirst.rend(); ++it) {
        const auto &name = *it;
        if (!p.replacementEstimates.contains(name) ||
            (p.reasons.contains(name) && p.reasons.at(name) == "shared_archive") ||
            p.entries.at(name).isImportant || CloudCopy(p.entries.at(name)) ||
            Held(storage.backupSubDir / name))
            continue;
        if (!p.roots.contains(name) || !Smart(p.entries.at(name).backupType) || p.invalid.contains(name))
            continue;
        const auto &previous = p.records.at(name).previousBackupFileName;
        if (p.roots.contains(previous) &&
            (previous != state.basedOnFullBackup || p.reasons.at(previous) != "chain_dependency"))
            continue;
        auto passes = [&](Name n) {
            while (!n.empty() && n != name)
                n = p.records.at(n).previousBackupFileName;
            return n == name;
        };
        auto roots = p.roots;
        if (!state.lastBackupFileName.empty() && !state.basedOnFullBackup.empty() &&
            passes(state.lastBackupFileName) && p.reasons.at(state.basedOnFullBackup) == "chain_dependency")
            roots.erase(state.basedOnFullBackup);
        set<Name> keep;
        bool protectedDescendant = false;
        for (auto root : roots) {
            if (passes(root) && (p.reasons[root] == "shared_archive" || p.entries.at(root).isImportant ||
                                 CloudCopy(p.entries.at(root)) || Held(storage.backupSubDir / root) ||
                                 p.invalid.contains(root)))
                protectedDescendant = true;
            while (!root.empty() && keep.insert(root).second && root != name)
                root = p.records.at(root).previousBackupFileName;
        }
        if (protectedDescendant || keep.size() >= p.protectedFiles.size())
            continue;
        p.promotionKeeps.emplace(name, std::move(keep));
        p.promotions.push_back(name);
    }
    if (!p.deletions.empty() || (prepareCompaction && !p.promotions.empty()))
        for (const auto &name : p.protectedFiles) {
            const auto archive = storage.backupSubDir / name;
            const auto proof = cache->archives.find(archive);
            p.witnesses.emplace(name,
                                proof == cache->archives.end() ? Digest(archive, token) : proof->second.digest);
        }
    return p;
}
} // namespace retention
