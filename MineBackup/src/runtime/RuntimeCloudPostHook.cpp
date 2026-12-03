#include "NativePath.h"
#include "RuntimeCloudPostHook.h"

#include "AtomicFileWriter.h"
#include "FolderRewindFormat.h"
#include "FolderRewindHistoryStore.h"
#include "WorldIdentity.h"
#include "CloudHistoryAnalysis.h"
#include <fstream>
#include <algorithm>
#include <cwctype>
#include "json.hpp"
#include "text_to_text.h"

#include <chrono>
#include <filesystem>

using namespace std;

namespace {

class TemporaryCloudFiles {
public:
	explicit TemporaryCloudFiles(NativeFs::path root)
		: root_(std::move(root)) {
	}
	~TemporaryCloudFiles() {
		error_code ignored;
		NativeFs::remove_all(root_, ignored);
	}
	const NativeFs::path& Root() const { return root_; }

private:
	NativeFs::path root_;
};

CloudPostResult Failed(string eventId, string detail) {
	CloudPostResult result;
	result.status = CloudPostStatus::Failed;
	result.diagnostics.push_back({
		std::move(eventId), DiagnosticSeverity::Error, std::move(detail)});
	return result;
}

bool RunCopy(
	const RcloneClient& client,
	const NativeFs::path& source,
	const wstring& destination,
	CloudPostResult& result,
	string eventId) {
	if (!NativeFs::is_regular_file(source)) {
		result = Failed(std::move(eventId),
			"Required cloud input does not exist: " + wstring_to_utf8(source.wstring()));
		return false;
	}
	const auto execution = client.CopyTo(source.wstring(), destination);
	if (!execution.command.success) {
		result = Failed(std::move(eventId), wstring_to_utf8(
			execution.command.detail.empty()
				? execution.command.message
				: execution.command.detail));
		return false;
	}
	return true;
}

bool ReadRemoteHistory(const RcloneClient& client, const Config& config, const NativeFs::path& staging,
                       bool allowMissing, vector<HistoryEntry>& entries) {
    const auto fetched = client.CopyTo(FolderRewindFormat::BuildGlobalHistoryRemotePath(config), staging.wstring()).command;
    if (!fetched.success) return allowMissing && RcloneClient::IsRemoteObjectMissing(fetched);
    NativeFs::ifstream stream(staging, ios::binary);
    const auto root = nlohmann::json::parse(stream, nullptr, false);
    if (!root.is_array()) return false;
    for (const auto& item : root) {
        HistoryEntry entry;
        wstring configId;
        if (!FolderRewindHistoryStore::TryParseHistoryItem(item, entry, configId)) return false;
        entries.push_back(std::move(entry));
    }
    return true;
}

} // namespace

SynchronousRcloneCloudPostHook::SynchronousRcloneCloudPostHook(
	AppPaths paths,
	HistoryRepository& history,
	ConfigSnapshot configSnapshot,
	RcloneClient::ProcessExecutor processExecutor,
	ToolResolver toolResolver)
	: paths_(std::move(paths)),
	  history_(history),
	  configSnapshot_(std::move(configSnapshot)),
	  processExecutor_(std::move(processExecutor)),
	  toolResolver_(toolResolver ? std::move(toolResolver) : ExternalToolManager::ResolveRclone) {
}

CloudPostResult SynchronousRcloneCloudPostHook::Run(
	const BackupRequest& request,
	const HistoryEntry& historyEntry,
	stop_token stopToken) {
    return Transfer(request.config, historyEntry, stopToken, nullptr);
}

RcloneClient SynchronousRcloneCloudPostHook::MakeClient(const Config& config, stop_token stopToken) const {
    const auto resolution = toolResolver_(config.rclonePath, paths_, stopToken);
    if (!resolution.available) throw runtime_error(wstring_to_utf8(resolution.diagnostic));
	RcloneClientOptions options;
	options.executable = resolution.executable;
	options.workingDirectory = config.cloudWorkingDirectory;
	options.timeout = chrono::seconds(max(1, config.cloudTimeoutSeconds));
	options.retryCount = max(0, config.cloudRetryCount);
	options.useLowPriority = config.useLowPriority;
	options.stopToken = stopToken;
    return RcloneClient(std::move(options), processExecutor_);
}

CloudCommandResult SynchronousRcloneCloudPostHook::UploadEntry(const Config& config, const HistoryEntry& entry, stop_token stop) {
    CloudCommandResult report;
    Transfer(config, entry, stop, &report);
    return report;
}

CloudPostResult SynchronousRcloneCloudPostHook::Transfer(const Config& config, const HistoryEntry& historyEntry,
                                                       stop_token stopToken, CloudCommandResult* manual) {
    if (!config.cloudSyncEnabled) return {};
    if (stopToken.stop_requested()) return Failed("cloud.upload.cancelled", "Cloud action cancelled.");
    if (config.rcloneRemotePath.empty()) return Failed("cloud.config.invalid", "The rclone remote path is empty.");
    optional<RcloneClient> resolved;
    try { resolved.emplace(MakeClient(config, stopToken)); }
    catch (const exception& ex) { return Failed("cloud.tool.unavailable", ex.what()); }
    auto& client = *resolved;
	FolderRewindFormat::StoragePaths storage;
	if (!FolderRewindFormat::TryResolveStoragePaths(
			config.backupPath,
			historyEntry.worldName,
			historyEntry.worldPath,
			storage)) {
		return Failed("cloud.storage.invalid", "Cannot resolve FolderRewind cloud paths.");
	}
	CloudPostResult result;
	const bool uploadArchive = manual || config.cloudSyncMode == static_cast<int>(CloudSyncMode::HistoryAndBackups);
	if (uploadArchive) {
		const NativeFs::path archive = storage.backupSubDir / historyEntry.backupFile;
		if (!RunCopy(
				client,
				archive,
				FolderRewindFormat::BuildArchiveRemotePath(
					config, storage.folderName, historyEntry.backupFile),
				result,
				"cloud.archive.upload_failed")) return result;
	}

	if (manual) manual->success = true; // The selected archive itself reached the remote.
	const NativeFs::path metadataState = storage.statePath;
	const NativeFs::path metadataRecord =
		storage.recordsDir / (historyEntry.backupFile + L".json");
	if (manual) manual->metadataPresent = NativeFs::is_regular_file(metadataState) || NativeFs::is_regular_file(metadataRecord);
	bool metadataComplete = true;
	if (NativeFs::is_regular_file(metadataState)
		&& !RunCopy(client, metadataState,
			FolderRewindFormat::BuildMetadataStateRemotePath(config, storage.folderName),
			result, "cloud.metadata.state_upload_failed")) {
		if (!manual) return result;
		metadataComplete = false;
	}
	if (NativeFs::is_regular_file(metadataRecord)
		&& !RunCopy(client, metadataRecord,
			FolderRewindFormat::BuildMetadataRecordRemotePath(
				config, storage.folderName, historyEntry.backupFile),
			result, "cloud.metadata.record_upload_failed")) {
		if (!manual) return result;
		metadataComplete = false;
	}

	if (manual) manual->metadataComplete = metadataComplete;
	const map<int, Config> configs = configSnapshot_ ? configSnapshot_() : map<int, Config>{};
	const wstring archiveRemote = uploadArchive
		? FolderRewindFormat::BuildArchiveRemotePath(
			config, storage.folderName, historyEntry.backupFile)
		: L"";
	const wstring stateRemote = FolderRewindFormat::BuildMetadataStateRemotePath(
		config, storage.folderName);
	const wstring recordRemote = FolderRewindFormat::BuildMetadataRecordRemotePath(
		config, storage.folderName, historyEntry.backupFile);
	const auto mutation = history_.Mutate(
		config.configId,
		paths_.HistoryFile(),
		configs,
		true,
		[&](vector<HistoryEntry>& entries) {
			for (auto& entry : entries) {
				if (!WorldIdentity::SameHistoryEntry(config, entry, historyEntry)) continue;
				entry.isCloudArchived = !archiveRemote.empty();
				entry.cloudArchivedAtUtc = FolderRewindFormat::MakeUtcTimestampString();
				entry.cloudArchiveRemotePath = archiveRemote;
				entry.cloudMetadataStateRemotePath = stateRemote;
				entry.cloudMetadataRecordRemotePath = recordRemote;
				return true;
			}
			return false;
		});
	if (!mutation.changed || !mutation.persisted) {
		return Failed(
			"cloud.history.commit_failed",
			"Cloud upload completed, but its local history state could not be committed.");
	}

	if (config.cloudSyncHistoryAfterUpload) {
		// 本地状态提交后再生成远端快照，保证 history.json 包含刚完成的 cloud 字段。
		const auto snapshot = history_.Snapshot();
		nlohmann::json historyJson = nlohmann::json::array();
		vector<HistoryEntry> configEntries;
		if (const auto found = snapshot->byConfigId.find(config.configId);
			found != snapshot->byConfigId.end()) {
			configEntries.assign(found->second->begin(), found->second->end());
		}

		const NativeFs::path tempRoot = paths_.runtimeRoot /
			(L"MineBackup_CloudPost_" + FolderRewindFormat::GenerateGuidString());
		TemporaryCloudFiles cleanup(tempRoot);
		const NativeFs::path historyFile = tempRoot / L"history.json";
		const NativeFs::path manifestFile = tempRoot / L"active-history.json";
        if (manual) {
            NativeFs::create_directories(tempRoot);
            vector<HistoryEntry> remote;
            if (!ReadRemoteHistory(client, config, tempRoot / L"previous.json", true, remote))
                return Failed("cloud.history.download_failed", "Cannot merge the remote history.");
            for (const auto& item : remote) {
                if (!std::ranges::equal(item.configId, config.configId, [](wchar_t a, wchar_t b) { return towlower(a) == towlower(b); }))
                    historyJson.push_back(FolderRewindHistoryStore::SerializeHistoryItem(Config{}, item));
            }
            for (const auto& item : configEntries)
                historyJson.push_back(FolderRewindHistoryStore::SerializeHistoryItem(config, item));
        } else {
			for (const auto& [index, candidate] : configs) {
				(void)index;
				const auto found = snapshot->byConfigId.find(candidate.configId);
				if (found == snapshot->byConfigId.end()) continue;
				for (const auto& entry : *found->second) {
					historyJson.push_back(
						FolderRewindHistoryStore::SerializeHistoryItem(candidate, entry));
				}
			}
        }
		const AtomicFileWriter::WriteOptions writeOptions{false, true};
		if (!AtomicFileWriter::WriteText(historyFile, historyJson.dump(2), writeOptions).success
			|| !AtomicFileWriter::WriteText(
				manifestFile,
				FolderRewindHistoryStore::SerializeActiveHistoryManifest(
					config, configEntries).dump(2),
				writeOptions).success) {
			return Failed("cloud.history.serialize_failed", "Cannot create the cloud history snapshot.");
		}
		if (!RunCopy(client, historyFile,
				FolderRewindFormat::BuildGlobalHistoryRemotePath(config),
				result, "cloud.history.upload_failed")) return result;
		if (!RunCopy(client, manifestFile,
				FolderRewindFormat::BuildActiveHistoryManifestRemotePath(config),
				result, "cloud.manifest.upload_failed")) return result;
		if (manual) manual->indexPublished = true;
	}

	result.status = CloudPostStatus::Succeeded;
	result.diagnostics.push_back({
		"cloud.upload.completed", DiagnosticSeverity::Info, {}});
	return result;
}

CloudSyncResult SynchronousRcloneCloudPostHook::PullHistory(const Config& config, stop_token stop) {
    CloudSyncResult result;
    if (!config.cloudSyncEnabled || config.rcloneRemotePath.empty() || stop.stop_requested()) return result;
    auto client = MakeClient(config, stop);
    const auto root = paths_.runtimeRoot / (L"MineBackup_CloudPull_" + FolderRewindFormat::GenerateGuidString());
    TemporaryCloudFiles cleanup(root);
    NativeFs::create_directories(root);
    vector<HistoryEntry> entries;
    if (!ReadRemoteHistory(client, config, root / L"history.json", false, entries)) return result;
    optional<CloudActiveHistoryManifest> manifest;
    auto file = root / L"active.json";
    const auto fetch = client.CopyTo(FolderRewindFormat::BuildActiveHistoryManifestRemotePath(config), file.wstring()).command;
    if (fetch.success) {
        NativeFs::ifstream input(file, ios::binary);
        manifest.emplace();
        if (!FolderRewindHistoryStore::TryParseActiveHistoryManifest(nlohmann::json::parse(input, nullptr, false), *manifest)) return result;
    } else if (!RcloneClient::IsRemoteObjectMissing(fetch)) return result;
    if (stop.stop_requested()) return result;
    const auto mutation = history_.Mutate(config.configId, paths_.HistoryFile(), configSnapshot_(), true,
        [&](vector<HistoryEntry>& local) {
            result.analysis = AnalyzeRemoteHistory(config, local, entries, manifest);
            if (!result.analysis.success) return false;
            MergeMappedCloudHistory(local, result.analysis.mappedItems, result.importedHistoryCount, result.duplicateHistoryCount);
            return result.importedHistoryCount != 0;
        });
    result.success = result.analysis.success && (!mutation.changed || mutation.persisted);
    if (!result.success && !mutation.committed) result.importedHistoryCount = 0;
    return result;
}
