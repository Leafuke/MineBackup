#include "NativePath.h"
#include "RetentionPlan.h"

#include "CloudSyncService.h"
#include "CloudSyncInternal.h"
#include "AppState.h"

#include "ConfigManager.h"
#include "AppPaths.h"
#include "HistoryManager.h"
#include "BackupManagerInternal.h"
#include "FolderRewindFormat.h"
#include "FolderRewindHistoryStore.h"
#include "FolderRewindMetadataStore.h"
#include "Logging.h"
#include "TaskCoordinator.h"
#include "ExternalToolManager.h"
#include "RcloneClient.h"
#include "i18n.h"
#include "json.hpp"
#include "DesktopPlatform.h"
#include "text_to_text.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

using namespace std;

namespace CloudSyncInternal {
	mutex g_cloudMutex;

	ExternalToolResolution ResolveRcloneExecutable(const Config& config) {
		return ExternalToolManager::ResolveRclone(
			config.rclonePath, GetAppPaths(), TaskCoordinator::CurrentStopToken());
	}

	bool IsIncrementalBackupType(const wstring& typeOrFileName) {
		return FolderRewindFormat::IsSmartBackupType(typeOrFileName);
	}

	bool IsFullLikeBackupType(const wstring& typeOrFileName) {
		return FolderRewindFormat::IsFullLikeBackupType(typeOrFileName);
	}

	void SetCloudRuntimeState(int configIndex, bool busy, int progress, const wstring& statusText, const wstring& lastMessage) {
		lock_guard<mutex> lock(g_appState.cloudTask.mutex);
		g_appState.cloudTask.busy = busy;
		g_appState.cloudTask.progress = progress;
		g_appState.cloudTask.activeConfigIndex = configIndex;
		if (!statusText.empty()) {
			g_appState.cloudTask.statusText = statusText;
		}
		if (!lastMessage.empty()) {
			g_appState.cloudTask.lastMessage = lastMessage;
		}
	}

	void UpdateConfigCloudLastResult(int configIndex, const CloudCommandResult& result) {
		auto configAccess = g_appState.configuration.Write();
		auto it = configAccess.Configs().find(configIndex);
		if (it == configAccess.Configs().end()) return;

		it->second.cloudLastRunUtc = FolderRewindFormat::MakeUtcTimestampString();
		it->second.cloudLastExitCode = result.exitCode;
		it->second.cloudLastErrorMessage = result.success ? L"" : result.message;
	}

	CloudCommandResult MakeConfigErrorResult(const char* key, const wstring& detail) {
		CloudCommandResult result;
		result.success = false;
		result.exitCode = -1;
		result.message = utf8_to_wstring(L(key));
		result.detail = detail;
		return result;
	}

	bool EnsureCloudConfigured(const Config& config, CloudCommandResult& outResult) {
		if (config.pendingLocalBinding) {
			outResult = MakeConfigErrorResult("CLOUD_CONFIG_INVALID", L"This configuration is waiting for local path binding.");
			return false;
		}
		if (config.rcloneRemotePath.empty()) {
			outResult = MakeConfigErrorResult("CLOUD_CONFIG_INVALID");
			return false;
		}
		const auto rclone = ResolveRcloneExecutable(config);
		if (!rclone.available) {
			outResult = MakeConfigErrorResult("CLOUD_RCLONE_NOT_FOUND", rclone.diagnostic);
			return false;
		}
		if (!config.cloudWorkingDirectory.empty() && !NativeFs::exists(config.cloudWorkingDirectory)) {
			outResult = MakeConfigErrorResult("CLOUD_WORKDIR_MISSING", config.cloudWorkingDirectory);
			return false;
		}
		return true;
	}

	FolderRewindFormat::StoragePaths ResolveStoragePaths(const Config& config, const wstring& folderName, const wstring& folderPath) {
		FolderRewindFormat::StoragePaths storagePaths;
		if (!FolderRewindFormat::TryResolveStoragePaths(config.backupPath, folderName, folderPath, storagePaths)) {
			storagePaths.folderName = FolderRewindFormat::SanitizePathSegment(folderName);
			storagePaths.backupSubDir = NativeFs::path(config.backupPath) / storagePaths.folderName;
			storagePaths.metadataDir = NativeFs::path(config.backupPath) / FolderRewindFormat::kMetadataRootDirName / storagePaths.folderName;
			storagePaths.recordsDir = storagePaths.metadataDir / FolderRewindFormat::kMetadataRecordsDirName;
			storagePaths.statePath = storagePaths.metadataDir / FolderRewindFormat::kMetadataStateFileName;
		}
		return storagePaths;
	}

	HistoryCloudPaths BuildHistoryPaths(const Config& config, const HistoryEntry& entry) {
		HistoryCloudPaths paths;
		FolderRewindFormat::StoragePaths storagePaths = ResolveStoragePaths(config, entry.worldName, entry.worldPath);

		paths.archiveLocalPath = storagePaths.backupSubDir / entry.backupFile;
		paths.metadataDir = storagePaths.metadataDir;
		paths.metadataStateLocalPath = storagePaths.statePath;
		paths.metadataRecordLocalPath = storagePaths.recordsDir / (entry.backupFile + L".json");

		paths.archiveRemotePath = entry.cloudArchiveRemotePath.empty()
			? FolderRewindFormat::BuildArchiveRemotePath(config, storagePaths.folderName, entry.backupFile)
			: entry.cloudArchiveRemotePath;
		paths.metadataStateRemotePath = entry.cloudMetadataStateRemotePath.empty()
			? FolderRewindFormat::BuildMetadataStateRemotePath(config, storagePaths.folderName)
			: entry.cloudMetadataStateRemotePath;
		paths.metadataRecordRemotePath = entry.cloudMetadataRecordRemotePath.empty()
			? FolderRewindFormat::BuildMetadataRecordRemotePath(config, storagePaths.folderName, entry.backupFile)
			: entry.cloudMetadataRecordRemotePath;
		return paths;
	}

	ProcessSpec BuildRcloneCopyToCommand(const Config& config, const wstring& sourcePath, const wstring& destinationPath) {
		return RcloneClient::BuildCopyToCommand(
			ResolveRcloneExecutable(config).executable,
			sourcePath,
			destinationPath);
	}

	CloudOperationScope::CloudOperationScope(int configIndex, const wstring& initialStatus)
		: configIndex_(configIndex), initialStatus_(initialStatus) {
		SetCloudRuntimeState(configIndex_, true, 0, initialStatus_);
	}

	CloudOperationScope::~CloudOperationScope() {
		if (!finished_) {
			// 提前返回或异常也必须只在这里清除 busy，避免 UI 永久停留在运行态。
			SetCloudRuntimeState(configIndex_, false, 100, initialStatus_);
		}
	}

	void CloudOperationScope::Finish(const CloudCommandResult& result, bool updateConfig) {
		if (finished_) return;
		if (updateConfig) UpdateConfigCloudLastResult(configIndex_, result);
		SetCloudRuntimeState(configIndex_, false, 100, result.message, result.message);
		finished_ = true;
	}

	void CloudOperationScope::Finish(const wstring& message, bool success, bool updateConfig) {
		CloudCommandResult result;
		result.success = success;
		result.exitCode = success ? 0 : -1;
		result.message = message;
		Finish(result, updateConfig);
	}


	ProcessSpec BuildRcloneCopyCommand(const Config& config, const wstring& sourcePath, const wstring& destinationPath) {
		return RcloneClient::BuildCopyCommand(
			ResolveRcloneExecutable(config).executable,
			sourcePath,
			destinationPath);
	}

	CloudCommandResult ExecuteCommandWithRetry(
		const Config& config,
		int configIndex,
		const ProcessSpec& command,
		const char* busyStatusKey,
		int progress) {
		SetCloudRuntimeState(configIndex, true, progress, utf8_to_wstring(L(busyStatusKey)));
		RcloneClientOptions options;
		options.executable = command.executable;
		options.workingDirectory = config.cloudWorkingDirectory;
		options.timeout = chrono::seconds(config.cloudTimeoutSeconds);
		options.retryCount = config.cloudRetryCount;
		options.useLowPriority = config.useLowPriority;
		options.stopToken = TaskCoordinator::CurrentStopToken();
		const RcloneExecutionResult execution =
			RcloneClient(std::move(options)).Execute(command.arguments);
		CloudCommandResult result = execution.command;
		result.message = result.success
			? utf8_to_wstring(L("CLOUD_TASK_COMPLETED"))
			: (result.timedOut
				? MineFormatMessage("CLOUD_TIMEOUT", config.cloudTimeoutSeconds)
				: MineFormatMessage("CLOUD_COMMAND_FAILED_WITH_CODE", result.exitCode));
		return result;
	}

	bool IsRemoteObjectMissing(const CloudCommandResult& result) {
		return RcloneClient::IsRemoteObjectMissing(result);
	}

	nlohmann::json SerializeHistoryEntryForCloud(const Config& config, const HistoryEntry& entry) {
		return FolderRewindHistoryStore::SerializeHistoryItem(config, entry);
	}

	bool TryParseCloudHistoryArray(const nlohmann::json& root, vector<HistoryEntry>& outEntries) {
		if (!root.is_array()) return false;

		vector<HistoryEntry> entries;
		entries.reserve(root.size());
		for (const auto& item : root) {
			HistoryEntry entry;
			wstring configId;
			if (!FolderRewindHistoryStore::TryParseHistoryItem(item, entry, configId)) return false;
			entries.push_back(std::move(entry));
		}
		outEntries = std::move(entries);
		return true;
	}

	NativeFs::path BuildTempFilePath(const wchar_t* prefix, const wchar_t* extension) {
		wstringstream name;
		name << prefix << L"_" << chrono::steady_clock::now().time_since_epoch().count() << extension;
		return GetAppPaths().runtimeRoot / name.str();
	}

	CloudActiveHistoryManifest BuildActiveManifest(int configIndex) {
		CloudActiveHistoryManifest manifest;
		const auto configs = SnapshotConfigState().configs;
		auto cfgIt = configs.find(configIndex);
		if (cfgIt == configs.end()) return manifest;

		manifest.configId = cfgIt->second.configId;
		manifest.configName = utf8_to_wstring(cfgIt->second.name);
		manifest.updatedAtUtc = FolderRewindFormat::MakeUtcTimestampString();
		for (const auto& entry : GetHistoryEntriesForConfig(configIndex)) {
			CloudActiveHistoryEntry item;
			item.folderPath = entry.worldPath;
			item.folderName = entry.worldName;
			item.fileName = entry.backupFile;
			item.timestamp = entry.timestamp_str;
			manifest.entries.push_back(std::move(item));
		}
		return manifest;
	}

	wstring BuildActiveManifestRemotePath(const Config& config) {
		return FolderRewindFormat::BuildActiveHistoryManifestRemotePath(config);
	}

	nlohmann::json SerializeManifest(const CloudActiveHistoryManifest& manifest) {
		nlohmann::json root;
		root["ConfigId"] = wstring_to_utf8(manifest.configId);
		root["ConfigName"] = wstring_to_utf8(manifest.configName);
		root["UpdatedAtUtc"] = wstring_to_utf8(manifest.updatedAtUtc);
		root["Entries"] = nlohmann::json::array();
		for (const auto& entry : manifest.entries) {
			nlohmann::json item;
			item["FolderPath"] = wstring_to_utf8(entry.folderPath);
			item["FolderName"] = wstring_to_utf8(entry.folderName);
			item["FileName"] = wstring_to_utf8(entry.fileName);
			item["Timestamp"] = wstring_to_utf8(entry.timestamp);
			root["Entries"].push_back(std::move(item));
		}
		return root;
	}

	bool ManifestContainsHistoryItem(const CloudActiveHistoryManifest& manifest, const HistoryEntry& entry) {
		return FolderRewindHistoryStore::ManifestContainsHistoryItem(manifest, entry);
	}

	bool BelongsToConfiguration(const Config& config, const HistoryEntry& entry) {
		return !config.configId.empty() && !entry.configId.empty()
			&& _wcsicmp(entry.configId.c_str(), config.configId.c_str()) == 0;
	}

	CloudCommandResult UploadConfigurationHistorySnapshotNoLock(const Config& config, int configIndex) {
		CloudCommandResult configError;
		if (!EnsureCloudConfigured(config, configError)) {
			return configError;
		}

		const NativeFs::path tempHistoryPath = BuildTempFilePath(L"MineBackup_cloud_history", L".json");
		const NativeFs::path tempManifestPath = BuildTempFilePath(L"MineBackup_cloud_manifest", L".json");
		const auto cleanupTempFiles = [&]() {
			error_code ec;
			NativeFs::remove(tempHistoryPath, ec);
			NativeFs::remove(tempManifestPath, ec);
		};

		CloudCommandResult result;
		CloudCommandResult remoteLoadResult;
		vector<HistoryEntry> mergedEntries = LoadRemoteHistoryEntriesNoLock(config, configIndex, remoteLoadResult);
		if (!remoteLoadResult.success) {

			if (IsRemoteObjectMissing(remoteLoadResult)) {
				// A genuinely absent remote history is the expected first-upload case.
				mergedEntries.clear();
			}
			else {
				cleanupTempFiles();
				return remoteLoadResult;
			}
		}
		mergedEntries.erase(
			remove_if(mergedEntries.begin(), mergedEntries.end(), [&](const HistoryEntry& entry) {
				return BelongsToConfiguration(config, entry);
			}),
			mergedEntries.end());
		vector<HistoryEntry> localEntries = GetHistoryEntriesForConfig(configIndex);
		mergedEntries.insert(mergedEntries.end(), localEntries.begin(), localEntries.end());

		NativeFs::ofstream historyOut(tempHistoryPath, ios::binary | ios::trunc);
		if (!historyOut.is_open()) {
			cleanupTempFiles();
			return MakeConfigErrorResult("CLOUD_HISTORY_EXPORT_FAILED");
		}
		nlohmann::json historyRoot = nlohmann::json::array();
		for (const auto& entry : mergedEntries) {
			historyRoot.push_back(SerializeHistoryEntryForCloud(BelongsToConfiguration(config, entry) ? config : Config{}, entry));
		}
		historyOut << historyRoot.dump(2);
		historyOut.close();

		NativeFs::ofstream manifestOut(tempManifestPath, ios::binary | ios::trunc);
		if (!manifestOut.is_open()) {
			cleanupTempFiles();
			return MakeConfigErrorResult("CLOUD_HISTORY_EXPORT_FAILED");
		}
		manifestOut << SerializeManifest(BuildActiveManifest(configIndex)).dump(2);
		manifestOut.close();

		const wstring historyRemotePath = FolderRewindFormat::BuildGlobalHistoryRemotePath(config);
		result = ExecuteCommandWithRetry(config, configIndex,
			BuildRcloneCopyToCommand(config, tempHistoryPath.wstring(), historyRemotePath),
			"CLOUD_STATUS_UPLOADING_HISTORY",
			85);
		if (!result.success) {
			cleanupTempFiles();
			return result;
		}

		const wstring manifestRemotePath = BuildActiveManifestRemotePath(config);
		CloudCommandResult manifestResult = ExecuteCommandWithRetry(config, configIndex,
			BuildRcloneCopyToCommand(config, tempManifestPath.wstring(), manifestRemotePath),
			"CLOUD_STATUS_UPLOADING_HISTORY",
			92);

		if (!manifestResult.success) {
			manifestResult.success = true;
			manifestResult.message = utf8_to_wstring(L("CLOUD_METADATA_PARTIAL"));
			cleanupTempFiles();
			return manifestResult;
		}

		result.success = true;
		result.exitCode = 0;
		result.message = utf8_to_wstring(L("CLOUD_HISTORY_UPLOAD_SUCCEEDED"));
		cleanupTempFiles();
		return result;
	}

	CloudCommandResult UploadHistoryEntryNoLock(const Config& config, int configIndex, const HistoryEntry& entry) {
		CloudCommandResult configError;
		if (!EnsureCloudConfigured(config, configError)) {
			return configError;
		}

		const HistoryCloudPaths paths = BuildHistoryPaths(config, entry);
        auto hold=retention::Hold(paths.archiveLocalPath);
		if (!NativeFs::exists(paths.archiveLocalPath)) {
			return MakeConfigErrorResult("CLOUD_LOCAL_ARCHIVE_MISSING", paths.archiveLocalPath.wstring());
		}

		CloudCommandResult result = ExecuteCommandWithRetry(
			config,
			configIndex,
			BuildRcloneCopyToCommand(config, paths.archiveLocalPath.wstring(), paths.archiveRemotePath),
			"CLOUD_STATUS_UPLOADING_ARCHIVE",
			40);
		if (!result.success) {
			result.message = MineFormatMessage("CLOUD_UPLOAD_FAILED", wstring_to_utf8(entry.backupFile).c_str());
			return result;
		}

		wstring warningMessage;
		result.metadataPresent = NativeFs::exists(paths.metadataStateLocalPath) || NativeFs::exists(paths.metadataRecordLocalPath);
		if (NativeFs::exists(paths.metadataStateLocalPath)) {
			CloudCommandResult metadataStateResult = ExecuteCommandWithRetry(
				config,
				configIndex,
				BuildRcloneCopyToCommand(config, paths.metadataStateLocalPath.wstring(), paths.metadataStateRemotePath),
				"CLOUD_STATUS_UPLOADING_METADATA",
				60);
			if (!metadataStateResult.success) {
				warningMessage = utf8_to_wstring(L("CLOUD_METADATA_PARTIAL"));
			}
		}

		if (NativeFs::exists(paths.metadataRecordLocalPath)) {
			CloudCommandResult metadataRecordResult = ExecuteCommandWithRetry(
				config,
				configIndex,
				BuildRcloneCopyToCommand(config, paths.metadataRecordLocalPath.wstring(), paths.metadataRecordRemotePath),
				"CLOUD_STATUS_UPLOADING_METADATA",
				75);
			if (!metadataRecordResult.success) {
				warningMessage = utf8_to_wstring(L("CLOUD_METADATA_PARTIAL"));
			}
		}

		result.metadataComplete = warningMessage.empty();
		UpdateHistoryCloudState(
			configIndex,
			entry.worldName,
			entry.backupFile,
			true,
			FolderRewindFormat::MakeUtcTimestampString(),
			paths.archiveRemotePath,
			paths.metadataRecordRemotePath,
			paths.metadataStateRemotePath);

		if (config.cloudSyncHistoryAfterUpload) {
			CloudCommandResult historyResult = UploadConfigurationHistorySnapshotNoLock(config, configIndex);
			result.indexPublished = historyResult.success;
			if (!historyResult.success) {
				warningMessage = historyResult.message;
			}
		}

		result.success = true;
		result.exitCode = 0;
		result.message = warningMessage.empty()
			? MineFormatMessage("CLOUD_UPLOAD_SUCCEEDED", wstring_to_utf8(entry.backupFile).c_str())
			: warningMessage;
		return result;
	}

	static CloudCommandResult DownloadHistoryMetadata(
		const Config& config,
		int configIndex,
		const HistoryEntry& entry,
		const HistoryCloudPaths& paths,
		bool smart) {
		const auto staging = GetAppPaths().runtimeRoot
			/ (L"MineBackup_cloud_metadata_" + FolderRewindFormat::GenerateGuidString());
		error_code error;
		if (!NativeFs::create_directory(staging, error)) {
			return MakeConfigErrorResult("CLOUD_METADATA_PARTIAL", staging.wstring());
		}
		BackupManagerInternal::ScopedRuntimeArtifact cleanup(staging);
		const auto recordPath = FolderRewindMetadataStore::TryGetRecordPath(staging, entry.backupFile);
		if (!recordPath || !NativeFs::create_directory(recordPath->parent_path(), error)) {
			return MakeConfigErrorResult("CLOUD_METADATA_PARTIAL", staging.wstring());
		}

		auto stateResult = ExecuteCommandWithRetry(config, configIndex,
			BuildRcloneCopyToCommand(config, paths.metadataStateRemotePath,
				FolderRewindMetadataStore::GetStatePath(staging).wstring()),
			"CLOUD_STATUS_DOWNLOADING_METADATA", 65);
		auto recordResult = ExecuteCommandWithRetry(config, configIndex,
			BuildRcloneCopyToCommand(config, paths.metadataRecordRemotePath, recordPath->wstring()),
			"CLOUD_STATUS_DOWNLOADING_METADATA", 80);

		FolderRewindFormat::MetadataState state;
		if (!stateResult.success) {
			stateResult.message = utf8_to_wstring(L("CLOUD_METADATA_PARTIAL"));
		}
		else if (!FolderRewindMetadataStore::LoadState(staging, state)) {
			stateResult = MakeConfigErrorResult("CLOUD_METADATA_INVALID", paths.metadataStateRemotePath);
		}
		FolderRewindFormat::ChangeRecord record;
		if (!recordResult.success) {
			recordResult.message = utf8_to_wstring(L("CLOUD_METADATA_PARTIAL"));
		}
		else if (!FolderRewindMetadataStore::LoadRecord(staging, entry.backupFile, record)) {
			recordResult = MakeConfigErrorResult("CLOUD_METADATA_INVALID", paths.metadataRecordRemotePath);
		}

		if (TaskCoordinator::CurrentStopToken().stop_requested()) {
			return MakeConfigErrorResult("CLOUD_METADATA_PARTIAL");
		}

		if (stateResult.success && recordResult.success) {
			const auto saved = FolderRewindMetadataStore::SaveDetailed(paths.metadataDir, state, record);
			if (saved.IsDurable()) return recordResult;
			return MakeConfigErrorResult("CLOUD_METADATA_PARTIAL", saved.error);
		}
		if (!smart) {
			if (stateResult.success) {
				const auto saved = FolderRewindMetadataStore::SaveStateDetailed(paths.metadataDir, state);
				if (!saved.IsDurable()) return MakeConfigErrorResult("CLOUD_METADATA_PARTIAL", saved.error);
			}
			if (recordResult.success) {
				const auto saved = FolderRewindMetadataStore::SaveRecordDetailed(paths.metadataDir, record);
				if (!saved.IsDurable()) return MakeConfigErrorResult("CLOUD_METADATA_PARTIAL", saved.error);
			}
		}

		return !stateResult.success ? std::move(stateResult) : std::move(recordResult);
	}

	CloudCommandResult DownloadHistoryEntryNoLock(const Config& config, int configIndex, const HistoryEntry& entry) {
		CloudCommandResult configError;
		if (!EnsureCloudConfigured(config, configError)) {
			return configError;
		}

		if (!FolderRewindFormat::IsSafeSinglePathSegment(entry.backupFile)) {
			return MakeConfigErrorResult("ERROR_INVALID_ARCHIVE_MSG", entry.backupFile);
		}
		const HistoryCloudPaths paths = BuildHistoryPaths(config, entry);
        auto hold=retention::Hold(paths.archiveLocalPath);
		if (paths.archiveRemotePath.empty()) {
			return MakeConfigErrorResult("CLOUD_NO_REMOTE_COPY");
		}

		error_code ec;
		NativeFs::create_directories(paths.archiveLocalPath.parent_path(), ec);

		CloudCommandResult result = ExecuteCommandWithRetry(
			config,
			configIndex,
			BuildRcloneCopyToCommand(config, paths.archiveRemotePath, paths.archiveLocalPath.wstring()),
			"CLOUD_STATUS_DOWNLOADING_ARCHIVE",
			45);
		if (!result.success) {
			result.message = MineFormatMessage("CLOUD_DOWNLOAD_FAILED", wstring_to_utf8(entry.backupFile).c_str());
			return result;
		}

		const bool smart = IsIncrementalBackupType(entry.backupType) || IsIncrementalBackupType(entry.backupFile);
		const auto metadataResult = DownloadHistoryMetadata(config, configIndex, entry, paths, smart);

		UpdateHistoryCloudState(
			configIndex,
			entry.worldName,
			entry.backupFile,
			true,
			entry.cloudArchivedAtUtc.empty() ? FolderRewindFormat::MakeUtcTimestampString() : entry.cloudArchivedAtUtc,
			paths.archiveRemotePath,
			paths.metadataRecordRemotePath,
			paths.metadataStateRemotePath);

		if (smart && !metadataResult.success) return metadataResult;

		result.message = metadataResult.success
			? MineFormatMessage("CLOUD_DOWNLOAD_SUCCEEDED", wstring_to_utf8(entry.backupFile).c_str())
			: metadataResult.message;
		if (!metadataResult.success) result.detail = metadataResult.detail;
		return result;
	}

	vector<HistoryEntry> LoadRemoteHistoryEntriesNoLock(const Config& config, int configIndex, CloudCommandResult& outResult) {
		const auto tempPath = BuildTempFilePath(L"MineBackup_cloud_analysis", L".json");
		BackupManagerInternal::ScopedRuntimeArtifact cleanup(tempPath);
		outResult = ExecuteCommandWithRetry(config, configIndex,
			BuildRcloneCopyToCommand(config, FolderRewindFormat::BuildGlobalHistoryRemotePath(config), tempPath.wstring()),
			"CLOUD_STATUS_ANALYZING", 20);
		if (!outResult.success) return {};

		vector<HistoryEntry> entries;
		try {
			NativeFs::ifstream in(tempPath, ios::binary);
			if (TryParseCloudHistoryArray(nlohmann::json::parse(in, nullptr, false), entries)) return entries;
		}
		catch (...) {}
		outResult = MakeConfigErrorResult("CLOUD_HISTORY_IMPORT_FAILED");
		return {};
	}

	ActiveManifestLoadStatus TryLoadActiveManifestNoLock(const Config& config, int configIndex,
		CloudActiveHistoryManifest& outManifest, CloudCommandResult& outResult) {
		const auto tempPath = BuildTempFilePath(L"MineBackup_cloud_active_history", L".json");
		BackupManagerInternal::ScopedRuntimeArtifact cleanup(tempPath);
		outResult = ExecuteCommandWithRetry(config, configIndex,
			BuildRcloneCopyToCommand(config, BuildActiveManifestRemotePath(config), tempPath.wstring()),
			"CLOUD_STATUS_ANALYZING", 30);
		if (!outResult.success) {
			return IsRemoteObjectMissing(outResult) ? ActiveManifestLoadStatus::NotFound : ActiveManifestLoadStatus::Failed;
		}

		try {
			NativeFs::ifstream in(tempPath, ios::binary);
			if (FolderRewindHistoryStore::TryParseActiveHistoryManifest(
					nlohmann::json::parse(in, nullptr, false), outManifest)) {
				return ActiveManifestLoadStatus::Loaded;
			}
		}
		catch (...) {}
		outResult = MakeConfigErrorResult("CLOUD_ACTIVE_HISTORY_INVALID");
		return ActiveManifestLoadStatus::Failed;
	}

	bool HasLocalBackupOrMetadataInternal(const Config& config, const HistoryEntry& entry) {
		const HistoryCloudPaths paths = BuildHistoryPaths(config, entry);
		if (!NativeFs::exists(paths.archiveLocalPath)) {
			return false;
		}
		if (IsIncrementalBackupType(entry.backupType) || IsIncrementalBackupType(entry.backupFile)) {
			return NativeFs::exists(paths.metadataStateLocalPath) && NativeFs::exists(paths.metadataRecordLocalPath);
		}
		return true;
	}
}

using namespace CloudSyncInternal;

bool CanUseCloudActions(const Config& config) {
	if (!config.cloudSyncEnabled) return false;
	CloudCommandResult result;
	return EnsureCloudConfigured(config, result);
}

wstring GetCloudActionsUnavailableReason(const Config& config) {
	if (!config.cloudSyncEnabled) return utf8_to_wstring(L("CLOUD_SYNC_DISABLED_REASON"));
	CloudCommandResult result;
	if (EnsureCloudConfigured(config, result)) return {};
	if (!result.detail.empty()) return result.message + L"\n" + result.detail;
	return result.message;
}

bool HasHistoryCloudCopy(const HistoryEntry& entry) {
	return entry.isCloudArchived && !entry.cloudArchiveRemotePath.empty();
}

bool HasLocalBackupOrMetadata(const Config& config, const HistoryEntry& entry) {
	return HasLocalBackupOrMetadataInternal(config, entry);
}

int ResolveConfigIndexForCloud(const Config& config) {
	{
		auto configAccess = g_appState.configuration.Write();
		for (const auto& pair : configAccess.ReadConfigs()) {
			const Config& candidate = pair.second;
			if (candidate.backupPath == config.backupPath
				&& candidate.saveRoot == config.saveRoot
				&& candidate.name == config.name) {
				return pair.first;
			}
		}
		for (const auto& pair : configAccess.ReadConfigs()) {
			const Config& candidate = pair.second;
			if (candidate.backupPath == config.backupPath
				&& candidate.saveRoot == config.saveRoot) {
				return pair.first;
			}
		}
	}
	return -1;
}

bool QueueUploadAfterBackup(const Config& config, int configIndex, const MyFolder& folder, const wstring& archiveFile, const wstring& comment) {
	(void)comment;
	if (!config.cloudSyncEnabled) {
		return false;
	}

    if (config.cloudSyncMode == static_cast<int>(CloudSyncMode::HistoryOnly))
        return QueueConfigurationHistorySyncAfterLocalChange(config,configIndex,"backup");
	HistoryEntry historyEntry;
	if (!TryGetHistoryEntry(configIndex, folder.name, archiveFile, historyEntry)) {
		historyEntry.worldName = folder.name;
		historyEntry.worldPath = folder.path;
		historyEntry.backupFile = archiveFile;
		historyEntry.backupType = L"";
	}

	const Config configCopy = config;
	const int configIndexCopy = configIndex;
	const HistoryEntry entryCopy = historyEntry;

    FolderRewindFormat::StoragePaths storage;
    if (!FolderRewindFormat::TryResolveStoragePaths(config.backupPath,historyEntry.worldName,historyEntry.worldPath,storage)) return false;
    auto hold = retention::Hold(storage.backupSubDir/archiveFile);
	return TaskCoordinator::Instance().Submit(L"cloud-upload-after-backup",
		{TaskCoordinator::CloudResourceKey(GetAppPaths().profileIdentity)},
		[configCopy, configIndexCopy, entryCopy, hold](stop_token) {
		unique_lock<mutex> lock(g_cloudMutex);
		CloudOperationScope operation(configIndexCopy, utf8_to_wstring(L("CLOUD_STATUS_PREPARING")));
		CloudCommandResult result = UploadHistoryEntryNoLock(configCopy, configIndexCopy, entryCopy);
		operation.Finish(result);
	});
}

bool QueueConfigurationHistorySyncAfterLocalChange(const Config& config, int configIndex, const char* reason) {
	if (!config.cloudSyncEnabled || !CanUseCloudActions(config)) {
		return false;
	}

	const Config configCopy = config;
	const string reasonCopy = reason ? reason : "";
	return TaskCoordinator::Instance().Submit(L"cloud-history-sync",
		{TaskCoordinator::CloudResourceKey(GetAppPaths().profileIdentity)},
		[configCopy, configIndex, reasonCopy](stop_token) {
		unique_lock<mutex> lock(g_cloudMutex);
		CloudOperationScope operation(configIndex, utf8_to_wstring(L("CLOUD_STATUS_UPLOADING_HISTORY")));
		CloudCommandResult result = UploadConfigurationHistorySnapshotNoLock(configCopy, configIndex);
		if (result.success && !reasonCopy.empty()) {
			MB_LOG_I18N_INFO(minebackup::logging::LogCategory::Cloud,
				"cloud.history.background_sync_completed",
				"CLOUD_BACKGROUND_HISTORY_SYNC_DONE", reasonCopy.c_str());
		}
		operation.Finish(result);
	});
}
