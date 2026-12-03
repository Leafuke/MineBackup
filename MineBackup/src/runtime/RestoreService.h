#pragma once

#include "AppPaths.h"
#include "ArchiveRunner.h"
#include "BackupService.h"
#include "OperationResult.h"
#include "RuntimeFileLock.h"
#include "RestoreTree.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <vector>

enum class RestoreMode {
	Clean,
	Overwrite
};

// Preserve the desktop's legacy chain selection while sharing safety and execution.
enum class RestoreVerificationMode { Managed, LegacyForward, Reverse };

struct RestoreRequest {
	Config config;
	WorldRef world;
	std::filesystem::path archive;
	std::vector<std::wstring> restorePreserve;
	RestoreMode mode = RestoreMode::Clean;
	// Per-operation preservation; never persisted in the profile configuration.
	bool preservePlayerData = false;
	std::vector<std::wstring> restorePreservePaths;
	bool confirmPartialClean = false;
	// Desktop-only selection adapters; not persisted or exposed as new CLI options.
	RestoreVerificationMode verificationMode = RestoreVerificationMode::Managed;
	std::vector<std::wstring> selectors;
	bool standaloneArchive = false;
};

struct RestoreSafetyBackup {
 BackupRequest request;
 BackupResult result;
};
struct RestoreExecutionOptions {
 std::optional<RestoreSafetyBackup> preparedSafetyBackup;
 const struct RestorePlan* preparedPlan = nullptr;
};

struct RestoreExtractionGroup {
    std::filesystem::path archive;
    std::vector<ArchiveMember> members;
    bool selectedOnly = false;
    std::uintmax_t archiveSize = 0;
    std::filesystem::file_time_type archiveModified;
    std::optional<RestoreTree::ObjectIdentity> archiveIdentity;
};

struct RestorePlan {
	OperationCode code = OperationCode::RestoreFailed;
	std::filesystem::path targetWorld;
	std::filesystem::path selectedArchive;
	std::vector<std::filesystem::path> archiveChain;
	RestoreMode mode = RestoreMode::Clean;
	std::size_t checkedArchiveCount = 0;
	bool usesExactSmartPlan = false;
	std::vector<RestoreExtractionGroup> extractionGroups;
	RestoreTree::Inventory expectedTree;
	std::vector<Diagnostic> diagnostics;
};

struct RestoreResult {
	OperationCode code = OperationCode::RestoreFailed;
	RestorePlan plan;
	bool dryRun = false;
	bool rollbackAttempted = false;
	bool rollbackSucceeded = false;
	std::optional<BackupResult> safetyBackup;
	std::vector<Diagnostic> diagnostics;
};

// Operation-scoped evidence reused only while preparing a retention batch.
struct RestoreVerificationCache {
    struct Entry {
        std::optional<RestoreTree::ObjectIdentity> identity;
        std::uintmax_t size;
        std::filesystem::file_time_type modified;
        ArchiveInventory inventory;
        std::string digest;
    };
    std::map<std::filesystem::path, Entry> archives;
    std::size_t hits = 0;
};

struct RestoreServiceDependencies {
    std::shared_ptr<RestoreVerificationCache> verificationCache;
    // Only the transaction preparing this replacement may read its original archive store.
    std::filesystem::path ownedRetentionPreparation;
    bool coordinatePhysicalTargets = false;
    // Attempt cloud repair once, only after identity and storage checks.
    std::function<void(const RestoreRequest&, std::stop_token)> repairArchiveChain;
    AppPaths paths;
    std::function<bool(const std::filesystem::path&)> isWorldOccupied;
    std::function<FileUseResult(const std::filesystem::path&)> probeWorldUse;
    std::function<BackupResult(const BackupRequest&, std::stop_token, BackupExecutionOptions)> backupBeforeRestore;
    std::function<void(const BackupRequest&, const HistoryEntry&, std::stop_token)> enforceRetention;
    std::function<ArchiveRunner(const std::filesystem::path&, const AppPaths&, std::stop_token)>
        archiveRunnerFactory;
};

class RestoreService {
public:
	explicit RestoreService(RestoreServiceDependencies dependencies);

	RestorePlan Verify(
		const RestoreRequest& request,
		std::stop_token stopToken = {},
		RestoreVerificationMode verificationMode = RestoreVerificationMode::Managed) const;
    // Materialize a verified complete restore into a caller-owned empty staging
    // directory. Never repairs archives or modifies the configured live world.
    bool StageVerifiedSnapshot(const RestoreRequest& request,
        const std::filesystem::path& staging, std::string& error,
        std::stop_token stopToken = {}) const;
	RestoreResult Run(
		const RestoreRequest& request,
		bool dryRun,
		std::stop_token stopToken = {},
		const RestoreExecutionOptions& options = {}) const;

private:
	RestorePlan BuildAndVerify(
		const RestoreRequest& request,
		bool requireColdWorld,
		std::stop_token stopToken,
        RestoreVerificationMode verificationMode, const RestorePlan* pinned = nullptr) const;
    RestorePlan VerifyAndRepair(const RestoreRequest& request, bool requireColdWorld,
        std::stop_token stopToken, RestoreVerificationMode verificationMode) const;

	RestoreServiceDependencies dependencies_;
};

const char* ToString(RestoreMode mode) noexcept;
