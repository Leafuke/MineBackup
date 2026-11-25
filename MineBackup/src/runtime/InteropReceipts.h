#pragma once
#include "InteropV3Protocol.h"
#include <chrono>
#include <map>
#include <functional>
#include <mutex>
#include <optional>

namespace minebackup::interop {
class Receipts {
  public:
    explicit Receipts(const Path& state, std::size_t capacity = 16384);
    const std::string& Domain() const { return domain_; }
    std::optional<Json> Existing(const Json& intent) const;
    // Returns true only to the unique caller responsible for starting work.
    std::pair<Json, bool> Reserve(const Json& intent, Json initial);
    Json Get(const std::string& id) const;
    Json Update(const std::string& id, const std::function<void(Json&)>& change);
    std::size_t Active() const;
    Json StatusRows() const;
    Json Recent() const;
    Json ActiveForSession(const std::string& session) const;
    std::string Owner(const std::string& op) const;
    bool LaunchReleased(const std::string& op) const;
    void ConfirmLaunch(const std::string& op);
    void RememberOpen(const std::string& op, const std::string& handoff, const Json& identity);
    std::optional<std::string> ProvenLaunch(const std::string& target, const std::string& handoff,
                                            const Json& identity) const;
    std::optional<Json> PreviousAck(const std::string& op, const Json& body) const;
    void RememberBackup(const std::string& op, Json candidate);
    std::vector<std::pair<std::string, Json>> PendingBackups() const;
    void RecordAck(const std::string& op, const Json& body);

  private:
    Path directory_;
    std::string domain_;
    mutable std::mutex mutex_;
    std::map<std::string, Json> entries_;
    std::size_t capacity_;
    bool healthy_ = true;
    void ExpireLocked();
};
} // namespace minebackup::interop
