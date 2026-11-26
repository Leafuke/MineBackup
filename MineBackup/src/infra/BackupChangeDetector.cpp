#include "NativePath.h"
#include "BackupChangeDetector.h"

#include "FolderRewindMetadataStore.h"
#include "text_to_text.h"

#include <algorithm>
#include <system_error>

using namespace std;

namespace {

bool IsSafeNormalizedRelativePath(const wstring& value) {
	if (value.empty() || value == L"." || value == L"..") return false;
	const NativeFs::path path(value);
	if (path.empty() || path.is_absolute() || path.has_root_name() || path.has_root_directory()) return false;
	for (const auto& part : path) {
		const wstring segment = part.wstring();
		if (segment.empty() || segment == L"." || segment == L".."
			|| !FolderRewindFormat::IsSafeSinglePathSegment(segment)) {
			return false;
		}
	}
	return true;
}

bool TryGetNormalizedRelativePath(
	const NativeFs::path& file,
	const NativeFs::path& root,
	wstring& result) {
	error_code ec;
	const NativeFs::path relative = NativeFs::relative(file, root, ec);
	if (ec || relative.empty() || relative.is_absolute()
		|| relative.has_root_name() || relative.has_root_directory()) {
		return false;
	}
	try {
		result = FolderRewindFormat::NormalizeRelativePath(relative);
	}
	catch (...) {
		result.clear();
		return false;
	}
	return IsSafeNormalizedRelativePath(result);
}

bool TryCaptureFileState(const NativeFs::path& file, FolderRewindFormat::FileState& result) {
	error_code ec;
	if (!NativeFs::is_regular_file(file, ec) || ec) return false;

	FolderRewindFormat::FileState state;
	state.size = NativeFs::file_size(file, ec);
	if (ec) return false;
	const auto modified = NativeFs::last_write_time(file, ec);
	if (ec) return false;
	state.lastWriteTimeUtc = FolderRewindFormat::FormatFileTimeUtc(modified);
	if (state.lastWriteTimeUtc.empty()) return false;
	result = std::move(state);
	return true;
}

bool ScanFailure(
	const NativeFs::path& path,
	const string& reason,
	string& failureDetail,
	const error_code& error = {}) {
	string name;
	try {
		const auto utf8 = path.generic_u8string();
		name.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
	}
	catch (...) {
		name = "(unrepresentable path)";
	}
	failureDetail = SanitizeUtf8(reason + ": " + name
		+ (error ? " (" + error.message() + ")" : ""), 8192).value;
	return false;
}

bool CollectCurrentState(
	const NativeFs::path& root,
	map<wstring, FolderRewindFormat::FileState>& state,
	const function<bool(const NativeFs::path&)>& excludePath,
	string& failureDetail) {
	map<wstring, FolderRewindFormat::FileState> nextState;
	error_code ec;
	if (!NativeFs::exists(root, ec) || ec)
		return ScanFailure(root, "Source directory is unavailable", failureDetail, ec);

	NativeFs::recursive_directory_iterator iterator(root, ec), end;
	if (ec) return ScanFailure(root, "Could not read source directory", failureDetail, ec);
	while (iterator != end) {
		const auto& entry = *iterator;
		// Do not canonicalize first: an explicitly excluded symlink may point
		// outside the world, and an excluded directory may be unreadable.
		const auto relativePath = entry.path().lexically_relative(root);
		bool excluded = false;
		try {
			excluded = excludePath && excludePath(relativePath);
		}
		catch (...) {
			return ScanFailure(relativePath, "Could not evaluate backup exclusions", failureDetail);
		}
		if (excluded) {
			iterator.disable_recursion_pending();
		}
		else {
			const bool regularFile = entry.is_regular_file(ec);
			if (ec) return ScanFailure(relativePath, "Could not inspect source entry", failureDetail, ec);
			if (regularFile) {
				wstring relative;
				FolderRewindFormat::FileState fileState;
				if (!TryGetNormalizedRelativePath(entry.path(), root, relative))
					return ScanFailure(relativePath, "Unsupported or unsafe backup path", failureDetail);
				if (!TryCaptureFileState(entry.path(), fileState))
					return ScanFailure(relativePath, "Could not read file size or modification time", failureDetail);
				nextState[relative] = std::move(fileState);
			}
		}
		iterator.increment(ec);
		if (ec) return ScanFailure(relativePath, "Could not traverse source directory", failureDetail, ec);
	}
	state = std::move(nextState);
	return true;
}

} // namespace

BackupScanResult BackupChangeDetector::Scan(
	const NativeFs::path& sourceRoot,
	const NativeFs::path& metadataDirectory,
	const NativeFs::path& backupDirectory,
	const function<bool(const NativeFs::path&)>& excludePath) const {
	BackupScanResult result;
	auto collectOrFail = [&](BackupScanStatus successStatus) {
		if (CollectCurrentState(sourceRoot, result.currentState, excludePath, result.failureDetail)) {
			result.status = successStatus;
		}
		else {
			result.currentState.clear();
			result.status = BackupScanStatus::ScanFailed;
		}
	};

	FolderRewindFormat::MetadataState metadata;
	if (!FolderRewindMetadataStore::LoadState(metadataDirectory, metadata)) {
		collectOrFail(BackupScanStatus::MetadataInvalid);
		return result;
	}

	for (const auto& [rawPath, state] : metadata.fileStates) {
		wstring normalized;
		try {
			normalized = FolderRewindFormat::NormalizeRelativePath(rawPath);
		}
		catch (...) {
			normalized.clear();
		}
		if (!IsSafeNormalizedRelativePath(normalized) || state.lastWriteTimeUtc.empty()) {
			collectOrFail(BackupScanStatus::MetadataInvalid);
			return result;
		}
	}
	result.previousLastBackupFileName = metadata.lastBackupFileName;
	result.previousBasedOnFullBackup = metadata.basedOnFullBackup;

	error_code ec;
	if (metadata.lastBackupFileName.empty()
		|| !NativeFs::exists(backupDirectory / metadata.lastBackupFileName, ec) || ec) {
		collectOrFail(BackupScanStatus::BaseBackupMissing);
		return result;
	}
	ec.clear();
	if (!metadata.basedOnFullBackup.empty()
		&& (!NativeFs::exists(backupDirectory / metadata.basedOnFullBackup, ec) || ec)) {
		collectOrFail(BackupScanStatus::BaseBackupMissing);
		return result;
	}

	if (metadata.hasRecapturePaths) {
		FolderRewindFormat::ChangeRecord record;
		if (!FolderRewindMetadataStore::LoadRecord(metadataDirectory, metadata.lastBackupFileName, record)
			|| record.needsRecapture.empty()
			|| any_of(record.needsRecapture.begin(), record.needsRecapture.end(),
				[&](const wstring& path) { return !metadata.fileStates.contains(path); })) {
			collectOrFail(BackupScanStatus::MetadataInvalid);
			return result;
		}
		result.needsRecapture = std::move(record.needsRecapture);
	}

	if (!CollectCurrentState(sourceRoot, result.currentState, excludePath, result.failureDetail)) {
		result.status = BackupScanStatus::ScanFailed;
		return result;
	}

	for (const auto& [path, state] : result.currentState) {
		const auto previous = metadata.fileStates.find(path);
		if (previous == metadata.fileStates.end()) {
			result.changes.addedFiles.push_back(path);
		}
		else if (previous->second.size != state.size
			|| previous->second.lastWriteTimeUtc != state.lastWriteTimeUtc
			|| binary_search(result.needsRecapture.begin(), result.needsRecapture.end(), path)) {
			result.changes.modifiedFiles.push_back(path);
		}
	}
	for (const auto& [path, ignored] : metadata.fileStates) {
		if (!result.currentState.contains(path)) result.changes.deletedFiles.push_back(path);
	}

	sort(result.changes.addedFiles.begin(), result.changes.addedFiles.end());
	sort(result.changes.modifiedFiles.begin(), result.changes.modifiedFiles.end());
	sort(result.changes.deletedFiles.begin(), result.changes.deletedFiles.end());
	result.status = result.changes.HasChanges()
		? BackupScanStatus::ChangesDetected
		: BackupScanStatus::NoChange;
	result.previousState = std::move(metadata.fileStates);
	return result;
}
