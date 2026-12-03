#include "DesktopRuntimeState.h"
#pragma once
#ifndef _BACKUP_MANAGER_H
#define _BACKUP_MANAGER_H
#include <filesystem>
#include <atomic>
#include <stop_token>
#include "DataModels.h"
#include "OperationResult.h"
#include "BackupService.h"
#include "RestoreService.h"

int ResolveDesktopConfigIndex(int requestedConfigIndex, int currentConfigIndex);

BackupOutcome DoBackup(const MyFolder& folder, const std::wstring& comment = L"");
BackupResult RunDesktopBackup(
	const MyFolder& folder,
	const std::wstring& comment,
	std::stop_token stopToken,
	BackupExecutionOptions options = {},
	const BackupRequest* operationOverrides = nullptr);
RestoreResult ExecuteInteropDesktopRestore(const RestoreRequest&, const RestorePlan&, std::stop_token);
RestorePlan PreflightDesktopRestore(const Config& config, const std::wstring& worldName,
    const std::wstring& backupFile, int restoreMethod, std::stop_token token = {},
    const RestoreRequest* operationOptions = nullptr);
bool DoRestore2(const Config& config, const std::wstring& worldName, const std::filesystem::path& fullBackupPath, int restoreMethod);
bool DoRestore(
	const Config& config,
	const std::wstring& worldName,
	const std::wstring& backupFile,
	int restoreMethod,
	const std::string& customRestoreList = "",
	const std::vector<std::wstring>* restoreWhitelistOverride = nullptr,
	const std::string& requestId = "",
	const RestoreSafetyBackup* safetyBackup = nullptr,
	const RestorePlan* preparedPlan = nullptr,
	const RestoreRequest* operationOptions = nullptr);
bool DoHotRestore(
	const MyFolder& world,
	bool deleteBackup,
	const std::wstring& backupFile = L"",
	int restoreMethod = 0,
	const std::vector<std::wstring>* restoreWhitelistOverride = nullptr,
	const std::string& customRestoreList = "",
	const std::string& requestId = "",
	const RestoreSafetyBackup* safetyBackup = nullptr,
	const RestorePlan* preparedPlan = nullptr,
	const RestoreRequest* operationOptions = nullptr);
void DoOthersBackup(const Config& config, std::filesystem::path backupWhat, const std::wstring& comment);
void DoExportForSharing(
	Config config,
	std::wstring worldName,
	std::wstring worldPath,
	std::wstring outputPath,
	std::wstring description);
void AutoBackupThreadFunction(int configIdx, int worldIdx, int intervalMinutes, std::stop_token stopToken, const MyFolder* initialTarget = nullptr);

enum class BackupDeleteMode {
	HistoryOnly = 0,
	LocalArchiveOnly = 1,
	LocalArchiveAndHistory = 2
};

void DeleteBackupWithMode(const Config& config, const HistoryEntry& entryToDelete, int configIndex, BackupDeleteMode mode, bool useSafeDelete);
void DoSafeDeleteBackup(const Config& config, const HistoryEntry& entryToDelete, int configIndex);
void DoDeleteBackup(const Config& config, const HistoryEntry& entryToDelete, int& configIndex);
void AddBackupToWESnapshots(const Config& config, const std::wstring& worldName, const std::wstring& backupFile);
#endif // BACKUP_MANAGER_H
