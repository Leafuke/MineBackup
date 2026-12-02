#include "RetentionTransaction.h"
#include "AtomicFileWriter.h"
#include "Sha256.h"
#include "FolderRewindMetadataStore.h"
#include "NativePath.h"
#include "PathIdentity.h"
#include "text_to_text.h"
#include <algorithm>
#include <limits>

using namespace std;
namespace fs = std::filesystem;
using nlohmann::json;
namespace retention {
namespace {
using namespace FolderRewindMetadataStore;
fs::path Marker(const Source &s) {
    return s.storage.backupSubDir / ".minebackup-retention.json";
}
void Require(bool ok, const char *detail) {
    if (!ok)
        throw runtime_error(detail);
}
fs::path LocalMarker(const FolderRewindFormat::StoragePaths &s, const AppPaths &paths) {
    if (paths.stateRoot.empty())
        return {};
    auto key = wstring_to_utf8(fs::absolute(s.backupSubDir).lexically_normal().generic_wstring());
    Sha256 hash;
    hash.Update(key.data(), key.size());
    return paths.stateRoot / "retention" / "transactions" / (hash.FinalHex() + ".json");
}
void Save(const Source &source, const json &journal, const AppPaths &paths) {
    const auto local = LocalMarker(source.storage, paths);
    if (!local.empty())
        Require(AtomicFileWriter::WriteText(local, journal.dump(), {.keepBackup = false}).IsDurable(),
                "Cannot persist device-local retention transaction");
    Require(AtomicFileWriter::WriteText(Marker(source), journal.dump(), {.keepBackup = false}).IsDurable(),
            "Cannot persist retention transaction");
}
fs::path Work(const Source &s, const json &j) {
    const string id = j.at("id");
    Require(id.size() == 36 && id.find_first_not_of("0123456789abcdefABCDEF-") == string::npos,
            "Invalid transaction ID");
    return s.storage.backupSubDir / (".minebackup-retention-" + id);
}
void CheckPath(const fs::path &path) {
    Require(path.is_absolute() && fs::weakly_canonical(path) == path.lexically_normal(),
            "Linked or redirected transaction path");
}
fs::path Target(const Source &s, const json &op) {
    const Name name = utf8_to_wstring(op.at("name").get<string>());
    Require(FolderRewindFormat::IsSafeSinglePathSegment(name), "Invalid retention filename");
    fs::path result;
    if (op.at("kind") == "state") {
        Require(name == L"state.json", "Invalid state target");
        result = s.storage.statePath;
    } else {
        auto ext = fs::path(name).extension().wstring();
        transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
        Require(ext == L".zip" || ext == L".7z", "Invalid archive extension");
        if (op.at("kind") == "archive")
            result = s.storage.backupSubDir / name;
        else {
            Require(op.at("kind") == "record", "Invalid transaction target");
            result = TryGetRecordPath(s.storage.metadataDir, name).value();
        }
    }
    CheckPath(result);
    return result;
}
void Move(const fs::path &from, const fs::path &to) {
    CheckPath(from);
    CheckPath(to);
    Require(!fs::exists(to), "Retention destination already exists");
    Require(AtomicFileWriter::ReplacePreparedFile(from, to, {.keepBackup = false}).IsDurable(),
            "Retention move was not confirmed durable");
    Require(AtomicFileWriter::FlushDirectory(from.parent_path()), "Cannot confirm source directory update");
}
bool Owner(const Source &s, const HistoryEntry &e) {
    return e.configId == s.config.configId &&
           (e.worldPath.empty() ? e.worldName == s.storage.folderName
                                : PathIdentity::PathsEqual(e.worldPath, s.path));
}
void FinishHistory(const Source &s, const json &j, HistoryRepository &history, const fs::path &file,
                   const map<int, Config> &cfgs) {
    bool consistent = false;
    const auto result = history.Mutate(s.config.configId, file, cfgs, true, [&](auto &rows) {
        auto next = rows;
        for (const auto &delta : j.at("history")) {
            Name old = utf8_to_wstring(delta.at("name").get<string>());
            Name target = utf8_to_wstring(delta.at("to").get<string>());
            auto locate = [&](const Name &n) {
                return find_if(next.begin(), next.end(),
                               [&](const auto &e) { return Owner(s, e) && e.backupFile == n; });
            };
            auto it = locate(old);
            if (it == next.end()) {
                if (!target.empty()) {
                    const auto renamed = locate(target);
                    if (renamed == next.end() ||
                        wstring_to_utf8(renamed->timestamp_str) != delta.at("time").get<string>())
                        return false;
                }
                continue;
            }
            if (it->isImportant || wstring_to_utf8(it->timestamp_str) != delta.at("time").get<string>())
                return false;
            if (!target.empty()) {
                if (CloudCopy(*it) || locate(target) != next.end())
                    return false;
                it->backupFile = target;
                it->backupType = L"Full";
                it->isPartialBackup = false;
            } else if (!CloudCopy(*it))
                next.erase(it);
        }
        consistent = true;
        // Persist even an all-cloud-only batch so that recovery confirms the history durability.
        rows = std::move(next);
        return true;
    });
    Require(consistent && result.persisted, "History change requires recovery");
}
void CheckWitnesses(const Source &s, const json &j, stop_token token) {
    for (const auto &witness : j.at("witnesses")) {
        Require(Digest(Target(s, witness), token) == witness.at("hash").get<string>(),
                "Retained copy changed; old files preserved");
    }
}
void Cleanup(const Source &s, const fs::path &work, const AppPaths &paths,
             const std::function<void(std::string_view)> &checkpoint = {}) {
    CheckPath(work);
    // The marker survives incomplete cleanup, which is safe to repeat after restart.
    if (fs::exists(work)) {
        const auto owner = work / "owner";
        if (!fs::is_empty(work)) {
            CheckPath(owner);
            NativeFs::ifstream in(owner);
            string id;
            getline(in, id);
            Require(work.filename().string() == ".minebackup-retention-" + id,
                    "Recovery directory has no matching transaction owner");
        }
        // Preserve the owner until the other contents are gone so an interrupted cleanup is repeatable.
        for (const auto &item : fs::directory_iterator(work))
            if (item.path() != owner) {
                fs::remove_all(item.path());
                if (checkpoint)
                    checkpoint("reclaiming");
            }
        fs::remove(owner);
        fs::remove(work);
    }
    Require(AtomicFileWriter::FlushDirectory(work.parent_path()), "Cannot confirm quarantine cleanup");
    fs::remove(Marker(s));
    Require(AtomicFileWriter::FlushDirectory(work.parent_path()), "Cannot confirm journal cleanup");
    const auto local = LocalMarker(s.storage, paths);
    if (!local.empty() && fs::remove(local))
        Require(AtomicFileWriter::FlushDirectory(local.parent_path()), "Cannot confirm local journal cleanup");
}
void Rollback(const Source &s, const json &j, const fs::path &work, const AppPaths &paths) {
    const auto &ops = j.at("operations");
    for (size_t i = ops.size(); i-- > 0;) {
        const auto &op = ops[i];
        const auto target = Target(s, op);
        const auto old = work / ("old-" + to_string(i));
        const string oldHash = op.at("old"), newHash = op.at("new");
        if (fs::exists(old)) {
            Require(Digest(old) == oldHash, "Quarantine file changed; manual recovery required");
            if (fs::exists(target)) {
                Require(!newHash.empty() && Digest(target) == newHash,
                        "Concurrent modification; manual recovery required");
                fs::remove(target);
            }
            Move(old, target);
        } else if (oldHash.empty() && fs::exists(target) && !fs::exists(work / ("new-" + to_string(i)))) {
            Require(!newHash.empty() && Digest(target) == newHash,
                    "Unexpected replacement; manual recovery required");
            fs::remove(target);
        } else if (!oldHash.empty()) {
            Require(fs::exists(target) && Digest(target) == oldHash,
                    "Original file unavailable; manual recovery required");
        }
    }
    Cleanup(s, work, paths);
}

struct Transaction {
    const Plan &plan;
    stop_token token;
    json journal;
    fs::path work;
    Outcome outcome;
    Transaction(const Plan &p, stop_token t, const AppPaths &paths) : plan(p), token(t) {
        journal = {
            {"version", 1},
            {"id", wstring_to_utf8(FolderRewindFormat::GenerateGuidString())},
            {"config", wstring_to_utf8(p.source.config.configId)},
            {"source", wstring_to_utf8(p.source.path)},
            {"profile", wstring_to_utf8(fs::absolute(paths.stateRoot).lexically_normal().generic_wstring())},
            {"phase", "preparing"},
            {"history", json::array()},
            {"operations", json::array()},
            {"witnesses", json::array()}};
        auto directoryIdentity = RestoreTree::Identity(p.source.storage.backupSubDir);
        Require(directoryIdentity.has_value(), "Cannot identify backup volume");
        journal["storageIdentity"] = *directoryIdentity;
        work = Work(p.source, journal);
        CheckPath(work);
        Require(!fs::exists(work), "Retention staging directory exists");
        Save(p.source, journal, paths);
        Require(fs::create_directory(work), "Cannot create retention staging directory");
        Require(
            AtomicFileWriter::WriteText(work / "owner", journal.at("id").get<string>(), {.keepBackup = false})
                .IsDurable(),
            "Cannot mark retention staging ownership");
    }
    void Add(string kind, const Name &name, const fs::path &replacement = {}) {
        json op{{"kind", kind}, {"name", wstring_to_utf8(name)}, {"old", ""}, {"new", ""}};
        const auto target = Target(plan.source, op);
        if (fs::exists(target))
            op["old"] = Digest(target, token);
        if (!replacement.empty()) {
            const auto staged = work / ("new-" + to_string(journal["operations"].size()));
            fs::rename(replacement, staged);
            op["new"] = Digest(staged, token);
            journal["witnesses"].push_back(
                {{"kind", kind}, {"name", wstring_to_utf8(name)}, {"hash", op["new"]}});
        }
        journal["operations"].push_back(std::move(op));
    }
    void Retire(const Name &name, const Name &rename = {}) {
        const auto &e = plan.entries.at(name);
        Require(!e.isImportant && !Held(plan.source.storage.backupSubDir / name), "Archive is protected");
        journal["history"].push_back({{"name", wstring_to_utf8(name)},
                                      {"to", wstring_to_utf8(rename)},
                                      {"time", wstring_to_utf8(e.timestamp_str)}});
        outcome.retired += fs::file_size(plan.source.storage.backupSubDir / name);
        Add("archive", name);
        if (!CloudCopy(e))
            Add("record", name);
        if (rename.empty())
            ++outcome.deleted;
    }
};

map<Name, string> TreeDigests(const fs::path &root, stop_token token) {
    map<Name, string> result;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        auto name = entry.path().lexically_relative(root).generic_wstring();
        if (entry.is_directory())
            result.emplace(name, "directory");
        else
            result.emplace(name, Digest(entry.path(), token));
    }
    return result;
}
set<Name> PreparePromotion(Transaction &tx, const Name &name, ArchiveRunner &runner, const AppPaths &paths,
                           const std::function<uintmax_t(const fs::path &)> &available) {
    const auto &p = tx.plan;
    const auto &s = p.source;
    const auto &storage = s.storage;
    const auto &e = p.entries.at(name);
    Name full = name;
    auto smart = full.find(L"[Smart]");
    Require(smart != Name::npos && !e.isImportant && !CloudCopy(e),
            "Retained version has a published or protected identity");
    full.replace(smart, 7, L"[Full]");
    full = fs::path(full).replace_extension(s.config.zipFormat).wstring();
    Require(!p.entries.contains(full) && !fs::exists(storage.backupSubDir / full) &&
                !fs::exists(TryGetRecordPath(storage.metadataDir, full).value()),
            "Promoted archive name already exists");
    RestoreServiceDependencies deps;
    deps.paths = paths;
    deps.ownedRetentionPreparation = storage.backupSubDir;
    deps.archiveRunnerFactory = [&runner](const auto &, const auto &, auto) { return runner; };
    RestoreService restore(std::move(deps));
    RestoreRequest request;
    request.config = s.config;
    request.world = {s.config.configId, s.world};
    request.archive = name;
    const auto original = restore.Verify(request, tx.token);
    Require(original.code == OperationCode::Success, "Cannot verify source snapshot");
    uintmax_t bytes = 0;
    for (const auto &[file, member] : original.expectedTree) {
        Require(member.size <= (numeric_limits<uintmax_t>::max() / 4) - bytes, "Snapshot exceeds space budget");
        bytes += member.size;
    }
    Require((available ? available(tx.work) : fs::space(tx.work).available) > 3 * bytes + 1024 * 1024,
            "Insufficient workspace for verified compaction");
    string error;
    const auto tree = tx.work / "snapshot";
    if (!restore.StageVerifiedSnapshot(request, tree, error, tx.token))
        throw runtime_error(error);
    auto expected = TreeDigests(tree, tx.token);
    const auto candidate = tx.work / full;
    auto args = ArchiveRunner::BuildCreateArguments(s.config, s.config.zipLevel, candidate);
    args.push_back(L"*");
    Require(runner.Execute(std::move(args), tree, true).status == ProcessStatus::Succeeded,
            "Cannot create Full archive");
    fs::remove_all(tree);
    Require(runner.Execute({L"t", candidate.wstring()}, {}, true).status == ProcessStatus::Succeeded &&
                runner.InspectMembers(candidate, true).IsValid(),
            "Invalid replacement archive");
    fs::create_directory(tree);
    Require(runner.Execute({L"x", candidate.wstring(), L"-o" + tree.wstring(), L"-y"}, {}, true).status ==
                    ProcessStatus::Succeeded &&
                TreeDigests(tree, tx.token) == expected,
            "Replacement content differs from retained snapshot");
    fs::remove_all(tree);
    tx.outcome.created = fs::file_size(candidate);
    tx.outcome.peakTemporaryBytes = bytes + tx.outcome.created;
    tx.Add("archive", full, candidate);
    const auto meta = tx.work / "metadata";
    auto record = p.records.at(name);
    record.archiveFileName = full;
    record.backupType = L"Full";
    record.previousBackupFileName.clear();
    record.basedOnFullBackup = full;
    record.deletedFiles.clear();
    record.modifiedFiles.clear();
    record.fullFileList.clear();
    for (const auto &[file, hash] : expected)
        if (hash != "directory")
            record.fullFileList.push_back(FolderRewindFormat::NormalizeRelativePath(file));
    record.addedFiles = record.fullFileList;
    Require(SaveRecord(meta, record), "Cannot prepare Full metadata");
    tx.Add("record", full, TryGetRecordPath(meta, full).value());

    // Follow actual predecessor edges; sibling branches can still depend on the original base.
    auto passes = [&](Name n) {
        while (n != name && p.records.contains(n))
            n = p.records.at(n).previousBackupFileName;
        return n == name;
    };
    FolderRewindFormat::MetadataState state;
    const bool hasState = fs::exists(storage.statePath);
    if (hasState)
        Require(LoadState(storage.metadataDir, state), "Invalid baseline");
    const auto &keep = p.promotionKeeps.at(name);
    if (hasState && passes(state.lastBackupFileName)) {
        state.basedOnFullBackup = full;
        if (state.lastBackupFileName == name)
            state.lastBackupFileName = full;
        Require(SaveState(meta, state), "Cannot stage baseline");
        tx.Add("state", L"state.json", GetStatePath(meta));
    }
    for (const auto &child : keep) {
        if (child == name || !passes(child))
            continue;
        const auto &row = p.entries.at(child);
        Require(!row.isImportant && !CloudCopy(row) && !Held(storage.backupSubDir / child),
                "Descendant has a protected or published identity");
        auto next = p.records.at(child);
        next.basedOnFullBackup = full;
        if (next.previousBackupFileName == name)
            next.previousBackupFileName = full;
        Require(SaveRecord(meta, next), "Cannot stage descendant metadata");
        tx.Add("record", child, TryGetRecordPath(meta, child).value());
    }
    tx.Retire(name, full);
    ++tx.outcome.rewritten;
    return keep;
}
} // namespace
bool Pending(const FolderRewindFormat::StoragePaths &storage, const AppPaths &paths) {
    return fs::exists(storage.backupSubDir / ".minebackup-retention.json") ||
           fs::exists(LocalMarker(storage, paths));
}
bool Pending(const Source &s, const AppPaths &paths) {
    return Pending(s.storage, paths);
}

void Recover(const Source &s, HistoryRepository &history, const fs::path &file, const map<int, Config> &configs,
             const AppPaths &paths) {
    if (!Pending(s, paths))
        return;
    Require(fs::is_directory(s.storage.backupSubDir),
            "Original backup storage is unavailable; reconnect it before recovery");
    const auto local = LocalMarker(s.storage, paths);
    const auto volume = Marker(s);
    CheckPath(volume);
    auto read = [](const fs::path &path) {
        NativeFs::ifstream input(path, ios::binary);
        return json::parse(input);
    };
    auto journal = fs::exists(local) ? read(local) : read(volume);
    if (fs::exists(volume))
        Require(read(volume).at("id") == journal.at("id"), "Device and archive transaction identities differ");
    Require(journal.at("profile") ==
                wstring_to_utf8(fs::absolute(paths.stateRoot).lexically_normal().generic_wstring()),
            "Retention transaction belongs to a different profile");
    Require(journal.at("version") == 1 && journal.at("config") == wstring_to_utf8(s.config.configId) &&
                journal.at("source") == wstring_to_utf8(s.path),
            "Retention transaction owner changed");
    const auto directoryIdentity = RestoreTree::Identity(s.storage.backupSubDir);
    Require(directoryIdentity && journal.at("storageIdentity") == json(*directoryIdentity),
            "Backup directory identity changed; original volume required");
    auto work = Work(s, journal);
    CheckPath(work);
    if (journal.at("phase") == "preparing") {
        Cleanup(s, work, paths);
        return;
    }
    if (journal.at("phase") == "prepared") {
        Rollback(s, journal, work, paths);
        return;
    }
    Require(journal.at("phase") == "published", "Unknown retention transaction phase");
    Save(s, journal, paths);
    CheckWitnesses(s, journal, {});
    FinishHistory(s, journal, history, file, configs);
    Cleanup(s, work, paths);
}
Outcome Execute(const Plan &p, const vector<Name> &deletes, const Name &promote, bool spaceFirst,
                ArchiveRunner &runner, const AppPaths &paths, HistoryRepository &history, const fs::path &file,
                const map<int, Config> &configs, stop_token token,
                const std::function<void(std::string_view)> &checkpoint,
                const std::function<uintmax_t(const fs::path &)> &available) {
    const auto &s = p.source;
    Require(!Pending(s, paths) && !p.blocked && !p.unlimited, "Source requires recovery");
    Transaction tx(p, token, paths);
    try {
        if (checkpoint)
            checkpoint("preparing");
        set<Name> retired(deletes.begin(), deletes.end());
        if (!promote.empty()) {
            const auto keep = PreparePromotion(tx, promote, runner, paths, available);
            for (const auto &[name, e] : p.entries)
                if (!keep.contains(name))
                    retired.insert(name);
        }
        for (const auto &name : retired)
            tx.Retire(name);
        if (!promote.empty() && spaceFirst && tx.outcome.created >= tx.outcome.retired) {
            Cleanup(s, tx.work, paths);
            return {.noBenefit = true};
        }
        for (const auto &[name, hash] : p.witnesses) {
            if (retired.contains(name) || name == promote)
                continue;
            tx.journal["witnesses"].push_back(
                {{"kind", "archive"}, {"name", wstring_to_utf8(name)}, {"hash", hash}});
        }
        for (const auto &[name, digest] : p.recordDigests) {
            json witness = {{"kind", "record"}, {"name", wstring_to_utf8(name)}, {"hash", digest}};
            Require(Digest(Target(s, witness), token) == digest, "Metadata changed after planning");
            const auto &ops = tx.journal["operations"];
            if (none_of(ops.begin(), ops.end(), [&](const auto &op) {
                    return op["kind"] == "record" && op["name"] == witness["name"];
                }))
                tx.journal["witnesses"].push_back(witness);
        }
        if (!p.stateDigest.empty()) {
            Require(Digest(s.storage.statePath, token) == p.stateDigest, "Baseline changed after planning");
            const auto &ops = tx.journal["operations"];
            if (none_of(ops.begin(), ops.end(), [](const auto &op) { return op["kind"] == "state"; }))
                tx.journal["witnesses"].push_back(
                    {{"kind", "state"}, {"name", "state.json"}, {"hash", p.stateDigest}});
        }
        Require(!token.stop_requested(), "Retention cancelled");
        tx.journal["phase"] = "prepared";
        Save(s, tx.journal, paths);
        if (checkpoint)
            checkpoint("prepared");
        for (size_t i = 0; i < tx.journal["operations"].size(); ++i) {
            const auto &op = tx.journal["operations"][i];
            auto target = Target(s, op);
            if (op["old"] != "") {
                Require(Digest(target, token) == op["old"].get<string>(),
                        "Retention input changed before publication");
                Move(target, tx.work / ("old-" + to_string(i)));
                if (checkpoint)
                    checkpoint("quarantined");
            }
            if (op["new"] != "") {
                Move(tx.work / ("new-" + to_string(i)), target);
                if (checkpoint)
                    checkpoint(op["kind"] == "archive" ? "archive_installed" : "metadata_installed");
            }
        }
        CheckWitnesses(s, tx.journal, token);
        tx.journal["phase"] = "published";
        Save(s, tx.journal, paths);
        if (checkpoint)
            checkpoint("published");
        FinishHistory(s, tx.journal, history, file, configs);
        if (checkpoint)
            checkpoint("history_committed");
        Cleanup(s, tx.work, paths, checkpoint);
        return tx.outcome;
    } catch (...) {
        // A visible published marker may have failed its durability check. Leave the fallback
        // bytes until recovery confirms the marker and the replacement on a subsequent attempt.
        if (Pending(s, paths) && tx.journal.at("phase") != "published")
            Recover(s, history, file, configs, paths);
        throw;
    }
}
} // namespace retention
