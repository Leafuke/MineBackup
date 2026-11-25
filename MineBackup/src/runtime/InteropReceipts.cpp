#include "InteropReceipts.h"
#include "NativePath.h"
#include <algorithm>

namespace minebackup::interop {
namespace {
long long Now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
bool Settled(const Json& snap) {
    if (snap.at("state") != "finished" || snap.contains("step") || snap.value("recoveryPending", false))
        return false;
    const auto follow = snap.value("followUp", std::string{});
    return follow != "waiting" && follow != "unconfirmed";
}
Json SameIntent(const Json& entry, const Json& intent) {
    if (entry.at("intent") != intent)
        throw Error("request_conflict");
    return entry.at("snapshot");
}
} // namespace
Receipts::Receipts(const Path& state, std::size_t capacity)
    : directory_(state / "interop-v3" / "operations"), capacity_(capacity) {
    NativeFs::create_directories(directory_);
    domain_ = DomainId(state);
    for (const auto& file : NativeFs::directory_iterator(directory_)) {
        if (file.path().extension() != ".json")
            continue;
        try {
            auto entry = ReadRecord(file.path());
            const auto id = Id(entry.at("intent"), "operationId");
            auto& snap = entry.at("snapshot");
            if (id != PathUtf8(file.path().stem()) || Id(snap, "operationId") != id ||
                entry.at("domainId") != domain_)
                throw Error("recovery_required");
            if (!Settled(snap)) {
                if (snap.at("state") != "finished")
                    snap["state"] = "unresolved";
                snap.erase("step");
                if (snap.at("kind") == "restore") {
                    snap["reopen"] = "blocked";
                    snap["followUp"] = "unconfirmed";
                }
                snap["rev"] = snap.at("rev").get<std::int64_t>() + 1;
                Persist(file.path(), entry);
            }
            entries_.emplace(id, std::move(entry));
        } catch (...) {
            healthy_ = false;
        }
    }
    ExpireLocked();
}
void Receipts::ExpireLocked() {
    const auto cutoff = Now() - 86400;
    for (auto i = entries_.begin(); i != entries_.end();) {
        if ((i->second.contains("openEvidence") && !i->second.value("launchReleased", false)) ||
            i->second.value("settledAt", Now()) > cutoff || !Settled(i->second.at("snapshot"))) {
            ++i;
            continue;
        }
        if (!NativeFs::remove(directory_ / (i->first + ".json"))) {
            ++i;
            continue;
        }
        i = entries_.erase(i);
    }
}
std::optional<Json> Receipts::Existing(const Json& intent) const {
    std::lock_guard lock(mutex_);
    auto i = entries_.find(Id(intent, "operationId"));
    return i == entries_.end() ? std::nullopt : std::optional{SameIntent(i->second, intent)};
}
std::pair<Json, bool> Receipts::Reserve(const Json& intent, Json initial) {
    auto id = Id(intent, "operationId");
    std::lock_guard lock(mutex_);
    auto i = entries_.find(id);
    if (i != entries_.end())
        return {SameIntent(i->second, intent), false};
    if (!healthy_)
        throw Error("recovery_required");
    if (entries_.size() >= capacity_)
        ExpireLocked();
    if (entries_.size() >= capacity_)
        throw Error("busy");
    Json entry = {{"intent", intent}, {"snapshot", initial}, {"domainId", domain_}};
    try {
        Persist(directory_ / (id + ".json"), entry);
    } catch (...) {
        healthy_ = false;
        throw Error("result_unknown");
    }
    entries_.emplace(id, std::move(entry));
    return {std::move(initial), true};
}
Json Receipts::Get(const std::string& id) const {
    std::lock_guard lock(mutex_);
    const auto i = entries_.find(id);
    if (i == entries_.end())
        throw Error("result_unknown");
    return i->second.at("snapshot");
}
Json Receipts::Update(const std::string& id, const std::function<void(Json&)>& change) {
    std::lock_guard lock(mutex_);
    auto entry = entries_.at(id);
    auto& snap = entry.at("snapshot");
    change(snap);
    if (snap.at("state") == "finished")
        snap.erase("phase");
    snap["rev"] = snap.at("rev").get<std::int64_t>() + 1;
    if (Settled(snap))
        entry["settledAt"] = Now();
    else
        entry.erase("settledAt");
    Persist(directory_ / (id + ".json"), entry);
    entries_.at(id) = entry;
    return snap;
}
std::string Receipts::Owner(const std::string& op) const {
    std::lock_guard lock(mutex_);
    return Id(entries_.at(op).at("intent"), "sessionId");
}
bool Receipts::LaunchReleased(const std::string& op) const {
    std::lock_guard lock(mutex_);
    return entries_.at(op).value("launchReleased", false);
}
void Receipts::ConfirmLaunch(const std::string& op) {
    std::lock_guard lock(mutex_);
    auto entry = entries_.at(op);
    entry["launchReleased"] = true;
    entry["settledAt"] = Now();
    Persist(directory_ / (op + ".json"), entry);
    entries_.at(op) = std::move(entry);
}
void Receipts::RememberOpen(const std::string& op, const std::string& handoff, const Json& identity) {
    std::lock_guard lock(mutex_);
    auto entry = entries_.at(op);
    entry["openEvidence"] = {{"handoffId", handoff}, {"identity", identity}};
    Persist(directory_ / (op + ".json"), entry);
    entries_.at(op) = std::move(entry);
}
std::optional<std::string> Receipts::ProvenLaunch(const std::string& target, const std::string& handoff,
                                                  const Json& identity) const {
    std::lock_guard lock(mutex_);
    for (const auto& [id, entry] : entries_) {
        auto& snap = entry.at("snapshot");
        if (snap.at("state") != "finished" || snap.at("targetRef") != target ||
            snap.value("recoveryPending", false))
            continue;
        if (!entry.contains("openEvidence") ||
            entry.at("openEvidence") != Json{{"handoffId", handoff}, {"identity", identity}})
            continue;
        if (!entry.contains("acks"))
            continue;
        for (const auto& ack : entry.at("acks"))
            if (ack.value("handoffId", std::string{}) == handoff &&
                ack.value("outcome", std::string{}) == "scriptStarted")
                return id;
    }
    return {};
}
Json Receipts::Recent() const {
    std::lock_guard lock(mutex_);
    std::multimap<long long, const Json*> latest;
    for (auto& [id, e] : entries_)
        if (e.contains("settledAt")) {
            latest.emplace(e.at("settledAt").get<long long>(), &e.at("snapshot"));
            if (latest.size() > 16)
                latest.erase(latest.begin());
        }
    Json rows = Json::array();
    for (auto i = latest.rbegin(); i != latest.rend(); ++i)
        rows.push_back(*i->second);
    return rows;
}
Json Receipts::ActiveForSession(const std::string& session) const {
    std::lock_guard lock(mutex_);
    Json rows = Json::array();
    for (const auto& [id, entry] : entries_) {
        auto& snap = entry.at("snapshot");
        if (entry.at("intent").at("sessionId") == session &&
            (snap.at("state") == "running" || snap.at("state") == "queued" || snap.contains("step")))
            rows.push_back({{"operationId", id}, {"rev", snap.at("rev")}});
    }
    return rows;
}
Json Receipts::StatusRows() const {
    std::lock_guard lock(mutex_);
    Json rows = Json::array();
    for (const auto& [id, entry] : entries_) {
        auto snap = entry.at("snapshot");
        if (snap.at("state") == "finished" && !snap.value("recoveryPending", false) &&
            snap.value("followUp", std::string{}) != "unconfirmed" &&
            (!entry.contains("openEvidence") || entry.value("launchReleased", false)))
            continue;
        snap.erase("step");
        rows.push_back(std::move(snap));
        if (rows.size() == 100)
            break;
    }
    return rows;
}
std::optional<Json> Receipts::PreviousAck(const std::string& op, const Json& body) const {
    std::lock_guard lock(mutex_);
    auto i = entries_.find(op);
    if (i == entries_.end())
        throw Error("result_unknown");
    auto acks = i->second.find("acks");
    if (acks == i->second.end())
        return {};
    auto ack = acks->find(Id(body, "stepId"));
    if (ack == acks->end())
        return {};
    if (*ack != body)
        throw Error("step_conflict");
    return i->second.at("snapshot");
}
void Receipts::RememberBackup(const std::string& op, Json candidate) {
    std::lock_guard lock(mutex_);
    auto entry = entries_.at(op);
    entry["candidate"] = std::move(candidate);
    Persist(directory_ / (op + ".json"), entry);
    entries_.at(op) = std::move(entry);
}
std::vector<std::pair<std::string, Json>> Receipts::PendingBackups() const {
    std::lock_guard lock(mutex_);
    std::vector<std::pair<std::string, Json>> pending;
    for (auto& [id, entry] : entries_)
        if (entry.contains("candidate") && entry.at("snapshot").at("state") == "unresolved")
            pending.emplace_back(id, entry.at("candidate"));
    return pending;
}
void Receipts::RecordAck(const std::string& op, const Json& body) {
    std::lock_guard lock(mutex_);
    auto entry = entries_.at(op);
    entry["acks"][Id(body, "stepId")] = body;
    auto& snapshot = entry.at("snapshot");
    snapshot.erase("step");
    snapshot["rev"] = snapshot.at("rev").get<std::int64_t>() + 1;
    Persist(directory_ / (op + ".json"), entry);
    entries_.at(op) = std::move(entry);
}
std::size_t Receipts::Active() const {
    std::lock_guard lock(mutex_);
    return std::count_if(entries_.begin(), entries_.end(), [](const auto& i) {
        const auto& state = i.second.at("snapshot").at("state");
        return state == "running" || state == "queued";
    });
}
} // namespace minebackup::interop
