#include "BackupServiceTests.h"

#include "BackupService.h"
#include "BackupSelection.h"
#include "ChainSafeRetention.h"
#include "ExternalToolManager.h"
#include "FolderRewindFormat.h"
#include "FolderRewindHistoryStore.h"
#include "FolderRewindMetadataStore.h"
#include "RuntimeIntegration.h"
#include "RestoreService.h"
#include "RuntimeCloudPostHook.h"
#include "RuntimeRetentionService.h"
#include "text_to_text.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stop_token>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace std;

namespace {

void WriteFixture(const filesystem::path& path, const string& content) {
	filesystem::create_directories(path.parent_path());
	ofstream(path, ios::binary | ios::trunc) << content;
}

string ReadFixture(const filesystem::path& path) {
	ifstream input(path, ios::binary);
	return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
}

string FileListingEntry(const string& path, uintmax_t size) {
	return "Path = " + path + "\nFolder = -\nSize = " + to_string(size) + "\n\n";
}

ArchiveRunner MakeFakeArchiveRunner(
	const shared_ptr<int>& processCount,
	stop_token stopToken,
	size_t archiveSize = 128 * 1024,
	bool createArchive = true,
	function<void(const ProcessSpec&)> inspect = {},
	function<void(ProcessResult&)> inspectListing = {}) {
	ExternalToolResolution resolution;
	resolution.available = true;
	resolution.executable = filesystem::path(L"fake-7zz");
	resolution.source = ExternalToolSource::Managed;
	auto listing = make_shared<string>();
	return ArchiveRunner(
		std::move(resolution),
		stopToken,
		[processCount, archiveSize, createArchive, inspect, inspectListing, listing](const ProcessSpec& spec, stop_token token) {
			ProcessResult result;
			if (token.stop_requested()) {
				result.status = ProcessStatus::Cancelled;
				return result;
			}
			result.status = ProcessStatus::Succeeded;
			result.exitCode = 0;
			if (spec.arguments.front() == L"t") return result;
			if (spec.arguments.front() == L"l") {
				result.standardOutput = *listing;
				if (inspectListing) inspectListing(result);
				return result;
			}
			++*processCount;
			if (inspect) inspect(spec);
			if (createArchive) {
				*listing = "----------\n";
				for (const auto& argument : spec.arguments) {
					if (!argument.starts_with(L"@")) continue;
					istringstream input(ReadFixture(filesystem::path(argument.substr(1))));
					string line;
					while (getline(input, line)) {
						const auto relative = filesystem::path(utf8_to_wstring(line));
						*listing += FileListingEntry(wstring_to_utf8(relative.generic_wstring()),
							filesystem::file_size(spec.workingDirectory / relative));
					}
				}
				if (spec.arguments.back() == L"*") {
					const auto markerPath = filesystem::path(FolderRewindFormat::kInternalRestoreMarkerDirectoryName)
						/ FolderRewindFormat::kInternalRestoreMarkerFileName;
					*listing += FileListingEntry(wstring_to_utf8(markerPath.generic_wstring()),
						filesystem::file_size(spec.workingDirectory / markerPath));
				}
				for (const auto& argument : spec.arguments) {
					const filesystem::path candidate(argument);
					if (candidate.extension() != L".7z") continue;
					filesystem::create_directories(candidate.parent_path());
					ofstream archive(candidate, ios::binary | ios::trunc);
					archive << string(archiveSize, 'a');
					break;
				}
			}
			return result;
		});
}

void RunScanReuseContracts(TestContext& test, const filesystem::path& temporaryRoot) {
	for (const string mode : {"full", "forced-full", "smart", "excluded-only", "overwrite"}) {
		const auto root = temporaryRoot / ("scan-reuse-" + mode);
		const auto world = root / "saves" / "world";
		WriteFixture(world / "level.dat", "original-level");
		WriteFixture(world / "region" / "r.0.0.mca", "unchanged-region");
		WriteFixture(world / "playerdata" / "player.dat", "player");
		WriteFixture(world / "session.lock", "session");
		WriteFixture(world / "region" / "write.lock", "nested-lock");
		WriteFixture(world / "cache" / "temp.bin", "cache");

		BackupRequest request;
		auto& config = request.config;
		config.configId = L"scan-reuse-" + utf8_to_wstring(mode);
		config.saveRoot = (root / "saves").wstring();
		config.backupPath = (root / "backups").wstring();
		config.zipPath = L"fake-7zz";
		config.zipFormat = L"7z";
		config.backupMode = 1;
		config.skipIfUnchanged = true;
		config.maxSmartBackupsPerFull = 0;
		config.worlds = {{L"world", L"World"}};
		// Lock exclusions must come from the production mandatory rules.
		config.blacklist = {L"cache"};
		request.world = {config.configId, L"world"};
		request.sourcePath = world;
		request.displayName = L"World";
		request.comment = L"baseline";

		vector<vector<wstring>> submittedLists;
		vector<HistoryEntry> history;
		auto processCount = make_shared<int>(0);
		BackupServiceDependencies dependencies;
		dependencies.paths.runtimeRoot = root / "runtime";
		dependencies.isFileLocked = [](const filesystem::path&) { return false; };
		dependencies.addHistory = [&](const HistoryEntry& entry) { history.push_back(entry); return true; };
		dependencies.archiveRunnerFactory = [&](const filesystem::path&, const AppPaths&, stop_token token) {
			return MakeFakeArchiveRunner(processCount, token, 128 * 1024, true, [&](const ProcessSpec& spec) {
				test.Expect(filesystem::equivalent(spec.workingDirectory, world),
					"archive list paths must resolve against the actual source world");
				int listCount = 0;
				for (const auto& argument : spec.arguments) {
					if (argument.empty() || argument.front() != L'@') continue;
					++listCount;
					const filesystem::path listPath(argument.substr(1));
					test.Expect(filesystem::is_regular_file(listPath), "archive executor must receive a real file list");
					istringstream input(ReadFixture(listPath));
					vector<wstring> files;
					string line;
					while (getline(input, line)) {
						if (!line.empty() && line.back() == '\r') line.pop_back();
						files.push_back(FolderRewindFormat::NormalizeRelativePath(utf8_to_wstring(line)));
					}
					submittedLists.push_back(std::move(files));
				}
				test.Expect(listCount == 1, "archive creation must use exactly one captured file list");
			});
		};
		BackupService service(dependencies);
		const auto baseline = service.Run(request);
		test.Expect(baseline.code == OperationCode::Success && baseline.historyEntry.has_value(),
			"scan-reuse fixture must establish a valid Full checkpoint through the real service");
		if (baseline.code != OperationCode::Success || !baseline.historyEntry || submittedLists.size() != 1) continue;
		const set<wstring> original{L"level.dat", L"playerdata/player.dat", L"region/r.0.0.mca"};
		test.Expect(set<wstring>(submittedLists.front().begin(), submittedLists.front().end()) == original,
			"baseline Full must exclude user blacklists and both root and nested lock files");

		config.backupMode = mode == "overwrite" ? 3 : mode == "full" ? 1 : 2;
		request.comment = utf8_to_wstring(mode); // Distinct archive names even within one clock second.
		WriteFixture(world / "cache" / "temp.bin", "changed-excluded-cache");
		WriteFixture(world / "session.lock", "changed-session-lock");
		WriteFixture(world / "region" / "write.lock", "changed-nested-lock");
		if (mode != "excluded-only") WriteFixture(world / "level.dat", "modified-allowed-level-with-new-size");
		if (mode == "forced-full") filesystem::remove(baseline.archivePath);
		if (mode == "smart") {
			filesystem::remove(world / "playerdata" / "player.dat");
			WriteFixture(world / "data" / "new.dat", "new-allowed-file");
		}
		const auto result = service.Run(request);
		if (mode == "excluded-only") {
			test.Expect(result.code == OperationCode::NoChanges && result.outcome == BackupOutcome::NoChanges
				&& submittedLists.size() == 1 && *processCount == 1 && history.size() == 1,
				"excluded-only changes must not create archives or history entries");
			continue;
		}
		test.Expect(result.code == OperationCode::Success && result.historyEntry.has_value()
			&& submittedLists.size() == 2 && history.size() == 2,
			"each changed fixture must commit exactly one archive and history entry");
		if (result.code != OperationCode::Success || !result.historyEntry || submittedLists.size() != 2) continue;

		FolderRewindFormat::StoragePaths storage;
		if (!FolderRewindFormat::TryResolveStoragePaths(config.backupPath, L"world", world.wstring(), storage)) {
			test.Expect(false, "fixture storage paths must resolve");
			continue;
		}
		FolderRewindFormat::MetadataState state;
		FolderRewindFormat::ChangeRecord record;
		const auto filename = result.historyEntry->backupFile;
		const bool loaded = FolderRewindMetadataStore::LoadState(storage.metadataDir, state)
			&& FolderRewindMetadataStore::LoadRecord(storage.metadataDir, filename, record);
		test.Expect(loaded, "contract must inspect metadata actually persisted by BackupService");
		if (!loaded) continue;
		set<wstring> stateFiles;
		for (const auto& [path, ignored] : state.fileStates) stateFiles.insert(path);
		const auto& submitted = submittedLists.back();
		const set<wstring> archived(submitted.begin(), submitted.end());
		test.Expect(archived.size() == submitted.size(), "archive file lists must not duplicate paths");
		test.Expect(state.lastBackupFileName == filename && record.archiveFileName == filename,
			"archive, history and persisted metadata must refer to the same committed backup");
		if (mode == "smart") {
			test.Expect(archived == set<wstring>{L"data/new.dat", L"level.dat"}
				&& stateFiles == set<wstring>{L"data/new.dat", L"level.dat", L"region/r.0.0.mca"},
				"Smart archives contain only allowed changes while state retains unchanged allowed files");
			test.Expect(record.backupType == L"Smart" && record.fullFileList.empty()
				&& record.addedFiles == vector<wstring>{L"data/new.dat"}
				&& record.modifiedFiles == vector<wstring>{L"level.dat"}
				&& record.deletedFiles == vector<wstring>{L"playerdata/player.dat"}
				&& record.previousBackupFileName == baseline.historyEntry->backupFile
				&& record.basedOnFullBackup == baseline.historyEntry->backupFile
				&& state.basedOnFullBackup == record.basedOnFullBackup,
				"Smart metadata must preserve filtered deltas and the existing Full chain");
		}
		else {
			test.Expect(archived == original && stateFiles == archived
				&& record.fullFileList == vector<wstring>(original.begin(), original.end()),
				"Full and Forced Full must archive exactly the filtered metadata snapshot");
			test.Expect(record.backupType == (mode == "overwrite" ? L"Overwrite" : L"Full") && record.previousBackupFileName.empty()
				&& record.basedOnFullBackup == filename && state.basedOnFullBackup == filename
				&& record.addedFiles == record.fullFileList && record.modifiedFiles.empty() && record.deletedFiles.empty(),
				"Full and Forced Full must establish a new complete checkpoint");
		}
	}
}

void RunCaptureEvidenceContracts(TestContext& test, const filesystem::path& temporaryRoot) {
	const auto root = temporaryRoot / "capture-evidence";
	const auto world = root / "saves" / "world";
	const auto changing = world / "region" / "r.0.0.mca";
	WriteFixture(changing, "baseline");
	WriteFixture(world / "inherited.dat", "parent payload");
	WriteFixture(world / "deleted.dat", "removed in the delta");

	BackupRequest request;
	request.config.configId = L"capture";
	request.config.saveRoot = (root / "saves").wstring();
	request.config.backupPath = (root / "backups").wstring();
	request.config.backupMode = 2;
	request.config.maxSmartBackupsPerFull = 0;
	request.world = {request.config.configId, L"world"};
	request.sourcePath = world;

	BackupServiceDependencies dependencies;
	dependencies.paths.runtimeRoot = root / "runtime";
	vector<HistoryEntry> history;
	dependencies.addHistory = [&](const HistoryEntry& entry) { history.push_back(entry); return true; };
	bool growDuringCapture = false;
	function<void(ProcessResult&)> alterListing;
	dependencies.archiveRunnerFactory = [&](const auto&, const auto&, stop_token token) {
		return MakeFakeArchiveRunner(make_shared<int>(0), token, 1, true, [&](const ProcessSpec&) {
			if (growDuringCapture) {
				const auto time = filesystem::last_write_time(changing);
				WriteFixture(changing, "grew after the initial inventory");
				filesystem::last_write_time(changing, time);
			}
		}, alterListing);
	};

	const auto initial = BackupService(dependencies).Run(request);
	test.Expect(initial.code == OperationCode::Success, "capture evidence fixture establishes a Full parent");
	if (!initial.historyEntry) return;
	FolderRewindFormat::StoragePaths storage;
	if (!FolderRewindFormat::TryResolveStoragePaths(request.config.backupPath, L"world", world.wstring(), storage))
		return;

	WriteFixture(changing, "next");
	WriteFixture(world / "added.dat", "new payload");
	filesystem::remove(world / "deleted.dat");
	growDuringCapture = true;
	BackupExecutionOptions driftOptions;
	int liveReadFinishes = 0;
	int memberListings = 0;
	driftOptions.finishLiveRead = [&] { ++liveReadFinishes; return true; };
	alterListing = [&](ProcessResult&) {
		++memberListings;
		test.Expect(liveReadFinishes == 1, "ordinary live read finishes before offline listing");
	};
	const auto drifted = BackupService(dependencies).Run(request, {}, driftOptions);
	alterListing = {};
	growDuringCapture = false;
	FolderRewindFormat::MetadataState state;
	FolderRewindFormat::ChangeRecord record;
	auto load = [&](const BackupResult& result) {
		return result.historyEntry
			&& FolderRewindMetadataStore::LoadState(storage.metadataDir, state)
			&& FolderRewindMetadataStore::LoadRecord(storage.metadataDir, result.historyEntry->backupFile, record);
	};
	const bool loadedDrift = load(drifted);
	test.Expect(drifted.code == OperationCode::Success && loadedDrift && memberListings == 1
		&& ranges::any_of(drifted.diagnostics, [](const Diagnostic& d) {
			return d.eventId == "capture.source_size_drift" && d.severity == DiagnosticSeverity::Warning;
		}), "ordinary size drift commits with a warning");
	if (!loadedDrift) return;
	const wstring path = L"region/r.0.0.mca";
	const bool matchingStats = state.fileStates.contains(path)
		&& state.fileStates.at(path).size == filesystem::file_size(changing)
		&& state.fileStates.at(path).lastWriteTimeUtc
			== FolderRewindFormat::FormatFileTimeUtc(filesystem::last_write_time(changing));
	test.Expect(matchingStats && state.hasRecapturePaths && state.fileStates.contains(L"inherited.dat")
		&& state.fileStates.contains(L"added.dat") && !state.fileStates.contains(L"deleted.dat")
		&& record.backupType == L"Smart" && record.captureSizeDrift && record.needsRecapture == vector<wstring>{path}
		&& record.addedFiles == vector<wstring>{L"added.dat"} && record.modifiedFiles == vector<wstring>{path}
		&& record.deletedFiles == vector<wstring>{L"deleted.dat"},
		"Smart persists the actual delta size, inherited files, deletions and recapture requirement");

	request.config.blacklist = {L"region"};
	WriteFixture(world / "added.dat", "included change");
	const auto excluded = BackupService(dependencies).Run(request);
	test.Expect(load(excluded) && state.fileStates.contains(path) && state.hasRecapturePaths
		&& record.needsRecapture == vector<wstring>{path} && !record.captureSizeDrift,
		"Smart carries an excluded path's parent state and recapture requirement");

	request.config.blacklist.clear();
	const auto recaptured = BackupService(dependencies).Run(request);
	test.Expect(recaptured.code == OperationCode::Success && load(recaptured)
		&& record.modifiedFiles == vector<wstring>{path} && record.needsRecapture.empty()
		&& !state.hasRecapturePaths, "a fresh service re-reads a marked file with identical size and timestamp");

	BackupExecutionOptions options;
	int finishes = 0;
	options.finishLiveRead = [&] { ++finishes; return false; };
	const auto unchanged = BackupService(dependencies).Run(request, {}, options);
	test.Expect(unchanged.code == OperationCode::NoChanges && finishes == 1
		&& ranges::any_of(unchanged.diagnostics, [](const Diagnostic& d) {
			return d.eventId == "backup.coordination_lost";
		}), "NoChanges finishes live reading and keeps its coordination warning");

	WriteFixture(world / "dir" / "extra.dat", "one more file");
	WriteFixture(world / "second.dat", "another file");
	const auto parentState = ReadFixture(storage.statePath);
	const auto originalHistoryCount = history.size();
	const string validEntries = FileListingEntry("dir/extra.dat", 13) + FileListingEntry("second.dat", 12);
	const string parentDirectory = "Path = dir\nFolder = +\nSize = 0\n\n";
	for (const auto& badListing : {
		FileListingEntry("dir/extra.dat", 13),
		validEntries + FileListingEntry("unplanned.dat", 10),
		validEntries + FileListingEntry("dir/extra.dat", 13),
		validEntries + FileListingEntry("../escaped.dat", 10),
		validEntries + "Path = unrelated\nFolder = +\nSize = 0\n\n",
		validEntries + parentDirectory + parentDirectory}) {
		alterListing = [&](ProcessResult& listing) { listing.standardOutput = "----------\n" + badListing; };
		const auto rejected = BackupService(dependencies).Run(request);
		test.Expect(rejected.code == OperationCode::VerificationFailed && !rejected.historyEntry
			&& history.size() == originalHistoryCount && ReadFixture(storage.statePath) == parentState,
			"invalid candidate inventory fails without changing history or the baseline");
	}
	alterListing = [&](ProcessResult& listing) { listing.standardOutput += parentDirectory; };
	const auto withParentDirectory = BackupService(dependencies).Run(request);
	test.Expect(withParentDirectory.code == OperationCode::Success,
		"an explicit directory that is also an implied parent is accepted once");
}

void RunOneShotSelectionContracts(TestContext& test, const filesystem::path& temporaryRoot) {
	const auto root = temporaryRoot / "one-shot-selection";
	const auto world = root / "saves" / "world";
	const vector<wstring> files = {L"level.dat", L"region/r.0.0.mca", L"region/r.-1.-1.mca",
		L"region/r.1.1.mca", L"region/r.8.8.mca", L"region/c.999.999.mcc", L"entities/r.0.0.mca",
		L"poi/r.0.0.mca", L"DIM-1/region/r.0.0.mca", L"DIM1/region/r.0.0.mca",
		L"DIM-1/data/map.dat", L"playerdata/player.dat", L"cache/temp.bin", L"other.txt",
		L"session.lock", L"region/write.lock", L"__FolderRewind_Internal/private.dat"};
	for (const auto& file : files) WriteFixture(world / file, "original");
	BackupRequest request;
	auto& config = request.config;
	config.configId = L"one-shot"; config.saveRoot = (root / "saves").wstring();
	config.backupPath = (root / "backups").wstring(); config.zipPath = L"fake-7zz";
	config.zipFormat = L"7z"; config.backupMode = 2; config.skipIfUnchanged = true;
	config.blacklist = {L"cache"}; config.worlds = {{L"world", L"World"}};
	request.world = {config.configId, L"world"}; request.sourcePath = world;
	vector<HistoryEntry> history;
	vector<set<wstring>> lists;
	auto processCount = make_shared<int>(0);
	bool failHistory = false;
	int retentionCalls = 0;
	BackupServiceDependencies dependencies;
	dependencies.paths.runtimeRoot = root / "runtime";
	dependencies.addHistory = [&](const auto& entry) { if (failHistory) return false; history.push_back(entry); return true; };
	dependencies.enforceRetention = [&](const auto&, const auto&, stop_token) { ++retentionCalls; };
	dependencies.archiveRunnerFactory = [&](const auto&, const auto&, stop_token token) {
		return MakeFakeArchiveRunner(processCount, token, 128 * 1024, true, [&](const auto& spec) {
			for (const auto& argument : spec.arguments) {
				if (!argument.starts_with(L"@")) continue;
				istringstream input(ReadFixture(filesystem::path(argument.substr(1))));
				set<wstring> selected; string line;
				while (getline(input, line)) selected.insert(FolderRewindFormat::NormalizeRelativePath(utf8_to_wstring(line)));
				lists.push_back(std::move(selected));
			}
		});
	};
	BackupService service(dependencies);
	const auto baseline = service.Run(request);
	test.Expect(baseline.historyEntry && baseline.historyEntry->backupType == L"Full", "Selection fixture starts with an ordinary Full baseline");
	if (!baseline.historyEntry) return;
	FolderRewindFormat::StoragePaths storage;
	FolderRewindFormat::TryResolveStoragePaths(config.backupPath, L"world", world.wstring(), storage);
	const auto statePath = FolderRewindMetadataStore::GetStatePath(storage.metadataDir);
	const auto baselineState = ReadFixture(statePath);
	request.backupWhitelist = {L"region/*.mca", L"cache", L"*.lock", L"__FolderRewind_Internal"};
	request.config.backupMode = 3;
	const auto whitelist = service.Run(request);
	const set<wstring> expectedWhitelist{L"region/r.0.0.mca", L"region/r.-1.-1.mca", L"region/r.1.1.mca", L"region/r.8.8.mca", L"cache/temp.bin"};
	test.Expect(whitelist.historyEntry && whitelist.historyEntry->backupType == L"Partial"
		&& whitelist.historyEntry->isPartialBackup && whitelist.historyEntry->backupFile.starts_with(L"[Partial]")
		&& lists.back() == expectedWhitelist && ReadFixture(statePath) == baselineState && retentionCalls == 1,
		"Whitelist snapshots override configured exclusions but preserve locks/internal exclusions, ignore Overwrite, and never advance baseline or retention");
	if (whitelist.historyEntry) {
		FolderRewindFormat::ChangeRecord record;
		test.Expect(FolderRewindMetadataStore::LoadRecord(storage.metadataDir, whitelist.historyEntry->backupFile, record)
			&& record.backupType == L"Partial" && record.basedOnFullBackup.empty() && record.previousBackupFileName.empty()
			&& set<wstring>(record.fullFileList.begin(), record.fullFileList.end()) == expectedWhitelist
			&& record.addedFiles == record.fullFileList && record.modifiedFiles.empty() && record.deletedFiles.empty(),
			"Partial metadata records exactly its standalone selected snapshot without chain links");
		HistoryEntry decoded; wstring id;
		test.Expect(FolderRewindHistoryStore::TryParseHistoryItem(FolderRewindHistoryStore::SerializeHistoryItem(config, *whitelist.historyEntry), decoded, id)
			&& decoded.isPartialBackup && decoded.backupType == L"Partial", "Partial history type and flag survive persistence");
	}
	request.backupWhitelist.clear(); request.backupScope = L"selected-regions";
	request.scopeAreas = L"# reversed and negative block-coordinate boundaries\n0,0,-1,-1\n512,512,512,512";
	request.scopeDimensions = L"world;DIM-1|minecraft:the_end";
	const auto regional = service.Run(request);
	const set<wstring> expectedRegions{L"level.dat", L"playerdata/player.dat", L"region/r.0.0.mca",
		L"region/r.-1.-1.mca", L"region/r.1.1.mca", L"entities/r.0.0.mca",
		L"poi/r.0.0.mca", L"DIM-1/region/r.0.0.mca", L"DIM1/region/r.0.0.mca", L"DIM-1/data/map.dat"};
	test.Expect(regional.historyEntry && regional.historyEntry->backupType == L"Partial" && lists.back() == expectedRegions
		&& ReadFixture(statePath) == baselineState && retentionCalls == 1,
		"Selected regions include essentials, chosen dimension data, region/entities/poi and external chunks, without unrelated files");
	request.scopeDimensions = L"overworld";
	request.backupWhitelist = {L"*.mca"};
	const auto intersection = service.Run(request);
	test.Expect(intersection.historyEntry && lists.back() == set<wstring>{L"region/r.0.0.mca", L"region/r.-1.-1.mca", L"region/r.1.1.mca", L"entities/r.0.0.mca", L"poi/r.0.0.mca"},
		"Whitelist intersects rooted scope and cannot pull in unselected dimensions");
	const auto committedCount = history.size();
	failHistory = true;
	const auto failed = service.Run(request);
	test.Expect(failed.code == OperationCode::BackupFailed && history.size() == committedCount && ReadFixture(statePath) == baselineState,
		"Failed partial history commit leaves the world baseline byte-for-byte unchanged");
	test.Expect(static_cast<size_t>(distance(filesystem::directory_iterator(storage.backupSubDir), filesystem::directory_iterator{})) == committedCount,
		"Failed partial history commit removes the provisional archive");
	failHistory = false;
	request.backupWhitelist = {L"does-not-exist"};
	const auto noMatch = service.Run(request);
	test.Expect(noMatch.code == OperationCode::NoChanges && history.size() == committedCount && ReadFixture(statePath) == baselineState,
		"Empty selections produce no archive or baseline mutation");
	request.backupWhitelist.clear(); request.backupScope.clear(); request.scopeDimensions.clear(); request.scopeAreas.clear();
	request.config.backupMode = 2;
	WriteFixture(world / "region/r.0.0.mca", "changed selected file");
	WriteFixture(world / "other.txt", "changed unselected file");
	const auto next = service.Run(request);
	FolderRewindFormat::ChangeRecord nextRecord;
	test.Expect(next.historyEntry && next.historyEntry->backupType == L"Smart"
		&& FolderRewindMetadataStore::LoadRecord(storage.metadataDir, next.historyEntry->backupFile, nextRecord)
		&& nextRecord.previousBackupFileName == baseline.historyEntry->backupFile
		&& nextRecord.basedOnFullBackup == baseline.historyEntry->backupFile
		&& lists.back() == set<wstring>{L"other.txt", L"region/r.0.0.mca"},
		"The next ordinary Smart backup still compares against the original full-world baseline and skips partial records");

	for (const auto& scope : {L"", L"full", L"all", L"default", L"none"}) {
		request.backupScope = scope;
		BackupSelection selection; string error;
		test.Expect(BackupSelection::TryBuild(request, selection, error) && !selection.IsPartial(), "Full scope aliases clear selection for one operation");
	}
	vector<pair<wstring, wstring>> invalidAreas{{L"0,0,1", L"invalid_region_area"}, {L"NaN,0,1,1", L"invalid_region_area"},
		{L"30000001,0,0,0", L"invalid_region_area"}, {L"0,0,2097152,0", L"region_limit_exceeded"}, {L"# only comment", L"region_area_required"}};
	request.backupScope = L"selected-regions"; request.scopeDimensions = L"overworld";
	for (const auto& [areas, expected] : invalidAreas) {
		request.scopeAreas = areas; BackupSelection selection; string error;
		test.Expect(!BackupSelection::TryBuild(request, selection, error) && error == wstring_to_utf8(expected), "Invalid or oversized region areas are rejected");
	}
	{
		BackupSelection bounded; string error;
		request.scopeAreas.assign(32769, L' ');
		test.Expect(!BackupSelection::TryBuild(request, bounded, error) && error == "region_input_too_large", "Region input bytes are bounded before parsing");
		request.scopeAreas.clear();
		for (int i = 0; i < 129; ++i) request.scopeAreas += L"0,0,0,0\n";
		test.Expect(!BackupSelection::TryBuild(request, bounded, error) && error == "region_too_many_lines", "Region input line count is bounded even when areas overlap");
		request.scopeAreas = L"0,0,2096640,0\n2097152,0,2097152,0";
		test.Expect(!BackupSelection::TryBuild(request, bounded, error) && error == "region_limit_exceeded", "Union of individually valid rectangles cannot exceed 4096 regions");
		request.scopeAreas = L"-30000000,-30000000,-30000000,-30000000\n30000000,30000000,30000000,30000000";
		test.Expect(BackupSelection::TryBuild(request, bounded, error)
			&& bounded.Includes(L"region/r.-58594.-58594.mca") && bounded.Includes(L"region/r.58593.58593.mca")
			&& !bounded.Includes(L"region/c.directory/nested.0.mcc"), "Coordinate extremes use floor division and external chunk matches stay in their selected directory");
	}
	request.scopeAreas = L"0,0,0,0"; request.scopeDimensions = L"unknown";
	const int beforeRejected = *processCount;
	test.Expect(service.Run(request).code == OperationCode::InvalidArguments && *processCount == beforeRejected, "Invalid selections fail before starting an archive");
	request.backupScope = L"directory"; request.scopeDimensions.clear(); request.scopeAreas.clear();
	test.Expect(service.Run(request).code == OperationCode::InvalidArguments, "Unimplemented scopes fail explicitly instead of becoming whole-world backups");
	request.backupScope.clear(); request.scopeAreas = L"0,0,0,0";
	test.Expect(service.Run(request).code == OperationCode::InvalidArguments, "Scope parameters without selected-regions fail explicitly");
	request.scopeAreas.clear();
	for (const auto* rule : {L"regex:.*", L"../outside", L"/absolute", L"C:\\absolute", L"region\nfile"}) {
		request.backupWhitelist = {rule};
		test.Expect(service.Run(request).code == OperationCode::InvalidArguments, "Unsupported or unsafe whitelist rules fail explicitly");
	}
	request.backupWhitelist.clear(); request.backupScope = L"selected-regions"; request.scopeAreas = L"0,0,0,0";
	WriteFixture(world / "dimensions/minecraft/overworld/region/r.0.0.mca", "modern");
	BackupSelection selection; string error;
	test.Expect(!BackupSelection::TryBuild(request, selection, error) && error == "dimension_layout_ambiguous", "Mixed legacy and modern overworld candidates are rejected");
	filesystem::remove_all(world / "region"); filesystem::remove_all(world / "entities"); filesystem::remove_all(world / "poi");
	request.scopeDimensions = L"overworld,nether";
	test.Expect(!BackupSelection::TryBuild(request, selection, error) && error == "dimension_layout_mixed", "Cross-family dimension layouts are rejected");
	request.scopeDimensions = L"overworld";
	test.Expect(BackupSelection::TryBuild(request, selection, error)
		&& selection.Includes(L"dimensions/minecraft/overworld/region/r.0.0.mca") && !selection.Includes(L"DIM-1/region/r.0.0.mca"), "Modern world dimension roots are supported with rooted matching");
	filesystem::remove_all(world / "DIM-1"); WriteFixture(root / "saves/world_nether/DIM-1/region/r.0.0.mca", "outside");
	request.scopeDimensions = L"nether";
	test.Expect(!BackupSelection::TryBuild(request, selection, error) && error == "dimension_outside_source", "Paper sibling dimensions outside the configured source are explicitly rejected");
#ifndef _WIN32
	filesystem::create_directory_symlink(root / "saves/world_nether/DIM-1", world / "DIM-1");
	test.Expect(!BackupSelection::TryBuild(request, selection, error) && error == "dimension_outside_source", "Symlinked dimensions cannot escape the world root");
	filesystem::remove(world / "DIM-1");
	WriteFixture(world / "linked-dimension/region/r.0.0.mca", "inside");
	filesystem::create_directory_symlink(world / "linked-dimension", world / "DIM-1");
	test.Expect(!BackupSelection::TryBuild(request, selection, error) && error == "dimension_symlink_unsupported", "Inside-root directory symlinks are rejected rather than silently omitting a dimension");
	filesystem::remove(world / "DIM-1");
#endif

	// A first-ever partial snapshot must not manufacture a Smart checkpoint.
	request.config.backupPath = (root / "fresh-backups").wstring();
	request.backupScope.clear(); request.scopeDimensions.clear(); request.scopeAreas.clear(); request.backupWhitelist = {L"level.dat"};
	const auto firstPartial = service.Run(request);
	FolderRewindFormat::TryResolveStoragePaths(request.config.backupPath, L"world", world.wstring(), storage);
	test.Expect(firstPartial.historyEntry && !filesystem::exists(FolderRewindMetadataStore::GetStatePath(storage.metadataDir)), "First-ever partial backup does not create state.json");
	request.backupWhitelist.clear();
	const auto firstFull = service.Run(request);
	test.Expect(firstFull.historyEntry && firstFull.historyEntry->backupType == L"Full"
		&& filesystem::exists(FolderRewindMetadataStore::GetStatePath(storage.metadataDir)), "The first ordinary backup after a Partial-only history still creates a Full baseline");
}

const BackupRuntimeEvent* FindLastEvent(
	const vector<BackupRuntimeEvent>& events,
	string_view eventId) {
	for (auto current = events.rbegin(); current != events.rend(); ++current) {
		if (current->eventId == eventId) return &*current;
	}
	return nullptr;
}

string EventField(const BackupRuntimeEvent& event, string_view name) {
	for (const auto& [key, value] : event.fields) {
		if (key == name) return value;
	}
	return {};
}

#ifdef _WIN32
class ScopedCleanupHandle {
public:
	~ScopedCleanupHandle() { Release(); }

	bool Open(const filesystem::path& path) {
		Release();
		handle_ = CreateFileW(
			path.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			nullptr);
		return handle_ != INVALID_HANDLE_VALUE;
	}

	bool Release() {
		if (handle_ == INVALID_HANDLE_VALUE) return true;
		const bool closed = CloseHandle(handle_) != FALSE;
		handle_ = INVALID_HANDLE_VALUE;
		return closed;
	}

private:
	HANDLE handle_ = INVALID_HANDLE_VALUE;
};
#else
class ScopedDirectoryPermissions {
public:
	~ScopedDirectoryPermissions() { Restore(); }

	bool Protect(const filesystem::path& path) {
		Restore();
		struct stat status {};
		if (::stat(path.c_str(), &status) != 0) return false;
		originalMode_ = status.st_mode;
		if (::chmod(path.c_str(), status.st_mode & ~S_IWUSR) != 0) return false;
		path_ = path;
		active_ = true;
		return true;
	}

	bool Restore() {
		if (!active_) return true;
		const bool restored = ::chmod(path_.c_str(), originalMode_) == 0;
		if (restored) {
			path_.clear();
			active_ = false;
		}
		return restored;
	}

private:
	filesystem::path path_;
	mode_t originalMode_ = 0;
	bool active_ = false;
};
#endif

void RunDirectRemoveTransactionTests(
	TestContext& test,
	const filesystem::path& temporaryRoot) {
	auto runCase = [&](const filesystem::path& caseRoot,
		bool commitSucceeds,
		bool injectCleanupFailure) {
		Config config;
		config.configId = L"direct-remove-" + caseRoot.filename().wstring();
		config.saveRoot = (caseRoot / "saves").wstring();
		config.worlds = {{L"world", L"World"}};
		config.backupPath = (caseRoot / "backups").wstring();
		config.zipFormat = L"7z";
		const filesystem::path world = caseRoot / "saves" / "world";
		FolderRewindFormat::StoragePaths storage;
		const bool storageResolved = FolderRewindFormat::TryResolveStoragePaths(
			config.backupPath, L"world", world.wstring(), storage);
		test.Expect(storageResolved, "DirectRemove fixture should resolve storage paths");
		if (!storageResolved) return;

		const wstring targetFile = L"[Full]-DirectRemove-A.7z";
		const wstring survivorFile = L"[Full]-DirectRemove-B.7z";
		WriteFixture(world / "level.dat", "direct-remove-world");
		WriteFixture(storage.backupSubDir / targetFile, "target archive");
		WriteFixture(storage.backupSubDir / survivorFile, "survivor archive");

		HistoryEntry target;
		target.configId = config.configId;
		target.worldName = storage.folderName;
		target.worldPath = world.wstring();
		target.backupFile = targetFile;
		target.backupType = L"Full";
		target.timestamp_str = L"2024-01-01T00:00:00";
		HistoryEntry survivor = target;
		survivor.backupFile = survivorFile;
		survivor.timestamp_str = L"2024-01-01T00:01:00";

		FolderRewindFormat::MetadataState metadataState;
		metadataState.lastBackupFileName = survivorFile;
		metadataState.basedOnFullBackup = survivorFile;
		FolderRewindFormat::ChangeRecord targetRecord;
		targetRecord.archiveFileName = targetFile;
		targetRecord.backupType = L"Full";
		targetRecord.basedOnFullBackup = targetFile;
		targetRecord.fullFileList = {L"level.dat"};
		FolderRewindFormat::ChangeRecord survivorRecord = targetRecord;
		survivorRecord.archiveFileName = survivorFile;
		survivorRecord.basedOnFullBackup = survivorFile;
		test.Expect(FolderRewindMetadataStore::SaveState(
				storage.metadataDir, metadataState)
				&& FolderRewindMetadataStore::SaveRecord(
					storage.metadataDir, targetRecord)
				&& FolderRewindMetadataStore::SaveRecord(
					storage.metadataDir, survivorRecord),
			"DirectRemove fixture should persist archive metadata");

		const filesystem::path runtimeRoot = caseRoot / "runtime";
		AppPaths paths;
		paths.runtimeRoot = runtimeRoot;
		vector<HistoryEntry> currentHistory{target, survivor};
		bool commitCalled = false;
		bool cleanupFailureInjected = false;
#ifdef _WIN32
		ScopedCleanupHandle cleanupHandle;
#else
		ScopedDirectoryPermissions protectedTempRoot;
#endif

		ChainSafeRetention::Request request;
		request.config = config;
		request.entry = target;
		request.history = currentHistory;
		request.backupDirectory = storage.backupSubDir;
		request.metadataDirectory = storage.metadataDir;
		request.paths = paths;
		request.commitHistory = [&](const ChainSafeRetention::HistoryChanges& changes) {
			commitCalled = true;
			if (!commitSucceeds) return false;
			if (!ChainSafeRetention::ApplyHistoryChanges(config, currentHistory, changes)) return false;
			if (!injectCleanupFailure) return true;

			error_code scanError;
			for (filesystem::directory_iterator iterator(runtimeRoot, scanError), end;
				!scanError && iterator != end; iterator.increment(scanError)) {
				error_code entryError;
				if (!iterator->is_directory(entryError) || entryError) continue;
				const wstring name = iterator->path().filename().wstring();
				if (name.rfind(L"MineBackup_Retention_", 0) != 0) continue;
				const filesystem::path tempRoot = iterator->path();
#ifdef _WIN32
				cleanupFailureInjected = cleanupHandle.Open(tempRoot / targetFile);
#else
				cleanupFailureInjected = protectedTempRoot.Protect(tempRoot);
#endif
				break;
			}
			return true;
		};

		const auto result = ChainSafeRetention::Remove(request);
		// The exact temporary directory is generated by production code; find it
		// again so the assertion observes the injected residue without guessing its GUID.
		bool retentionResidue = false;
		if (injectCleanupFailure && cleanupFailureInjected) {
			error_code scanError;
			for (filesystem::directory_iterator iterator(runtimeRoot, scanError), end;
				!scanError && iterator != end; iterator.increment(scanError)) {
				if (iterator->path().filename().wstring().rfind(
						L"MineBackup_Retention_", 0) == 0) {
					retentionResidue = true;
					break;
				}
			}
		}
		FolderRewindFormat::ChangeRecord loadedTarget;
		const bool targetMetadataExists = FolderRewindMetadataStore::LoadRecord(
			storage.metadataDir, targetFile, loadedTarget);
		const bool targetHistoryExists = any_of(
			currentHistory.begin(), currentHistory.end(),
			[&](const HistoryEntry& entry) {
				return entry.backupFile == targetFile;
			});
		if (injectCleanupFailure) {
			test.Expect(commitCalled && cleanupFailureInjected
					&& result.changed && !result.warning
					&& !filesystem::exists(storage.backupSubDir / targetFile)
					&& !targetMetadataExists && !targetHistoryExists
					&& retentionResidue,
				"Committed DirectRemove must not rollback data when temp cleanup fails");
		}
		else {
			test.Expect(commitCalled && !result.changed && result.warning
					&& filesystem::exists(storage.backupSubDir / targetFile)
					&& targetMetadataExists && targetHistoryExists,
				"DirectRemove must rollback archive, metadata, and history on commit failure");
		}

#ifdef _WIN32
		test.Expect(cleanupHandle.Release(),
			"DirectRemove test should release the temporary archive handle");
#else
		test.Expect(protectedTempRoot.Restore(),
			"DirectRemove test should restore temporary-directory permissions");
#endif
		error_code cleanupError;
		filesystem::remove_all(caseRoot, cleanupError);
		test.Expect(!cleanupError, "DirectRemove fixture should clean up after the transaction test");
	};

#ifndef _WIN32
	if (::geteuid() == 0) {
		cout << "[SKIP] DirectRemove cleanup-failure injection requires a non-root POSIX test user\n";
	}
	else
#endif
	{
		runCase(temporaryRoot / "direct-remove-cleanup-failure", true, true);
	}
	runCase(temporaryRoot / "direct-remove-commit-failure", false, false);
}

} // namespace

void RunBackupServiceTests(
	TestContext& test,
	const filesystem::path& temporaryRoot) {
 for (const string fault : {"deploy", "metadata", "history", "rollback"}) {
  const auto r = temporaryRoot / ("merge-fault-" + fault); const auto backup = r / "backups" / "world"; const auto meta = r / "backups" / "_metadata" / "world";
  Config cfg; cfg.configId=L"merge"; cfg.saveRoot=(r/"saves").wstring(); cfg.backupPath=(r/"backups").wstring(); cfg.worlds={{L"world",L""}};
  HistoryEntry full; full.configId=cfg.configId; full.worldName=L"world"; full.worldPath=(r/"saves"/"world").wstring(); full.backupFile=L"[Full]-base.7z"; full.backupType=L"Full"; full.timestamp_str=L"2024-01-01T00:00:00";
  auto smart=full; smart.backupFile=L"[Smart]-tail.7z"; smart.backupType=L"Smart"; smart.timestamp_str=L"2024-01-01T00:01:00";
  WriteFixture(backup/full.backupFile,"full"); WriteFixture(backup/smart.backupFile,"original");
  FolderRewindFormat::ChangeRecord base; base.archiveFileName=full.backupFile; base.backupType=L"Full"; base.basedOnFullBackup=full.backupFile; base.fullFileList={L"level.dat"};
  auto delta=base; delta.archiveFileName=smart.backupFile; delta.backupType=L"Smart"; delta.previousBackupFileName=full.backupFile;
  FolderRewindMetadataStore::SaveRecord(meta,base); FolderRewindMetadataStore::SaveRecord(meta,delta);
  ExternalToolResolution resolution; resolution.available=true; resolution.executable=L"fake";
  ArchiveRunner runner(resolution,{},[](const ProcessSpec& spec,stop_token){
   if(spec.arguments.front()==L"a") for(const auto& arg:spec.arguments) if(filesystem::path(arg).extension()==L".7z") WriteFixture(arg,"rebuilt");
   ProcessResult result; result.status=ProcessStatus::Succeeded; return result;
  });
  ChainSafeRetention::Request req; req.config=cfg; req.entry=full; req.history={full,smart}; req.backupDirectory=backup; req.metadataDirectory=meta; req.archiveRunner=&runner;
  req.commitHistory=[&](const ChainSafeRetention::HistoryChanges&){return fault!="history" && fault!="rollback";};
  int replacements=0;
  req.replacePrepared=[&](const filesystem::path& from,const filesystem::path& to){
   ++replacements; if(fault=="deploy" || (fault=="rollback" && replacements>1)) return AtomicFileWriter::WriteResult{};
   return AtomicFileWriter::ReplacePreparedFile(from,to);
  };
  if(fault=="metadata") req.beforeMetadataCommit=[] {throw runtime_error("metadata injection");};
  const auto result=ChainSafeRetention::Remove(req);
  test.Expect(result.warning && (fault=="rollback" ? filesystem::exists(result.recoveryPath/"target_backup.7z") : ReadFixture(backup/smart.backupFile)=="original"),
   "failed merge preserves original archive or explicit recovery copy");
  test.Expect(ReadFixture(backup/full.backupFile)=="full", "failed merge preserves deleted checkpoint");
 }

 {
  const auto r=temporaryRoot/"unique-archives"; WriteFixture(r/"saves"/"world"/"level.dat","baseline");
  BackupRequest req; req.config.configId=L"unique"; req.config.saveRoot=(r/"saves").wstring(); req.config.backupPath=(r/"backups").wstring(); req.config.worlds={{L"world",L""}}; req.config.backupMode=2; req.config.maxSmartBackupsPerFull=0; req.config.skipIfUnchanged=false; req.world={L"unique",L"world"}; req.sourcePath=r/"saves"/"world";
  BackupServiceDependencies deps; deps.paths.runtimeRoot=r/"runtime"; deps.addHistory=[](const HistoryEntry&){return true;};
  deps.archiveRunnerFactory=[](const filesystem::path&,const AppPaths&,stop_token token){return MakeFakeArchiveRunner(make_shared<int>(0),token);};
  BackupService service(deps); const auto full=service.Run(req);
  WriteFixture(req.sourcePath/"level.dat","first-change"); const auto one=service.Run(req);
  WriteFixture(req.sourcePath/"level.dat","second-longer-change"); const auto two=service.Run(req);
  FolderRewindFormat::ChangeRecord record;
  test.Expect(IsSuccessful(full.code) && IsSuccessful(one.code) && IsSuccessful(two.code) && one.archivePath!=two.archivePath
   && filesystem::exists(one.archivePath) && FolderRewindMetadataStore::LoadRecord(r/"backups"/"_metadata"/"world",two.archivePath.filename().wstring(),record)
   && record.previousBackupFileName==one.archivePath.filename().wstring(),"rapid Smart checkpoints have unique archives and committed noncyclic predecessors");
  const auto name = FolderRewindFormat::GenerateArchiveFileName(L"Full", L"[world]", L"[same]", L"7z");
  const wstring_view prefix = L"[Full][", suffix = L"]world [same].7z";
  test.Expect(name.starts_with(prefix) && name.ends_with(suffix) && name.size() == prefix.size() + 19 + suffix.size(),
              "ordinary archive names match FolderRewind without a unique suffix");
  const auto metadata = r / "backups" / "_metadata" / "world";
  filesystem::path collision, recordedCollision, concurrentCollision;
  deps.archiveRunnerFactory=[&](const filesystem::path&,const AppPaths&,stop_token token){
   auto fake=MakeFakeArchiveRunner(make_shared<int>(0),token);
   ExternalToolResolution resolution; resolution.available=true; resolution.executable=L"fake";
   return ArchiveRunner(resolution,token,[&,fake](const ProcessSpec& spec,stop_token){
    if(spec.arguments.front()==L"t" && collision.empty()) {
     collision=r/"backups"/"world"/filesystem::path(spec.arguments.back()).filename();
     WriteFixture(collision,"existing-archive");
     recordedCollision = collision.parent_path() / (collision.stem().wstring() + L"-2.7z");
     FolderRewindFormat::ChangeRecord older;
     older.archiveFileName = recordedCollision.filename().wstring();
     older.backupType = L"Full";
     older.basedOnFullBackup = older.archiveFileName;
     test.Expect(FolderRewindMetadataStore::SaveRecord(metadata, older),
                 "fixture records an archive with no local file");
    }
    return fake.Execute(spec.arguments,spec.workingDirectory,spec.useLowPriority);
   });
  };
  req.config.backupMode=1;
  req.comment = L"same-second collision";
  BackupExecutionOptions options;
  std::wstring recordedName;
  options.beforeNewHistoryEntry = [&](const HistoryEntry& entry, const auto&, const auto&) {
   recordedName = entry.backupFile;
   if (concurrentCollision.empty()) {
    concurrentCollision = collision.parent_path() / entry.backupFile;
    WriteFixture(concurrentCollision, "concurrent-archive");
   }
  };
  const auto collided=BackupService(deps).Run(req, {}, options);
  test.Expect(IsSuccessful(collided.code)
   && concurrentCollision.filename().wstring() == collision.stem().wstring() + L"-3.7z"
   && recordedName == collision.stem().wstring() + L"-4.7z" && collided.archivePath.filename() == recordedName
   && ReadFixture(collision)=="existing-archive" && ReadFixture(concurrentCollision)=="concurrent-archive"
   && !filesystem::exists(recordedCollision)
   && FolderRewindMetadataStore::LoadRecord(metadata, recordedCollision.filename().wstring(), record)
   && FolderRewindMetadataStore::LoadRecord(metadata, collided.archivePath.filename().wstring(), record)
   && record.basedOnFullBackup==collided.archivePath.filename().wstring(),
   "archive collisions with existing files and metadata use short suffixes and preserve earlier backups");
  vector<HistoryEntry> tied;
  for(int i=0;i<32;++i) {HistoryEntry e;e.configId=req.config.configId;e.worldName=L"world";e.backupFile=L"[Full]-"+to_wstring(32-i)+L".7z";e.timestamp_str=L"2024-01-01T00:00:00";tied.push_back(e);}
  const auto manifest=FolderRewindHistoryStore::SerializeActiveHistoryManifest(req.config,tied);
  test.Expect(manifest["Entries"][0]["FileName"]=="[Full]-32.7z"
   && manifest["Entries"][31]["FileName"]=="[Full]-1.7z",
   "same-second history serialization preserves committed order independently of archive filenames");
 }

#ifdef _WIN32
 for(const wstring format:{L"7z",L"zip"}) {
  const auto tool=filesystem::path(__FILE__).parent_path().parent_path()/"MineBackup"/"Assets"/"7za.exe";
  const auto r=temporaryRoot/L"真实覆盖 空格"/format; const auto world=r/L"saves"/L"world";
  WriteFixture(world/"level.dat","before"); WriteFixture(world/"deleted.txt","gone"); WriteFixture(world/"session.lock","excluded"); WriteFixture(world/"cache"/"secret.txt","excluded");
  BackupRequest req; req.config.configId=L"real-overwrite"; req.config.saveRoot=(r/"saves").wstring(); req.config.backupPath=(r/"backups").wstring(); req.config.zipPath=tool.wstring(); req.config.zipFormat=format; req.config.zipMethod=format==L"zip"?L"Deflate":L"LZMA2"; req.config.backupMode=3; req.config.skipIfUnchanged=false; req.config.blacklist={L"cache"}; req.config.worlds={{L"world",L""}}; req.world={req.config.configId,L"world"}; req.sourcePath=world;
  BackupServiceDependencies deps; deps.paths.runtimeRoot=r/"runtime"; deps.addHistory=[](const HistoryEntry&){return true;};
  BackupService backup(deps);
  req.config.backupMode=2; req.config.maxSmartBackupsPerFull=0;
  const auto full=backup.Run(req); const auto originalFull=ReadFixture(full.archivePath);
  WriteFixture(world/"level.dat","smart-content"); const auto smart=backup.Run(req);
  const auto originalSmart=ReadFixture(smart.archivePath);
  req.config.backupMode=3;
  const auto before=backup.Run(req); filesystem::remove(world/"deleted.txt"); WriteFixture(world/"level.dat","after"); const auto after=backup.Run(req);
  test.Expect(IsSuccessful(full.code) && IsSuccessful(smart.code)
   && smart.archivePath.filename().wstring().starts_with(L"[Smart]")
   && ReadFixture(full.archivePath)==originalFull && ReadFixture(smart.archivePath)==originalSmart,
   "switching Smart to Overwrite preserves the original chain archives byte for byte");
  const auto runner=ArchiveRunner::Resolve(tool,deps.paths); string error;
  const auto listing=runner.Execute({L"l",L"-slt",after.archivePath.wstring()});
  test.Expect(IsSuccessful(before.code) && IsSuccessful(after.code) && runner.ValidateMembers(after.archivePath,error)
   && listing.standardOutput.find("deleted.txt")==string::npos && listing.standardOutput.find("session.lock")==string::npos && listing.standardOutput.find("secret.txt")==string::npos,
   "real overwrite archives synchronize deletions and exclude mandatory locks and user rules");
  RestoreRequest restore; restore.config=req.config; restore.world=req.world; restore.archive=after.archivePath;
  RestoreServiceDependencies restoreDeps; restoreDeps.paths=deps.paths; RestoreService restoreService(restoreDeps);
  WriteFixture(world/"level.dat","changed");
  test.Expect(restoreService.Run(restore,false).code==OperationCode::Success && ReadFixture(world/"level.dat")=="after", "real overwrite restores level.dat at world root");
  restore.archive=smart.archivePath;
  test.Expect(restoreService.Run(restore,false).code==OperationCode::Success
   && ReadFixture(world/"level.dat")=="smart-content" && ReadFixture(world/"deleted.txt")=="gone"
   && !filesystem::exists(world/"cache"/"secret.txt"),
   "real Smart chain remains restorable after Overwrite creates an independent checkpoint");
  const auto legacy=r/"backups"/"world"/(L"[Overwrite]-legacy."+format);
  runner.Execute({L"a",L"-t"+format,legacy.wstring(),L"-spf",world.wstring()+L"/*"}); restore.archive=legacy;
  WriteFixture(world/"level.dat","keep-original");
  test.Expect(restoreService.Run(restore,false).code==OperationCode::VerificationFailed && ReadFixture(world/"level.dat")=="keep-original" && filesystem::exists(legacy),"legacy absolute-path archive is rejected before world mutation");
 }
#endif

	for (bool realLock : {false, true}) {
#ifndef _WIN32
		if (realLock) continue;
#endif
		const auto r = temporaryRoot / (realLock ? "record-rollback-lock" : "record-rollback-injection");
		BackupRequest req; req.config.configId=L"record-rollback"; req.config.saveRoot=(r/"saves").wstring();
		req.config.backupPath=(r/"backups").wstring(); req.config.worlds={{L"world",L""}};
		req.config.backupMode=1; req.config.skipIfUnchanged=false; req.world={req.config.configId,L"world"}; req.sourcePath=r/"saves/world";
		WriteFixture(req.sourcePath/"level.dat","original");
		BackupServiceDependencies deps; deps.paths.runtimeRoot=r/"runtime"; bool failHistory=false; wstring failedName;
#ifdef _WIN32
		ScopedCleanupHandle recordLock;
#endif
		deps.archiveRunnerFactory=[](const filesystem::path&,const AppPaths&,stop_token token){return MakeFakeArchiveRunner(make_shared<int>(0),token);};
		deps.addHistory=[&](const HistoryEntry& entry){
			if (!failHistory) return true;
			failedName=entry.backupFile;
#ifdef _WIN32
			if(realLock) test.Expect(recordLock.Open(r/"backups/_metadata/world/records"/(failedName+L".json")),"lock new metadata record before rollback");
#endif
			return false;
		};
		deps.deleteMetadataRecord=[&](const filesystem::path& metadata,const wstring& archive){
			return realLock ? FolderRewindMetadataStore::DeleteRecord(metadata,archive) : false;
		};
		BackupService service(deps); const auto original=service.Run(req);
		const auto originalState=ReadFixture(r/"backups/_metadata/world/state.json");
		failHistory=true; WriteFixture(req.sourcePath/"level.dat","changed contents longer"); const auto failed=service.Run(req);
		filesystem::path retained;
		for(const auto& item:filesystem::directory_iterator(r/"backups")) if(item.path().filename().wstring().starts_with(L"MineBackup_Create_")) retained=item.path();
		test.Expect(failed.code==OperationCode::BackupFailed && filesystem::exists(original.archivePath)
			&& ReadFixture(r/"backups/_metadata/world/state.json")==originalState
			&& filesystem::exists(failed.archivePath)
			&& ReadFixture(retained/"metadata-recovery/state.json")==originalState
			&& filesystem::exists(r/"backups/_metadata/world/records"/(failedName+L".json"))
			&& any_of(failed.diagnostics.begin(),failed.diagnostics.end(),[&](const auto& d){return d.eventId=="backup.rollback.incomplete" && d.detail.find(wstring_to_utf8(retained.wstring()))!=string::npos;}),
			"failed record rollback retains old archive, exact old state, new archive and reported recovery copy");
	}

	RunScanReuseContracts(test, temporaryRoot);
	RunCaptureEvidenceContracts(test, temporaryRoot);
	RunOneShotSelectionContracts(test, temporaryRoot);
	const filesystem::path root = temporaryRoot / "backup-service";
	const filesystem::path world = root / "saves" / "world";
	WriteFixture(world / "level.dat", "world-data");

	Config config;
	config.configId = L"config-service-test";
	config.saveRoot = (root / "saves").wstring();
	config.backupPath = (root / "backups").wstring();
	config.zipPath = L"fake-7zz";
	config.zipFormat = L"7z";
	config.backupMode = 1;
	config.skipIfUnchanged = true;
	config.worlds = {{L"world", L"World"}};

	BackupRequest request;
	request.config = config;
	request.world = {config.configId, L"world"};
	request.sourcePath = world;
	request.displayName = L"World";
	request.comment = L"service-test";

	vector<HistoryEntry> history;
	vector<BackupRuntimeEvent> events;
	auto processCount = make_shared<int>(0);
	BackupServiceDependencies dependencies;
	dependencies.paths.runtimeRoot = root / "runtime";
	dependencies.archiveRunnerFactory = [processCount](
		const filesystem::path&,
		const AppPaths&,
		stop_token token) {
		return MakeFakeArchiveRunner(processCount, token);
	};
	dependencies.addHistory = [&](const HistoryEntry& entry) {
		history.push_back(entry);
		return true;
	};
	dependencies.removeHistory = [](const wstring&, const wstring&) { return true; };
	dependencies.eventSink = make_shared<CallbackRuntimeEventSink>([&](const BackupRuntimeEvent& event) {
		events.push_back(event);
	});

	BackupService service(dependencies);
	const BackupResult created = service.Run(request);
	test.Expect(created.code == OperationCode::Success
			&& created.outcome == BackupOutcome::Created,
		"BackupService should create a real archive through its injected process port");
	test.Expect(filesystem::is_regular_file(created.archivePath),
		"BackupService should return the committed archive path");
	test.Expect(created.historyEntry.has_value() && history.size() == 1,
		"BackupService should commit and return the same history entry");
	const auto* backupStarted = FindLastEvent(events, "backup_started");
	const auto* backupSucceeded = FindLastEvent(events, "backup_success");
	test.Expect(backupStarted && backupSucceeded
			&& EventField(*backupSucceeded, "world") == "world"
			&& !EventField(*backupSucceeded, "file").empty(),
		"BackupService should emit the companion-mod backup lifecycle");

	const BackupResult unchanged = service.Run(request);
	test.Expect(unchanged.code == OperationCode::NoChanges
			&& unchanged.outcome == BackupOutcome::NoChanges,
		"BackupService should preserve the no-change outcome");
	test.Expect(*processCount == 1 && history.size() == 1,
		"No-change backup should not create a new archive or history entry");
	const auto* noChanges = FindLastEvent(events, "command_completed");
	test.Expect(noChanges
			&& EventField(*noChanges, "command") == "BACKUP"
			&& EventField(*noChanges, "result") == "no_changes",
		"No-change backup should emit a terminal event that releases hot-backup state");

	auto runArchiveHealthCase = [&](const char* name, size_t archiveSize, bool createArchive) {
		const filesystem::path caseRoot = temporaryRoot / (string("backup-archive-health-") + name);
		const filesystem::path caseWorld = caseRoot / "saves" / "world";
		WriteFixture(caseWorld / "level.dat", "archive-health-world-data");
		Config caseConfig = config;
		caseConfig.configId = L"config-archive-health";
		caseConfig.saveRoot = (caseRoot / "saves").wstring();
		caseConfig.backupPath = (caseRoot / "backups").wstring();
		caseConfig.skipIfUnchanged = false;
		BackupRequest caseRequest = request;
		caseRequest.config = caseConfig;
		caseRequest.world = {caseConfig.configId, L"world"};
		caseRequest.sourcePath = caseWorld;

		BackupServiceDependencies caseDependencies = dependencies;
		caseDependencies.paths.runtimeRoot = caseRoot / "runtime";
		caseDependencies.archiveRunnerFactory = [processCount, archiveSize, createArchive](
			const filesystem::path&,
			const AppPaths&,
			stop_token token) {
			return MakeFakeArchiveRunner(processCount, token, archiveSize, createArchive);
		};
		return BackupService(std::move(caseDependencies)).Run(caseRequest);
	};

	events.clear();
	const BackupResult smallArchive = runArchiveHealthCase("small", 1, true);
	test.Expect(smallArchive.code == OperationCode::Success
			&& smallArchive.outcome == BackupOutcome::Created
			&& filesystem::file_size(smallArchive.archivePath) == 1
			&& FindLastEvent(events, "backup_warning") == nullptr,
		"A valid non-empty small archive must not fail or warn the backup operation");
	const BackupResult missingArchive = runArchiveHealthCase("missing", 0, false);
	test.Expect(missingArchive.code == OperationCode::BackupFailed
			&& missingArchive.outcome == BackupOutcome::Failed
			&& any_of(missingArchive.diagnostics.begin(), missingArchive.diagnostics.end(),
				[](const Diagnostic& diagnostic) {
					return diagnostic.eventId == "backup.archive.missing";
				}),
		"A successful archive command without an archive must be reported as missing");
	const BackupResult emptyArchive = runArchiveHealthCase("empty", 0, true);
	test.Expect(emptyArchive.code == OperationCode::BackupFailed
			&& emptyArchive.outcome == BackupOutcome::Failed
			&& any_of(emptyArchive.diagnostics.begin(), emptyArchive.diagnostics.end(),
				[](const Diagnostic& diagnostic) {
					return diagnostic.eventId == "backup.archive.empty";
				}),
		"A zero-byte archive must be reported as empty");

	WriteFixture(world / "level.dat", "changed-world-data");
	BackupServiceDependencies unavailableDependencies = dependencies;
	unavailableDependencies.archiveRunnerFactory = [](
		const filesystem::path&,
		const AppPaths&,
		stop_token token) {
		ExternalToolResolution resolution;
		resolution.diagnostic = L"No supported 7zz executable was found.";
		return ArchiveRunner(std::move(resolution), token);
	};
	const BackupResult unavailable = BackupService(unavailableDependencies).Run(request);
	test.Expect(unavailable.code == OperationCode::ToolUnavailable
			&& unavailable.outcome == BackupOutcome::Failed
			&& any_of(unavailable.diagnostics.begin(), unavailable.diagnostics.end(),
				[](const Diagnostic& diagnostic) {
					return diagnostic.eventId == "backup.tool.unavailable";
				}),
		"BackupService should report a deterministic tool-unavailable contract through its injected archive port");

	events.clear();
	bool successPublishedBeforeCloud = false;
	dependencies.cloudPost = make_shared<CallbackCloudPostHook>([&](const BackupRequest&, const HistoryEntry&, stop_token) {
		successPublishedBeforeCloud = FindLastEvent(events, "backup_success") != nullptr;
		CloudPostResult result;
		result.status = CloudPostStatus::Failed;
		result.diagnostics.push_back({
			"cloud.upload.failed", DiagnosticSeverity::Error, "fixture"});
		return result;
	});
	BackupService cloudFailureService(dependencies);
	const BackupResult partial = cloudFailureService.Run(request);
	test.Expect(partial.code == OperationCode::PartialSuccess
			&& partial.outcome == BackupOutcome::Created
			&& filesystem::exists(partial.archivePath),
		"Cloud failure should preserve the local backup and return partial success");
	test.Expect(successPublishedBeforeCloud,
		"Hot-backup success should release companion auto-save before cloud post-processing");

	stop_source cancelled;
	cancelled.request_stop();
	const BackupResult cancelledResult = service.Run(request, cancelled.get_token());
	test.Expect(cancelledResult.code == OperationCode::Cancelled
			&& cancelledResult.outcome == BackupOutcome::Rejected,
		"BackupService should honor the explicit stop token before doing work");
	test.Expect(FindLastEvent(events, "backup_failed") != nullptr,
		"Rejected backup should emit the companion-mod failure terminal event");

	request.config.cloudSyncEnabled = true;
	NetworkDisabledCloudPostHook networkDisabledCloud;
	const CloudPostResult skippedCloud = networkDisabledCloud.Run(
		request, history.front(), {});
	test.Expect(skippedCloud.status == CloudPostStatus::Skipped
			&& !skippedCloud.diagnostics.empty()
			&& skippedCloud.diagnostics.front().eventId == "cloud.network_disabled",
		"NetworkDisabled cloud adapter should skip with a stable diagnostic");

	NetworkDisabledKnotLinkBridge networkDisabledKnotLink;
	const HotBackupPreparation degraded = networkDisabledKnotLink.Prepare(request, {});
	test.Expect(degraded.status == HotBackupStatus::Degraded
			&& !degraded.diagnostics.empty()
			&& degraded.diagnostics.front().eventId == "knotlink.network_disabled",
		"NetworkDisabled KnotLink adapter should preserve the live-file fallback");

	WriteFixture(world / "level.dat", "locked-world-fallback-data");
	request.config.cloudSyncEnabled = false;
	bool hotBackupAttempted = false;
	dependencies.isFileLocked = [](const filesystem::path&) { return true; };
	dependencies.hotBackup = make_shared<CallbackHotBackupBridge>(
		[&](const BackupRequest&, stop_token) {
			hotBackupAttempted = true;
			HotBackupPreparation preparation;
			preparation.status = HotBackupStatus::Degraded;
			preparation.diagnostics.push_back({
				"knotlink.hot_backup.timeout", DiagnosticSeverity::Warning,
				"fixture"});
			return preparation;
		});
	dependencies.cloudPost = make_shared<NoopCloudPostHook>();
	const BackupResult fallback = BackupService(dependencies).Run(request);
	test.Expect(hotBackupAttempted
			&& fallback.code == OperationCode::Success
			&& fallback.outcome == BackupOutcome::Created
			&& any_of(fallback.diagnostics.begin(), fallback.diagnostics.end(),
				[](const Diagnostic& diagnostic) {
					return diagnostic.eventId == "knotlink.hot_backup.timeout"
						&& diagnostic.severity == DiagnosticSeverity::Warning;
				}),
		"A timed-out hot-backup handshake should warn and continue with the live-file fallback");

	const filesystem::path cloudRoot = temporaryRoot / "runtime-cloud-post";
	Config cloudConfig = config;
	cloudConfig.cloudSyncEnabled = true;
	cloudConfig.cloudSyncMode = static_cast<int>(CloudSyncMode::HistoryAndBackups);
	cloudConfig.rcloneRemotePath = L"fixture:minebackup";
	cloudConfig.backupPath = (cloudRoot / "backups").wstring();
	map<int, Config> cloudConfigs{{1, cloudConfig}};
	FolderRewindFormat::StoragePaths cloudStorage;
	test.Expect(FolderRewindFormat::TryResolveStoragePaths(
		cloudConfig.backupPath, L"world", world.wstring(), cloudStorage),
		"Cloud post fixture should resolve FolderRewind paths");
	HistoryEntry cloudEntry = history.front();
	cloudEntry.configId = cloudConfig.configId;
	cloudEntry.worldName = cloudStorage.folderName;
	cloudEntry.worldPath = world.wstring();
	cloudEntry.backupFile = L"fixture.7z";
	WriteFixture(cloudStorage.backupSubDir / cloudEntry.backupFile, "archive");
	WriteFixture(cloudStorage.statePath, "{}");
	WriteFixture(cloudStorage.recordsDir / (cloudEntry.backupFile + L".json"), "{}");
	HistoryRepository cloudHistory;
	FolderRewindHistoryStore::HistoryByConfigId initialHistory;
	initialHistory[cloudConfig.configId].push_back(cloudEntry);
	test.Expect(cloudHistory.ReplaceAll(
		std::move(initialHistory), cloudRoot / "history.json", cloudConfigs, true),
		"Cloud post fixture history should persist");

	auto copyCount = make_shared<int>(0);
	vector<pair<wstring, string>> cloudUploads;
	SynchronousRcloneCloudPostHook cloudHook(
		AppPaths{
			.configRoot = cloudRoot,
			.dataRoot = cloudRoot,
			.runtimeRoot = cloudRoot / "runtime"},
		cloudHistory,
		[cloudConfigs] { return cloudConfigs; },
		[copyCount, &cloudUploads](const ProcessSpec& spec, stop_token) {
			++*copyCount;
			if (spec.arguments.size() >= 3) {
				cloudUploads.emplace_back(
					spec.arguments[2], ReadFixture(filesystem::path(spec.arguments[1])));
			}
			ProcessResult process;
			process.status = ProcessStatus::Succeeded;
			process.exitCode = 0;
			return process;
		},
		[](const filesystem::path&, const AppPaths&, stop_token) {
			ExternalToolResolution resolution;
			resolution.available = true;
			resolution.executable = L"fake-rclone";
			resolution.source = ExternalToolSource::Managed;
			return resolution;
		});
	BackupRequest cloudRequest = request;
	cloudRequest.config = cloudConfig;
	cloudRequest.world.configId = cloudConfig.configId;
	const CloudPostResult uploaded = cloudHook.Run(cloudRequest, cloudEntry, {});
	test.Expect(uploaded.status == CloudPostStatus::Succeeded && *copyCount == 5,
		"Synchronous cloud hook should wait for archive, metadata, history, and manifest uploads");
	const auto cloudEntries = cloudHistory.EntriesForConfig(cloudConfig.configId);
	test.Expect(cloudEntries->size() == 1
			&& cloudEntries->front().isCloudArchived
			&& !cloudEntries->front().cloudArchiveRemotePath.empty(),
		"Synchronous cloud hook should atomically commit cloud history state");
	auto uploadedHistory = find_if(cloudUploads.begin(), cloudUploads.end(),
		[](const auto& upload) {
			return upload.first.find(L"history.json") != wstring::npos
				&& upload.first.find(L"active-history.json") == wstring::npos;
		});
	test.Expect(uploadedHistory != cloudUploads.end()
			&& uploadedHistory->second.find("\"IsCloudArchived\": true") != string::npos,
		"Cloud history upload should include the local cloud state committed by the same backup");

    // Two portable runtimes share only an isolated simulated remote.
    map<wstring, string> remoteObjects;
    auto executeCloud = [&](const ProcessSpec& spec, stop_token) {
        ProcessResult result;
        const auto& from = spec.arguments.at(1);
        const auto& to = spec.arguments.at(2);
        if (from.starts_with(L"fixture:")) {
            auto object = remoteObjects.find(from);
            if (object == remoteObjects.end()) { result.exitCode = 4; return result; }
            WriteFixture(filesystem::path(to), object->second);
        } else remoteObjects[to] = ReadFixture(filesystem::path(from));
        result.status = ProcessStatus::Succeeded; result.exitCode = 0;
        return result;
    };
    auto tool = [](const filesystem::path&, const AppPaths&, stop_token) {
        ExternalToolResolution result; result.available = true; result.executable = L"fake-rclone"; return result;
    };
    auto remoteHistory = FolderRewindFormat::BuildGlobalHistoryRemotePath(cloudConfig);
    auto other = cloudEntry;
    other.configId = L"another-project";
    remoteObjects[remoteHistory] = nlohmann::json::array({FolderRewindHistoryStore::SerializeHistoryItem(Config{}, other)}).dump();
    SynchronousRcloneCloudPostHook sender(AppPaths{.dataRoot=cloudRoot,.runtimeRoot=cloudRoot/"runtime"},
        cloudHistory, [cloudConfigs] { return cloudConfigs; }, executeCloud, tool);
    auto manualConfig = cloudConfig;
    manualConfig.cloudSyncMode = static_cast<int>(CloudSyncMode::HistoryOnly);
    auto published = sender.UploadEntry(manualConfig, cloudEntry, {});
    test.Expect(published.success && published.metadataComplete && published.indexPublished && remoteObjects[remoteHistory].find("another-project") != string::npos,
        "Manual upload publishes the selected archive and preserves unrelated remote history");
    const auto receiverRoot = cloudRoot/"receiving-device";
    HistoryRepository receivingHistory;
    SynchronousRcloneCloudPostHook receiver(AppPaths{.dataRoot=receiverRoot,.runtimeRoot=receiverRoot/"runtime"},
        receivingHistory, [cloudConfigs] { return cloudConfigs; }, executeCloud, tool);
    const auto pulled = receiver.PullHistory(cloudConfig, {});
    test.Expect(pulled.success && pulled.importedHistoryCount == 1 && receiver.PullHistory(cloudConfig, {}).duplicateHistoryCount == 1,
        "History-only pull imports once and reports a duplicate on repeat");

	cloudUploads.clear();
	Config noRemoteHistoryConfig = cloudConfig;
	noRemoteHistoryConfig.cloudSyncHistoryAfterUpload = false;
	const filesystem::path noRemoteHistoryRoot = cloudRoot / "no-history";
	HistoryEntry noRemoteHistoryEntry = cloudEntry;
	noRemoteHistoryEntry.isCloudArchived = false;
	HistoryRepository noRemoteHistory;
	FolderRewindHistoryStore::HistoryByConfigId noRemoteInitialHistory;
	noRemoteInitialHistory[noRemoteHistoryConfig.configId].push_back(noRemoteHistoryEntry);
	test.Expect(noRemoteHistory.ReplaceAll(
		std::move(noRemoteInitialHistory),
		noRemoteHistoryRoot / "history.json",
		map<int, Config>{{1, noRemoteHistoryConfig}},
		true),
		"Cloud history switch-off fixture should persist local history");
	SynchronousRcloneCloudPostHook noRemoteHistoryHook(
		AppPaths{
			.configRoot = noRemoteHistoryRoot,
			.dataRoot = noRemoteHistoryRoot,
			.runtimeRoot = noRemoteHistoryRoot / "runtime"},
		noRemoteHistory,
		[noRemoteHistoryConfig] {
			return map<int, Config>{{1, noRemoteHistoryConfig}};
		},
		[&cloudUploads](const ProcessSpec& spec, stop_token) {
			if (spec.arguments.size() >= 3) {
				cloudUploads.emplace_back(
					spec.arguments[2], ReadFixture(filesystem::path(spec.arguments[1])));
			}
			ProcessResult process;
			process.status = ProcessStatus::Succeeded;
			return process;
		},
		[](const filesystem::path&, const AppPaths&, stop_token) {
			ExternalToolResolution resolution;
			resolution.available = true;
			resolution.executable = L"fake-rclone";
			return resolution;
		});
	BackupRequest noRemoteHistoryRequest = cloudRequest;
	noRemoteHistoryRequest.config = noRemoteHistoryConfig;
	noRemoteHistoryRequest.world.configId = noRemoteHistoryConfig.configId;
	const CloudPostResult noRemoteHistoryResult = noRemoteHistoryHook.Run(
		noRemoteHistoryRequest, noRemoteHistoryEntry, {});
	const bool uploadedGlobalHistory = any_of(
		cloudUploads.begin(), cloudUploads.end(), [](const auto& upload) {
			return upload.first.find(L"history.json") != wstring::npos;
		});
	const auto noRemoteEntries = noRemoteHistory.EntriesForConfig(
		noRemoteHistoryConfig.configId);
	test.Expect(noRemoteHistoryResult.status == CloudPostStatus::Succeeded
			&& cloudUploads.size() == 3
			&& !uploadedGlobalHistory
			&& noRemoteEntries->size() == 1
			&& noRemoteEntries->front().isCloudArchived,
		"cloudSyncHistoryAfterUpload=false should skip remote history while committing local state");

	const filesystem::path cloudFailureRoot = cloudRoot / "history-upload-failure";
	HistoryRepository cloudFailureHistory;
	FolderRewindHistoryStore::HistoryByConfigId failureInitialHistory;
	failureInitialHistory[cloudConfig.configId].push_back(cloudEntry);
	test.Expect(cloudFailureHistory.ReplaceAll(
		std::move(failureInitialHistory),
		cloudFailureRoot / "history.json",
		cloudConfigs,
		true),
		"Cloud history failure fixture should persist local history");
	bool historyUploadAttempted = false;
	SynchronousRcloneCloudPostHook cloudFailureHook(
		AppPaths{
			.configRoot = cloudFailureRoot,
			.dataRoot = cloudFailureRoot,
			.runtimeRoot = cloudFailureRoot / "runtime"},
		cloudFailureHistory,
		[cloudConfigs] { return cloudConfigs; },
		[&historyUploadAttempted](const ProcessSpec& spec, stop_token) {
			ProcessResult process;
			if (spec.arguments.size() >= 3
				&& spec.arguments[2].find(L"history.json") != wstring::npos
				&& spec.arguments[2].find(L"active-history.json") == wstring::npos) {
				historyUploadAttempted = true;
				process.status = ProcessStatus::ExitedWithError;
				process.exitCode = 17;
				process.error = L"fixture history upload failure";
				return process;
			}
			process.status = ProcessStatus::Succeeded;
			process.exitCode = 0;
			return process;
		},
		[](const filesystem::path&, const AppPaths&, stop_token) {
			ExternalToolResolution resolution;
			resolution.available = true;
			resolution.executable = L"fake-rclone";
			return resolution;
		});
	const CloudPostResult cloudFailure = cloudFailureHook.Run(
		cloudRequest, cloudEntry, {});
	const auto failureEntries = cloudFailureHistory.EntriesForConfig(cloudConfig.configId);
	test.Expect(cloudFailure.status == CloudPostStatus::Failed
			&& historyUploadAttempted
			&& failureEntries->size() == 1
			&& failureEntries->front().isCloudArchived,
		"Remote history failure should preserve committed local cloud state and report failure");

	const filesystem::path retentionRoot = temporaryRoot / "runtime-retention";
	Config retentionConfig = config;
	retentionConfig.backupPath = (retentionRoot / "backups").wstring();
	retentionConfig.keepCount = 1;
	retentionConfig.backupMode = 1;
	map<int, Config> retentionConfigs{{1, retentionConfig}};
	FolderRewindFormat::StoragePaths retentionStorage;
	test.Expect(FolderRewindFormat::TryResolveStoragePaths(
		retentionConfig.backupPath, L"world", world.wstring(), retentionStorage),
		"Retention fixture should resolve FolderRewind paths");
	const filesystem::path oldArchive = retentionStorage.backupSubDir / L"old.7z";
	const filesystem::path newArchive = retentionStorage.backupSubDir / L"new.7z";
	WriteFixture(oldArchive, "old");
	WriteFixture(newArchive, "new");
	filesystem::last_write_time(
		oldArchive, filesystem::file_time_type::clock::now() - chrono::hours(1));
	HistoryEntry oldEntry = cloudEntry;
	oldEntry.configId = retentionConfig.configId;
	oldEntry.worldName = retentionStorage.folderName;
	oldEntry.worldPath = world.wstring();
	oldEntry.backupFile = L"old.7z";
	HistoryEntry newEntry = oldEntry;
	newEntry.backupFile = L"new.7z";
	HistoryRepository retentionHistory;
	FolderRewindHistoryStore::HistoryByConfigId retentionItems;
	retentionItems[retentionConfig.configId] = {oldEntry, newEntry};
	const filesystem::path retentionHistoryFile = retentionRoot / "history.json";
	test.Expect(retentionHistory.ReplaceAll(
		std::move(retentionItems), retentionHistoryFile, retentionConfigs, true),
		"Retention fixture history should persist");
    auto retentionTool = [](const auto&, const AppPaths&, stop_token) {
        ExternalToolResolution tool; tool.available=true; tool.executable=L"fixture-7z"; return tool;
    };
    auto retentionProcess = [](const ProcessSpec& spec,stop_token) {
        ProcessResult r; r.status=ProcessStatus::Succeeded;
        if (spec.arguments.front()==L"l") r.standardOutput="----------\n"+FileListingEntry("level.dat",3);
        return r;
    };
    for (const auto& entry:{oldEntry,newEntry}) {
        FolderRewindFormat::ChangeRecord record;
        record.backupType=L"Full"; record.archiveFileName=entry.backupFile;
        test.Expect(FolderRewindMetadataStore::SaveRecord(retentionStorage.metadataDir,record),"Retention fixture record persists");
    }
	RuntimeRetentionService retention(
		retentionHistory, retentionHistoryFile, retentionConfigs, {},retentionProcess,retentionTool);
	BackupRequest retentionRequest = request;
	retentionRequest.config = retentionConfig;
	retentionRequest.world.configId = retentionConfig.configId;
    WriteFixture(retentionStorage.backupSubDir / "README.md", "not a backup");
    WriteFixture(retentionStorage.backupSubDir / "orphan.7z", "not managed");
	retention.Enforce(retentionRequest, newEntry);
    retention.Enforce(retentionRequest, newEntry);
	test.Expect(!filesystem::exists(oldArchive) && filesystem::exists(newArchive)
			&& retentionHistory.EntriesForConfig(retentionConfig.configId)->size() == 1,
		("Runtime retention removes the oldest verified archive: "+retention.Status(retentionConfig.configId,{}).dump()).c_str());
	RunDirectRemoveTransactionTests(test, temporaryRoot / "direct-remove-transactions");

    for (const string scenario : {"mods", "arbitrary", "important", "history-failed"}) {
        const auto root = temporaryRoot / ("aux-" + scenario);
        Config cfg = retentionConfig; cfg.configId = L"auxiliary-" + root.filename().wstring();
        cfg.backupPath = (root / "backups").wstring(); cfg.backupMode = 3;
        cfg.skipIfUnchanged = true; // Auxiliary backups retain their existing always-Full behavior.
        const auto source = root / "outside" / (scenario == "mods" ? "mods" : "custom folder");
        WriteFixture(source / "payload.dat", "auxiliary payload");
        BackupRequest req; req.config = cfg; req.world = {cfg.configId, source.filename().wstring()};
        req.sourcePath = source; req.auxiliarySource = true;
        map<int,Config> configs{{5,cfg},{1,config}}; // UI could select another configuration.
        HistoryRepository history; AppPaths app; app.runtimeRoot = root / "runtime";
        const auto historyFile = root / "history.json";
        BackupServiceDependencies deps; deps.paths = app;
        deps.archiveRunnerFactory = [](const auto&,const auto&,stop_token token) {
            return MakeFakeArchiveRunner(make_shared<int>(0), token);
        };
        bool failHistory = false; int retentionCalls = 0;
        deps.addHistory = [&](const HistoryEntry& entry) {
            if (failHistory) return false;
            const auto result = history.Mutate(cfg.configId, historyFile, configs, true,
                [&](auto& entries){entries.push_back(entry);return true;});
            return result.changed && result.persisted;
        };
        deps.enforceRetention = [&](const BackupRequest& request, const HistoryEntry& entry, stop_token token) {
            ++retentionCalls;
            RuntimeRetentionService(history, historyFile, configs, app,retentionProcess,retentionTool).Request(request, entry);
        };
        BackupService service(deps);
        const auto first = service.Run(req);
        test.Expect(first.historyEntry && first.historyEntry->backupType == L"Full", "Auxiliary mode remains Full even with world Overwrite configured");
        if (!first.historyEntry) continue;
        const auto old = *first.historyEntry;
        filesystem::last_write_time(first.archivePath, filesystem::file_time_type::clock::now() - chrono::hours(1));
        if (scenario == "important") history.Mutate(cfg.configId, historyFile, configs, true,
            [](auto& entries){entries.front().isImportant = true;return true;});
        auto unrelated = old; unrelated.worldPath = (root / "another-source").wstring(); unrelated.worldName=L"other-source"; unrelated.backupFile = L"unrelated.7z";
        history.Mutate(cfg.configId, historyFile, configs, true,
            [&](auto& entries){entries.push_back(unrelated);return true;});
        WriteFixture(first.archivePath.parent_path() / unrelated.backupFile, "other source");
        failHistory = scenario == "history-failed";
        FolderRewindFormat::StoragePaths auxiliaryStorage;
        FolderRewindFormat::TryResolveStoragePaths(cfg.backupPath, old.worldName, old.worldPath, auxiliaryStorage);
        const auto statePath = auxiliaryStorage.metadataDir / "state.json";
        const auto oldState = ReadFixture(statePath);
        const auto second = service.Run(req);
        RuntimeRetentionService(history,historyFile,configs,app,retentionProcess,retentionTool).Pump();
        test.Expect(!history.EntriesForConfig(config.configId)->size(), "Auxiliary backup history belongs to its config ID rather than UI selection");
        test.Expect(ReadFixture(first.archivePath.parent_path() / unrelated.backupFile) == "other source", "Auxiliary retention never deletes another recorded source");
        if (failHistory) {
            test.Expect(!IsSuccessful(second.code) && retentionCalls == 1 && filesystem::exists(first.archivePath)
                && history.EntriesForConfig(cfg.configId)->size() == 2 && ReadFixture(statePath) == oldState,
                "Auxiliary history commit failure restores state and never runs retention");
        } else {
            const bool important = scenario == "important";
            test.Expect(second.historyEntry && second.archivePath != first.archivePath && filesystem::exists(second.archivePath)
                && filesystem::exists(first.archivePath) == important
                && history.EntriesForConfig(cfg.configId)->size() == (important ? 3 : 2),
                ("Auxiliary retention: " + scenario + " " + RuntimeRetentionService(history,historyFile,configs,app).Status(cfg.configId,{}).dump()).c_str());
        }
        auto alias = old; alias.worldPath = (source / ".").wstring();
        test.Expect(ChainSafeRetention::SameAuxiliarySource(cfg, old, alias), "Auxiliary source paths are canonicalized");
        alias.worldPath.clear();
        test.Expect(!ChainSafeRetention::SameAuxiliarySource(cfg, old, alias)
            && !ChainSafeRetention::SameAuxiliarySource(cfg, old, unrelated), "Unknown and different auxiliary source identities remain protected");
        ChainSafeRetention::HistoryChanges changes; changes.auxiliarySource = true; changes.deletions = {old};
        vector<HistoryEntry> latest{old}; latest.front().isImportant = true;
        test.Expect(!ChainSafeRetention::ApplyHistoryChanges(cfg, latest, changes), "Concurrent important flag conflicts also protect auxiliary backups");
        ChainSafeRetention::HistoryChanges rename; rename.auxiliarySource = true;
        rename.renames.push_back({old, L"[Full] renamed.7z", L"Full"});
        test.Expect(!ChainSafeRetention::ApplyHistoryChanges(cfg, latest, rename),
            "Concurrent important flag conflicts protect renamed compaction targets too");
        test.Expect(latest.front().backupFile == old.backupFile && latest.front().isImportant,
            "Rejected compaction preserves the pinned exact filename and importance");
    }


    for (const string scenario : {"plain", "unrelated", "important", "referenced", "missing-record", "history-named"}) {
        const auto root = temporaryRoot / ("overwrite-retention-" + scenario);
        Config cfg = retentionConfig; cfg.backupPath = (root / "backups").wstring(); cfg.backupMode = 3;
        FolderRewindFormat::StoragePaths paths;
        FolderRewindFormat::TryResolveStoragePaths(cfg.backupPath, L"world", world.wstring(), paths);
        auto old = oldEntry; old.backupFile = L"[Overwrite]-old.7z"; old.backupType = L"Overwrite";
        old.isImportant = scenario == "important";
        auto latest = old; latest.backupFile = L"[Overwrite]-latest.7z"; latest.isImportant = false;
        WriteFixture(paths.backupSubDir / old.backupFile, "old payload");
        WriteFixture(paths.backupSubDir / latest.backupFile, "latest payload");
        filesystem::last_write_time(paths.backupSubDir / old.backupFile, filesystem::file_time_type::clock::now() - chrono::hours(1));
        vector<HistoryEntry> entries{old, latest};
        for (const auto& entry : entries) {
            FolderRewindFormat::ChangeRecord record; record.archiveFileName = entry.backupFile; record.backupType = L"Overwrite";
            test.Expect(FolderRewindMetadataStore::SaveRecord(paths.metadataDir, record), "Overwrite retention records persist");
        }
        if (scenario == "unrelated") {
            WriteFixture(paths.backupSubDir / "README.md", "explanation");
            WriteFixture(paths.backupSubDir / "random.zip", "unmanaged archive");
        }
        if (scenario == "referenced" || scenario == "missing-record" || scenario == "history-named") {
            auto smart = old; smart.backupFile = scenario == "history-named" ? L"legacy.zip" : L"[Smart]-dependent.7z";
            smart.backupType = L"Smart"; smart.isImportant = false; entries.push_back(smart);
            WriteFixture(paths.backupSubDir / smart.backupFile, "dependent");
            if (scenario == "referenced") {
                FolderRewindFormat::ChangeRecord record; record.archiveFileName = smart.backupFile;
                record.backupType = L"Smart"; record.previousBackupFileName = old.backupFile;
                test.Expect(FolderRewindMetadataStore::SaveRecord(paths.metadataDir, record), "Reference record persists");
            }
        }
        HistoryRepository repository; map<int,Config> configs{{1,cfg}};
        test.Expect(repository.ReplaceAll({{cfg.configId,entries}}, root / "history.json", configs, true), "Overwrite history persists");
        BackupRequest req; req.config = cfg;
        AppPaths appPaths; appPaths.runtimeRoot = root / "runtime";
        RuntimeRetentionService service(repository, root / "history.json", configs, appPaths,retentionProcess,retentionTool);
        service.Enforce(req, latest);
        const bool preserved = scenario != "plain" && scenario != "unrelated";
        test.Expect(filesystem::exists(paths.backupSubDir / old.backupFile) == preserved
            && ReadFixture(paths.backupSubDir / latest.backupFile) == "latest payload"
            && repository.EntriesForConfig(cfg.configId)->size() == entries.size() - (preserved ? 0 : 1),
            ("Overwrite retention: "+scenario+" "+service.Status(cfg.configId,{}).dump()).c_str());
        if (preserved) test.Expect(ReadFixture(paths.backupSubDir / old.backupFile) == "old payload", "Preserved archive bytes are unchanged");
        if (scenario == "unrelated") test.Expect(ReadFixture(paths.backupSubDir / "README.md") == "explanation"
            && ReadFixture(paths.backupSubDir / "random.zip") == "unmanaged archive", "Unrelated files remain untouched");
    }


	auto runSmartRetention = [&](const filesystem::path& chainRoot,
		bool importantTail, bool failMerge, bool cancelMerge, const string& message, bool includePartial = false) {
		Config chainConfig = retentionConfig;
		chainConfig.configId = L"chain-" + chainRoot.filename().wstring();
		chainConfig.backupPath = (chainRoot / "backups").wstring();
		chainConfig.backupMode = 2;
		chainConfig.keepCount = 1;
		map<int, Config> chainConfigs{{1, chainConfig}};
		FolderRewindFormat::StoragePaths chainStorage;
		FolderRewindFormat::TryResolveStoragePaths(
			chainConfig.backupPath, L"world", world.wstring(), chainStorage);
		const wstring fullFile = L"[Full]-Chain.7z";
		const wstring smartOneFile = L"[Smart]-Chain-1.7z";
		const wstring smartTwoFile = L"[Smart]-Chain-2.7z";
		WriteFixture(chainStorage.backupSubDir / fullFile, "full");
		WriteFixture(chainStorage.backupSubDir / smartOneFile, "smart-one");
		WriteFixture(chainStorage.backupSubDir / smartTwoFile, "smart-two");
		HistoryEntry full = oldEntry;
		full.configId = chainConfig.configId;
		full.worldName = chainStorage.folderName;
		full.backupFile = fullFile;
		full.backupType = L"Full";
		full.timestamp_str = L"2024-01-01T00:00:00";
		HistoryEntry smartOne = full;
		smartOne.backupFile = smartOneFile;
		smartOne.backupType = L"Smart";
		smartOne.timestamp_str = L"2024-01-01T00:01:00";
		HistoryEntry smartTwo = smartOne;
		smartTwo.backupFile = smartTwoFile;
		smartTwo.timestamp_str = L"2024-01-01T00:02:00";
		smartTwo.isImportant = importantTail;
		FolderRewindFormat::MetadataState chainState;
		chainState.lastBackupFileName = smartTwoFile;
		chainState.basedOnFullBackup = fullFile;
		test.Expect(FolderRewindMetadataStore::SaveState(
			chainStorage.metadataDir, chainState),
			"Smart retention fixture should write metadata state");
		FolderRewindFormat::ChangeRecord fullRecord;
		fullRecord.archiveFileName = fullFile;
		fullRecord.backupType = L"Full";
		fullRecord.basedOnFullBackup = fullFile;
		fullRecord.fullFileList = {L"level.dat"};
		FolderRewindFormat::ChangeRecord oneRecord;
		oneRecord.archiveFileName = smartOneFile;
		oneRecord.backupType = L"Smart";
		oneRecord.previousBackupFileName = fullFile;
		oneRecord.basedOnFullBackup = fullFile;
		oneRecord.addedFiles = {L"one.dat"};
		FolderRewindFormat::ChangeRecord twoRecord;
		twoRecord.archiveFileName = smartTwoFile;
		twoRecord.backupType = L"Smart";
		twoRecord.previousBackupFileName = smartOneFile;
		twoRecord.basedOnFullBackup = fullFile;
		twoRecord.addedFiles = {L"two.dat"};
		test.Expect(FolderRewindMetadataStore::SaveRecord(chainStorage.metadataDir, fullRecord)
			&& FolderRewindMetadataStore::SaveRecord(chainStorage.metadataDir, oneRecord)
			&& FolderRewindMetadataStore::SaveRecord(chainStorage.metadataDir, twoRecord),
			"Smart retention fixture should write a complete metadata chain");
		HistoryRepository chainHistory;
		FolderRewindHistoryStore::HistoryByConfigId chainItems;
		chainItems[chainConfig.configId] = {full, smartOne, smartTwo};
		HistoryEntry partial = full;
		if (includePartial) {
			partial.backupFile = L"[Partial]-island.7z"; partial.backupType = L"Partial"; partial.isPartialBackup = true;
			partial.timestamp_str = L"2024-01-01T00:00:30";
			WriteFixture(chainStorage.backupSubDir / partial.backupFile, "partial island");
			FolderRewindFormat::ChangeRecord partialRecord;
			partialRecord.archiveFileName = partial.backupFile; partialRecord.backupType = L"Partial";
			partialRecord.fullFileList = {L"island.dat"}; partialRecord.addedFiles = partialRecord.fullFileList;
			test.Expect(FolderRewindMetadataStore::SaveRecord(chainStorage.metadataDir, partialRecord), "Partial retention fixture writes standalone metadata");
			chainItems[chainConfig.configId].push_back(partial);
		}
		const auto chainHistoryFile = chainRoot / "history.json";
		test.Expect(chainHistory.ReplaceAll(
			std::move(chainItems), chainHistoryFile, chainConfigs, true),
			"Smart retention fixture history should persist");
		AppPaths chainPaths;
		chainPaths.runtimeRoot = chainRoot / "runtime";
		const auto cancelSource = cancelMerge ? make_shared<stop_source>()
			: shared_ptr<stop_source>{};
		const auto process = [failMerge, cancelMerge, cancelSource](
			const ProcessSpec& spec, stop_token) {
			ProcessResult result;
			if (cancelMerge && !spec.arguments.empty()
				&& spec.arguments.front() == L"x") {
				cancelSource->request_stop();
				result.status = ProcessStatus::Cancelled;
				return result;
			}
			if (!spec.arguments.empty() && spec.arguments.front() == L"a") {
				if (failMerge) {
					result.status = ProcessStatus::ExitedWithError;
					result.exitCode = 7;
					return result;
				}
				for (const auto& argument : spec.arguments) {
					if (argument.size() > 3 && argument.rfind(L".7z") == argument.size() - 3) {
						WriteFixture(argument, "rebuilt");
						break;
					}
				}
				result.status = ProcessStatus::Succeeded;
				return result;
			}
			if (!spec.arguments.empty() && spec.arguments.front() == L"t") { result.status = ProcessStatus::Succeeded; return result; }
			if (!spec.arguments.empty() && spec.arguments.front() == L"x") {
				filesystem::path destination;
				for (const auto& argument : spec.arguments) {
					if (argument.rfind(L"-o", 0) == 0) destination = argument.substr(2);
				}
				WriteFixture(destination / "chain-state.txt", "extracted");
				result.status = ProcessStatus::Succeeded;
				return result;
			}
			result.status = ProcessStatus::FailedToStart;
			return result;
		};
		const auto resolver = [](const filesystem::path&, const AppPaths&, stop_token) {
			ExternalToolResolution resolution;
			resolution.available = true;
			resolution.executable = L"fake-7zz";
			resolution.source = ExternalToolSource::Managed;
			return resolution;
		};
		RuntimeRetentionService chainRetention(
			chainHistory, chainHistoryFile, chainConfigs, chainPaths, process, resolver);
		BackupRequest chainRequest = request;
		chainRequest.config = chainConfig;
		chainRequest.world.configId = chainConfig.configId;
		chainRetention.Enforce(
			chainRequest,
			smartTwo,
			cancelSource ? cancelSource->get_token() : stop_token{});
		const auto remainingEntries = chainHistory.EntriesForConfig(chainConfig.configId);
		const int archiveCount = static_cast<int>(distance(
			filesystem::directory_iterator(chainStorage.backupSubDir),
			filesystem::directory_iterator{})) - (includePartial ? 1 : 0);
        test.Expect(archiveCount == 3 && remainingEntries->size() == (includePartial ? 4 : 3)
            && filesystem::exists(chainStorage.backupSubDir / fullFile)
            && filesystem::exists(chainStorage.backupSubDir / smartTwoFile), message.c_str());
		if (includePartial) {
			test.Expect(ReadFixture(chainStorage.backupSubDir / partial.backupFile) == "partial island"
				&& any_of(remainingEntries->begin(), remainingEntries->end(), [&](const auto& entry) { return entry.backupFile == partial.backupFile && entry.isPartialBackup; }),
				"Ordinary Smart retention preserves independent Partial archives and their history");
		}

	};

	runSmartRetention(
		temporaryRoot / "runtime-retention-smart",
		false,
		false,
		false,
		"Automatic retention keeps the exact Full -> Smart -> Smart recovery chain");
	runSmartRetention(
		temporaryRoot / "runtime-retention-smart-with-partial",
		false, false, false,
		"Ordinary retention preserves its active chain across an independent Partial snapshot", true);
	runSmartRetention(
		temporaryRoot / "runtime-retention-important",
		true,
		false,
		false,
		"Runtime retention should retain an Important Smart tail and its required predecessor");
	runSmartRetention(
		temporaryRoot / "runtime-retention-failed-merge",
		false,
		true,
		false,
		"Failed Smart retention merge should leave archives and history unchanged");
	runSmartRetention(
		temporaryRoot / "runtime-retention-cancelled-merge",
		false,
		false,
		true,
		"Cancelled Smart retention merge should leave archives and history unchanged");
}
