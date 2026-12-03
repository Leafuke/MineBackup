#include "MinecraftInterop.h"
#include "FolderRewindFormat.h"
#include "JobDocument.h"
#include "Logging.h"
#include "NativePath.h"
#include "PathIdentity.h"
#include "Sha256.h"
#include "InteropTargetGuard.h"
#include "RuntimeFileLock.h"
#include "WorldIdentity.h"
#include "text_to_text.h"
#include "MineBackupVersion.h"

#include <algorithm>
#include <charconv>

namespace minebackup::interop {
using namespace std::chrono_literals;
namespace {
std::string Ref(const Json& fields) {
    auto bytes = fields.dump();
    Sha256 sha;
    sha.Update(bytes.data(), bytes.size());
    return sha.FinalHex();
}
void AddCatalogDetails(Json& item, const HistoryEntry& entry) {
    if (auto createdAt = FolderRewindFormat::HistoryTimestampToUtc(entry.timestamp_str); !createdAt.empty())
        item["createdAt"] = wstring_to_utf8(createdAt);
    item["comment"] = wstring_to_utf8(entry.comment);
    try {
        Encode(item, MessageLimit - 1024);
    } catch (const Error&) {
        item.erase("comment");
    }
}

Path ArchiveDirectory(const Config& config, const std::wstring& world, const Path& source) {
    FolderRewindFormat::StoragePaths storage;
    if (!FolderRewindFormat::TryResolveStoragePaths(config.backupPath, world, source.wstring(), storage))
        return {};
    return PathIdentity::NormalizeExistingOrProspectivePath(storage.backupSubDir);
}

Target::ArchiveState InspectArchiveDirectory(Path path) {
    using State = Target::ArchiveState;
    if (path.empty())
        return State::Obstructed;
    while (!path.empty()) {
        std::error_code ec;
        const auto status = NativeFs::status(path, ec);
        if (ec == std::errc::not_a_directory || (NativeFs::exists(status) && !NativeFs::is_directory(status)))
            return State::Obstructed;
        if (ec && ec != std::errc::no_such_file_or_directory)
            return State::Unverified;
        if (NativeFs::is_directory(status))
            return State::DirectoryOrMissing;
        // A dangling link is different from a directory that has yet to be created.
        const auto link = NativeFs::symlink_status(path, ec);
        if (NativeFs::is_symlink(link) || (ec && ec != std::errc::no_such_file_or_directory))
            return State::Unverified;
        auto parent = path.parent_path();
        if (parent == path)
            return State::Obstructed;
        path = std::move(parent);
    }
    return State::Unverified;
}

const char* PreferStorageConflict(const char* problem, const char* next) {
    return problem && std::string_view(next) != "storage_conflict" ? problem : next;
}

bool Flag(const Json& options, const char* key) {
    if (!options.contains(key))
        return false;
    if (!options.at(key).is_boolean())
        throw Error("invalid_message");
    return options.at(key).get<bool>();
}
void BackupOptions(const Json& opts) {
    Fields(opts,
           {"explicitTarget", "comment", "protect", "mode", "compression", "whitelist", "blacklist", "scope"});
    if (Flag(opts, "protect") &&
        ((opts.contains("whitelist") && !opts.at("whitelist").empty()) ||
         (opts.contains("blacklist") && !opts.at("blacklist").empty()) ||
         (opts.contains("scope") && opts.at("scope").value("kind", std::string{}) != "full")))
        throw Error("unsupported_option");
    if (opts.contains("comment"))
        Text(opts, "comment");
    if (opts.contains("mode") && opts.at("mode") != "full" && opts.at("mode") != "smart")
        throw Error("unsupported_option");
    if (opts.contains("compression")) {
        const auto& c = opts.at("compression");
        Fields(c, {"method", "level"});
        auto m = Text(c, "method");
        if (m != "LZMA2" && m != "Deflate" && m != "BZip2" && m != "zstd")
            throw Error("unsupported_option");
        if (!c.at("level").is_number_integer() || c.at("level") < (m == "BZip2" || m == "zstd" ? 1 : 0) ||
            c.at("level") > (m == "zstd" ? 22 : 9))
            throw Error("unsupported_option");
    }
    for (auto key : {"blacklist", "whitelist"})
        if (opts.contains(key)) {
            if (!opts.at(key).is_array())
                throw Error("unsupported_option");
            for (auto& rule : opts.at(key))
                if (!rule.is_string())
                    throw Error("unsupported_option");
        }
    if (opts.contains("scope")) {
        const auto& scope = opts.at("scope");
        auto k = Text(scope, "kind");
        if (k == "full")
            Fields(scope, {"kind"});
        else if (k == "selectedRegions") {
            Fields(scope, {"kind", "dimensions", "areas"});
            if (!scope.at("dimensions").is_array() || !scope.at("areas").is_array() || scope.at("areas").empty())
                throw Error("unsupported_option");
            for (auto& d : scope.at("dimensions"))
                if (!d.is_string())
                    throw Error("unsupported_option");
            for (auto& a : scope.at("areas")) {
                if (!a.is_array() || a.size() != 4)
                    throw Error("unsupported_option");
                for (auto& n : a)
                    if (!n.is_number_integer() || n < -30000000 || n > 30000000)
                        throw Error("unsupported_option");
            }
        } else
            throw Error("unsupported_option");
    }
}
} // namespace

MinecraftInterop::MinecraftInterop(Backend backend, Path userDir, Notify notify, Now now)
    : backend_(std::move(backend)), userDir_(std::move(userDir)), receipts_(backend_.paths.stateRoot),
      now_(std::move(now)), windowEnd_(now_() + 120s), notify_(std::move(notify)),
      worker_([this](std::stop_token st) { Run(st); }) {
    ReconcileBackups();
}
MinecraftInterop::~MinecraftInterop() { Stop(); }
void MinecraftInterop::Stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    worker_.request_stop();
    cv_.notify_all();
    if (worker_.joinable())
        worker_.join();
}

std::vector<Target> MinecraftInterop::Targets() const {
    std::vector<Target> targets;
    const auto configs = backend_.configs();
    for (const auto& [index, config] : configs) {
        if (config.pendingLocalBinding || config.configId.empty() || config.saveRoot.empty())
            continue;
        const auto sourceRoot = PathIdentity::NormalizeExistingOrProspectivePath(config.saveRoot);
        if (!sourceRoot.is_absolute())
            continue;
        for (const auto& [name, label] : config.worlds) {
            std::wstring relative;
            if (!JobStorage::TryNormalizeWorldPath(name, relative) || relative != name)
                continue;
            auto source = PathIdentity::NormalizeExistingOrProspectivePath(sourceRoot / relative);
            if (!source.is_absolute())
                continue;
            auto ref = Ref({wstring_to_utf8(config.configId), wstring_to_utf8(name), PathUtf8(source)});
            auto archive = ArchiveDirectory(config, relative, source);
            auto state = InspectArchiveDirectory(archive);
            targets.push_back({index, config, name, std::move(source), std::move(ref), std::move(archive), state});
        }
    }
    return targets;
}

const char* MinecraftInterop::StorageProblem(const Target& target, const std::vector<Target>& targets) {
    using State = Target::ArchiveState;
    if (target.archiveState == State::Obstructed)
        return "target_unverified";
    bool unverified = target.archiveState == State::Unverified;
    for (const auto& other : targets) {
        if (&other == &target || other.archiveState == State::Obstructed)
            continue;
        // An unusable path cannot share a directory. An unverifiable comparison might.
        const auto comparison = PathIdentity::Compare(target.archiveDirectory, other.archiveDirectory, true);
        if (comparison.relation == PathIdentity::Relation::Same)
            return "storage_conflict";
        if (comparison.relation == PathIdentity::Relation::Unknown)
            unverified = true;
    }
    return unverified ? "target_unverified" : nullptr;
}

Target MinecraftInterop::LocalTarget(const Config& config, const std::wstring& world, const Path& source) const {
    const auto targets = Targets();
    const Target* selected = nullptr;
    for (const auto& target : targets) {
        if (target.config.configId != config.configId || target.world != world)
            continue;
        if (selected)
            throw Error("target_unverified");
        selected = &target;
    }
    if (!selected)
        throw Error("target_unverified");
    if (const auto problem = StorageProblem(*selected, targets))
        throw Error(problem);
    const auto requestedArchive = ArchiveDirectory(config, world, source);
    if (requestedArchive.empty())
        throw Error("target_unverified");
    const auto comparison = PathIdentity::Compare(requestedArchive, selected->archiveDirectory, true);
    if (comparison.relation == PathIdentity::Relation::Unknown)
        throw Error("target_unverified");
    if (comparison.relation == PathIdentity::Relation::Different)
        throw Error("stale_binding");
    return *selected;
}
std::string MinecraftInterop::ArchiveRef(const Target& target, const HistoryEntry& entry, const Path& archive,
                                         bool local) {
    Json evidence = {target.ref, wstring_to_utf8(entry.backupFile), wstring_to_utf8(entry.timestamp_str)};
    if (local) {
        auto identity = RestoreTree::Identity(archive);
        if (!identity)
            throw Error("target_unverified");
        evidence.push_back(*identity);
        evidence.push_back(NativeFs::file_size(archive));
        evidence.push_back(NativeFs::last_write_time(archive).time_since_epoch().count());
    }
    return Ref(evidence);
}
void MinecraftInterop::ReconcileBackups() {
    for (const auto& [op, candidate] : receipts_.PendingBackups()) {
        try {
            const auto targets = Targets();
            for (const auto& t : targets)
                if (candidate.at("targetRef") == t.ref && !StorageProblem(t, targets)) {
                    for (auto& [item, entry] : Archives(t))
                        if (item.at("local") == true && item.at("backupRef") == candidate.at("backupRef") &&
                            (!candidate.at("protect").get<bool>() || entry.isImportant)) {
                            receipts_.Update(op, [&](Json& s) {
                                s["state"] = "finished";
                                s.erase("phase");
                                s["result"] = {{"outcome", "succeeded"},
                                               {"effect", "created"},
                                               {"backupRef", item.at("backupRef")}};
                                if (candidate.at("protect") == true)
                                    s["result"]["important"] = true;
                                if (candidate.contains("warningCodes"))
                                    s["warningCodes"] = candidate.at("warningCodes");
                                else if (candidate.value("degraded", false))
                                    s["warningCodes"] = {"coordination_lost"};
                                else
                                    s.erase("warningCodes");
                            });
                            break;
                        }
                }
        } catch (...) { /* Keep unresolved until the recorded artifact can be verified. */
        }
    }
}
std::vector<std::pair<Json, HistoryEntry>> MinecraftInterop::Archives(const Target& target) const {
    std::vector<std::pair<Json, HistoryEntry>> out;
    auto entries = backend_.history(target.index, target.config);
    for (auto i = entries.rbegin(); i != entries.rend(); ++i) {
        if (!WorldIdentity::Matches(target.config, target.world, *i))
            continue;
        Path leaf(i->backupFile);
        if (leaf.empty() || leaf.has_parent_path() || leaf == "." || leaf == "..")
            continue;
        auto p = target.archiveDirectory / leaf;
        std::error_code ec;
        bool local = NativeFs::is_regular_file(p, ec);
        out.emplace_back(Json{{"backupRef", ArchiveRef(target, *i, p, local)},
                              {"label", wstring_to_utf8(i->backupFile)},
                              {"completeness", FolderRewindFormat::IsPartialBackupType(i->backupFile) ||
                                                       FolderRewindFormat::IsPartialBackupType(i->backupType)
                                                   ? "partial"
                                                   : "complete"},
                              {"local", local},
                              {"important", i->isImportant}},
                         *i);
    }
    return out;
}
std::string MinecraftInterop::Handle(std::string_view bytes) {
    Json response = {{"v", 3}, {"type", "reply"}, {"instanceId", instance_}, {"ok", false}};
    try {
        auto req = Decode(bytes);
        response["rid"] = Id(req, "rid");
        if (!req.at("v").is_number_integer() || req.at("v") != 3)
            throw Error("protocol_mismatch");
        if (Id(req, "instanceId") != instance_)
            throw Error("wrong_instance");
        auto body = Dispatch(Text(req, "type"), req.at("body"));
        response["ok"] = true;
        response["body"] = std::move(body);
        return Encode(response);
    } catch (const Error& e) {
        response["error"] = {{"code", e.what()}};
        if (std::string_view(e.what()) == "protocol_mismatch")
            response["error"]["supportedMajor"] = 3;
    } catch (const Json::exception&) {
        response["error"] = {{"code", "invalid_message"}};
    } catch (...) {
        response["error"] = {{"code", "operation_failed"}};
    }
    response["ok"] = false;
    response.erase("body");
    return Encode(response);
}
Json MinecraftInterop::Status(bool detailed) const {
    std::lock_guard lock(mutex_);
    Json status = {{"accepting", !stopping_}, {"activeOperations", receipts_.Active()}};
    if (detailed) {
        status["pendingOperations"] = receipts_.StatusRows();
        status["recentOperations"] = receipts_.Recent();
    }
    return status;
}
Json MinecraftInterop::Dispatch(const std::string& type, const Json& body) {
    if (type == "hello") {
        Fields(body, {});
        std::lock_guard lock(mutex_);
        auto now = now_();
        if (now >= windowEnd_) {
            window_ = NewId();
            windowEnd_ = now + 120s;
        }
        Json hello = {
            {"product", "minebackup"},
            {"domainId", Domain()},
            {"appVersion", MINEBACKUP_VERSION_STRING},
            {"protocolMajor", 3},
            {"pluginState", "notApplicable"},
            {"minecraftInterop", "ready"},
            {"capabilities",
             {"backup", "catalog", "hotBackup", "protect", "importance", "backupAll", "backupOverrides",
              "selectedRegions", "restoreIntegrated", "restoreSidecar", "restorePreservePaths",
              "preservePlayerData", "partialCleanConfirm"}},
            {"admissionRef", window_},
            {"admissionTtlMs", std::chrono::duration_cast<std::chrono::milliseconds>(windowEnd_ - now).count()}};
        if (backend_.cloudUpload) hello["capabilities"].push_back("cloudUpload");
        if (backend_.cloudHistoryPull) hello["capabilities"].push_back("cloudHistoryPull");
        return hello;
    }
    if (type == "match" || type == "bind")
        return Match(body, type == "bind");
    if (type == "leave" || type == "sync") {
        Fields(body, {"sessionId", "bindingId"});
        auto session = Id(body, "sessionId"), bound = Id(body, "bindingId");
        std::lock_guard lock(mutex_);
        auto it = bindings_.find(session);
        if (it == bindings_.end() && type == "leave")
            return Json::object();
        if (it == bindings_.end() || it->second.id != bound)
            throw Error("stale_binding");
        if (type == "leave") {
            bindings_.erase(it);
            cv_.notify_all();
            return Json::object();
        }
        Json ops = receipts_.ActiveForSession(session);
        for (auto& [id, s] : steps_)
            if (s.owner == session &&
                std::none_of(ops.begin(), ops.end(), [&](const Json& row) { return row.at("operationId") == id; }))
                ops.push_back({{"operationId", id}, {"rev", receipts_.Get(id).at("rev")}});
        return {{"operations", std::move(ops)}};
    }
    if (type == "catalog")
        return Catalog(body);
    if (type == "submit")
        return Submit(body);
    if (type == "step")
        return GameStep(body);
    if (type == "get") {
        Fields(body, {"operationId", "sessionId"});
        auto id = Id(body, "operationId");
        std::lock_guard lock(mutex_);
        auto snap = receipts_.Get(id);
        if (auto i = steps_.find(id); i != steps_.end() && snap.contains("step") &&
                                      body.value("sessionId", i->second.owner) == i->second.owner) {
            snap["step"]["remainingMs"] = std::max<std::int64_t>(
                0, std::chrono::duration_cast<std::chrono::milliseconds>(i->second.deadline - now_()).count());
        } else
            snap.erase("step");
        return snap;
    }
    throw Error("unsupported_option");
}
Json MinecraftInterop::Match(const Json& body, bool bind) {
    if (bind)
        Fields(body, {"sessionId", "worldRoot", "environment", "targetRef", "handoffId"});
    else
        Fields(body, {"sessionId", "worldRoot", "environment"});
    auto session = Id(body, "sessionId"), env = Text(body, "environment");
    auto world = FromUtf8(Text(body, "worldRoot"));
    if (!world.is_absolute() || (env != "integrated" && env != "dedicated"))
        throw Error("invalid_message");
    std::error_code ec;
    if (!NativeFs::is_directory(world, ec) || ec)
        throw Error("target_unverified");
    Json matches = Json::array();
    std::optional<Target> chosen;
    const auto wanted = bind ? Text(body, "targetRef") : std::string{};
    const auto activeRoot = PathIdentity::NormalizeExistingOrProspectivePath(world);
    const auto targets = Targets();
    const char* problem = nullptr;
    for (const auto& t : targets) {
        if (bind && t.ref != wanted)
            continue;
        const bool same = NativeFs::exists(t.root, ec) && NativeFs::equivalent(world, t.root, ec);
        if (!same || ec) {
            if (ec && (bind || t.root == activeRoot))
                problem = PreferStorageConflict(problem, "target_unverified");
            continue;
        }
        if (const auto invalid = StorageProblem(t, targets)) {
            problem = PreferStorageConflict(problem, invalid);
            continue;
        }
        if (bind) {
            if (chosen)
                throw Error("target_ambiguous");
            chosen = t;
        } else {
            matches.push_back({{"targetRef", t.ref},
                               {"label", t.config.name + "/" + wstring_to_utf8(t.world)},
                               {"scope", "world"},
                               {"cloudUpload", t.config.cloudSyncEnabled && !t.config.rcloneRemotePath.empty() && bool(backend_.cloudUpload)},
                               {"cloudHistoryPull", t.config.cloudSyncEnabled && !t.config.rcloneRemotePath.empty() && bool(backend_.cloudHistoryPull)}});
        }
    }
    if (problem && (bind ? !chosen : matches.empty()))
        throw Error(problem);
    if (!bind)
        return {{"targets", matches}};
    if (!chosen)
        throw Error("target_not_found");
    if (!RestoreTree::Identity(world))
        throw Error("target_unverified");
    std::optional<std::string> confirmedHandoff, oldOwner;
    if (body.contains("handoffId")) {
        auto handoff = Id(body, "handoffId");
        auto identity = RestoreTree::Identity(world);
        if (env == "dedicated" && identity && ProbeRuntimeWorldUse(world).state == FileUseState::Occupied) {
            auto op = receipts_.ProvenLaunch(chosen->ref, handoff, *identity);
            if (op) {
                oldOwner = receipts_.Owner(*op);
                if (receipts_.LaunchReleased(*op))
                    confirmedHandoff = handoff;
                else if (TargetGuard::ReleaseLaunch(userDir_ / "guards", *op, Domain(), world)) {
                    receipts_.ConfirmLaunch(*op);
                    confirmedHandoff = handoff;
                }
            }
        }
    }
    std::lock_guard lock(mutex_);
    if (confirmedHandoff && oldOwner && *oldOwner != session)
        bindings_.erase(*oldOwner);
    if (!bindings_.contains(session) && bindings_.size() >= 256)
        throw Error("busy");
    auto [it, inserted] = bindings_.try_emplace(
        session, Binding{session, NewId(), chosen->ref, env, world, RestoreTree::Identity(world)});
    if (!inserted && (it->second.target != chosen->ref || it->second.environment != env))
        throw Error("stale_binding");
    if (now_() >= windowEnd_) {
        window_ = NewId();
        windowEnd_ = now_() + 120s;
    }
    Json response = {{"bindingId", it->second.id},
                     {"targetRef", chosen->ref},
                     {"admissionRef", window_},
                     {"admissionTtlMs",
                      std::max<std::int64_t>(
                          0, std::chrono::duration_cast<std::chrono::milliseconds>(windowEnd_ - now_()).count())}};
    if (confirmedHandoff)
        response["handoffId"] = *confirmedHandoff;
    return response;
}
bool MinecraftInterop::HasBinding(const Path& root) const {
    std::lock_guard lock(mutex_);
    for (const auto& [id, b] : bindings_) {
        std::error_code ec;
        if (NativeFs::equivalent(root, b.root, ec) && !ec)
            return true;
    }
    return false;
}
Json MinecraftInterop::Catalog(const Json& body) {
    Fields(body, {"view", "configRef", "targetRef", "backupRef", "limit", "cursor"});
    auto view = Text(body, "view");
    if (view == "status")
        return Status();
    Json items = Json::array();
    if (view == "configs" || view == "config") {
        for (auto& [index, c] : backend_.configs()) {
            Json item = {{"configRef", wstring_to_utf8(c.configId)}, {"label", c.name}};
            if (view == "config" && item.at("configRef") == Text(body, "configRef"))
                return item;
            items.push_back(item);
        }
        if (view == "config")
            throw Error("target_not_found");
    } else if (view == "targets") {
        const auto targets = Targets();
        const auto config = Text(body, "configRef");
        const char* problem = nullptr;
        for (const auto& t : targets) {
            if (wstring_to_utf8(t.config.configId) != config)
                continue;
            if (const auto invalid = StorageProblem(t, targets))
                problem = PreferStorageConflict(problem, invalid);
            else
                items.push_back({{"targetRef", t.ref}, {"label", wstring_to_utf8(t.world)}, {"scope", "world"}});
        }
        if (items.empty() && problem)
            throw Error(problem);
    } else if (view == "backups" || view == "latest" || view == "importance") {
        auto targets = Targets();
        auto ref = Text(body, "targetRef");
        auto it = std::find_if(targets.begin(), targets.end(), [&](auto& t) { return t.ref == ref; });
        if (it == targets.end())
            throw Error("target_not_found");
        if (const auto invalid = StorageProblem(*it, targets))
            throw Error(invalid);
        for (auto& [item, entry] : Archives(*it)) {
            if (view == "importance") {
                if (item.at("backupRef") == Text(body, "backupRef"))
                    return {{"backupRef", item.at("backupRef")}, {"important", item.at("important")}};
                continue;
            }
            if (view == "latest" && item.at("local") != true)
                continue;
            AddCatalogDetails(item, entry);
            if (view == "latest")
                return item;
            items.push_back(std::move(item));
        }
        if (view != "backups")
            throw Error("stale_ref");
    } else
        throw Error("unsupported_option");
    if (body.contains("limit") && !body.at("limit").is_number_integer())
        throw Error("invalid_message");
    auto limit = body.value("limit", 100);
    if (limit < 1 || limit > 100)
        throw Error("invalid_message");
    Json pagination = body;
    pagination.erase("cursor");
    pagination.erase("limit");
    auto tag = Ref({Domain(), pagination, items});
    std::size_t offset = 0;
    if (body.contains("cursor")) {
        auto c = Text(body, "cursor");
        auto dot = c.find('.');
        if (dot == std::string::npos || c.substr(0, dot) != tag)
            throw Error("cursor_expired");
        auto [end, err] = std::from_chars(c.data() + dot + 1, c.data() + c.size(), offset);
        if (err != std::errc{} || end != c.data() + c.size() || offset >= items.size())
            throw Error("cursor_expired");
    }
    Json page = {{"items", Json::array()}};
    auto end = std::min(items.size(), offset + static_cast<std::size_t>(limit));
    std::size_t used = 16; // The items key and enclosing JSON.
    for (; offset < end; ++offset) {
        auto bytes = Encode(items[offset]).size() + 1;
        if (!page["items"].empty() && used + bytes > MessageLimit / 2)
            break;
        page["items"].push_back(items[offset]);
        used += bytes;
    }
    if (offset < items.size())
        page["nextCursor"] = tag + "." + std::to_string(offset);
    return page;
}
Json MinecraftInterop::Submit(const Json& b) {
    // Serialize only new submissions; status and action callbacks do not need this lock.
    std::lock_guard admission(admissionMutex_);
    Fields(b, {"operationId", "admissionRef", "sessionId", "bindingId", "kind", "targetRef", "options"});
    auto id = Id(b, "operationId"), session = Id(b, "sessionId"), kind = Text(b, "kind"),
         ref = Text(b, "targetRef");
    auto options = b.at("options");
    bool explicitTarget = Flag(options, "explicitTarget");
    Json intent = b;
    intent.erase("admissionRef");
    intent.erase("bindingId");
    if (auto existing = receipts_.Existing(intent))
        return *existing;
    if (kind == "backup" || kind == "backupAll") {
        BackupOptions(options);
        if (kind == "backupAll" && (!explicitTarget || options.contains("protect")))
            throw Error("unsupported_option");
    } else if (kind == "restore") {
        Fields(options, {"backupRef", "mode", "explicitTarget", "preservePlayerData", "whitelist", "preservePaths",
                         "confirmPartialClean"});
        if (options.contains("mode") && options.at("mode") != "overwrite" && options.at("mode") != "clean")
            throw Error("unsupported_option");
        Flag(options, "preservePlayerData");
        Flag(options, "confirmPartialClean");
        for (auto k : {"whitelist", "preservePaths"})
            if (options.contains(k)) {
                if (!options[k].is_array())
                    throw Error("unsupported_option");
                for (auto& e : options[k])
                    if (!e.is_string())
                        throw Error("unsupported_option");
            }
    } else if (kind == "cloudUpload" && backend_.cloudUpload) {
        Fields(options, {"backupRef"});
    } else if (kind == "cloudHistoryPull" && backend_.cloudHistoryPull) {
        Fields(options, {});
    } else if (kind == "setImportance") {
        Fields(options, {"backupRef", "important", "explicitTarget"});
        options.at("important");
        Flag(options, "important");
    } else
        throw Error("unsupported_option");

    Work w;
    w.intent = intent;
    const auto targets = Targets();
    for (const auto& t : targets) {
        if ((kind == "backupAll" ? wstring_to_utf8(t.config.configId) : t.ref) != ref)
            continue;
        if (kind != "backupAll") {
            if (const auto invalid = StorageProblem(t, targets))
                throw Error(invalid);
        }
        w.targets.push_back(t);
    }
    if (w.targets.empty() || (kind != "backupAll" && w.targets.size() != 1))
        throw Error("target_not_found");
    if ((kind == "cloudUpload" || kind == "cloudHistoryPull") &&
        (!w.targets.front().config.cloudSyncEnabled || w.targets.front().config.rcloneRemotePath.empty()))
        throw Error("cloud_unavailable");
    if (kind == "restore" || kind == "setImportance" || kind == "cloudUpload") {
        auto backup = Text(options, "backupRef");
        for (auto& [item, e] : Archives(w.targets.front()))
            if (item.at("backupRef") == backup && item.at("local") == true) {
                if (w.archive)
                    throw Error("stale_ref");
                w.archive = e;
            }
        if (!w.archive)
            throw Error("stale_ref");
    }
    std::lock_guard lock(mutex_);
    if (auto existing = receipts_.Existing(intent))
        return *existing;
    if (stopping_ || queue_.size() >= 64)
        throw Error("busy");
    if (Text(b, "admissionRef") != window_ || now_() >= windowEnd_)
        throw Error("submission_expired");
    if (b.contains("bindingId") || !explicitTarget) {
        auto i = bindings_.find(session);
        if (i == bindings_.end() || i->second.id != Id(b, "bindingId") ||
            (!explicitTarget && i->second.target != ref))
            throw Error("stale_binding");
        if (kind == "restore" && explicitTarget && i->second.environment == "dedicated")
            throw Error("unsupported_option");
    }
    Json snap = {{"operationId", id}, {"kind", kind}, {"targetRef", ref}, {"rev", 1}, {"state", "queued"}};
    if (kind == "restore") {
        snap.update(Json{{"disk", "untouched"},
                         {"recoveryPending", false},
                         {"reopen", "blocked"},
                         {"effectiveMode", options.value("mode", std::string("clean"))}});
    }
    auto [saved, newWork] = receipts_.Reserve(intent, std::move(snap));
    if (newWork) {
        try {
            queue_.push_back(std::move(w));
        } catch (...) {
            return receipts_.Update(id, [](Json& s) {
                s["state"] = "finished";
                s["result"] = {{"outcome", "failed"}, {"code", "operation_failed"}};
            });
        }
        MB_LOG_INFO(logging::LogCategory::KnotLink, "interop.accepted", "Accepted {} operation {}", kind, id);
        cv_.notify_all();
    }
    return saved;
}
void MinecraftInterop::Changed(const std::string& op, const std::string& session, const Json& snap) const {
    if (!notify_ || session.empty())
        return;
    try {
        notify_(session, Encode({{"v", 3},
                                 {"type", "changed"},
                                 {"instanceId", instance_},
                                 {"sessionId", session},
                                 {"operationId", op},
                                 {"rev", snap.at("rev")}},
                                SignalLimit));
    } catch (...) {
    }
}
Json MinecraftInterop::Update(const std::string& op, const std::string& session,
                              const std::function<void(Json&)>& change) {
    auto s = receipts_.Update(op, change);
    Changed(op, session, s);
    return s;
}
} // namespace minebackup::interop
