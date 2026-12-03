#include "NativePath.h"
#include "ProfileKnotLinkCommands.h"

#include "FolderRewindFormat.h"
#include "MineBackupVersion.h"
#include "ProfileRuntime.h"
#include "RuntimeFileLock.h"
#include "RuntimeIntegration.h"
#include "WorldIdentity.h"
#include "text_to_text.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cctype>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

using namespace std;
using namespace minebackup::knotlink;

namespace {

struct ResolvedTarget {
	Config config;
	wstring world;
	NativeFs::path fullPath;
};

string LowerAscii(string value) {
	transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
		return static_cast<char>(tolower(character));
	});
	return value;
}

optional<bool> ParseBoolean(string_view value) {
	const string normalized = LowerAscii(string(value));
	if (normalized == "true") return true;
	if (normalized == "false") return false;
	return nullopt;
}

bool TryParseIndex(string_view value, size_t& result) {
	if (value.empty()) return false;
	const char* begin = value.data();
	const char* end = begin + value.size();
	const auto parsed = from_chars(begin, end, result);
	return parsed.ec == errc{} && parsed.ptr == end;
}

string JoinDelimited(const vector<string>& values) {
	string result;
	for (size_t index = 0; index < values.size(); ++index) {
		if (index != 0) result.push_back(';');
		result += values[index];
	}
	return result;
}

string BackupModeName(int mode) {
	if (mode == 2) return "Incremental";
	if (mode == 3) return "Overwrite";
	return "Full";
}

const Config* ResolveConfig(
	const ProfileConfigCatalog& catalog,
	string_view identifier) {
	if (identifier.empty()) return nullptr;
	const wstring wide = utf8_to_wstring(string(identifier));
	if (const Config* config = catalog.FindConfig(wide)) return config;
	for (const auto& [index, config] : catalog.configs) {
		(void)index;
		if (config.name == identifier) return &config;
	}
	size_t index = 0;
	if (TryParseIndex(identifier, index)) {
		const auto found = catalog.configs.find(static_cast<int>(index));
		if (found != catalog.configs.end()) return &found->second;
	}
	return nullptr;
}

optional<ResolvedTarget> ResolveTarget(
	const ProfileRuntime& runtime,
	const KnotLinkCommandRequest& request,
	string& error) {
	const auto currentSave = ParseBoolean(request.Get("current_save", "false"));
	if (!currentSave.has_value()) {
		error = "current_save must be true or false.";
		return nullopt;
	}
	const auto catalog = runtime.CatalogSnapshot();
	if (*currentSave) {
		vector<ResolvedTarget> occupied;
		for (const auto& [index, config] : catalog.configs) {
			(void)index;
			for (const auto& [world, description] : config.worlds) {
				(void)description;
				const NativeFs::path path = NativeFs::path(config.saveRoot) / world;
				const auto use = ProbeRuntimeWorldUse(path);
				if (use.state == FileUseState::Unknown) {
					error = "Could not determine whether a configured world is active.";
					return nullopt;
				}
				if (use.state == FileUseState::Occupied) {
					occupied.push_back({config, world, path});
				}
			}
		}
		if (occupied.empty()) {
			error = "No active world was found.";
			return nullopt;
		}
		if (occupied.size() != 1) {
			error = "Multiple active worlds were found; specify config_id and folder.";
			return nullopt;
		}
		return occupied.front();
	}
	const Config* config = ResolveConfig(catalog, request.Get("config_id"));
	if (!config) {
		error = "Unknown or missing config_id.";
		return nullopt;
	}
	const string selector = request.Get("folder");
	if (selector.empty()) {
		error = "Missing folder.";
		return nullopt;
	}
	size_t index = 0;
	if (TryParseIndex(selector, index) && index < config->worlds.size()) {
		const auto& world = config->worlds[index].first;
		return ResolvedTarget{*config, world,
			NativeFs::path(config->saveRoot) / world};
	}
	const wstring wide = utf8_to_wstring(selector);
	for (const auto& [world, description] : config->worlds) {
		(void)description;
		const NativeFs::path full = NativeFs::path(config->saveRoot) / world;
		if (world == wide
			|| full.lexically_normal() == NativeFs::path(wide).lexically_normal()) {
			return ResolvedTarget{*config, world, full};
		}
	}
	error = "Unknown folder.";
	return nullopt;
}

optional<BackupRequest> ResolveBackupRequest(
	const ProfileRuntime& runtime,
	const ResolvedTarget& target,
	const KnotLinkCommandRequest& command,
	string& error) {
	auto request = runtime.ResolveBackup(
		target.config.configId, target.world,
		utf8_to_wstring(command.Get("comment")));
	if (!request) {
		error = "The selected world is not configured.";
		return nullopt;
	}
	if (command.Has("backup_mode") && !command.Get("backup_mode").empty()) {
		const string mode = LowerAscii(command.Get("backup_mode"));
		if (mode == "full") request->config.backupMode = 1;
		else if (mode == "incremental") request->config.backupMode = 2;
		else {
			error = "backup_mode must be full or incremental.";
			return nullopt;
		}
	}
	if (command.Has("compression_method")
		&& !command.Get("compression_method").empty()) {
		const string method = LowerAscii(command.Get("compression_method"));
		if (method == "lzma2") request->config.zipMethod = L"LZMA2";
		else if (method == "deflate") request->config.zipMethod = L"Deflate";
		else if (method == "bzip2") request->config.zipMethod = L"BZip2";
		else if (method == "zstd") request->config.zipMethod = L"zstd";
		else {
			error = "Unsupported compression_method.";
			return nullopt;
		}
	}
	if (command.Has("compression_level")
		&& !command.Get("compression_level").empty()) {
		int level = -1;
		const string value = command.Get("compression_level");
		const auto parsed = from_chars(value.data(), value.data() + value.size(), level);
		const string method = LowerAscii(wstring_to_utf8(request->config.zipMethod));
		const int minimum = method == "zstd" || method == "bzip2" ? 1 : 0;
		const int maximum = method == "zstd" ? 22 : 9;
		if (parsed.ec != errc{} || parsed.ptr != value.data() + value.size()
			|| level < minimum || level > maximum) {
			error = "compression_level is outside the supported range.";
			return nullopt;
		}
		request->config.zipLevel = level;
	}
	if (command.Has("backup_blacklist")) {
		for (const auto& item : KnotLinkKeyValueCodec::DecodeOperationList(
				command.GetEncoded("backup_blacklist"))) {
			const wstring rule = utf8_to_wstring(item);
			if (find(request->config.blacklist.begin(),
					request->config.blacklist.end(), rule)
				== request->config.blacklist.end()) {
				request->config.blacklist.push_back(rule);
			}
		}
	}
    for (const auto& item : KnotLinkKeyValueCodec::DecodeOperationList(command.GetEncoded("backup_whitelist"))) {
        request->backupWhitelist.push_back(utf8_to_wstring(item));
    }
    request->protect = ParseBoolean(command.Get("protect", "false")).value_or(false);
    request->backupScope = utf8_to_wstring(command.Get("backup_scope"));
    request->scopeDimensions = utf8_to_wstring(command.Get("scope_dimensions"));
    request->scopeAreas = utf8_to_wstring(command.Get("scope_areas"));
	return request;
}

NativeFs::path LocalArchive(
	const ResolvedTarget& target,
	const wstring& backupFile) {
	FolderRewindFormat::StoragePaths paths;
	if (!FolderRewindFormat::TryResolveStoragePaths(
			target.config.backupPath, target.world,
			target.fullPath.wstring(), paths)) return {};
	return paths.backupSubDir / backupFile;
}

optional<wstring> LatestLocalBackup(
	const ProfileRuntime& runtime,
	const ResolvedTarget& target) {
	const auto entries = runtime.HistorySnapshot(target.config.configId);
	for (auto current = entries.rbegin(); current != entries.rend(); ++current) {
		if (!WorldIdentity::Matches(target.config, target.world, *current)) continue;
		error_code error;
		if (NativeFs::is_regular_file(
				LocalArchive(target, current->backupFile), error) && !error) {
			return current->backupFile;
		}
	}
	return nullopt;
}

BackupRuntimeEvent Event(
	string eventId,
	const KnotLinkCommandContext& context,
	vector<pair<string, string>> fields = {}) {
	if (!context.metadata.from.empty()) {
		fields.emplace_back("from", context.metadata.from);
	}
	if (!context.metadata.requestId.empty()) {
		fields.emplace_back("request_id", context.metadata.requestId);
	}
	return {std::move(eventId), std::move(fields)};
}

} // namespace

struct ProfileKnotLinkCommands::Implementation {
	struct Operation {
		stop_source cancellation;
		atomic<bool> completed{false};
		jthread worker;
	};

	ProfileRuntime& runtime;
	mutex stateMutex;
	weak_ptr<IRuntimeEventSink> bridge;
	map<pair<string, string>, shared_ptr<Operation>> operations;
	bool stopping = false;

	Implementation(ProfileRuntime& runtimeValue, shared_ptr<IRuntimeEventSink> bridgeValue)
		: runtime(runtimeValue), bridge(std::move(bridgeValue)) {
	}

	~Implementation() {
		vector<shared_ptr<Operation>> pending;
		{
			lock_guard lock(stateMutex);
			stopping = true;
			for (auto& [id, operation] : operations) {
				(void)id;
				operation->cancellation.request_stop();
				pending.push_back(operation);
			}
			operations.clear();
		}
		for (const auto& operation : pending) {
			if (operation->worker.joinable()) operation->worker.join();
		}
	}

	void RequestStop() {
		lock_guard lock(stateMutex);
		stopping = true;
		for (auto& [id, operation] : operations) {
			(void)id;
			operation->cancellation.request_stop();
		}
	}

	void Cleanup() {
		vector<shared_ptr<Operation>> completed;
		{
			lock_guard lock(stateMutex);
			for (auto current = operations.begin(); current != operations.end();) {
				if (!current->second->completed.load(memory_order_acquire)) {
					++current;
					continue;
				}
				completed.push_back(current->second);
				current = operations.erase(current);
			}
		}
		for (const auto& operation : completed) {
			if (operation->worker.joinable()) operation->worker.join();
		}
	}

	void Publish(const BackupRuntimeEvent& event) {
		shared_ptr<IRuntimeEventSink> current;
		{
			lock_guard lock(stateMutex);
			current = bridge.lock();
		}
		if (current) current->Publish(event);
	}

    void Complete(const shared_ptr<KnotLinkCommandContext>& context, KnotLinkCommandResult outcome) {
        if (context->terminalPublished.exchange(true)) return;
        outcome.fields.emplace_back("command", context->request.command);
        outcome.fields.emplace_back("message", outcome.message);
        Publish(Event(outcome.success ? "command_completed" : "command_failed", *context, std::move(outcome.fields)));
    }

	bool Submit(
		const shared_ptr<KnotLinkCommandContext>& context,
		function<KnotLinkCommandResult(stop_token)> work) {
		Cleanup();
		const auto id = pair{context->metadata.from, context->metadata.requestId};
		auto operation = make_shared<Operation>();
		{
			lock_guard lock(stateMutex);
			if (stopping || operations.contains(id)) return false;
			operations.emplace(id, operation);
		}
		Publish(Event("command_accepted", *context,
			{{"command", context->request.command}}));
		operation->worker = jthread([this, operation, context, work = std::move(work)](stop_token) {
			KnotLinkCommandScope scope(context);
			Publish(Event("command_started", *context,
				{{"command", context->request.command}}));
			KnotLinkCommandResult outcome;
			try {
				outcome = work(operation->cancellation.get_token());
			}
			catch (const exception& error) {
				outcome = {false, error.what()};
			}
			catch (...) {
				outcome = {false, "Unknown task failure."};
			}
            Complete(context, std::move(outcome));
			operation->completed.store(true, memory_order_release);
		});
		return true;
	}

	string Handle(const shared_ptr<KnotLinkCommandContext>& context) {
		Cleanup();
		const auto& request = context->request;
		auto error = [&](string_view message,
			KnotLinkProtocolFormatter::Fields fields = {}) {
			fields.emplace_back("command", request.command);
			return KnotLinkProtocolFormatter::FormatError(
				context.get(), message, fields);
		};
		auto ok = [&](KnotLinkProtocolFormatter::Fields fields = {}) {
			return KnotLinkProtocolFormatter::FormatOk(*context, fields);
		};

		if (request.command == "PING") {
			return ok({{"message", "pong"}, {"version", MINEBACKUP_VERSION_STRING}});
		}
		if (request.command == "GET_CAPABILITIES") {
			return ok({
				{"content_type", "application/json"},
				{"encoding", "percent"},
				{"manifest_version", string(KnotLinkCapabilities::ManifestVersion)},
				{"func_list", string(KnotLinkCapabilities::ManifestJson())}});
		}
		if (request.command == "GET_STATUS") {
			const string active = to_string(ActiveOperationCount());
			const string data = "enabled=True;initialized=True;active_tasks=" + active;
			Publish(Event("status", *context,
				{{"enabled", "True"}, {"initialized", "True"}, {"active_tasks", active}}));
			return ok({{"data", data}});
		}
		if (request.command == "LIST_CONFIGS") {
			vector<string> configs;
			for (const auto& [index, config] : runtime.CatalogSnapshot().configs) {
				(void)index;
				configs.push_back(wstring_to_utf8(config.configId) + "," + config.name);
			}
			const string data = JoinDelimited(configs);
			Publish(Event("list_configs", *context, {{"data", data}}));
			return ok({{"data", data}});
		}
		if (request.command == "LIST_FOLDERS") {
			const auto catalog = runtime.CatalogSnapshot();
			const Config* config = ResolveConfig(catalog, request.Get("config_id"));
			if (!config) return error("Unknown or missing config_id.");
			vector<string> folders;
			for (const auto& [world, description] : config->worlds) {
				(void)description;
				folders.push_back(wstring_to_utf8(world));
			}
			const string data = JoinDelimited(folders);
			Publish(Event("list_folders", *context,
				{{"config", wstring_to_utf8(config->configId)}, {"data", data}}));
			return ok({{"data", data}});
		}
		if (request.command == "GET_CONFIG") {
			const auto catalog = runtime.CatalogSnapshot();
			const Config* config = ResolveConfig(catalog, request.Get("config_id"));
			if (!config) return error("Unknown or missing config_id.");
			const string mode = BackupModeName(config->backupMode);
			const string format = wstring_to_utf8(config->zipFormat);
			const string keep = to_string(config->keepCount);
			const string data = "name=" + config->name + ";backup_mode=" + mode
				+ ";format=" + format + ";keep_count=" + keep;
			Publish(Event("get_config", *context,
				{{"config", wstring_to_utf8(config->configId)}}));
			return ok({{"data", data}});
		}
		if (request.command == "LIST_BACKUPS") {
			string targetError;
			const auto target = ResolveTarget(runtime, request, targetError);
			if (!target) return error(targetError);
			vector<string> backups;
			for (const auto& entry : runtime.HistorySnapshot(target->config.configId)) {
				if (!WorldIdentity::Matches(
						target->config, target->world, entry)) continue;
				error_code fileError;
				if (NativeFs::is_regular_file(
						LocalArchive(*target, entry.backupFile), fileError) && !fileError) {
					backups.push_back(wstring_to_utf8(entry.backupFile));
				}
			}
			const string data = JoinDelimited(backups);
			Publish(Event("list_backups", *context,
				{{"config", wstring_to_utf8(target->config.configId)},
					{"folder", wstring_to_utf8(target->world)}, {"data", data}}));
			return ok({{"data", data}});
		}

		if (request.command == "BACKUP") {
			string targetError;
			const auto target = ResolveTarget(runtime, request, targetError);
			if (!target) return error(targetError);
			const auto backup = ResolveBackupRequest(runtime, *target, request, targetError);
			if (!backup) return error(targetError);
            if (!Submit(context, [this, context, backup = *backup](stop_token token) {
                BackupExecutionOptions options;
                if (backup.protect) options.onProtectedCommit = [this, context](const BackupResult& local) {
                    Complete(context, {true, ToString(local.code), {
                        {"result", local.outcome == BackupOutcome::Created ? "created" : "reused"},
                        {"file", wstring_to_utf8(local.historyEntry->backupFile)}, {"important", "true"}}});
                };
                const auto result = runtime.RunBackupRequest(backup, token, false, std::move(options));
                KnotLinkCommandResult completion{IsSuccessful(result.code), ToString(result.code)};
                if (backup.protect && result.code == OperationCode::Cancelled) {
                    completion.fields.emplace_back("reason", "canceled");
                }
                if (backup.protect && completion.success) {
                    if (!result.historyEntry || !result.historyEntry->isImportant
                        || result.historyEntry->backupFile.empty()
                        || (result.outcome != BackupOutcome::Created
                            && result.outcome != BackupOutcome::NoChanges)) {
                        return KnotLinkCommandResult{false, "Protected snapshot was not verified."};
                    }
                    completion.fields = {
                        {"result", result.outcome == BackupOutcome::Created ? "created" : "reused"},
                        {"file", wstring_to_utf8(result.historyEntry->backupFile)},
                        {"important", "true"}};
                }
                return completion;
            })) return error("The headless runtime is stopping or this request is already active.");
			return ok({{"message", "Command accepted."}});
		}
		if (request.command == "BACKUP_ALL") {
			const auto catalog = runtime.CatalogSnapshot();
			const Config* config = ResolveConfig(catalog, request.Get("config_id"));
			if (!config) return error("Unknown or missing config_id.");
			vector<BackupRequest> backups;
			for (const auto& [world, description] : config->worlds) {
				(void)description;
				const ResolvedTarget target{*config, world,
					NativeFs::path(config->saveRoot) / world};
				string backupError;
				auto backup = ResolveBackupRequest(runtime, target, request, backupError);
				if (!backup) return error(backupError);
				backups.push_back(std::move(*backup));
			}
			if (!Submit(context, [this, context, configId = config->configId,
                backups = std::move(backups)](stop_token token) {
                Publish(Event("backup_all_started", *context,
                    {{"config", wstring_to_utf8(configId)}}));
                size_t created = 0, unchanged = 0, failed = 0, attempted = 0;
                for (const auto& backup : backups) {
                    if (token.stop_requested()) break;
                    ++attempted;
                    const auto result = runtime.RunBackupRequest(backup, token);
                    if (!IsSuccessful(result.code)) ++failed;
                    else if (result.outcome == BackupOutcome::NoChanges) ++unchanged;
                    else ++created;
                }
                failed += backups.size() - attempted;
                const bool succeeded = failed == 0 && !token.stop_requested();
                Publish(Event(succeeded ? "backup_all_completed" : "backup_all_failed", *context,
                    {{"config", wstring_to_utf8(configId)}, {"created", to_string(created)},
                     {"unchanged", to_string(unchanged)}, {"failed", to_string(failed)}}));
                return pair{succeeded, "created=" + to_string(created) + ", unchanged="
                    + to_string(unchanged) + ", failed=" + to_string(failed)};
			})) return error("The headless runtime is stopping or this request is already active.");
			return ok({{"message", "Command accepted."}});
		}
		if (request.command == "RESTORE") {
			string targetError;
			const auto target = ResolveTarget(runtime, request, targetError);
			if (!target) return error(targetError);
			const bool currentSave = ParseBoolean(
				request.Get("current_save", "false")).value_or(false);
			wstring archive = utf8_to_wstring(request.Get("file"));
			if (archive.empty()) {
				const auto latest = LatestLocalBackup(runtime, *target);
				if (!latest) return error("No local history backup is available.");
				archive = *latest;
			}
			const string mode = LowerAscii(request.Get("mode", "clean"));
			if (mode != "clean" && mode != "overwrite") {
				return error("mode must be overwrite or clean.");
			}
			RestoreRequest restore;
			restore.config = target->config;
			restore.world = {target->config.configId, target->world};
			restore.archive = archive;
			restore.mode = mode == "clean" ? RestoreMode::Clean : RestoreMode::Overwrite;
			restore.restorePreserve = runtime.RestorePreserveSnapshot();
            restore.preservePlayerData = ParseBoolean(request.Get("preserve_player_data", "false")).value_or(false);
            restore.confirmPartialClean = ParseBoolean(request.Get("confirm_partial_clean", "false")).value_or(false);
            for (const auto& item : KnotLinkKeyValueCodec::DecodeOperationList(request.GetEncoded("restore_preserve_paths"), true)) {
                restore.restorePreservePaths.push_back(utf8_to_wstring(item));
            }
			if (request.Has("restore_whitelist")) {
				for (const auto& item : KnotLinkKeyValueCodec::DecodeOperationList(
						request.GetEncoded("restore_whitelist"))) {
					const wstring rule = utf8_to_wstring(item);
					if (find(restore.restorePreserve.begin(),
							restore.restorePreserve.end(), rule)
						== restore.restorePreserve.end()) {
						restore.restorePreserve.push_back(rule);
					}
				}
			}
			if (currentSave) {
				HotRestoreRequest hotRequest;
				hotRequest.configId = target->config.configId;
				hotRequest.worldPath = target->world;
				hotRequest.fullWorldPath = target->fullPath;
				hotRequest.requestId = context->metadata.requestId;
				if (!Submit(context, [this, context,
						hotRequest = std::move(hotRequest),
						restore = std::move(restore)](stop_token token) {
                    const auto fields = KnotLinkProtocolFormatter::Fields{
                        {"config", wstring_to_utf8(restore.config.configId)},
                        {"folder", wstring_to_utf8(restore.world.relativePath)},
                        {"world", wstring_to_utf8(restore.world.relativePath)},
                        {"file", wstring_to_utf8(restore.archive.filename().wstring())}};
                    Publish(Event("restore_started", *context, fields));
					const auto result = runtime.RunHotRestore(
						hotRequest, restore, token);
                    Publish(Event(IsSuccessful(result.code) ? "restore_success" : "restore_failed", *context, fields));
					return KnotLinkCommandResult{IsSuccessful(result.code), ToString(result.code)};
				})) return error("The headless runtime is stopping or this request is already active.");
				return ok({{"message", "Command accepted."}});
			}
			if (!Submit(context, [this, context, restore = std::move(restore)](stop_token token) {
                const auto fields = KnotLinkProtocolFormatter::Fields{
                    {"config", wstring_to_utf8(restore.config.configId)},
                    {"folder", wstring_to_utf8(restore.world.relativePath)},
                    {"world", wstring_to_utf8(restore.world.relativePath)},
                    {"file", wstring_to_utf8(restore.archive.filename().wstring())}};
                Publish(Event("restore_started", *context, fields));
				const auto result = runtime.Restore(restore, false, token);
                Publish(Event(IsSuccessful(result.code) ? "restore_success" : "restore_failed", *context, fields));
				return KnotLinkCommandResult{IsSuccessful(result.code), ToString(result.code)};
			})) return error("The headless runtime is stopping or this request is already active.");
			return ok({{"message", "Command accepted."}});
		}
        if (request.command == "MARK_IMPORTANT" || request.command == "GET_IMPORTANCE") {
            string targetError;
            const auto target = ResolveTarget(runtime, request, targetError);
            if (!target) return error(targetError);
            const wstring file = utf8_to_wstring(request.Get("file"));
            if (file.empty()) return error("An exact file is required.");
            const bool marking = request.command == "MARK_IMPORTANT";
            const auto important = ParseBoolean(request.Get("important"));
            if (marking && !important.has_value()) {
                return error("important=true|false is required.");
            }
            const auto result = marking
                ? runtime.SetBackupImportanceResult(target->config.configId, target->world, file, *important)
                : runtime.QueryBackupImportance(target->config.configId, target->world, file);
            if (!result.success) return error(result.error);
            auto fields = KnotLinkProtocolFormatter::Fields{
                {"file", wstring_to_utf8(result.file)},
                {"important", result.important ? "true" : "false"}};
            if (marking) {
                auto eventFields = fields;
                eventFields.emplace_back("config", wstring_to_utf8(target->config.configId));
                eventFields.emplace_back("folder", wstring_to_utf8(target->world));
                Publish(Event("mark_important", *context, std::move(eventFields)));
                fields.emplace_back("message", "Importance flag updated.");
            }
            return ok(fields);
        }

		return error("Unknown command.", {{"code", "unknown_command"}});
	}

	size_t ActiveOperationCount() {
		Cleanup();
		lock_guard lock(stateMutex);
		return operations.size();
	}
};

ProfileKnotLinkCommands::ProfileKnotLinkCommands(
	ProfileRuntime& runtime,
	shared_ptr<IRuntimeEventSink> bridge)
	: implementation_(make_unique<Implementation>(runtime, std::move(bridge))) {
}

ProfileKnotLinkCommands::~ProfileKnotLinkCommands() = default;

void ProfileKnotLinkCommands::SetBridge(shared_ptr<IRuntimeEventSink> bridge) {
	lock_guard lock(implementation_->stateMutex);
	implementation_->bridge = std::move(bridge);
}

void ProfileKnotLinkCommands::Stop() {
	implementation_->RequestStop();
}

string ProfileKnotLinkCommands::Handle(
	const shared_ptr<KnotLinkCommandContext>& context) {
	return implementation_->Handle(context);
}

size_t ProfileKnotLinkCommands::ActiveOperationCount() {
	return implementation_->ActiveOperationCount();
}
