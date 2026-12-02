#include "DesktopFeatures.h"
#include "NativePath.h"
#include "KnotLinkService.h"
#include "GameSessionManager.h"

#include "KnotLinkCommandDispatcher.h"
#include "InteropListener.h"
#include "Logging.h"
#include "knotlink/OpenSocketResponser.hpp"
#include "knotlink/SignalSender.hpp"

#include "AppState.h"
#include "BackupManager.h"
#include "Broadcast.h"
#include "FolderRewindFormat.h"
#include "Globals.h"
#include "HistoryManager.h"
#include "CloudSyncService.h"
#include "TaskCoordinator.h"
#include "text_to_text.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <sstream>
#include <stop_token>
#include <utility>

namespace minebackup::knotlink {
namespace {


struct ResolvedFolder {
    Config config;
    int configIndex = -1;
    int folderIndex = -1;
    std::wstring folderName;
    std::wstring folderPath;

    MyFolder ToMyFolder() const {
        return {folderPath,
                folderName,
                config.worlds[static_cast<std::size_t>(folderIndex)].second,
                config,
                configIndex,
                folderIndex};
    }
};

std::string LowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return value;
}

std::string JoinDelimited(
    const std::vector<std::string>& values, char delimiter = ';') {
    std::string result;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index != 0) {
            result.push_back(delimiter);
        }
        result.append(values[index]);
    }
    return result;
}

std::string BackupModeName(int mode) {
    switch (mode) {
    case 2:
        return "Incremental";
    case 3:
        return "Overwrite";
    default:
        return "Full";
    }
}

bool IsSupportedBackupArchive(const NativeFs::path& path) {
    const std::string extension =
        LowerAscii(wstring_to_utf8(path.extension().wstring()));
    return extension == ".7z" || extension == ".zip";
}

bool TryParseInteger(std::string_view value, int& result) {
    if (value.empty()) {
        return false;
    }
    const char* first = value.data();
    const char* last = first + value.size();
    const auto parsed = std::from_chars(first, last, result);
    return parsed.ec == std::errc{} && parsed.ptr == last;
}

std::optional<bool> ParseBoolean(std::string_view value) {
    const std::string normalized = LowerAscii(std::string(value));
    if (normalized == "true") {
        return true;
    }
    if (normalized == "false") {
        return false;
    }
    return std::nullopt;
}

std::optional<std::pair<int, Config>> ResolveConfig(std::string_view identifier) {
    if (identifier.empty()) {
        return std::nullopt;
    }

    auto configAccess = g_appState.configuration.Write();
    const std::wstring wideIdentifier = utf8_to_wstring(std::string(identifier));
    for (const auto& [index, config] : configAccess.ReadConfigs()) {
        if (!config.configId.empty() && config.configId == wideIdentifier) {
            return std::pair{index, config};
        }
    }
    for (const auto& [index, config] : configAccess.ReadConfigs()) {
        if (config.name == identifier) {
            return std::pair{index, config};
        }
    }
    int numericIndex = -1;
    if (TryParseInteger(identifier, numericIndex)) {
        const auto found = configAccess.ReadConfigs().find(numericIndex);
        if (found != configAccess.ReadConfigs().end()) {
            return std::pair{found->first, found->second};
        }
    }
    return std::nullopt;
}

std::optional<ResolvedFolder> ResolveFolder(
    const KnotLinkCommandRequest& request, std::string& error) {
    const auto currentSave = ParseBoolean(request.Get("current_save", "false"));
    if (!currentSave.has_value()) {
        error = "current_save must be true or false.";
        return std::nullopt;
    }
    if (*currentSave) {
        std::vector<ResolvedFolder> occupied;
        {
            const auto configs = SnapshotConfigState().configs;
            for (const auto& [configIndex, config] : configs) {
                for (std::size_t worldIndex = 0;
                     worldIndex < config.worlds.size(); ++worldIndex) {
                    const auto& world = config.worlds[worldIndex];
                    const NativeFs::path path =
                        JoinPath(config.saveRoot, world.first);
                    if (IsWorldOccupied(path)) {
                        occupied.push_back({
                            config, configIndex, static_cast<int>(worldIndex),
                            world.first, path.wstring()});
                    }
                }
            }
        }
        if (occupied.empty()) {
            error = "No active world was found.";
            return std::nullopt;
        }
        if (occupied.size() != 1) {
            error = "Multiple active worlds were found; specify config_id and folder.";
            return std::nullopt;
        }
        return occupied.front();
    }

    const auto resolvedConfig = ResolveConfig(request.Get("config_id"));
    if (!resolvedConfig.has_value()) {
        error = "Unknown or missing config_id.";
        return std::nullopt;
    }
    const std::string selector = request.Get("folder");
    if (selector.empty()) {
        error = "Missing folder.";
        return std::nullopt;
    }

    const auto& [configIndex, config] = *resolvedConfig;
    int folderIndex = -1;
    if (TryParseInteger(selector, folderIndex) && folderIndex >= 0 &&
        folderIndex < static_cast<int>(config.worlds.size())) {
        const auto& folder = config.worlds[static_cast<std::size_t>(folderIndex)];
        return ResolvedFolder{
            config, configIndex, folderIndex, folder.first,
            JoinPath(config.saveRoot, folder.first).wstring()};
    }

    const std::wstring wideSelector = utf8_to_wstring(selector);
    for (std::size_t index = 0; index < config.worlds.size(); ++index) {
        const auto& folder = config.worlds[index];
        const NativeFs::path fullPath = JoinPath(config.saveRoot, folder.first);
        if (folder.first == wideSelector ||
            fullPath.lexically_normal() == NativeFs::path(wideSelector).lexically_normal()) {
            return ResolvedFolder{
                config, configIndex, static_cast<int>(index), folder.first,
                fullPath.wstring()};
        }
    }
    error = "Unknown folder.";
    return std::nullopt;
}

std::optional<Config> ApplyBackupOverrides(
    const KnotLinkCommandRequest& request, const Config& source, std::string& error) {
    Config config = source;
    if (request.Has("backup_mode") && !request.Get("backup_mode").empty()) {
        const std::string mode = LowerAscii(request.Get("backup_mode"));
        if (mode == "full") {
            config.backupMode = 1;
        } else if (mode == "incremental") {
            config.backupMode = 2;
        } else {
            error = "backup_mode must be full or incremental.";
            return std::nullopt;
        }
    }

    if (request.Has("compression_method") &&
        !request.Get("compression_method").empty()) {
        const std::string method = LowerAscii(request.Get("compression_method"));
        if (method == "lzma2") {
            config.zipMethod = L"LZMA2";
        } else if (method == "deflate") {
            config.zipMethod = L"Deflate";
        } else if (method == "bzip2") {
            config.zipMethod = L"BZip2";
        } else if (method == "zstd") {
            config.zipMethod = L"zstd";
        } else {
            error = "Unsupported compression_method.";
            return std::nullopt;
        }
    }

    if (request.Has("compression_level") &&
        !request.Get("compression_level").empty()) {
        int level = -1;
        if (!TryParseInteger(request.Get("compression_level"), level)) {
            error = "compression_level must be an integer.";
            return std::nullopt;
        }
        const std::string method = LowerAscii(wstring_to_utf8(config.zipMethod));
        const int minimum = method == "zstd" || method == "bzip2" ? 1 : 0;
        const int maximum = method == "zstd" ? 22 : 9;
        if (level < minimum || level > maximum) {
            error = "compression_level is outside the supported range.";
            return std::nullopt;
        }
        config.zipLevel = level;
    }

    if (request.Has("backup_blacklist")) {
        for (const auto& item :
             KnotLinkKeyValueCodec::DecodeOperationList(request.GetEncoded("backup_blacklist"))) {
            const std::wstring rule = utf8_to_wstring(item);
            if (std::find(config.blacklist.begin(), config.blacklist.end(), rule) ==
                config.blacklist.end()) {
                config.blacklist.push_back(rule);
            }
        }
    }
    return config;
}

BackupRequest BackupSelectionOverrides(const KnotLinkCommandRequest& request) {
    BackupRequest result;
    for (const auto& item : KnotLinkKeyValueCodec::DecodeOperationList(request.GetEncoded("backup_whitelist"))) {
        result.backupWhitelist.push_back(utf8_to_wstring(item));
    }
    result.protect = ParseBoolean(request.Get("protect", "false")).value_or(false);
    result.backupScope = utf8_to_wstring(request.Get("backup_scope"));
    result.scopeDimensions = utf8_to_wstring(request.Get("scope_dimensions"));
    result.scopeAreas = utf8_to_wstring(request.Get("scope_areas"));
    return result;
}

NativeFs::path BackupDirectory(const ResolvedFolder& folder) {
    FolderRewindFormat::StoragePaths paths;
    if (FolderRewindFormat::TryResolveStoragePaths(
            folder.config.backupPath, folder.folderName, folder.folderPath, paths)) {
        return paths.backupSubDir;
    }
    return JoinPath(folder.config.backupPath, folder.folderName);
}

std::optional<std::wstring> LatestBackup(const ResolvedFolder& folder) {
    const auto directory = BackupDirectory(folder);
    const auto history = GetHistoryEntriesForWorld(folder.configIndex, folder.folderName);
    for (auto current = history.rbegin(); current != history.rend(); ++current) {
        std::error_code error;
        if (NativeFs::is_regular_file(directory / current->backupFile, error) && !error) {
            return current->backupFile;
        }
    }
    return std::nullopt;
}

KnotLinkProtocolFormatter::Fields EventTargetFields(const ResolvedFolder& folder) {
    return {
        {"config", wstring_to_utf8(folder.config.configId)},
        {"folder", wstring_to_utf8(folder.folderName)}};
}

} // namespace

namespace {
interop::Backend DesktopBackend() {
    interop::Backend b;
    b.paths = GetAppPaths();
    b.configs = [] { return SnapshotConfigState().configs; };
    b.history = [](int index, const Config&) { return GetHistoryEntriesForConfig(index); };
    b.backup = [](const BackupRequest& req, BackupExecutionOptions opts, std::stop_token token) {
        MyFolder folder{req.sourcePath.wstring(), req.world.relativePath,
                        req.displayName,          req.config,
                        req.legacyConfigIndex,    -1};
        return RunDesktopBackup(folder, req.comment, token, std::move(opts), &req);
    };
    b.verify = [](const RestoreRequest& r, std::stop_token st) {
        return PreflightDesktopRestore(r.config, r.world.relativePath, r.archive.wstring(),
                                       r.mode == RestoreMode::Clean ? 0 : 1, st, &r);
    };
    b.cloudUpload = [](const Config& c, int index, const HistoryEntry& entry, std::stop_token stop) {
        if (stop.stop_requested() || g_appState.profileRecoveryRequired.load() || !CanUseCloudActions(c)) return CloudCommandResult{};
        return UploadHistoryEntry(c, index, entry);
    };
    b.cloudHistoryPull = [](const Config& c, int index, std::stop_token stop) {
        if (stop.stop_requested() || g_appState.profileRecoveryRequired.load() || !CanUseCloudActions(c)) return CloudSyncResult{};
        return SyncConfigFromCloud(c, index, CloudSyncMode::HistoryOnly);
    };
    b.restore = ExecuteInteropDesktopRestore;
    b.restoreWhitelist = [] { return SettingsState().restoreWhitelist; };
    b.setImportance = [](const Config& c, const std::wstring& world, const std::wstring& file, bool flag) {
        if (g_appState.profileRecoveryRequired.load())
            return ImportanceResult{};
        return GetHistoryRepository().SetImportance(c, world, file, flag, GetAppPaths().HistoryFile(),
                                                    SnapshotConfigState().configs);
    };
    return b;
}
} // namespace
struct KnotLinkService::Implementation {
    std::unique_ptr<interop::Listener> minecraft;
    std::unique_ptr<::knotlink::SignalSender> sender;
    std::unique_ptr<::knotlink::OpenSocketResponser> responder;
    KnotLinkCommandDispatcher dispatcher;
    KnotLinkCallbackTracker callbacks;
};

class KnotLinkService::ContextScope {
public:
    explicit ContextScope(std::shared_ptr<KnotLinkCommandContext> context)
        : scope_(std::move(context)) {}

    ~ContextScope() = default;

private:
    KnotLinkCommandScope scope_;
};

KnotLinkService::KnotLinkService()
    : implementation_(std::make_unique<Implementation>()) {
    implementation_->dispatcher.SetHandler(
        [this](const std::shared_ptr<KnotLinkCommandContext>& context) {
            return HandleRequest(context);
        });
}

KnotLinkService::~KnotLinkService() {
    Stop();
}

bool KnotLinkService::Start() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (running_.load()) {
        return true;
    }
    try {
        if (!implementation_->minecraft)
            implementation_->minecraft =
                std::make_unique<interop::Listener>(DesktopBackend(), interop::UserDirectory());
        running_.store(true);
        MB_LOG_INFO(logging::LogCategory::KnotLink,
            "knotlink.service.started", "KnotLink service started");
        return true;
    } catch (const std::exception& error) {
        implementation_->responder.reset();
        implementation_->sender.reset();
        MB_LOG_ERROR(logging::LogCategory::KnotLink,
            "knotlink.service.start_failed",
            "KnotLink initialization failed: {}", error.what());
        running_.store(false);
        return false;
    }
}

void KnotLinkService::Stop() {
    std::unique_ptr<::knotlink::OpenSocketResponser> responder;
    std::unique_ptr<::knotlink::SignalSender> sender;
    std::unique_ptr<interop::Listener> minecraft;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        running_.store(false);
        minecraft = std::move(implementation_->minecraft);
        responder = std::move(implementation_->responder);
        sender = std::move(implementation_->sender);
    }
    responder.reset();
    sender.reset();
}

bool KnotLinkService::IsRunning() const noexcept {
    std::lock_guard lock(lifecycleMutex_);
    return implementation_->minecraft && implementation_->minecraft->Online();
}

std::string KnotLinkService::InteropStatus() const {
    std::lock_guard lock(lifecycleMutex_);
    return implementation_->minecraft ? implementation_->minecraft->Status().dump() : "{}";
}

std::shared_ptr<KnotLinkCommandContext> KnotLinkService::CurrentCommandContext() {
    return KnotLinkCommandScope::Current();
}

std::recursive_mutex& KnotLinkService::ModConversationMutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

void KnotLinkService::Broadcast(
    std::string_view eventName,
    const KnotLinkProtocolFormatter::Fields& fields,
    const std::shared_ptr<KnotLinkCommandContext>& context) {
    if (running_.load())
        return;
    const auto effectiveContext = context ? context : KnotLinkCommandScope::Current();
    if ((eventName == "command_completed" || eventName == "command_failed") && effectiveContext
        && effectiveContext->request.command == "BACKUP"
        && ParseBoolean(effectiveContext->request.Get("protect", "false")).value_or(false)
        && effectiveContext->terminalPublished.exchange(true)) return;
    implementation_->callbacks.ObserveEvent(eventName, fields, effectiveContext.get());
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (!implementation_->sender) {
        return;
    }
    implementation_->sender->emitt(KnotLinkProtocolFormatter::FormatEvent(
        effectiveContext.get(), eventName, fields));
}

void KnotLinkService::BroadcastLegacyPayload(std::string_view payload) {
    KnotLinkProtocolFormatter::Fields fields;
    std::string eventName;
    try {
        const auto parsed = KnotLinkKeyValueCodec::Parse(payload);
        const auto event = parsed.values.find("event");
        if (event == parsed.values.end() || event->second.empty()) {
            return;
        }
        eventName = event->second;
        for (const auto& [key, value] : parsed.values) {
            if (key != "event") {
                fields.emplace_back(key, value);
            }
        }
    } catch (const KnotLinkProtocolError&) {
        std::size_t start = 0;
        while (start <= payload.size()) {
            const std::size_t end = payload.find(';', start);
            const std::string_view segment =
                payload.substr(start, end == std::string_view::npos
                                          ? payload.size() - start
                                          : end - start);
            const std::size_t separator = segment.find('=');
            if (separator != std::string_view::npos && separator > 0) {
                const std::string key =
                    KnotLinkKeyValueCodec::NormalizeKey(segment.substr(0, separator));
                const std::string value(segment.substr(separator + 1));
                if (key == "event") {
                    eventName = value;
                } else {
                    fields.emplace_back(key, value);
                }
            }
            if (end == std::string_view::npos) {
                break;
            }
            start = end + 1;
        }
    }
    if (!eventName.empty()) {
        Broadcast(eventName, fields);
    }
}

std::string KnotLinkService::HandlePayload(
    std::string_view payload) {
    return implementation_->dispatcher.Dispatch(payload);
}

std::string KnotLinkService::HandleRequest(
    const std::shared_ptr<KnotLinkCommandContext>& context) {
    const auto& request = context->request;
    auto error = [&](std::string_view message,
                     KnotLinkProtocolFormatter::Fields fields = {}) {
        fields.emplace_back("command", request.command);
        return KnotLinkProtocolFormatter::FormatError(
            context.get(), message, fields);
    };
    auto ok = [&](KnotLinkProtocolFormatter::Fields fields = {}) {
        return KnotLinkProtocolFormatter::FormatOk(*context, fields);
    };

    if (request.command == "PING") {
        return ok({{"message", "pong"}, {"version", ApplicationVersion()}});
    }
    if (request.command == "GET_CAPABILITIES") {
        return ok({
            {"content_type", "application/json"},
            {"encoding", "percent"},
            {"manifest_version", std::string(KnotLinkCapabilities::ManifestVersion)},
            {"func_list", std::string(KnotLinkCapabilities::ManifestJson())}});
    }
    if (request.command == "GET_STATUS") {
        const std::string enabled = SettingsState().enableKnotLink ? "True" : "False";
        const std::string initialized = IsRunning() ? "True" : "False";
        const std::string activeTaskCount =
            std::to_string(TaskCoordinator::Instance().ActiveTaskCount());
        const std::string data =
            "enabled=" + enabled +
            ";initialized=" + initialized +
            ";active_tasks=" + activeTaskCount;
        Broadcast("status",
                  {{"enabled", enabled},
                   {"initialized", initialized},
                   {"active_tasks", activeTaskCount}},
                  context);
        return ok({{"data", data}});
    }
    if (request.command == "LIST_CONFIGS") {
        std::vector<std::string> records;
        {
            auto configAccess = g_appState.configuration.Write();
            for (const auto& [index, config] : configAccess.ReadConfigs()) {
                (void)index;
                records.push_back(
                    wstring_to_utf8(config.configId) + "," + config.name);
            }
        }
        const std::string data = JoinDelimited(records);
        Broadcast("list_configs", {{"data", data}}, context);
        return ok({{"data", data}});
    }
    if (request.command == "LIST_FOLDERS") {
        const auto resolved = ResolveConfig(request.Get("config_id"));
        if (!resolved.has_value()) {
            return error("Unknown or missing config_id.");
        }
        const auto& [configIndex, config] = *resolved;
        (void)configIndex;
        std::vector<std::string> folders;
        for (const auto& folder : config.worlds) {
            folders.push_back(wstring_to_utf8(folder.first));
        }
        const std::string data = JoinDelimited(folders);
        Broadcast("list_folders",
                  {{"config", wstring_to_utf8(config.configId)}, {"data", data}},
                  context);
        return ok({{"data", data}});
    }
    if (request.command == "LIST_BACKUPS") {
        std::string targetError;
        const auto folder = ResolveFolder(request, targetError);
        if (!folder.has_value()) {
            return error(targetError);
        }
        std::vector<std::string> archiveNames;
        const auto directory = BackupDirectory(*folder);
        std::error_code iteratorError;
        if (NativeFs::exists(directory)) {
            for (const auto& entry :
                 NativeFs::directory_iterator(directory, iteratorError)) {
                if (!iteratorError && entry.is_regular_file() &&
                    IsSupportedBackupArchive(entry.path())) {
                    archiveNames.push_back(
                        wstring_to_utf8(entry.path().filename().wstring()));
                }
            }
        }
        const std::string data = JoinDelimited(archiveNames);
        auto fields = EventTargetFields(*folder);
        fields.emplace_back("data", data);
        Broadcast("list_backups", fields, context);
        return ok({{"data", data}});
    }
    if (request.command == "GET_CONFIG") {
        const auto resolved = ResolveConfig(request.Get("config_id"));
        if (!resolved.has_value()) {
            return error("Unknown or missing config_id.");
        }
        const auto& [configIndex, config] = *resolved;
        (void)configIndex;
        const std::string mode = BackupModeName(config.backupMode);
        const std::string format = wstring_to_utf8(config.zipFormat);
        const std::string keepCount = std::to_string(config.keepCount);
        const std::string data =
            "name=" + config.name +
            ";backup_mode=" + mode +
            ";format=" + format +
            ";keep_count=" + keepCount;
        Broadcast("get_config",
                  {{"config", wstring_to_utf8(config.configId)},
                   {"name", config.name},
                   {"backup_mode", mode},
                   {"format", format},
                   {"keep_count", keepCount}},
                  context);
        return ok({{"data", data}});
    }

    if (const auto callbackError = implementation_->callbacks.Validate(request)) {
        return error(*callbackError, {{"code", "callback_mismatch"}});
    }
    if (request.command == "HANDSHAKE_RESPONSE") {
        const std::string version = request.Get("mod_version");
        if (version.empty()) {
            return error("Missing mod_version.");
        }
        auto& mod = g_appState.knotLinkMod;
        mod.modDetected = true;
        mod.modVersion = version;
        mod.versionCompatible = KnotLinkModInfo::IsVersionCompatible(
            version, KnotLinkModInfo::MIN_MOD_VERSION);
        mod.notifyFlag(&KnotLinkModInfo::handshakeReceived);
        return ok({
            {"compatible", mod.versionCompatible.load() ? "true" : "false"},
            {"minimum_mod_version", KnotLinkModInfo::MIN_MOD_VERSION}});
    }
    if (request.command == "WORLD_SAVED") {
        g_appState.knotLinkMod.notifyFlag(&KnotLinkModInfo::worldSaveComplete);
        return ok({{"message", "World save acknowledged."}});
    }
    if (request.command == "WORLD_SAVE_AND_EXIT_COMPLETE") {
        if (g_appState.hotkeyRestoreState != HotRestoreState::WAITING_FOR_MOD) {
            return error("MineBackup is not waiting for world save-and-exit.");
        }
        g_appState.isRespond = true;
        g_appState.knotLinkMod.notifyFlag(
            &KnotLinkModInfo::worldSaveAndExitComplete);
        return ok({{"message", "World save-and-exit acknowledged."}});
    }
    if (request.command == "REJOIN_RESULT") {
        const std::string result = LowerAscii(request.Get("result"));
        if (result != "success" && result != "failure") {
            return error("result must be success or failure.");
        }
        g_appState.knotLinkMod.rejoinSuccess = result == "success";
        g_appState.knotLinkMod.notifyFlag(
            &KnotLinkModInfo::rejoinResponseReceived);
        return ok({{"message", "Rejoin result acknowledged."}});
    }

    auto submit = [&](std::wstring taskName,
                      std::vector<std::wstring> resources,
                      std::function<KnotLinkCommandResult()> work) {
        Broadcast("command_accepted", {{"command", request.command}}, context);
        const bool queued = TaskCoordinator::Instance().Submit(
            std::move(taskName), std::move(resources),
            [this, context, command = request.command, work = std::move(work)](
                std::stop_token) mutable {
                ContextScope scope(context);
                Broadcast("command_started", {{"command", command}}, context);
                try {
                    auto result = work();
                    result.fields.emplace_back("command", command);
                    result.fields.emplace_back("message", result.message);
                    Broadcast(result.success ? "command_completed" : "command_failed",
                        result.fields, context);
                } catch (const std::exception& exception) {
                    Broadcast("command_failed",
                              {{"command", command}, {"message", exception.what()}},
                              context);
                } catch (...) {
                    Broadcast("command_failed",
                              {{"command", command},
                               {"message", "Unknown task failure."}},
                              context);
                }
            });
        if (!queued) {
            Broadcast("command_failed",
                      {{"command", request.command},
                       {"message", "Application is shutting down."}},
                      context);
            return error("Application is shutting down.");
        }
        return ok({{"message", "Command accepted."}});
    };

    if (request.command == "BACKUP") {
        std::string targetError;
        auto folder = ResolveFolder(request, targetError);
        if (!folder.has_value()) {
            return error(targetError);
        }
        auto config =
            ApplyBackupOverrides(request, folder->config, targetError);
        if (!config.has_value()) {
            return error(targetError);
        }
        folder->config = std::move(*config);
        const MyFolder target = folder->ToMyFolder();
        const std::wstring comment = utf8_to_wstring(request.Get("comment"));
        return submit(
            L"KnotLink v2 backup",
            {TaskCoordinator::WorldResourceKey(target.config.configId, target.path)},
            [this, context, target, comment, overrides = BackupSelectionOverrides(request)] {
                BackupExecutionOptions options;
                if (overrides.protect) options.onProtectedCommit = [this, context](const BackupResult& local) {
                    Broadcast("command_completed", {{"command", "BACKUP"}, {"message", ToString(local.code)},
                        {"result", local.outcome == BackupOutcome::Created ? "created" : "reused"},
                        {"file", wstring_to_utf8(local.historyEntry->backupFile)}, {"important", "true"}}, context);
                };
                const auto result = RunDesktopBackup(target, comment,
                    TaskCoordinator::CurrentStopToken(), std::move(options), &overrides);
                KnotLinkCommandResult completion{IsSuccessful(result.code), ToString(result.code)};
                if (!overrides.protect) {
                    switch (result.outcome) {
                        case BackupOutcome::Created: return KnotLinkCommandResult{true, "Backup created."};
                        case BackupOutcome::NoChanges: return KnotLinkCommandResult{true, "No changes."};
                        case BackupOutcome::Rejected: return KnotLinkCommandResult{false, "Backup rejected."};
                        case BackupOutcome::Failed: return KnotLinkCommandResult{false, "Backup failed."};
                    }
                }
                if (overrides.protect && result.code == OperationCode::Cancelled) {
                    completion.fields.emplace_back("reason", "canceled");
                }
                if (overrides.protect && completion.success) {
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
            });
    }
    if (request.command == "BACKUP_ALL") {
        const auto resolved = ResolveConfig(request.Get("config_id"));
        if (!resolved.has_value()) {
            return error("Unknown or missing config_id.");
        }
        std::string overrideError;
        const auto overridden =
            ApplyBackupOverrides(request, resolved->second, overrideError);
        if (!overridden.has_value()) {
            return error(overrideError);
        }
        std::vector<MyFolder> targets;
        std::vector<std::wstring> resources;
        for (std::size_t index = 0; index < overridden->worlds.size(); ++index) {
            const auto& world = overridden->worlds[index];
            const std::wstring path =
                JoinPath(overridden->saveRoot, world.first).wstring();
            targets.push_back({
                path, world.first, world.second, *overridden,
                resolved->first, static_cast<int>(index)});
            resources.push_back(
                TaskCoordinator::WorldResourceKey(overridden->configId, path));
        }
        const std::wstring comment = utf8_to_wstring(request.Get("comment"));
        return submit(
            L"KnotLink v2 backup all", std::move(resources),
            [this, context, targets = std::move(targets), comment,
             overrides = BackupSelectionOverrides(request)] {
                DesktopTaskNotice notice(L"backup", targets.empty()?L"MineBackup":utf8_to_wstring(targets.front().config.name));
                Broadcast("backup_all_started", {}, context);
                int created = 0;
                int unchanged = 0;
                int failed = 0;
                for (const auto& target : targets) {
                    switch (RunDesktopBackup(target, comment, TaskCoordinator::CurrentStopToken(), {}, &overrides).outcome) {
                        case BackupOutcome::Created: ++created; break;
                        case BackupOutcome::NoChanges: ++unchanged; break;
                        case BackupOutcome::Failed:
                        case BackupOutcome::Rejected: ++failed; break;
                    }
                }
                const bool success = failed == 0;
                notice.Finish(!success ? OperationCode::BackupFailed : created ? OperationCode::Success : OperationCode::NoChanges);
                Broadcast(
                    success ? "backup_all_completed" : "backup_all_failed",
                    {{"created", std::to_string(created)},
                     {"unchanged", std::to_string(unchanged)},
                     {"failed", std::to_string(failed)}},
                    context);
                return std::pair{
                    success,
                    "created=" + std::to_string(created) +
                        ", unchanged=" + std::to_string(unchanged) +
                        ", failed=" + std::to_string(failed)};
            });
    }
    if (request.command == "RESTORE") {
        std::string targetError;
        const auto folder = ResolveFolder(request, targetError);
        if (!folder.has_value()) {
            return error(targetError);
        }
        std::wstring backupFile = utf8_to_wstring(request.Get("file"));
        if (backupFile.empty()) {
            const auto latest = LatestBackup(*folder);
            if (!latest.has_value()) {
                return error("No backup is available for the selected folder.");
            }
            backupFile = *latest;
        }
        const std::string mode = LowerAscii(request.Get("mode", "clean"));
        if (mode != "overwrite" && mode != "clean") {
            return error("mode must be overwrite or clean.");
        }
        // The shared restore planner distinguishes independent Partial archives
        // from complete Smart chains and enforces clean-restore confirmation.
        RestoreRequest operationOptions;
        operationOptions.preservePlayerData = ParseBoolean(request.Get("preserve_player_data", "false")).value_or(false);
        operationOptions.confirmPartialClean = ParseBoolean(request.Get("confirm_partial_clean", "false")).value_or(false);
        for (const auto& item : KnotLinkKeyValueCodec::DecodeOperationList(request.GetEncoded("restore_preserve_paths"), true)) {
            operationOptions.restorePreservePaths.push_back(utf8_to_wstring(item));
        }
        const bool hasRestoreWhitelist = request.Has("restore_whitelist");
        std::vector<std::wstring> requestedRestoreWhitelist;
        if (request.Has("restore_whitelist")) {
            for (const auto& item : KnotLinkKeyValueCodec::DecodeOperationList(
                     request.GetEncoded("restore_whitelist"))) {
                requestedRestoreWhitelist.push_back(utf8_to_wstring(item));
            }
        }
        const auto currentSave =
            ParseBoolean(request.Get("current_save", "false")).value_or(false);
        if (currentSave) {
            const MyFolder target = folder->ToMyFolder();
            const std::string requestId = context->metadata.requestId;
            return submit(
                L"KnotLink v2 current restore",
                {TaskCoordinator::WorldResourceKey(
                    target.config.configId, target.path)},
                [target, backupFile, mode,
                 requestedRestoreWhitelist = std::move(requestedRestoreWhitelist), requestId,
                 operationOptions, hasRestoreWhitelist] {
                    std::lock_guard conversation(KnotLinkService::ModConversationMutex());
                    const auto plan = PreflightDesktopRestore(target.config, target.name, backupFile,
                        mode == "clean" ? 0 : 1, TaskCoordinator::CurrentStopToken(), &operationOptions);
                    if (!IsSuccessful(plan.code)) {
                        return std::pair{false, std::string("Restore verification failed before world exit.")};
                    }
                    HotRestoreState expected = HotRestoreState::IDLE;
                    if (!g_appState.hotkeyRestoreState.compare_exchange_strong(
                            expected, HotRestoreState::WAITING_FOR_MOD)) {
                        return std::pair{
                            false,
                            std::string("A hot restore is already in progress.")};
                    }
                    g_appState.isRespond = false;
                    const bool modAvailable = PerformModHandshake(
                        "restore", wstring_to_utf8(target.name), 3000, requestId);
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    if (!modAvailable) {
                        g_appState.hotkeyRestoreState = HotRestoreState::IDLE;
                        g_appState.isRespond = false;
                        return std::pair{
                            false,
                            std::string(
                                "A compatible linkage mod is required for "
                                "current-world restore.")};
                    }
                    const bool restored = DoHotRestore(
                        target, false, backupFile,
                        mode == "clean" ? 0 : 1,
                        hasRestoreWhitelist ? &requestedRestoreWhitelist : nullptr, "", requestId,
                        nullptr, &plan, &operationOptions);
                    return std::pair{
                        restored,
                        restored
                            ? std::string("Current-world restore completed.")
                            : std::string("Current-world restore failed.")};
                });
        }
        const Config config = folder->config;
        const std::wstring worldName = folder->folderName;
        return submit(
            L"KnotLink v2 restore",
            {TaskCoordinator::WorldResourceKey(config.configId, folder->folderPath)},
            [config, worldName, backupFile, mode,
             requestedRestoreWhitelist = std::move(requestedRestoreWhitelist),
             operationOptions, hasRestoreWhitelist] {
                const bool restored = DoRestore(
                    config, worldName, backupFile,
                    mode == "clean" ? 0 : 1, "",
                    hasRestoreWhitelist ? &requestedRestoreWhitelist : nullptr,
                    "", nullptr, nullptr, &operationOptions);
                return std::pair{
                    restored,
                    restored ? std::string("Restore completed.")
                             : std::string("Restore failed.")};
            });
    }
    if (request.command == "MARK_IMPORTANT" || request.command == "GET_IMPORTANCE") {
        std::string targetError;
        const auto folder = ResolveFolder(request, targetError);
        if (!folder.has_value()) return error(targetError);
        const std::wstring file = utf8_to_wstring(request.Get("file"));
        if (file.empty()) return error("An exact file is required.");
        const bool marking = request.command == "MARK_IMPORTANT";
        const auto important = ParseBoolean(request.Get("important"));
        if (marking && !important.has_value()) return error("important=true|false is required.");
        if (g_appState.profileRecoveryRequired.load()) {
            return error("Reload the profile before accessing history importance.");
        }
        ImportanceResult result;
        if (marking) {
            result = GetHistoryRepository().SetImportance(folder->config, folder->folderName,
                file, *important, GetAppPaths().HistoryFile(), SnapshotConfigState().configs);
        } else {
            result = GetHistoryRepository().QueryImportance(folder->config, folder->folderName, file);
        }
        if (!result.success) return error(result.error);
        auto fields = KnotLinkProtocolFormatter::Fields{
            {"file", wstring_to_utf8(result.file)},
            {"important", result.important ? "true" : "false"}};
        if (marking) {
            auto eventFields = EventTargetFields(*folder);
            eventFields.insert(eventFields.end(), fields.begin(), fields.end());
            Broadcast("mark_important", eventFields, context);
            fields.emplace_back("message", "Importance flag updated.");
        }
        return ok(fields);
    }

    return error("Unknown command.", {{"code", "unknown_command"}});
}

KnotLinkService& GetKnotLinkService() {
    static KnotLinkService service;
    return service;
}

} // namespace minebackup::knotlink
