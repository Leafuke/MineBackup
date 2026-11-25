#pragma once

#include "InteropV3Protocol.h"
#include <memory>

namespace minebackup::interop {
// Destruction releases a known-safe reservation. Retain() transfers cleanup to
// evidence-based recovery after an incomplete rollback or uncertain launch.
class TargetGuard {
  public:
    TargetGuard(Path root, std::string operation, std::string domain, Path directory, bool readOnly = false);
    ~TargetGuard();
    TargetGuard(const TargetGuard&) = delete;
    TargetGuard& operator=(const TargetGuard&) = delete;
    void Retain() { retain_ = true; }
    static std::unique_ptr<TargetGuard> Admit(const Path& target, const Path& stateRoot, bool readOnly = false);
    static bool ReleaseLaunch(const Path& directory, const std::string& op, const std::string& domain,
                              const Path& target);
    bool Covers(const Path& target) const;
    static const TargetGuard* Current() { return current_; }

  private:
    struct Owner;
    std::unique_ptr<Owner> owner_;
    Path root_, directory_, file_;
    Json record_;
    bool retain_ = false;
    static thread_local TargetGuard* current_;
    TargetGuard* previous_ = nullptr;
};
} // namespace minebackup::interop
