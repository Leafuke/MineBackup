#include "RuntimeRetentionService.h"
#include "RetentionTransaction.h"
#include "NativePath.h"
#include "InteropTargetGuard.h"
#include "InteropListener.h"
#include "ProfileTransaction.h"
#include "RestoreService.h"

#include "BackupManagerInternal.h"
#include "FolderRewindFormat.h"
#include "FolderRewindMetadataStore.h"
#include "JobDocument.h"
#include "RestoreWorkspace.h"
#include "RestorePreservedPaths.h"
#include "PlayerDataPreservation.h"
#include "WorldIdentity.h"
#include "PathIdentity.h"
#include "PathRuleSet.h"
#include "text_to_text.h"

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace std;
using namespace BackupManagerInternal;

namespace {

struct SmartRestoreArchiveGroup {
	NativeFs::path archive;
	vector<wstring> files;
};

struct SmartFilePlan {
	vector<SmartRestoreArchiveGroup> archiveGroups;
};

Diagnostic Failure(string eventId, string detail = {}) {
	return {std::move(eventId), DiagnosticSeverity::Error, std::move(detail)};
}



FileUseResult WorldUse(const NativeFs::path& root, const RestoreServiceDependencies& dependencies) {
    if (dependencies.probeWorldUse) return dependencies.probeWorldUse(root);
    if (!dependencies.isWorldOccupied) return ProbeRuntimeWorldUse(root);
    // Compatibility for existing injected probes; production uses the result-valued probe.
    try {
        if (dependencies.isWorldOccupied(root)) return {FileUseState::Occupied, root, 0, "World is occupied."};
        if (!NativeFs::exists(root)) return {};
        string error;
        if (!RestoreWorkspace::ValidateSafeTree(root, error)) return {FileUseState::Unknown, root, 0, error};
        for (const auto& entry : NativeFs::recursive_directory_iterator(root)) {
            if ((entry.path().filename() == "level.dat" || entry.path().filename() == "session.lock")
                && dependencies.isWorldOccupied(entry.path().parent_path()))
                return {FileUseState::Occupied, entry.path().parent_path(), 0, "Nested world is occupied."};
        }
        return {};
    } catch (const exception& exception) { return {FileUseState::Unknown, root, 0, exception.what()}; }
}
Diagnostic UseFailure(const FileUseResult& use) {
    return Failure(use.state == FileUseState::Occupied ? "restore.world.occupied" : "restore.world.use_unknown",
        use.detail + "; path=" + wstring_to_utf8(use.path.wstring()) + "; native=" + to_string(use.nativeError));
}

void CleanupMarkers(const NativeFs::path& target, RestoreTree::Inventory* expected = nullptr, stop_token token = {}) {
	for (const wchar_t* marker : {
		FolderRewindFormat::kInternalRestoreMarkerDirectoryName,
		L"__MineBackup_Internal"}) {
		error_code error;
		const NativeFs::path path = target / marker;
		if (!NativeFs::exists(path, error)) {
            if (error) throw system_error(error, "Could not inspect restore marker");
            continue;
        }
        if (expected) {
            vector<NativeFs::path> removed{path.lexically_relative(target)};
            if (NativeFs::is_directory(path)) for (const auto& item : NativeFs::recursive_directory_iterator(path))
                removed.push_back(item.path().lexically_relative(target));
            string detail;
            if (!RestoreTree::ApplyChanges(*expected, target, removed, {}, detail, token)) throw runtime_error(detail);
        }
		ClearReadonlyAttributesRecursively(path);
		NativeFs::remove_all(path, error);
        if (error) throw system_error(error, "Could not remove restore marker");
	}
}

void PlanLegacyPreservation(RestoreTree::Inventory& expected, const NativeFs::path& current,
    const NativeFs::path& staging, vector<wstring> rules, stop_token token) {
    rules.push_back(L"session.lock");
    const PathRuleSet matcher(rules);
    RestoreTree::Inventory source;
    string error;
    if (!RestoreTree::Capture(current, source, error, token)) throw runtime_error(error);
    vector<ArchiveMember> selected;
    for (const auto& [name, member] : source)
        if (matcher.MatchesSelfOrAncestor(current / NativeFs::path(name), current)) selected.push_back(member);
    if (!selected.empty() && !RestoreTree::Merge(expected, selected, error, staging, token)) throw runtime_error(error);
}

bool BuildMetadataChain(
	const NativeFs::path& metadata,
	const NativeFs::path& backupRoot,
	const NativeFs::path& selected,
	vector<NativeFs::path>& chain,
	string& eventId) {
	set<wstring> visited;
	wstring current = selected.filename().wstring();
	for (;;) {
		if (!visited.insert(current).second) {
			eventId = "restore.metadata.cycle";
			return false;
		}
		if (!FolderRewindFormat::IsSafeSinglePathSegment(current)) {
            eventId = "restore.metadata.path_invalid"; return false;
        }
        FolderRewindFormat::ChangeRecord record;
		if (!FolderRewindMetadataStore::LoadRecord(metadata, current, record)) {
			eventId = "restore.metadata.missing";
			return false;
		}
		const NativeFs::path archive = backupRoot / current;
		if (!NativeFs::is_regular_file(archive)) {
			eventId = "restore.chain.archive_missing";
			return false;
		}
		chain.push_back(archive);
		const wstring type = record.backupType.empty() ? current : record.backupType;
		if (!FolderRewindFormat::IsSmartBackupType(type)) break;
		if (record.previousBackupFileName.empty()) {
			eventId = "restore.chain.full_base_missing";
			return false;
		}
		current = record.previousBackupFileName;
	}
	reverse(chain.begin(), chain.end());
	if (chain.empty()
		|| !FolderRewindFormat::IsFullLikeBackupType(chain.front().filename().wstring())) {
		eventId = "restore.chain.full_base_missing";
		return false;
	}
	return true;
}

static vector<NativeFs::path> BuildLegacyForwardRestoreChain(const NativeFs::path& backupDir, const NativeFs::path& targetBackupPath) {
	vector<NativeFs::path> backupsToApply;
	const auto targetTime = NativeFs::last_write_time(targetBackupPath);

	if (FolderRewindFormat::IsSmartBackupType(targetBackupPath.filename().wstring())) {
		NativeFs::path baseFullBackup;
		auto baseFullTime = NativeFs::file_time_type{};
		for (const auto& entry : NativeFs::directory_iterator(backupDir)) {
			if (!entry.is_regular_file()) continue;
			if (!FolderRewindFormat::IsFullLikeBackupType(entry.path().filename().wstring())) continue;
			auto entryTime = entry.last_write_time();
			if (entryTime < targetTime && (baseFullBackup.empty() || entryTime > baseFullTime)) {
				baseFullTime = entryTime;
				baseFullBackup = entry.path();
			}
		}
		if (baseFullBackup.empty()) {
			return {};
		}
		backupsToApply.push_back(baseFullBackup);
		for (const auto& entry : NativeFs::directory_iterator(backupDir)) {
			if (!entry.is_regular_file()) continue;
			if (!FolderRewindFormat::IsSmartBackupType(entry.path().filename().wstring())) continue;
			auto entryTime = entry.last_write_time();
			if (entryTime > baseFullTime && entryTime <= targetTime) {
				backupsToApply.push_back(entry.path());
			}
		}
		sort(backupsToApply.begin(), backupsToApply.end(), [](const auto& a, const auto& b) {
			const auto left = NativeFs::last_write_time(a), right = NativeFs::last_write_time(b);
            return left != right ? left < right : a.filename() < b.filename();
		});
		return backupsToApply;
	}

	backupsToApply.push_back(targetBackupPath);
	return backupsToApply;
}

static vector<NativeFs::path> BuildReverseRestoreChain(const NativeFs::path& backupDir, const NativeFs::path& targetBackupPath) {
	vector<NativeFs::path> backupsToApply;
	const auto targetTime = NativeFs::last_write_time(targetBackupPath);
	for (const auto& entry : NativeFs::directory_iterator(backupDir)) {
		if (!entry.is_regular_file()) continue;
		if (entry.path().extension() != targetBackupPath.extension()
            || (!FolderRewindFormat::IsFullLikeBackupType(entry.path().filename().wstring())
                && !FolderRewindFormat::IsSmartBackupType(entry.path().filename().wstring()))) continue;
		if (entry.last_write_time() >= targetTime) {
			backupsToApply.push_back(entry.path());
		}
	}
	sort(backupsToApply.begin(), backupsToApply.end(), [](const auto& a, const auto& b) {
		const auto left = NativeFs::last_write_time(a), right = NativeFs::last_write_time(b);
        return left != right ? left > right : a.filename() > b.filename();
	});
	return backupsToApply;
}


bool BuildSmartFilePlan(
	const NativeFs::path& metadata,
	const vector<NativeFs::path>& chain,
	SmartFilePlan& plan) {
	if (chain.empty()) return false;
	FolderRewindFormat::ChangeRecord base;
	if (!FolderRewindMetadataStore::LoadRecord(
			metadata, chain.front().filename().wstring(), base)
		|| base.fullFileList.empty()) return false;
	map<wstring, wstring> owners;
	for (const auto& file : base.fullFileList) {
		if (!file.empty()) owners[file] = chain.front().filename().wstring();
	}
	for (size_t index = 1; index < chain.size(); ++index) {
		FolderRewindFormat::ChangeRecord record;
		if (!FolderRewindMetadataStore::LoadRecord(
				metadata, chain[index].filename().wstring(), record)) return false;
		for (const auto& file : record.deletedFiles) owners.erase(file);
		for (const auto& file : record.addedFiles) owners[file] = record.archiveFileName;
		for (const auto& file : record.modifiedFiles) owners[file] = record.archiveFileName;
		if (!record.fullFileList.empty()) {
			if (owners.size() != record.fullFileList.size()) return false;
			auto owner = owners.begin();
			auto expected = record.fullFileList.begin();
			for (; owner != owners.end(); ++owner, ++expected) {
				if (owner->first != *expected) return false;
			}
		}
	}
	map<wstring, NativeFs::path> archives;
	map<wstring, size_t> order;
	for (size_t index = 0; index < chain.size(); ++index) {
		archives[chain[index].filename().wstring()] = chain[index];
		order[chain[index].filename().wstring()] = index;
	}
	map<wstring, vector<wstring>> grouped;
	for (const auto& [file, owner] : owners) grouped[owner].push_back(file);
	for (auto& [owner, files] : grouped) {
		if (!archives.contains(owner)) return false;
		sort(files.begin(), files.end());
		plan.archiveGroups.push_back({archives[owner], std::move(files)});
	}
	sort(plan.archiveGroups.begin(), plan.archiveGroups.end(), [&](const auto& left, const auto& right) {
		return order[left.archive.filename().wstring()]
			< order[right.archive.filename().wstring()];
	});
	return true;
}

bool Glob(const wstring& pattern, const wstring& text) {
    auto equal = [](wchar_t left, wchar_t right) {
#ifdef _WIN32
        // Preserve 7-Zip's Windows selector matching; destination collisions are
        // independently checked with the filesystem's actual namespace rules.
        return CompareStringOrdinal(&left, 1, &right, 1, TRUE) == CSTR_EQUAL;
#else
        return left == right;
#endif
    };
    size_t p = 0, t = 0, star = wstring::npos, retry = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == L'?' || equal(pattern[p], text[t]))) { ++p; ++t; }
        else if (p < pattern.size() && pattern[p] == L'*') { star = p++; retry = t; }
        else if (star != wstring::npos) { p = star + 1; t = ++retry; }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == L'*') ++p;
    return p == pattern.size();
}

bool Selectors(const vector<wstring>& input, vector<wstring>& output, string& error) {
    for (auto value : input) {
        replace(value.begin(), value.end(), L'\\', L'/');
        if (value.empty() || value.front() == L'/' || value.front() == L'-' || value.front() == L'@'
            || value.find(L':') != wstring::npos) { error = "Invalid custom restore selector."; return false; }
        if (value.back() == L'/') value.pop_back();
        size_t start = 0;
        for (size_t end = 0; end <= value.size(); ++end) {
            if (end != value.size() && value[end] != L'/') {
                if (value[end] < 32 || value[end] == 127) { error = "Invalid restore selector control character."; return false; }
                continue;
            }
            const auto part = value.substr(start, end - start);
            if (part.empty() || part == L"." || part == L"..") { error = "Invalid custom restore selector."; return false; }
            start = end + 1;
        }
        output.push_back(std::move(value));
    }
    return true;
}

void PrepareDirectoryLayout(const RestorePlan& plan, const NativeFs::path& staging, stop_token token) {
    for (const auto& [name, member] : plan.expectedTree) {
        if (token.stop_requested()) throw runtime_error("Restore cancelled.");
        if (!member.directory) continue;
        const auto destination = staging / NativeFs::path(name);
        NativeFs::create_directory(destination);
        const auto original = plan.targetWorld / NativeFs::path(name);
        string error;
        if (NativeFs::is_directory(original) && !RestoreTree::CopyDirectoryProperties(original, destination, error))
            throw runtime_error(error);
    }
}

void PreserveDirectoryProperties(const NativeFs::path& original, const NativeFs::path& staging, stop_token token) {
    string error;
    RestoreTree::Inventory actual;
    if (!RestoreTree::Capture(staging, actual, error, token)) throw runtime_error(error);
    if (!RestoreTree::CopyDirectoryProperties(original, staging, error)) throw runtime_error(error);
    for (const auto& [name, member] : actual) {
        if (token.stop_requested()) throw runtime_error("Restore cancelled.");
        if (member.directory && NativeFs::is_directory(original / NativeFs::path(name))
            && !RestoreTree::CopyDirectoryProperties(original / NativeFs::path(name), staging / NativeFs::path(name), error))
            throw runtime_error(error);
    }
}

bool ExtractChain(const RestorePlan& plan, const NativeFs::path&,
    const NativeFs::path& target, const ArchiveRunner& runner,
    const AppPaths& paths, bool lowPriority) {
    for (size_t index = 0; index < plan.extractionGroups.size(); ++index) {
        const auto& group = plan.extractionGroups[index];
        auto unchanged = [&] {
            return RestoreTree::Identity(group.archive) == group.archiveIdentity
                && NativeFs::file_size(group.archive) == group.archiveSize
                && NativeFs::last_write_time(group.archive) == group.archiveModified;
        };
        if (!unchanged()) return false;
        if (group.members.empty()) continue;
        vector<wstring> arguments{L"x", group.archive.wstring(), L"-o" + target.wstring(), L"-y", L"-spd", L"-scsUTF-8"};
        NativeFs::path list;
        if (group.selectedOnly) list = paths.runtimeRoot / (L"restore-" + FolderRewindFormat::GenerateGuidString() + L".txt");
        ScopedRuntimeArtifact cleanup(list);
        if (group.selectedOnly) {
            NativeFs::create_directories(paths.runtimeRoot);
            NativeFs::ofstream output(list, ios::binary | ios::trunc);
            for (const auto& member : group.members) output << wstring_to_utf8(member.path) << '\n';
            output.close();
            if (!output) return false;
            arguments.push_back(L"@" + list.wstring());
        }
        if (runner.Execute(std::move(arguments), {}, lowPriority).status != ProcessStatus::Succeeded || !unchanged()) return false;
    }
    return true;
}

} // namespace

RestoreService::RestoreService(RestoreServiceDependencies dependencies)
	: dependencies_(std::move(dependencies)) {
	if (!dependencies_.archiveRunnerFactory) {
		dependencies_.archiveRunnerFactory = [](
			const NativeFs::path& executable,
			const AppPaths& paths,
			stop_token stopToken) {
			return ArchiveRunner::Resolve(executable, paths, stopToken);
		};
	}
}

RestorePlan RestoreService::BuildAndVerify(
	const RestoreRequest& request,
	bool requireColdWorld,
	stop_token stopToken,
    RestoreVerificationMode verificationMode, const RestorePlan* pinned) const {
	RestorePlan plan;
    try {
	plan.mode = request.mode;
	plan.targetWorld = NativeFs::path(request.config.saveRoot) / request.world.relativePath;
	if (request.config.pendingLocalBinding) {
		plan.diagnostics.push_back(Failure("restore.profile.binding_required"));
		return plan;
	}
	if (request.world.configId != request.config.configId) {
		plan.diagnostics.push_back(Failure("restore.config.identity_mismatch"));
		return plan;
	}
	wstring normalized;
	if (!JobStorage::TryNormalizeWorldPath(request.world.relativePath, normalized)
		|| normalized != request.world.relativePath) {
		plan.diagnostics.push_back(Failure("restore.world.invalid"));
		return plan;
	}
	WorldIdentity::Value identity;
 if (none_of(request.config.worlds.begin(), request.config.worlds.end(), [&](const auto& world) { return world.first == normalized; })
  || !WorldIdentity::TryBuild(request.config, normalized, identity)) {
  plan.diagnostics.push_back(Failure("restore.world.unconfigured")); return plan;
 }
 for (const auto& conflict : WorldIdentity::FindStorageConflicts({{0,request.config}})) {
  if (conflict.leftWorldPath == normalized || conflict.rightWorldPath == normalized) {
   plan.diagnostics.push_back(Failure("restore.world.ambiguous")); return plan;
  }
 }
 plan.targetWorld = identity.sourcePath;
	FolderRewindFormat::StoragePaths storagePaths;
	if (!FolderRewindFormat::TryResolveStoragePaths(
			request.config.backupPath,
			normalized,
			plan.targetWorld.wstring(),
			storagePaths)) {
		plan.diagnostics.push_back(Failure("restore.storage.invalid", wstring_to_utf8(normalized)));
		return plan;
	}
    if (retention::Pending(storagePaths,dependencies_.paths) && dependencies_.ownedRetentionPreparation != storagePaths.backupSubDir) {
        plan.diagnostics.push_back(Failure("retention.recovery_required"));
        return plan;
    }
	const NativeFs::path backupRoot = storagePaths.backupSubDir;
	plan.selectedArchive = request.archive.is_absolute()
		? request.archive.lexically_normal()
		: (backupRoot / request.archive).lexically_normal();
	if (!request.standaloneArchive && (!PathIdentity::IsEqualOrDescendant(plan.selectedArchive, backupRoot) || !PathIdentity::PathsEqual(plan.selectedArchive.parent_path(), backupRoot))) {
        plan.diagnostics.push_back(Failure("restore.backup.outside_storage")); return plan;
    }
    if (!NativeFs::is_regular_file(plan.selectedArchive)) {
		plan.diagnostics.push_back(Failure("restore.backup.not_found",
			wstring_to_utf8(plan.selectedArchive.wstring())));
		return plan;
	}
	const wstring selectedName = plan.selectedArchive.filename().wstring();
    const bool partial = FolderRewindFormat::IsPartialBackupType(selectedName);
    if (partial && request.mode == RestoreMode::Clean && !request.confirmPartialClean) {
        plan.diagnostics.push_back(Failure("restore.partial.clean_confirmation_required")); return plan;
    }
    vector<wstring> normalizedPreserve;
    string preservationError;
    if (!RestorePreservedPaths::Normalize(request.restorePreservePaths, normalizedPreserve, preservationError)) {
        plan.diagnostics.push_back(Failure("restore.preserve.invalid", preservationError)); return plan;
    }
    if (!request.standaloneArchive && !partial && !FolderRewindFormat::IsSmartBackupType(selectedName) && !FolderRewindFormat::IsFullLikeBackupType(selectedName)) {
        plan.diagnostics.push_back(Failure("restore.backup.type_invalid", wstring_to_utf8(selectedName))); return plan;
    }
    if (request.standaloneArchive || partial) {
        plan.archiveChain.push_back(plan.selectedArchive);
    } else if (verificationMode == RestoreVerificationMode::Reverse) {
        plan.archiveChain = BuildReverseRestoreChain(backupRoot, plan.selectedArchive);
    } else if (FolderRewindFormat::IsSmartBackupType(selectedName)) {
        string eventId;
        if (!BuildMetadataChain(storagePaths.metadataDir, backupRoot, plan.selectedArchive, plan.archiveChain, eventId)) {
            if (verificationMode == RestoreVerificationMode::LegacyForward && eventId == "restore.metadata.missing") {
                plan.archiveChain = BuildLegacyForwardRestoreChain(backupRoot, plan.selectedArchive);
                plan.diagnostics.push_back({"restore.metadata.legacy_fallback", DiagnosticSeverity::Info, wstring_to_utf8(selectedName)});
            } else {
                plan.diagnostics.push_back(Failure(eventId, wstring_to_utf8(selectedName))); return plan;
            }
        }
        plan.usesExactSmartPlan = verificationMode == RestoreVerificationMode::Managed && request.mode == RestoreMode::Clean;
        if (plan.usesExactSmartPlan) {
            SmartFilePlan smart;
            if (!BuildSmartFilePlan(storagePaths.metadataDir, plan.archiveChain, smart)) {
                plan.diagnostics.push_back(Failure("restore.smart.plan_invalid", wstring_to_utf8(selectedName))); return plan;
            }
        }
    } else {
        plan.archiveChain.push_back(plan.selectedArchive);
    }
    if (pinned) {
        if (!IsSuccessful(pinned->code) || !PathIdentity::PathsEqual(pinned->targetWorld, plan.targetWorld)
            || !PathIdentity::PathsEqual(pinned->selectedArchive, plan.selectedArchive) || pinned->archiveChain.empty()) {
            plan.diagnostics.push_back(Failure("restore.prepared_plan.invalid")); return plan;
        }
        for (const auto& group : pinned->extractionGroups) {
            if (RestoreTree::Identity(group.archive) != group.archiveIdentity
                || NativeFs::file_size(group.archive) != group.archiveSize
                || NativeFs::last_write_time(group.archive) != group.archiveModified) {
                plan.diagnostics.push_back(Failure("restore.archive.changed")); return plan;
            }
        }
        if (!request.standaloneArchive && any_of(pinned->archiveChain.begin(), pinned->archiveChain.end(), [&](const auto& path) {
            return !PathIdentity::PathsEqual(path.parent_path(), backupRoot);
        })) { plan.diagnostics.push_back(Failure("restore.prepared_plan.invalid")); return plan; }
        plan.archiveChain = pinned->archiveChain;
    }
    if (plan.archiveChain.empty()) {
        plan.diagnostics.push_back(Failure("restore.chain.full_base_missing", wstring_to_utf8(selectedName))); return plan;
    }

	const auto runner = dependencies_.archiveRunnerFactory(
		request.config.zipPath, dependencies_.paths, stopToken);
	if (!runner.IsAvailable()) {
		plan.code = OperationCode::ToolUnavailable;
		plan.diagnostics.push_back(Failure("restore.tool.unavailable",
			wstring_to_utf8(runner.Resolution().diagnostic)));
		return plan;
	}
    vector<wstring> selectors;
    string memberError;
    if (!Selectors(request.selectors, selectors, memberError)) {
        plan.diagnostics.push_back(Failure("restore.selection.invalid", memberError)); return plan;
    }
    SmartFilePlan exact;
    if (plan.usesExactSmartPlan && !BuildSmartFilePlan(storagePaths.metadataDir, plan.archiveChain, exact)) {
        plan.diagnostics.push_back(Failure("restore.smart.plan_invalid")); return plan;
    }
    if (request.mode == RestoreMode::Overwrite && !RestoreTree::Capture(plan.targetWorld, plan.expectedTree, memberError, stopToken)) {
        plan.diagnostics.push_back(Failure("restore.target.unreadable", memberError)); return plan;
    }
    bool selectedAnything = false;
    for (const auto& archive : plan.archiveChain) {
        if (stopToken.stop_requested()) { plan.code = OperationCode::Cancelled; return plan; }
        RestoreExtractionGroup group;
        group.archive = archive;
        group.archiveIdentity = RestoreTree::Identity(archive);
        group.archiveSize = NativeFs::file_size(archive);
        group.archiveModified = NativeFs::last_write_time(archive);
        if (!group.archiveIdentity) { plan.diagnostics.push_back(Failure("restore.archive.unreadable")); return plan; }
        ArchiveInventory inventory;
        const auto cache = dependencies_.verificationCache;
        bool reused = false;
        if (cache) {
            const auto it = cache->archives.find(archive);
            if (it != cache->archives.end() && it->second.identity == group.archiveIdentity
                && it->second.size == group.archiveSize && it->second.modified == group.archiveModified) {
                inventory = it->second.inventory;
                reused = true;
                ++cache->hits;
            }
        }
        if (!reused) {
            const auto tested = runner.Execute({L"t", archive.wstring(), L"-y"}, {}, request.config.useLowPriority);
            if (tested.status != ProcessStatus::Succeeded) {
                plan.code = tested.status == ProcessStatus::Cancelled ? OperationCode::Cancelled : OperationCode::VerificationFailed;
                plan.diagnostics.push_back(Failure("restore.archive.corrupt", wstring_to_utf8(archive.wstring()))); return plan;
            }
            inventory = runner.InspectMembers(archive, request.config.useLowPriority);
        }
        if (!inventory.IsValid()) {
            plan.code = inventory.status == ProcessStatus::Cancelled ? OperationCode::Cancelled : OperationCode::VerificationFailed;
            plan.diagnostics.push_back(Failure("restore.archive.paths_unsupported", inventory.error)); return plan;
        }
        const auto digest = cache && !reused ? retention::Digest(archive,stopToken) : string{};
        if (RestoreTree::Identity(archive) != group.archiveIdentity || NativeFs::file_size(archive) != group.archiveSize
            || NativeFs::last_write_time(archive) != group.archiveModified) {
            plan.diagnostics.push_back(Failure("restore.archive.changed")); return plan;
        }
        if (cache && !reused) cache->archives[archive] = {group.archiveIdentity, group.archiveSize, group.archiveModified, inventory, digest};
        group.selectedOnly = plan.usesExactSmartPlan || !selectors.empty();
        set<wstring> owned;
        if (plan.usesExactSmartPlan) {
            for (const auto& item : exact.archiveGroups) if (item.archive == archive) owned.insert(item.files.begin(), item.files.end());
        }
        for (const auto& member : inventory.members) {
            if (plan.usesExactSmartPlan && !owned.contains(member.path)) continue;
            if (!selectors.empty() && none_of(selectors.begin(), selectors.end(), [&](const wstring& selector) {
                return Glob(selector, member.path) || Glob(selector + L"/*", member.path);
            })) continue;
            group.members.push_back(member);
        }
        if (plan.usesExactSmartPlan) for (const auto& path : owned) {
            if (none_of(group.members.begin(), group.members.end(), [&](const auto& member) { return member.path == path && !member.directory; })) {
                plan.diagnostics.push_back(Failure("restore.smart.member_missing", wstring_to_utf8(path))); return plan;
            }
        }
        selectedAnything = selectedAnything || !group.members.empty();
        RestoreTree::Inventory archiveTree;
        if (!RestoreTree::Merge(archiveTree, group.members, memberError)
            || !RestoreTree::ValidateNames(archiveTree, plan.targetWorld, memberError, stopToken)
            || !RestoreTree::Merge(plan.expectedTree, group.members, memberError, plan.targetWorld, stopToken)) {
            plan.code = stopToken.stop_requested() ? OperationCode::Cancelled : OperationCode::VerificationFailed;
            plan.diagnostics.push_back(Failure("restore.archive.member_collision", memberError)); return plan;
        }
        plan.extractionGroups.push_back(std::move(group));
        ++plan.checkedArchiveCount;
    }
    if (!selectors.empty() && !selectedAnything) { plan.diagnostics.push_back(Failure("restore.selection.empty")); return plan; }
    if (!RestoreTree::ValidateNames(plan.expectedTree, plan.targetWorld, memberError, stopToken)) {
        plan.code = stopToken.stop_requested() ? OperationCode::Cancelled : OperationCode::VerificationFailed;
        plan.diagnostics.push_back(Failure("restore.archive.member_collision", memberError)); return plan;
    }
    if (requireColdWorld) {
        const auto use = WorldUse(plan.targetWorld, dependencies_);
        if (!use.IsFree()) { plan.diagnostics.push_back(UseFailure(use)); return plan; }
    }

	plan.code = OperationCode::Success;
	return plan;
    } catch (const exception& exception) {
        plan.code = stopToken.stop_requested() ? OperationCode::Cancelled : OperationCode::VerificationFailed;
        plan.diagnostics.push_back(Failure("restore.preflight.failed", exception.what()));
        return plan;
    }
}

RestorePlan RestoreService::VerifyAndRepair(const RestoreRequest& request, bool requireColdWorld,
    stop_token stopToken, RestoreVerificationMode verificationMode) const {
    auto plan = BuildAndVerify(request, requireColdWorld, stopToken, verificationMode);
    const bool repairable = any_of(plan.diagnostics.begin(), plan.diagnostics.end(), [](const Diagnostic& diagnostic) {
        const auto& id = diagnostic.eventId;
        return id == "restore.backup.not_found" || id == "restore.metadata.missing"
            || id == "restore.chain.archive_missing" || id == "restore.chain.full_base_missing"
            || id == "restore.smart.plan_invalid" || id == "restore.metadata.legacy_fallback";
    });
    // Never repair after an unsafe member layout or corrupt archive was detected.
    if (dependencies_.repairArchiveChain && repairable && !stopToken.stop_requested()
        && (plan.code == OperationCode::RestoreFailed || IsSuccessful(plan.code))) {
        // Check every available material before repair can mutate local metadata/history.
        if (plan.code == OperationCode::RestoreFailed) {
            const auto runner = dependencies_.archiveRunnerFactory(request.config.zipPath, dependencies_.paths, stopToken);
            auto available = plan.archiveChain;
            if (NativeFs::is_regular_file(plan.selectedArchive)) available.push_back(plan.selectedArchive);
            for (const auto& archive : available) {
                string error;
                if (!runner.ValidateMembers(archive, error, request.config.useLowPriority)) {
                    plan.code = stopToken.stop_requested() ? OperationCode::Cancelled : OperationCode::VerificationFailed;
                    plan.diagnostics.push_back(Failure("restore.archive.paths_unsupported", error)); return plan;
                }
            }
        }
        try {
            dependencies_.repairArchiveChain(request, stopToken);
        } catch (const exception& exception) {
            plan.code = OperationCode::RestoreFailed;
            plan.diagnostics.push_back(Failure("restore.chain.repair_failed", exception.what())); return plan;
        }
        plan = BuildAndVerify(request, requireColdWorld, stopToken, verificationMode);
    }
    if (stopToken.stop_requested()) plan.code = OperationCode::Cancelled;
    return plan;
}

RestorePlan RestoreService::Verify(const RestoreRequest& request, stop_token stopToken,
    RestoreVerificationMode verificationMode) const {
    auto plan = VerifyAndRepair(request, false, stopToken,
        verificationMode == RestoreVerificationMode::Managed ? request.verificationMode : verificationMode);
    if (plan.code == OperationCode::RestoreFailed) plan.code = OperationCode::VerificationFailed;
    return plan;
}

RestoreResult RestoreService::Run(
	const RestoreRequest& request,
	bool dryRun,
	stop_token stopToken,
	const RestoreExecutionOptions& options) const {
    auto foreground=RuntimeRetentionService::Foreground();
	RestoreResult result;
    if (!ProfileTransaction::Inspect(dependencies_.paths.ConfigFile(), result.diagnostics)) {
        result.code = OperationCode::InvalidProfile;
        return result;
    }

    if (!dryRun && dependencies_.coordinatePhysicalTargets && !minebackup::interop::TargetGuard::Current()) {
        try {
            auto linked = minebackup::interop::Listener::LocalRestore(
                dependencies_.paths, request,
                [&](const RestorePlan& plan) {
                    auto effective = options;
                    effective.preparedPlan = &plan;
                    return Run(request, false, stopToken, effective);
                },
                stopToken);
            if (linked)
                return *linked;
        } catch (const std::exception& error) {
            result.code = OperationCode::RestoreFailed;
            result.diagnostics.push_back(Failure("restore.coordination_failed", error.what()));
            return result;
        }
    }

        optional<BackupRequest> safetyBackupRequest;
	result.dryRun = dryRun;
	result.plan = options.preparedPlan
        ? BuildAndVerify(request, true, stopToken, request.verificationMode, options.preparedPlan)
        : VerifyAndRepair(request, true, stopToken, request.verificationMode);
	result.code = result.plan.code;
	result.diagnostics = result.plan.diagnostics;
	if (!IsSuccessful(result.plan.code) || dryRun) return result;
        std::unique_ptr<minebackup::interop::TargetGuard> access;
        if (dependencies_.coordinatePhysicalTargets) {
            try {
                access = minebackup::interop::TargetGuard::Admit(result.plan.targetWorld,
                                                                 dependencies_.paths.stateRoot);
            } catch (...) {
                result.code = OperationCode::ProfileBusy;
                result.diagnostics.push_back(Failure("restore.world.in_use"));
                return result;
            }
        }
 if (options.preparedSafetyBackup) {
  const auto& safety=*options.preparedSafetyBackup;
  if (!IsSuccessful(safety.result.code) || safety.request.world.configId!=request.world.configId
   || safety.request.world.relativePath!=request.world.relativePath
   || !PathIdentity::PathsEqual(safety.request.sourcePath,result.plan.targetWorld)) {
   result.code=OperationCode::RestoreFailed; result.diagnostics.push_back(Failure("restore.safety_backup.invalid")); return result;
  }
  safetyBackupRequest=safety.request; result.safetyBackup=safety.result;
 } else if (request.config.backupBefore) {
		if (!dependencies_.backupBeforeRestore) {
			result.code = OperationCode::RestoreFailed;
			result.diagnostics.push_back(Failure("restore.safety_backup.runtime_missing"));
			return result;
		}
		BackupRequest backup;
		backup.config = request.config;
		backup.world = request.world;
		backup.sourcePath = result.plan.targetWorld;
		backup.displayName = request.world.relativePath;
		backup.comment = L"Automatic backup before restore";
		safetyBackupRequest = backup;
		result.safetyBackup = dependencies_.backupBeforeRestore(
			backup, stopToken, BackupExecutionOptions{.deferRetention = true});
		if (!IsSuccessful(result.safetyBackup->code)) {
			result.code = OperationCode::RestoreFailed;
			result.diagnostics.push_back(Failure("restore.safety_backup.failed"));
			return result;
		}
	}
    const auto beforePrepareUse = WorldUse(result.plan.targetWorld, dependencies_);
    if (!beforePrepareUse.IsFree()) {
        result.code = OperationCode::RestoreFailed; result.diagnostics.push_back(UseFailure(beforePrepareUse)); return result;
    }
	WorldOperationGuard guard(result.plan.targetWorld, FolderState::RESTORE);
	if (!guard.Acquired()) {
		result.code = OperationCode::RestoreFailed;
		result.diagnostics.push_back(Failure("restore.world.busy"));
		return result;
	}
	const auto runner = dependencies_.archiveRunnerFactory(
		request.config.zipPath, dependencies_.paths, stopToken);
	RestoreWorkspace::State workspace;
	string errorText;
    bool committed = false;
    try {
        if (!RestoreWorkspace::Prepare(result.plan.targetWorld, workspace, errorText,
            request.mode == RestoreMode::Clean ? RestoreWorkspace::Mode::Clean : RestoreWorkspace::Mode::Overlay, stopToken))
            throw runtime_error(errorText);
        const auto& staging = workspace.stage;
        PrepareDirectoryLayout(result.plan, staging, stopToken);
        if (!ExtractChain(result.plan, GetMetadataDirectory(request.config, request.world.relativePath),
                staging, runner, dependencies_.paths, request.config.useLowPriority))
            throw runtime_error("Restore extraction failed, was cancelled, or archive changed.");
        if (!RestoreTree::ValidateOutput(result.plan.expectedTree, staging, errorText, stopToken)) {
            result.diagnostics.push_back(Failure("restore.output.mismatch", errorText)); throw runtime_error(errorText);
        }
        auto finalExpected = result.plan.expectedTree;
        CleanupMarkers(staging, &finalExpected, stopToken);
        if (request.mode == RestoreMode::Clean)
            PlanLegacyPreservation(finalExpected, result.plan.targetWorld, staging, request.restorePreserve, stopToken);
        if (request.mode == RestoreMode::Overwrite && (request.preservePlayerData || !request.restorePreservePaths.empty()))
            PlanLegacyPreservation(finalExpected, result.plan.targetWorld, staging, {L"session.lock"}, stopToken);
        if (request.mode == RestoreMode::Clean && !RestoreWorkspace::CopyLegacyPreservedToStaging(
            result.plan.targetWorld, staging, request.restorePreserve, errorText, stopToken)) throw runtime_error(errorText);
        if (request.mode == RestoreMode::Overwrite && (request.preservePlayerData || !request.restorePreservePaths.empty())
            && !RestoreWorkspace::CopyLegacyPreservedToStaging(result.plan.targetWorld, staging,
                {L"session.lock"}, errorText, stopToken)) throw runtime_error(errorText);
        if (request.preservePlayerData) {
            vector<PlayerDataPreservation::Proposal> proposals;
            if (!PlayerDataPreservation::Prepare(result.plan.targetWorld, staging, runner, proposals,
                    errorText, stopToken, request.config.useLowPriority)) throw runtime_error(errorText);
            vector<ArchiveMember> playerChanges;
            for (const auto& proposal : proposals) playerChanges.push_back({proposal.relativePath.generic_wstring(), false, proposal.content.size()});
            if ((!playerChanges.empty() && !RestoreTree::Merge(finalExpected, playerChanges, errorText, staging, stopToken))
                || !PlayerDataPreservation::ApplyToStaging(proposals, staging, errorText, stopToken)) throw runtime_error(errorText);
        }
        if (!RestorePreservedPaths::Apply(result.plan.targetWorld, staging, request.restorePreservePaths, errorText, stopToken, &finalExpected))
            throw runtime_error(errorText);
        PreserveDirectoryProperties(result.plan.targetWorld, staging, stopToken);
        if (!RestoreTree::ValidateOutput(finalExpected, staging, errorText, stopToken)) {
            result.diagnostics.push_back(Failure("restore.output.mismatch", errorText)); throw runtime_error(errorText);
        }
        const auto use = WorldUse(result.plan.targetWorld, dependencies_);
        if (!use.IsFree()) { result.diagnostics.push_back(UseFailure(use)); throw runtime_error("World is not confirmed free before commit."); }
        const auto commit = RestoreWorkspace::Commit(workspace, {}, errorText, {.stopToken = stopToken});
        committed = commit.WasCommitted();
        result.rollbackAttempted = workspace.rollbackAttempted;
        result.rollbackSucceeded = workspace.rollbackSucceeded;
        if (commit.status == RestoreWorkspace::CommitStatus::CleanupWarning)
            result.diagnostics.push_back({"restore.snapshot.cleanup_failed", DiagnosticSeverity::Warning,
                commit.error + "; retained snapshot: " + wstring_to_utf8(commit.retainedSnapshot.wstring())});
        else if (!committed)
            result.diagnostics.push_back(Failure(workspace.phase == RestoreWorkspace::Phase::Ready
                ? "restore.target.unswappable" : "restore.commit.failed", errorText));
    } catch (const exception& exception) { errorText = exception.what(); }

	if (!committed) {
		result.code = stopToken.stop_requested()
			? OperationCode::Cancelled : OperationCode::RestoreFailed;
		result.diagnostics.push_back(Failure("restore.extract.failed", errorText));
        if (workspace.phase == RestoreWorkspace::Phase::RecoveryRequired) {
            result.rollbackAttempted = true;
            result.rollbackSucceeded = false;
            result.diagnostics.push_back(Failure("restore.rollback.failed", errorText));
        }
		if (workspace.CanRollback()) {
			result.rollbackAttempted = true;
			result.rollbackSucceeded = RestoreWorkspace::Rollback(workspace, errorText);
			if (!result.rollbackSucceeded) {
				result.diagnostics.push_back(Failure("restore.rollback.failed", errorText));
			}
		}
                if (access && result.rollbackAttempted && !result.rollbackSucceeded)
                    access->Retain();
                if (!RestoreWorkspace::Cleanup(workspace, errorText))
                    result.diagnostics.push_back(
                        {"restore.stage.cleanup_failed", DiagnosticSeverity::Warning, errorText});
		return result;
	}
	if (safetyBackupRequest && result.safetyBackup->historyEntry
		&& dependencies_.enforceRetention && !stopToken.stop_requested()) {
		try {
			// 先完成已锁定的 restore plan，再收敛安全备份的保留数量，避免 --latest 被新备份改写。
			dependencies_.enforceRetention(
				*safetyBackupRequest,
				*result.safetyBackup->historyEntry,
				stopToken);
		}
		catch (const exception& exception) {
			result.diagnostics.push_back({
				"restore.safety_backup.retention_failed",
				DiagnosticSeverity::Warning,
				SanitizeUtf8(exception.what(), 256u * 1024u).value});
		}
		catch (...) {
			result.diagnostics.push_back({
				"restore.safety_backup.retention_failed",
				DiagnosticSeverity::Warning,
				"unknown exception"});
		}
	}
	result.code = OperationCode::Success;
	return result;
}

const char* ToString(RestoreMode mode) noexcept {
	return mode == RestoreMode::Clean ? "clean" : "overwrite";
}

bool RestoreService::StageVerifiedSnapshot(const RestoreRequest& request,
    const NativeFs::path& staging, string& error, stop_token stopToken) const {
    try {
    if (FolderRewindFormat::IsPartialBackupType(request.archive.filename().wstring())) {
        error = "A partial archive is not a complete source snapshot."; return false;
    }
    auto snapshotRequest = request;
    snapshotRequest.mode = RestoreMode::Clean;
    snapshotRequest.selectors.clear();
    const auto plan = BuildAndVerify(snapshotRequest, false, stopToken, RestoreVerificationMode::Managed);
    if (!IsSuccessful(plan.code)) {
        error = plan.diagnostics.empty() ? "Archive verification failed." : plan.diagnostics.front().eventId;
        return false;
    }
    if (PathIdentity::IsEqualOrDescendant(staging, plan.targetWorld)
        || PathIdentity::IsEqualOrDescendant(plan.targetWorld, staging)) {
        error = "Snapshot staging must be isolated from the live world."; return false;
    }
    error_code ec;
    if (NativeFs::exists(staging, ec) || ec) {
        error = "Snapshot staging directory must not already exist."; return false;
    }
    NativeFs::create_directories(staging, ec);
    if (ec) { error = ec.message(); return false; }
    if (!RestoreTree::CopyDirectoryProperties(plan.targetWorld, staging, error)) return false;
    PrepareDirectoryLayout(plan, staging, stopToken);
    if (!RestoreTree::ValidateNames(plan.expectedTree, staging, error, stopToken)) return false;
    const auto runner = dependencies_.archiveRunnerFactory(request.config.zipPath, dependencies_.paths, stopToken);
    if (!ExtractChain(plan, GetMetadataDirectory(request.config, request.world.relativePath),
            staging, runner, dependencies_.paths, request.config.useLowPriority)) {
        error = "Could not materialize the verified archive chain."; return false;
    }
    if (!RestoreTree::ValidateOutput(plan.expectedTree, staging, error, stopToken)) return false;
    NativeFs::remove_all(staging / FolderRewindFormat::kInternalRestoreMarkerDirectoryName, ec);
    if (ec) { error = ec.message(); return false; }
    return !stopToken.stop_requested();
    } catch (const exception& exception) { error = exception.what(); return false; }
}
