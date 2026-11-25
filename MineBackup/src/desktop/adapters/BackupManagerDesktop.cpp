#include "NativePath.h"
#include "DesktopFeatures.h"
#include "BackupManager.h"

#include "AppPaths.h"
#include "AppState.h"
#include "BackupManagerInternal.h"
#include "BackupService.h"
#include "RuntimeRetentionService.h"
#include "Broadcast.h"
#include "CloudSyncService.h"
#include "HistoryManager.h"
#include "KnotLinkService.h"
#include "MigrationCoordinator.h"
#include "DesktopPlatform.h"
#include "RuntimeIntegration.h"
#include "TaskCoordinator.h"
#include "text_to_text.h"

#include <chrono>
#include <thread>

using namespace std;

namespace {

HotBackupPreparation PrepareDesktopHotBackup(
	const BackupRequest& request,
	stop_token stopToken) {
	HotBackupPreparation result;
	if (stopToken.stop_requested()) {
		result.status = HotBackupStatus::Rejected;
		result.diagnostics.push_back({
			"backup.cancelled", DiagnosticSeverity::Warning,
			"Cancellation was requested before the hot-backup handshake."});
		return result;
	}

        result.status = HotBackupStatus::Degraded;
        result.diagnostics.push_back({"knotlink.hot_backup.unavailable", DiagnosticSeverity::Warning,
                                      "No current-world v3 binding; automatic saving was not coordinated."});
        return result;
}

} // namespace

BackupResult RunDesktopBackup(
	const MyFolder& folder,
	const wstring& comment,
	stop_token stopToken,
	BackupExecutionOptions options,
	const BackupRequest* operationOverrides) {
    DesktopTaskNotice notice(L"backup",folder.desc.empty()?folder.name:folder.desc,options.deferRetention);
    // Include the archive and terminal event, not only the save handshake.
    // Recursive acquisition permits a restore's preflight safety backup.
    lock_guard conversation(minebackup::knotlink::KnotLinkService::ModConversationMutex());
    if (g_appState.profileRecoveryRequired.load()) {
        BackupResult result;
        result.code = OperationCode::InvalidProfile;
        result.outcome = BackupOutcome::Rejected;
        result.diagnostics.push_back({"profile.transaction.recovery_required", DiagnosticSeverity::Error, {}});
        return result;
    }
	const int configIndex = ResolveDesktopConfigIndex(
		folder.configIndex,
		SelectedConfigIndex());
	BackupRequest request;
	request.config = folder.config;
	request.world = {folder.config.configId, folder.name};
	request.sourcePath = folder.path;
	request.displayName = folder.desc.empty() ? folder.name : folder.desc;
	request.comment = comment;
	request.legacyConfigIndex = configIndex;
    if (operationOverrides) {
        request.protect = operationOverrides->protect;
        request.backupWhitelist = operationOverrides->backupWhitelist;
        request.backupScope = operationOverrides->backupScope;
        request.scopeDimensions = operationOverrides->scopeDimensions;
        request.scopeAreas = operationOverrides->scopeAreas;
    }

	BackupServiceDependencies dependencies;
	dependencies.paths = GetAppPaths();
        dependencies.coordinatePhysicalTargets = true;
        dependencies.history = &GetHistoryRepository();
        dependencies.historyConfigs = SnapshotConfigState().configs;
        dependencies.canPersistHistory = [] {
            return !g_appState.profileRecoveryRequired.load() &&
                   !MigrationCoordinator::IsHistoryPersistenceBlocked();
        };
	dependencies.ensureMigration = [configIndex](const BackupRequest& value) {
		return MigrationCoordinator::EnsureWorldMigrated(
			value.config,
			configIndex,
			value.world.relativePath,
			value.sourcePath.wstring());
	};
	dependencies.isFileLocked = [](const NativeFs::path& path) {
		return IsFileLocked(path.wstring());
	};
	dependencies.hotBackup = make_shared<CallbackHotBackupBridge>(PrepareDesktopHotBackup);
	dependencies.addHistory = [configIndex](const HistoryEntry& entry) {
        if (entry.isImportant && MigrationCoordinator::IsHistoryPersistenceBlocked()) return false;
		return UpsertHistoryEntry(configIndex, entry, false);
	};
	dependencies.removeHistory = [configIndex](
		const wstring& worldName,
		const wstring& backupFile) {
		RemoveHistoryEntry(configIndex, worldName, backupFile);
		return true;
	};
	dependencies.enforceRetention = [](
        const BackupRequest& request, const HistoryEntry& entry, stop_token token) {
        RuntimeRetentionService retention(GetHistoryRepository(), GetAppPaths().HistoryFile(),
            SnapshotConfigState().configs, GetAppPaths());
        retention.Enforce(request, entry, token);
    };	dependencies.cloudPost = make_shared<CallbackCloudPostHook>([configIndex](
		const BackupRequest& value,
		const HistoryEntry& entry,
		stop_token) {
		CloudPostResult result;
		if (!value.config.cloudSyncEnabled) return result;
		MyFolder cloudFolder{
			value.sourcePath.wstring(),
			entry.worldName,
			value.displayName,
			value.config,
			configIndex,
			-1};
		if (QueueUploadAfterBackup(
				value.config,
				configIndex,
				cloudFolder,
				entry.backupFile,
				entry.comment)) {
			result.status = CloudPostStatus::Succeeded;
			result.diagnostics.push_back({
				"cloud.upload.queued", DiagnosticSeverity::Info, {}});
		}
		else {
			result.status = CloudPostStatus::Failed;
			result.diagnostics.push_back({
				"cloud.upload.queue_failed", DiagnosticSeverity::Error,
				"The desktop cloud upload could not be queued."});
		}
		return result;
	});
	dependencies.eventSink = make_shared<CallbackRuntimeEventSink>([](const BackupRuntimeEvent& event) {
		BroadcastEvent(event.eventId, event.fields);
	});

	BackupService service(std::move(dependencies));
	auto result=service.Run(request, stopToken, options);
    notice.Finish(result.code);
    return result;
}

BackupOutcome DoBackup(const MyFolder& folder, const wstring& comment) {
	return RunDesktopBackup(
		folder,
		comment,
		TaskCoordinator::CurrentStopToken()).outcome;
}
