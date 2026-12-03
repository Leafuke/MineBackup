#include "NativePath.h"
#include "WorldIdentity.h"

#include "FolderRewindFormat.h"
#include "JobDocument.h"
#include "PathIdentity.h"
#include "text_to_text.h"

#include <algorithm>
#include <cwctype>
#include <map>

using namespace std;

namespace WorldIdentity {
namespace {

bool SameStorage(const NativeFs::path& root, const wstring& left, const wstring& right) {
    return PathIdentity::PathsEqual(root / left, root / right);
}

bool SamePath(const NativeFs::path& left, const NativeFs::path& right) {
	return PathIdentity::PathsEqual(left, right);
}

string Describe(const wstring& configId, const wstring& worldPath) {
	return wstring_to_utf8(configId + L":" + worldPath);
}

bool TryBuildNormalized(
	const Config& config,
	const wstring& normalized,
	Value& value,
	string* errorText) {
	const auto configured = find_if(config.worlds.begin(), config.worlds.end(),
		[&](const auto& world) { return world.first == normalized; });
	if (configured == config.worlds.end()) {
		if (errorText) *errorText = "World is not configured: "
			+ Describe(config.configId, normalized);
		return false;
	}
	const NativeFs::path sourceRoot =
		PathIdentity::NormalizeExistingOrProspectivePath(config.saveRoot);
	const NativeFs::path sourcePath =
		PathIdentity::NormalizeExistingOrProspectivePath(sourceRoot / normalized);
	const NativeFs::path backupRoot =
		PathIdentity::NormalizeExistingOrProspectivePath(config.backupPath);
	FolderRewindFormat::StoragePaths storage;
	if (!FolderRewindFormat::TryResolveStoragePaths(
			backupRoot.wstring(), normalized, sourcePath.wstring(), storage)) {
		if (errorText) *errorText = "Cannot resolve storage path: "
			+ Describe(config.configId, normalized);
		return false;
	}
	value.configId = config.configId;
	value.relativeWorldPath = normalized;
	value.sourcePath = sourcePath;
	value.backupRoot = backupRoot;
	value.storageFolderName = storage.folderName;
	return true;
}

vector<Value> ConfigWorldIdentities(const Config& config) {
	vector<Value> values;
	for (const auto& [worldPath, unused] : config.worlds) {
		(void)unused;
		Value value;
		if (TryBuildNormalized(config, worldPath, value, nullptr)) {
			values.push_back(std::move(value));
		}
	}
	return values;
}

bool TryBuildFromHistory(
	const Config& config,
	const HistoryEntry& entry,
	Value& value) {
	if (entry.configId != config.configId) return false;
	const auto identities = ConfigWorldIdentities(config);
	if (!entry.worldPath.empty()) {
		const auto found = find_if(identities.begin(), identities.end(), [&](const Value& candidate) {
			return SamePath(NativeFs::path(entry.worldPath), candidate.sourcePath);
		});
		if (found != identities.end()
			&& count_if(identities.begin(), identities.end(), [&](const Value& candidate) {
				return SamePath(candidate.sourcePath, found->sourcePath);
			}) == 1) {
			value = *found;
			value.backupFile = entry.backupFile;
			return true;
		}
		// A recorded source identity must not be redirected through a legacy storage alias.
		return false;
	}
	const auto found = find_if(identities.begin(), identities.end(), [&](const Value& candidate) {
		return SameStorage(candidate.backupRoot, candidate.storageFolderName, entry.worldName);
	});
	if (found != identities.end()
		&& count_if(identities.begin(), identities.end(), [&](const Value& candidate) {
			return PathIdentity::PathsEqual(candidate.backupRoot, found->backupRoot)
				&& SameStorage(candidate.backupRoot, candidate.storageFolderName, found->storageFolderName);
		}) == 1) {
		value = *found;
		value.backupFile = entry.backupFile;
		return true;
	}
	if (entry.worldPath.empty()) {
		const auto legacy = find_if(identities.begin(), identities.end(), [&](const Value& candidate) {
			return candidate.relativeWorldPath == entry.worldName;
		});
		if (legacy != identities.end()
			&& count_if(identities.begin(), identities.end(), [&](const Value& candidate) {
				return candidate.relativeWorldPath == legacy->relativeWorldPath;
			}) == 1) {
			value = *legacy;
			value.backupFile = entry.backupFile;
			return true;
		}
	}
	return false;
}

} // namespace

bool TryBuild(
	const Config& config,
	const wstring& requestedWorldPath,
	Value& value,
	string* errorText) {
	if (errorText) errorText->clear();
	wstring normalized;
	if (!JobStorage::TryNormalizeWorldPath(requestedWorldPath, normalized)) {
		if (errorText) *errorText = "Invalid world path: "
			+ wstring_to_utf8(requestedWorldPath);
		return false;
	}
	// 展示名称、配置相对路径、绝对源路径和存储目录名不是同一概念。
	if (TryBuildNormalized(config, normalized, value, errorText)) return true;
	const auto identities = ConfigWorldIdentities(config);
	const auto found = find_if(identities.begin(), identities.end(), [&](const Value& candidate) {
		return SameStorage(candidate.backupRoot, candidate.storageFolderName, normalized);
	});
	if (found != identities.end()
		&& count_if(identities.begin(), identities.end(), [&](const Value& candidate) {
			return PathIdentity::PathsEqual(candidate.backupRoot, found->backupRoot)
				&& SameStorage(candidate.backupRoot, candidate.storageFolderName, found->storageFolderName);
		}) == 1) {
		value = *found;
		if (errorText) errorText->clear();
		return true;
	}
	return false;
}

bool TryResolveHistory(const Config& config, const HistoryEntry& entry, Value& value) {
 if (!TryBuildFromHistory(config, entry, value)) return false;
 const auto conflicts = FindStorageConflicts({{0, config}});
 return none_of(conflicts.begin(), conflicts.end(), [&](const auto& conflict) {
  return SameStorage(value.backupRoot, conflict.storageFolderName, value.storageFolderName);
 });
}

bool Matches(
	const Config& config,
	const wstring& requestedWorldPath,
	const HistoryEntry& entry,
	const wstring& backupFile) {
	if (entry.configId != config.configId
		|| (!backupFile.empty() && entry.backupFile != backupFile)) return false;
	Value target;
	if (!TryBuild(config, requestedWorldPath, target, nullptr)) return false;
	if (!entry.worldPath.empty()
		&& SamePath(NativeFs::path(entry.worldPath), target.sourcePath)) return true;
	if (!entry.worldPath.empty()) return false;
	if (SameStorage(target.backupRoot, entry.worldName, target.storageFolderName)) {
		Value resolved;
		return TryBuildFromHistory(config, entry, resolved)
			&& SamePath(resolved.sourcePath, target.sourcePath);
	}
	const auto identities = ConfigWorldIdentities(config);
	const auto sameStorageCount = count_if(identities.begin(), identities.end(),
		[&](const Value& candidate) {
			return PathIdentity::PathsEqual(candidate.backupRoot, target.backupRoot)
				&& SameStorage(candidate.backupRoot, candidate.storageFolderName, target.storageFolderName);
		});
	// 仅兼容没有 worldPath 的旧历史，而且必须保证 storage key 唯一。
	return sameStorageCount == 1 && entry.worldName == target.relativeWorldPath;
}

bool SameHistoryEntry(
	const Config& config,
	const HistoryEntry& left,
	const HistoryEntry& right) {
	if (left.configId != config.configId || right.configId != config.configId
		|| left.backupFile != right.backupFile) return false;
	Value identity;
	if (TryBuildFromHistory(config, left, identity)) {
		return Matches(config, identity.relativeWorldPath, right, left.backupFile);
	}
	if (!left.worldPath.empty() || !right.worldPath.empty()
		|| left.worldName != right.worldName) return false;
	const auto identities = ConfigWorldIdentities(config);
	const auto storageMatches = count_if(identities.begin(), identities.end(),
		[&](const Value& candidate) {
			return SameStorage(candidate.backupRoot, candidate.storageFolderName, left.worldName);
		});
	const auto relativeMatches = count_if(identities.begin(), identities.end(),
		[&](const Value& candidate) {
			return candidate.relativeWorldPath == left.worldName;
		});
	// 只有旧历史的展示名在当前配置中唯一时，才允许无 worldPath 的兜底匹配。
	return storageMatches == 1 || relativeMatches == 1;
}

vector<StorageConflict> FindStorageConflicts(const map<int, Config>& configs) {
	struct Occupant {
		wstring configId;
		wstring worldPath;
		NativeFs::path backupRoot;
		wstring storageFolderName;
	};
	vector<Occupant> occupied;
	vector<StorageConflict> conflicts;
	for (const auto& [index, config] : configs) {
		(void)index;
		for (const auto& value : ConfigWorldIdentities(config)) {
			const Occupant current{
                value.configId, value.relativeWorldPath, value.backupRoot,
                value.storageFolderName};
            const auto it = find_if(occupied.begin(), occupied.end(), [&](const auto& previous) {
                const auto comparison = PathIdentity::Compare(
                    previous.backupRoot / previous.storageFolderName,
                    current.backupRoot / current.storageFolderName, true);
                // Unknown names cannot safely share an archive store.
                return comparison.relation != PathIdentity::Relation::Different;
            });
            if (it == occupied.end()) { occupied.push_back(current); continue; }
			conflicts.push_back({
				it->backupRoot.wstring(), it->storageFolderName,
				it->configId, it->worldPath,
				current.configId, current.worldPath});
		}
	}
	return conflicts;
}

} // namespace WorldIdentity
