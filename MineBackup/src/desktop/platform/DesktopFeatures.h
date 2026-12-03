#pragma once
#include "DesktopServices.h"
#include "OperationResult.h"
#include <deque>
#include <set>

namespace LinuxAutostart {
std::filesystem::path EntryPath();
std::filesystem::path Executable(const std::filesystem::path &current);
CapabilityStatus Update(const std::filesystem::path &entry,
                        const std::filesystem::path &executable, bool enabled,
                        bool manual);
} // namespace LinuxAutostart

// Desktop-only terminal events. Recursive helpers (including safety backups)
// belong to the outer operation and must not produce additional notifications.
class DesktopTaskNotice {
public:
  DesktopTaskNotice(std::wstring kind, std::wstring target,
                    bool silent = false);
  ~DesktopTaskNotice();
  DesktopTaskNotice(const DesktopTaskNotice &) = delete;
  DesktopTaskNotice &operator=(const DesktopTaskNotice &) = delete;
  void Finish(OperationCode code) { code_ = code; }
  void Finish(bool success) {
    code_ = success ? OperationCode::Success : OperationCode::RestoreFailed;
  }

private:
  std::wstring id_, kind_, target_;
  OperationCode code_ = OperationCode::BackupFailed;
  bool outer_ = false;
};
class DesktopNotificationPolicy {
  std::deque<std::wstring> order_;
  std::set<std::wstring> seen_;

public:
  bool Deliver(const std::wstring &id, bool enabled, bool background);
};
