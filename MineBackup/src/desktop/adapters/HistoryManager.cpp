#include "NativePath.h"
#include "HistoryManager.h"

#include "AppPaths.h"
#include "AppState.h"
#include "FolderRewindFormat.h"
#include "FolderRewindHistoryStore.h"
#include "Logging.h"
#include "DesktopPlatform.h"
#include "text_to_text.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <utility>

using namespace std;

namespace {

HistoryRepository g_historyRepository;

bool IsSameHistoryEntry(
    const HistoryEntry& entry,
    const wstring& worldName,
    const wstring& backupFile) {
    return entry.worldName == worldName && entry.backupFile == backupFile;
}

map<int, Config> SnapshotConfigs() {
    auto configAccess = g_appState.configuration.Write();
    return configAccess.ReadConfigs();
}

wstring ResolveConfigId(int configIndex) {
    auto configAccess = g_appState.configuration.Write();
    const auto it = configAccess.ReadConfigs().find(configIndex);
    if (it == configAccess.ReadConfigs().end()) return {};
    return it->second.configId;
}

void PrepareHistoryFileForWrite() {
#ifdef _WIN32
    SetFileAttributesWin(GetAppPaths().HistoryFile().wstring(), 0);
#endif
}

void FinishHistoryFileWrite(bool saved) {
#ifdef _WIN32
    if (saved) SetFileAttributesWin(GetAppPaths().HistoryFile().wstring(), 1);
#else
    (void)saved;
#endif
}

HistoryMutationResult MutateHistory(
    int configIndex,
    const HistoryRepository::Mutator& mutator) {
    const wstring configId = ResolveConfigId(configIndex);
    if (configId.empty()) return {};
    const map<int, Config> configs = SnapshotConfigs();
    PrepareHistoryFileForWrite();
    const HistoryMutationResult result = g_historyRepository.Mutate(
        configId,
        GetAppPaths().HistoryFile(),
        configs,
        true,
        mutator);
    FinishHistoryFileWrite(result.persisted);
    if (result.changed && !result.persisted) {
        MB_LOG_ERROR(
            minebackup::logging::LogCategory::History,
            "history.save.failed",
            "Failed to persist the history store; the in-memory snapshot was not published.");
    }
    return result;
}

} // namespace

HistoryRepository& GetHistoryRepository() {
    return g_historyRepository;
}

bool LoadHistory() {
    const auto historyFile = GetAppPaths().HistoryFile();
    const auto configs = SnapshotConfigs();
    error_code error;
    const bool exists = NativeFs::exists(historyFile, error);
    if (!error && !exists) return g_historyRepository.ReplaceAll({}, historyFile, configs, false);
    if (!error && g_historyRepository.Load(historyFile, configs)) {
        MB_LOG_DEBUG(
            minebackup::logging::LogCategory::History,
            "history.load.completed",
            "Loaded {} configuration history groups.",
            g_historyRepository.Snapshot()->byConfigId.size());
        return true;
    }

    MB_LOG_ERROR(
        minebackup::logging::LogCategory::History,
        "history.load.invalid",
        "Could not load the history store: {}.", wstring_to_utf8(historyFile.wstring()));
    return false;
}

void AddHistoryEntry(
    int configIndex,
    const wstring& worldName,
    const wstring& backupFile,
    const wstring& backupType,
    const wstring& comment,
    const wstring& worldPath) {
    const wstring configId = ResolveConfigId(configIndex);
    if (configId.empty()) return;

    HistoryEntry entry;
    entry.configId = configId;
    entry.timestamp_str = FolderRewindFormat::MakeLocalHistoryTimestampString();
    entry.worldPath = worldPath;
    entry.worldName = worldName;
    entry.backupFile = backupFile;
    entry.backupType = backupType;
    entry.isPartialBackup = FolderRewindFormat::IsSmartBackupType(backupType);
    entry.comment = comment;
    (void)MutateHistory(configIndex, [&](vector<HistoryEntry>& entries) {
        entries.push_back(entry);
        return true;
    });
}

void RemoveHistoryEntry(int configIndex, const wstring& backupFileToRemove) {
    (void)MutateHistory(configIndex, [&](vector<HistoryEntry>& entries) {
        const auto oldSize = entries.size();
        erase_if(entries, [&](const HistoryEntry& entry) {
            return entry.backupFile == backupFileToRemove;
        });
        return entries.size() != oldSize;
    });
}

void RemoveHistoryEntry(
    int configIndex,
    const wstring& worldName,
    const wstring& backupFileToRemove) {
    (void)MutateHistory(configIndex, [&](vector<HistoryEntry>& entries) {
        const auto oldSize = entries.size();
        erase_if(entries, [&](const HistoryEntry& entry) {
            return IsSameHistoryEntry(entry, worldName, backupFileToRemove);
        });
        return entries.size() != oldSize;
    });
}

bool ExportHistoryToFile(const wstring& destinationPath, int configIndex) {
    const map<int, Config> configs = SnapshotConfigs();
    const auto snapshot = g_historyRepository.Snapshot();
    FolderRewindHistoryStore::HistoryByConfigId history;
    if (configIndex < 0) {
        for (const auto& pair : snapshot->byConfigId) history[pair.first] = *pair.second;
    }
    else {
        const auto configIt = configs.find(configIndex);
        if (configIt == configs.end()) return false;
        const auto historyIt = snapshot->byConfigId.find(configIt->second.configId);
        if (historyIt != snapshot->byConfigId.end()) {
            history[configIt->second.configId] = *historyIt->second;
        }
    }
    return FolderRewindHistoryStore::SaveHistoryFileByConfigId(
        NativeFs::path(destinationPath), configs, history);
}

HistoryRepository::EntriesView GetHistoryEntriesViewForConfig(int configIndex) {
    return g_historyRepository.EntriesForConfig(ResolveConfigId(configIndex));
}

shared_ptr<const HistorySnapshot> GetHistorySnapshot() {
    return g_historyRepository.Snapshot();
}

vector<HistoryEntry> GetHistoryEntriesForConfig(int configIndex) {
    return *GetHistoryEntriesViewForConfig(configIndex);
}

vector<HistoryEntry> GetHistoryEntriesForWorld(
    int configIndex,
    const wstring& worldName) {
    vector<HistoryEntry> result;
    for (const auto& entry : *GetHistoryEntriesViewForConfig(configIndex)) {
        if (entry.worldName == worldName) result.push_back(entry);
    }
    stable_sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.timestamp_str < rhs.timestamp_str;
    });
    return result;
}

bool TryGetHistoryEntry(
    int configIndex,
    const wstring& worldName,
    const wstring& backupFile,
    HistoryEntry& outEntry) {
    for (const auto& entry : *GetHistoryEntriesViewForConfig(configIndex)) {
        if (IsSameHistoryEntry(entry, worldName, backupFile)) {
            outEntry = entry;
            return true;
        }
    }
    return false;
}

bool UpsertHistoryEntry(
    int configIndex,
    const HistoryEntry& entry,
    bool overwriteExisting) {
    if (entry.worldName.empty() || entry.backupFile.empty()) return false;
    const HistoryMutationResult result = MutateHistory(
        configIndex,
        [&](vector<HistoryEntry>& entries) {
            for (auto& existing : entries) {
                if (!IsSameHistoryEntry(existing, entry.worldName, entry.backupFile)) continue;
                if (overwriteExisting) {
                    existing = entry;
                    existing.configId = ResolveConfigId(configIndex);
                    return true;
                }
                bool changed = false;
                auto fill = [&](wstring& target, const wstring& value) {
                    if (target.empty() && !value.empty()) {
                        target = value;
                        changed = true;
                    }
                };
                fill(existing.configId, entry.configId);
                fill(existing.timestamp_str, entry.timestamp_str);
                fill(existing.worldPath, entry.worldPath);
                fill(existing.comment, entry.comment);
                fill(existing.backupType, entry.backupType);
                if (!existing.isPartialBackup && entry.isPartialBackup) {
                    existing.isPartialBackup = true;
                    changed = true;
                }
                if (!existing.isImportant && entry.isImportant) {
                    existing.isImportant = true;
                    changed = true;
                }
                if (!existing.isCloudArchived && entry.isCloudArchived) {
                    existing.isCloudArchived = true;
                    changed = true;
                }
                fill(existing.cloudArchivedAtUtc, entry.cloudArchivedAtUtc);
                fill(existing.cloudArchiveRemotePath, entry.cloudArchiveRemotePath);
                fill(existing.cloudMetadataRecordRemotePath, entry.cloudMetadataRecordRemotePath);
                fill(existing.cloudMetadataStateRemotePath, entry.cloudMetadataStateRemotePath);
                return changed;
            }
            HistoryEntry copy = entry;
            copy.configId = ResolveConfigId(configIndex);
            entries.push_back(std::move(copy));
            return true;
        });
    return result.changed && (result.persisted || result.committed);
}

bool UpdateHistoryEntry(
    int configIndex,
    const wstring& worldName,
    const wstring& backupFile,
    const function<void(HistoryEntry&)>& update) {
    if (!update) return false;
    const HistoryMutationResult result = MutateHistory(
        configIndex,
        [&](vector<HistoryEntry>& entries) {
            for (auto& entry : entries) {
                if (!IsSameHistoryEntry(entry, worldName, backupFile)) continue;
                update(entry);
                return true;
            }
            return false;
        });
    return result.changed && (result.persisted || result.committed);
}

bool ReplaceHistoryEntriesForConfig(int configIndex, vector<HistoryEntry> entries) {
    const wstring configId = ResolveConfigId(configIndex);
    if (configId.empty()) return false;
    for (auto& entry : entries) entry.configId = configId;
    const HistoryMutationResult result = MutateHistory(
        configIndex,
        [entries = std::move(entries)](vector<HistoryEntry>& target) mutable {
            target = std::move(entries);
            return true;
        });
    return result.persisted || result.committed;
}

bool ClearHistoryEntriesForWorld(int configIndex, const wstring& worldName) {
	const HistoryMutationResult result = MutateHistory(
        configIndex,
        [&](vector<HistoryEntry>& entries) {
            const auto oldSize = entries.size();
            erase_if(entries, [&](const HistoryEntry& entry) {
                return entry.worldName == worldName;
            });
            return entries.size() != oldSize;
        });
	return !result.changed || result.persisted || result.committed;
}

bool RemoveHistoryEntriesIf(
    int configIndex,
    const function<bool(const HistoryEntry&)>& predicate,
    size_t* removedCount) {
    if (removedCount) *removedCount = 0;
    if (!predicate) return false;

    size_t removed = 0;
    const HistoryMutationResult result = MutateHistory(
        configIndex,
        [&](vector<HistoryEntry>& entries) {
            const size_t oldSize = entries.size();
            erase_if(entries, [&](const HistoryEntry& entry) {
                return predicate(entry);
            });
            removed = oldSize - entries.size();
            return removed != 0;
        });
    if (removedCount && removed != 0
        && (result.persisted || result.committed)) {
        *removedCount = removed;
    }
    return !result.changed || result.persisted || result.committed;
}

bool UpdateHistoryCloudState(
    int configIndex,
    const wstring& worldName,
    const wstring& backupFile,
    bool isCloudArchived,
    const wstring& archivedAtUtc,
    const wstring& archiveRemotePath,
    const wstring& metadataRecordRemotePath,
    const wstring& metadataStateRemotePath) {
    return UpdateHistoryEntry(
        configIndex,
        worldName,
        backupFile,
        [&](HistoryEntry& entry) {
            entry.isCloudArchived = isCloudArchived;
            if (isCloudArchived) {
                if (!archivedAtUtc.empty()) entry.cloudArchivedAtUtc = archivedAtUtc;
                if (!archiveRemotePath.empty()) entry.cloudArchiveRemotePath = archiveRemotePath;
                if (!metadataRecordRemotePath.empty()) {
                    entry.cloudMetadataRecordRemotePath = metadataRecordRemotePath;
                }
                if (!metadataStateRemotePath.empty()) {
                    entry.cloudMetadataStateRemotePath = metadataStateRemotePath;
                }
            }
            else {
                entry.cloudArchivedAtUtc.clear();
                entry.cloudArchiveRemotePath.clear();
                entry.cloudMetadataRecordRemotePath.clear();
                entry.cloudMetadataStateRemotePath.clear();
            }
        });
}
