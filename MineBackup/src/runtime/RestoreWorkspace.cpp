#include "RestoreWorkspace.h"

#include "BackupManagerInternal.h"
#include "PathRuleSet.h"
#include "FolderRewindFormat.h"
#include "Logging.h"
#include "text_to_text.h"

#include <algorithm>
#include <system_error>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace std;

namespace RestoreWorkspace {
namespace {

bool EnsureDirectory(const filesystem::path& path, string& errorText) {
	error_code error;
	if (filesystem::exists(path, error)) {
		if (error) {
			errorText = "failed to inspect preserved directory: " + error.message();
			return false;
		}
		if (!filesystem::is_directory(path, error) || error) {
			errorText = "preserved directory conflicts with a non-directory: "
				+ path.string();
			return false;
		}
		return true;
	}
	filesystem::create_directories(path, error);
	if (error) {
		errorText = "failed to create preserved directory: " + error.message();
		return false;
	}
	return true;
}

bool CopyPreserved(
	const filesystem::path& source,
	const filesystem::path& target,
	vector<wstring> rules,
	string& errorText,
	stop_token stopToken) {
	if (!ValidateSafeTree(source, errorText, stopToken) || !ValidateSafeTree(target, errorText, stopToken)) return false;
	// session.lock 由恢复工作区统一保留，避免桌面端与 headless 端出现不同语义。
	if (none_of(rules.begin(), rules.end(), [](const wstring& item) {
		return item == L"session.lock";
	})) {
		rules.push_back(L"session.lock");
	}
	error_code error;
	if (!filesystem::exists(source, error)) {
		if (error) errorText = "failed to inspect restore snapshot: " + error.message();
		return !error;
	}
	const PathRuleSet matcher(rules);
	filesystem::recursive_directory_iterator iterator(source, {}, error);
	if (error) {
		errorText = "failed to enumerate restore snapshot: " + error.message();
		return false;
	}
	for (const filesystem::recursive_directory_iterator end; iterator != end;
		iterator.increment(error)) {
		if (error) {
			errorText = "failed to enumerate preserved entries: " + error.message();
			return false;
		}
		if (stopToken.stop_requested()) {
			errorText = "restore cancelled before commit";
			return false;
		}
		error_code entryError;
		if (!iterator->is_directory(entryError)) {
			if (entryError) {
				errorText = "failed to inspect preserved entry: " + entryError.message();
				return false;
			}
			continue;
		}
		if (!matcher.MatchesSelfOrAncestor(iterator->path(), source)) continue;
		const auto relative = filesystem::relative(iterator->path(), source, error);
		if (error) {
			errorText = "failed to resolve preserved directory: " + error.message();
			return false;
		}
		if (!EnsureDirectory(target / relative, errorText)) return false;
	}

	error.clear();
	iterator = filesystem::recursive_directory_iterator(source, {}, error);
	if (error) {
		errorText = "failed to enumerate restore snapshot: " + error.message();
		return false;
	}
	for (const filesystem::recursive_directory_iterator end; iterator != end;
		iterator.increment(error)) {
		if (error) {
			errorText = "failed to enumerate preserved files: " + error.message();
			return false;
		}
		if (stopToken.stop_requested()) {
			errorText = "restore cancelled before commit";
			return false;
		}
		error_code entryError;
		if (!iterator->is_regular_file(entryError)) {
			if (entryError) {
				errorText = "failed to inspect preserved file: " + entryError.message();
				return false;
			}
			continue;
		}
		if (!matcher.MatchesSelfOrAncestor(iterator->path(), source)) continue;
		const auto relative = filesystem::relative(iterator->path(), source, error);
		if (error) {
			errorText = "failed to resolve preserved file: " + error.message();
			return false;
		}
		const auto destination = target / relative;
		if (!EnsureDirectory(destination.parent_path(), errorText)) return false;
		if (filesystem::exists(destination, error)) {
			if (error) {
				errorText = "failed to inspect preserved destination: " + error.message();
				return false;
			}
			if (filesystem::is_directory(destination, error) || error) {
				errorText = "preserved file conflicts with a directory: "
					+ destination.string();
				return false;
			}
		}
		error.clear();
		filesystem::copy_file(iterator->path(), destination,
			filesystem::copy_options::overwrite_existing, error);
		if (error) {
			errorText = "failed to copy preserved file: " + error.message();
			return false;
		}
	}
	return true;
}

} // namespace

bool ValidateSafeTree(const filesystem::path& root, string& error, stop_token token) {
    RestoreTree::Inventory inventory;
    return RestoreTree::Capture(root, inventory, error, token);
}

bool CopyLegacyPreservedToStaging(const filesystem::path& source, const filesystem::path& staging,
    const vector<wstring>& rules, string& error, stop_token token) {
    return CopyPreserved(source, staging, rules, error, token);
}

State::~State() {
    string error;
    if (!Cleanup(*this, error))
        MB_LOG_WARNING(minebackup::logging::LogCategory::Restore, "restore.stage.cleanup_failed", "{}", error);
}

bool Cleanup(State& state, string& errorText) {
    if (state.stage.empty() || state.retainStage) return true;
    try {
        BackupManagerInternal::ClearReadonlyAttributesRecursively(state.stage);
        filesystem::remove_all(state.stage);
        state.stage.clear();
        return true;
    } catch (const exception& exception) {
        errorText = string(exception.what()) + "; incomplete staging: " + wstring_to_utf8(state.stage.wstring());
        return false;
    }
}

bool Prepare(const filesystem::path& target, State& state, string& errorText, Mode mode, stop_token token) {
    errorText.clear();
    if (state.phase != Phase::Empty) { errorText = "Restore workspace is already initialized."; return false; }
    state.target = target;
    try {
        if (token.stop_requested()) throw runtime_error("Restore cancelled.");
        if (target.empty() || target == target.root_path() || target.filename().empty())
            throw runtime_error("A filesystem root cannot be replaced by restore.");
        RestoreTree::Inventory current;
        if (!RestoreTree::Capture(target, current, errorText, token)) return false;
        state.targetOriginallyExisted = filesystem::exists(target);
        if (state.targetOriginallyExisted) {
            state.targetIdentity = RestoreTree::Identity(target);
            if (!state.targetIdentity) throw runtime_error("Could not establish the restore target identity.");
            const auto parentIdentity = RestoreTree::Identity(target.parent_path());
            if (!parentIdentity) throw runtime_error("Could not establish the restore parent identity.");
            if ((*parentIdentity)[0] != (*state.targetIdentity)[0])
                throw runtime_error("A mounted filesystem root cannot be replaced by restore.");
        }
        filesystem::create_directories(target.parent_path());
        const auto identity = FolderRewindFormat::GenerateGuidString();
        state.stage = target.parent_path() / (L".minebackup-restore-stage-" + identity);
        state.snapshot = target.parent_path() / (target.filename().wstring() + L"-MineBackup-Restore-Snapshot-" + identity);
        if (!filesystem::create_directory(state.stage)) {
            state.stage.clear();
            throw runtime_error("Could not exclusively create the restore staging directory.");
        }
        state.phase = Phase::Preparing;
        MB_LOG_INFO(minebackup::logging::LogCategory::Restore, "restore.stage.created",
            "operation={} target={} stage={} snapshot={}", wstring_to_utf8(identity),
            wstring_to_utf8(target.wstring()), wstring_to_utf8(state.stage.wstring()), wstring_to_utf8(state.snapshot.wstring()));
        if (state.targetOriginallyExisted && !RestoreTree::CopyDirectoryProperties(target, state.stage, errorText)) return false;
        if (mode == Mode::Overlay) {
            for (const auto& [relative, entry] : current) {
                if (token.stop_requested()) throw runtime_error("Restore cancelled.");
                const auto source = target / filesystem::path(relative);
                const auto destination = state.stage / filesystem::path(relative);
                if (entry.directory) {
                    filesystem::create_directory(destination);
                    if (!RestoreTree::CopyDirectoryProperties(source, destination, errorText)) return false;
                } else filesystem::copy_file(source, destination, filesystem::copy_options::overwrite_existing);
            }
        }
        return true;
    } catch (const exception& exception) { errorText = exception.what(); return false; }
}

namespace {
void Rename(State& state, const filesystem::path& source, const filesystem::path& target, error_code& error) {
    error.clear();
    try {
        if (state.rename) state.rename(source, target, error);
        else filesystem::rename(source, target, error);
    } catch (const system_error& exception) { error = exception.code(); }
    catch (...) { error = make_error_code(errc::io_error); }
}
}

bool Rollback(State& state, string& errorText) {
    errorText.clear();
    if (!state.CanRollback()) return state.phase != Phase::RecoveryRequired;
    state.rollbackAttempted = true;
    error_code error;
    if (filesystem::exists(state.target, error) || error) {
        state.phase = Phase::RecoveryRequired;
        errorText = "Rollback refused to overwrite an unexpected target; retained old world: " + state.snapshot.string();
        return false;
    }
    Rename(state, state.snapshot, state.target, error);
    if (error) {
        state.phase = Phase::RecoveryRequired;
        errorText = "Could not restore the old world: " + error.message() + "; retained old world: " + state.snapshot.string();
        return false;
    }
    state.rollbackSucceeded = true;
    state.phase = Phase::RolledBack;
    MB_LOG_INFO(minebackup::logging::LogCategory::Restore, "restore.rollback.completed",
        "Restored original world to {}", wstring_to_utf8(state.target.wstring()));
    state.snapshot.clear();
    return true;
}

CommitResult Commit(State& state, const vector<wstring>& preserve, string& errorText, const CommitOptions& options) {
    errorText.clear();
    if (state.phase != Phase::Preparing && state.phase != Phase::Ready)
        return {CommitStatus::NotCommitted, state.snapshot, "Restore staging is not prepared."};
    try {
        if (!preserve.empty() && !CopyPreserved(state.target, state.stage, preserve, errorText, options.stopToken))
            return {CommitStatus::NotCommitted, {}, errorText};
        if (!ValidateSafeTree(state.stage, errorText, options.stopToken)) return {CommitStatus::NotCommitted, {}, errorText};
        if (options.stopToken.stop_requested()) { errorText = "Restore cancelled before commit."; return {CommitStatus::NotCommitted, {}, errorText}; }
        const auto actualIdentity = RestoreTree::Identity(state.target);
        if (actualIdentity != state.targetIdentity || filesystem::exists(state.target) != state.targetOriginallyExisted) {
            errorText = "Restore target changed while preparing the result.";
            return {CommitStatus::NotCommitted, {}, errorText};
        }
        state.phase = Phase::Ready;
        state.retainStage = true;
        state.rename = options.rename;
        MB_LOG_INFO(minebackup::logging::LogCategory::Restore, "restore.commit.begin",
            "target={} stage={} snapshot={}", wstring_to_utf8(state.target.wstring()),
            wstring_to_utf8(state.stage.wstring()), wstring_to_utf8(state.snapshot.wstring()));
        error_code error;
        if (state.targetOriginallyExisted) {
            if (filesystem::exists(state.snapshot)) {
                errorText = "Restore snapshot path already exists.";
                return {CommitStatus::NotCommitted, {}, errorText};
            }
            Rename(state, state.target, state.snapshot, error);
            if (error) {
                errorText = "Target cannot be switched: " + error.message() + "; prepared result: " + state.stage.string();
                return {CommitStatus::NotCommitted, {}, errorText};
            }
            state.phase = Phase::OldMoved;
        }
        // This short switch is not cancellable. A committed result must never be undone by late cancellation.
        Rename(state, state.stage, state.target, error);
        if (error) {
            errorText = "Could not install prepared restore: " + error.message() + "; prepared result: " + state.stage.string();
            if (state.CanRollback()) {
                string rollbackError;
                if (!Rollback(state, rollbackError)) errorText += "; " + rollbackError;
            }
            return {CommitStatus::NotCommitted, state.snapshot, errorText};
        }
        state.phase = Phase::Committed;
        MB_LOG_INFO(minebackup::logging::LogCategory::Restore, "restore.commit.completed",
            "Installed prepared restore at {}", wstring_to_utf8(state.target.wstring()));
        state.stage.clear();
        state.retainStage = false;
        if (state.targetOriginallyExisted) {
            BackupManagerInternal::ClearReadonlyAttributesRecursively(state.snapshot);
            if (options.removeSnapshot) options.removeSnapshot(state.snapshot, error);
            else filesystem::remove_all(state.snapshot, error);
            if (error) {
                errorText = "Restore committed; snapshot cleanup failed: " + error.message();
                return {CommitStatus::CleanupWarning, state.snapshot, errorText};
            }
        }
        state.snapshot.clear();
        return {CommitStatus::Committed, {}, {}};
    } catch (const exception& exception) {
        errorText = exception.what();
        if (state.phase == Phase::Committed) return {CommitStatus::CleanupWarning, state.snapshot, errorText};
        if (state.CanRollback()) { string rollbackError; if (!Rollback(state, rollbackError)) errorText += "; " + rollbackError; }
        return {CommitStatus::NotCommitted, state.snapshot, errorText};
    }
}

} // namespace RestoreWorkspace
