#include "NativePath.h"
#include "DesktopFeatures.h"
#include "RuntimeFileLock.h"
#include "RuntimeRetentionService.h"
#include "BackupManager.h"
#include "BackupManagerInternal.h"

#include "ArchiveRunner.h"
#include "AppPaths.h"
#include "Broadcast.h"
#include "CloudSyncService.h"
#include "ConfigManager.h"
#include "FolderRewindFormat.h"
#include "GameSessionManager.h"
#include "Globals.h"
#include "HistoryManager.h"
#include "HotRestoreCoordinator.h"
#include "KnotLinkService.h"
#include "Logging.h"
#include "MigrationCoordinator.h"
#include "DesktopPlatform.h"
#include "RestoreService.h"
#include "WorldIdentity.h"
#include "text_to_text.h"
#include "i18n.h"
#include "TaskCoordinator.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>

using namespace std;
using namespace BackupManagerInternal;

#define RESTORE_INFO(...) MB_LOG_PRINTF_INFO(minebackup::logging::LogCategory::Restore, "restore.progress", __VA_ARGS__)
#define RESTORE_WARNING(...) MB_LOG_PRINTF_WARNING(minebackup::logging::LogCategory::Restore, "restore.warning", __VA_ARGS__)
#define RESTORE_ERROR(...) MB_LOG_PRINTF_ERROR(minebackup::logging::LogCategory::Restore, "restore.error", __VA_ARGS__)

namespace {

RestoreServiceDependencies DesktopVerificationDependencies() {
    RestoreServiceDependencies dependencies; dependencies.paths = GetAppPaths();
    dependencies.coordinatePhysicalTargets = true;
    dependencies.probeWorldUse = ProbeRuntimeWorldUse;
    dependencies.repairArchiveChain = [](const RestoreRequest& request, stop_token token) {
        if (token.stop_requested()) return;
        const auto configs = SnapshotConfigState().configs;
        auto found = find_if(configs.begin(), configs.end(), [&](const auto& pair) { return pair.second.configId == request.config.configId; });
        const int index = found == configs.end() ? -1 : found->first;
        const auto archive = request.archive.filename().wstring();
        const auto entries = GetHistoryRepository().EntriesForConfig(request.config.configId);
        const auto entry = find_if(entries->begin(), entries->end(), [&](const HistoryEntry& item) {
            return WorldIdentity::Matches(request.config, request.world.relativePath, item, archive);
        });
        if (request.config.cloudAutoDownloadBeforeRestore && index >= 0 && entry != entries->end())
            EnsureRestoreChainAvailable(request.config, index, *entry);
        if (!token.stop_requested()) MigrationCoordinator::EnsureWorldMigrated(request.config, index,
            request.world.relativePath, (NativeFs::path(request.config.saveRoot) / request.world.relativePath).wstring());
    };
    return dependencies;
}

bool RunSharedManagedRestore(const Config& config, const wstring& worldName, const wstring& backupFile,
                             RestoreMode mode, const vector<wstring>* restoreWhitelistOverride,
                             const string& requestId, const RestoreSafetyBackup* safetyBackup,
                             const RestorePlan* preparedPlan, const RestoreRequest* operationOptions,
                             RestoreVerificationMode verificationMode = RestoreVerificationMode::Managed,
                             vector<wstring> selectors = {}, bool standalone = false,
                             RestoreResult* captured = nullptr,
                             stop_token token = TaskCoordinator::CurrentStopToken()) {
    DesktopTaskNotice notice(L"restore",worldName);
	const string operationId = requestId.empty()
		? wstring_to_utf8(FolderRewindFormat::GenerateGuidString()) : requestId;
	minebackup::logging::ScopedLogContext operationContext{{
		{"operation_id", operationId},
		{"config_id", wstring_to_utf8(config.configId)},
		{"world", wstring_to_utf8(worldName)}}};
	auto fail = [&](string reason) {
        minebackup::knotlink::KnotLinkProtocolFormatter::Fields fields{
            {"config", wstring_to_utf8(config.configId)}, {"config_id", wstring_to_utf8(config.configId)},
            {"folder", wstring_to_utf8(worldName)}, {"world", wstring_to_utf8(worldName)}, {"error", reason}};
        if (!requestId.empty()) fields.emplace_back("request_id", requestId);
        BroadcastEvent("restore_failed", fields);
		return false;
	};
	if (g_appState.profileRecoveryRequired.load()) return fail("profile_recovery_required");
	if (config.pendingLocalBinding) {
		RESTORE_WARNING("Restore is disabled until local paths are bound.");
		return fail("binding_required");
	}

	const NativeFs::path destination = JoinPath(config.saveRoot, worldName);
	WorldIdentity::Value identity;
	if (!WorldIdentity::TryBuild(config, worldName, identity) || identity.relativeWorldPath != worldName
		|| !WorldIdentity::FindStorageConflicts({{0, config}}).empty()) return fail("world_identity_invalid");

	const int configIndex = ResolveConfigIndexForCloud(config);

	RestoreRequest request;
	request.config = config;
	request.world = {config.configId, worldName};
	request.archive = backupFile;
	request.mode = mode;
    request.verificationMode = verificationMode;
    request.selectors = std::move(selectors);
    request.standaloneArchive = standalone;
	request.restorePreserve = restoreWhitelistOverride
		? *restoreWhitelistOverride : SettingsState().restoreWhitelist;
    if (operationOptions) {
        request.restorePreservePaths = operationOptions->restorePreservePaths;
        request.preservePlayerData = operationOptions->preservePlayerData;
        request.confirmPartialClean = operationOptions->confirmPartialClean;
    }
	RestoreServiceDependencies dependencies = DesktopVerificationDependencies();
    if (preparedPlan) dependencies.repairArchiveChain = {};
	dependencies.probeWorldUse = ProbeRuntimeWorldUse;
	dependencies.backupBeforeRestore = [config, worldName, configIndex](
		const BackupRequest&, stop_token stopToken, BackupExecutionOptions options) {
		wstring description;
		const auto found = find_if(config.worlds.begin(), config.worlds.end(),
			[&](const auto& world) { return world.first == worldName; });
		if (found != config.worlds.end()) description = found->second;
		MyFolder world{JoinPath(config.saveRoot, worldName).wstring(), worldName,
			description, config, configIndex, -1};
		return RunDesktopBackup(
			world, L"Automatic backup before restore", stopToken, options);
	};
	dependencies.enforceRetention = [](
        const BackupRequest& request, const HistoryEntry& entry, stop_token token) {
        RuntimeRetentionService retention(GetHistoryRepository(), GetAppPaths().HistoryFile(),
            SnapshotConfigState().configs, GetAppPaths());
        retention.Enforce(request, entry, token);
    };
	RESTORE_INFO(L("LOG_RESTORE_START_HEADER"));
	RESTORE_INFO(L("LOG_RESTORE_PREPARE"), wstring_to_utf8(worldName).c_str());
	RESTORE_INFO(L("LOG_RESTORE_USING_FILE"), wstring_to_utf8(backupFile).c_str());
	RestoreService service(std::move(dependencies));
        const auto restored =
            service.Run(request, false, token,
                        RestoreExecutionOptions{
                            safetyBackup ? optional<RestoreSafetyBackup>(*safetyBackup) : nullopt, preparedPlan});
        if (captured)
            *captured = restored;
        for (const auto& diagnostic : restored.diagnostics) {
		if (diagnostic.severity == DiagnosticSeverity::Error) {
			RESTORE_ERROR("%s: %s", diagnostic.eventId.c_str(), diagnostic.detail.c_str());
		}
		else if (diagnostic.severity == DiagnosticSeverity::Warning) {
			RESTORE_WARNING("%s: %s", diagnostic.eventId.c_str(), diagnostic.detail.c_str());
		}
		else {
			RESTORE_INFO("%s: %s", diagnostic.eventId.c_str(), diagnostic.detail.c_str());
		}
	}
	notice.Finish(restored.code);
	if (!IsSuccessful(restored.code)) return fail(ToString(restored.code));

	RESTORE_INFO(L("LOG_RESTORE_END_HEADER"));
    minebackup::knotlink::KnotLinkProtocolFormatter::Fields fields{
        {"config", wstring_to_utf8(config.configId)}, {"config_id", wstring_to_utf8(config.configId)},
        {"folder", wstring_to_utf8(worldName)}, {"world", wstring_to_utf8(worldName)},
        {"file", wstring_to_utf8(backupFile)}, {"backup", wstring_to_utf8(backupFile)}};
    if (!requestId.empty()) fields.emplace_back("request_id", requestId);
    BroadcastEvent("restore_success", fields);
	return true;
}

} // namespace

RestoreResult ExecuteInteropDesktopRestore(const RestoreRequest& request, const RestorePlan& plan,
                                           stop_token stop) {
    RestoreResult result;
    RunSharedManagedRestore(request.config, request.world.relativePath, request.archive.wstring(), request.mode,
                            &request.restorePreserve, {}, nullptr, &plan, &request,
                            RestoreVerificationMode::Managed, {}, false, &result, stop);
    return result;
}

RestorePlan PreflightDesktopRestore(const Config& config, const wstring& worldName,
    const wstring& backupFile, int restoreMethod, stop_token token,
    const RestoreRequest* operationOptions) {
    RestoreRequest request; request.config = config; request.world = {config.configId, worldName}; request.archive = backupFile;
    request.mode = restoreMethod == 0 ? RestoreMode::Clean : RestoreMode::Overwrite;
    if (operationOptions) {
        request.restorePreservePaths = operationOptions->restorePreservePaths;
        request.preservePlayerData = operationOptions->preservePlayerData;
        request.confirmPartialClean = operationOptions->confirmPartialClean;
    }
    const auto mode = restoreMethod == 2 ? RestoreVerificationMode::Reverse
        : restoreMethod == 3 ? RestoreVerificationMode::LegacyForward : RestoreVerificationMode::Managed;
    return RestoreService(DesktopVerificationDependencies()).Verify(request, token, mode);
}

bool DoRestore2(const Config& config, const wstring& worldName,
    const NativeFs::path& fullBackupPath, int restoreMethod) {
    return RunSharedManagedRestore(config, worldName, NativeFs::absolute(fullBackupPath).wstring(),
        restoreMethod == 0 ? RestoreMode::Clean : RestoreMode::Overwrite,
        nullptr, {}, nullptr, nullptr, nullptr, RestoreVerificationMode::Managed, {}, true);
}

bool DoRestore(const Config& config, const wstring& worldName, const wstring& backupFile,
    int restoreMethod, const string& customRestoreList, const vector<wstring>* restoreWhitelistOverride,
    const string& requestId, const RestoreSafetyBackup* safetyBackup,
    const RestorePlan* preparedPlan, const RestoreRequest* operationOptions) {
    if (restoreMethod < 0 || restoreMethod > 3) return false;
    vector<wstring> selectors;
    if (restoreMethod == 3 && !customRestoreList.empty()) {
        istringstream input(customRestoreList);
        string value;
        while (getline(input, value, ',')) {
            const auto begin = value.find_first_not_of(" \t\r\n");
            if (begin != string::npos) selectors.push_back(utf8_to_wstring(
                value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1)));
        }
        if (selectors.empty()) return false;
    }
    return RunSharedManagedRestore(config, worldName, backupFile,
        restoreMethod == 0 ? RestoreMode::Clean : RestoreMode::Overwrite,
        restoreWhitelistOverride, requestId, safetyBackup, preparedPlan, operationOptions,
        restoreMethod == 2 ? RestoreVerificationMode::Reverse
            : restoreMethod == 3 ? RestoreVerificationMode::LegacyForward : RestoreVerificationMode::Managed,
        std::move(selectors));
}

bool DoHotRestore(
	const MyFolder& world,
	bool deleteBackup,
	const wstring& backupFile,
	int restoreMethod,
	const vector<wstring>* restoreWhitelistOverride,
	const string& customRestoreList,
	const string& requestId,
	const RestoreSafetyBackup* safetyBackup,
    const RestorePlan* preparedPlan,
    const RestoreRequest* operationOptions) {
    DesktopTaskNotice notice(L"restore",world.desc.empty()?world.name:world.desc);
	(void)deleteBackup;
    lock_guard conversation(minebackup::knotlink::KnotLinkService::ModConversationMutex());
	auto& mod = g_appState.knotLinkMod;
	const string operationId = requestId.empty()
		? wstring_to_utf8(FolderRewindFormat::GenerateGuidString()) : requestId;
	minebackup::logging::ScopedLogContext operationContext{{
		"operation_id", operationId},
		{"config_id", wstring_to_utf8(world.config.configId)},
		{"world", wstring_to_utf8(world.name)}};
	RESTORE_INFO(L("KNOTLINK_HOT_RESTORE_START"), wstring_to_utf8(world.name).c_str());
	HotRestoreDependencies dependencies;
	dependencies.transport.reset = [&] { mod.resetForOperation(); };
	dependencies.transport.emit = [](string_view eventName,
		const vector<pair<string, string>>& fields) {
		BroadcastEvent(eventName, fields);
		return true;
	};
	dependencies.transport.waitHandshake = [&mod](chrono::milliseconds, stop_token) {
		return mod.versionCompatible.load()
			? HotRestoreHandshakeStatus::Compatible
			: HotRestoreHandshakeStatus::Incompatible;
	};
	dependencies.transport.waitSaveAndExit = [&mod](
		chrono::milliseconds timeout, stop_token) {
		return mod.waitForFlag(&KnotLinkModInfo::worldSaveAndExitComplete, timeout);
	};
	dependencies.transport.waitRejoin = [&mod](
		chrono::milliseconds timeout, stop_token) -> optional<bool> {
		if (!mod.waitForFlag(&KnotLinkModInfo::rejoinResponseReceived, timeout)) {
			return nullopt;
		}
		lock_guard<mutex> lock(mod.mtx);
		return mod.rejoinSuccess;
	};
	dependencies.isWorldOccupied = [](const NativeFs::path& path) {
		return IsWorldOccupied(path.wstring());
	};
	dependencies.executeRestore = [&, pinnedBackup = backupFile](stop_token) {
		g_appState.hotkeyRestoreState = HotRestoreState::RESTORING;
		RESTORE_INFO(L("KNOTLINK_HOT_RESTORE_PROCEEDING"));
		RestoreResult result;
		wstring selected = pinnedBackup;
		if (selected.empty()) {
			FolderRewindFormat::StoragePaths storage;
			if (FolderRewindFormat::TryResolveStoragePaths(
					world.config.backupPath, world.name, world.path, storage)) {
				const auto history = GetHistoryEntriesForWorld(
					world.configIndex, world.name);
				for (auto current = history.rbegin(); current != history.rend(); ++current) {
					error_code error;
					if (NativeFs::is_regular_file(
							storage.backupSubDir / current->backupFile, error) && !error) {
						selected = current->backupFile;
						break;
					}
				}
			}
		}
		if (selected.empty()) {
			result.code = OperationCode::TargetNotFound;
			return result;
		}
		result.code = DoRestore(
			world.config, world.name, selected, restoreMethod,
			customRestoreList, restoreWhitelistOverride, requestId, safetyBackup, preparedPlan, operationOptions)
			? OperationCode::Success : OperationCode::RestoreFailed;
		return result;
	};
	HotRestoreRequest request;
	request.configId = world.config.configId;
	request.worldPath = world.name;
	request.fullWorldPath = world.path;
	request.requestId = requestId;
	request.handshakeComplete = true;
	const auto result = HotRestoreCoordinator(std::move(dependencies)).Run(request);
	g_appState.hotkeyRestoreState = HotRestoreState::IDLE;
	g_appState.isRespond = false;
	notice.Finish(result.code);
	return IsSuccessful(result.code);
}
