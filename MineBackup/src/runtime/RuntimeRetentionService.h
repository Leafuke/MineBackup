#pragma once
#include "BackupService.h"
#include "HistoryRepository.h"
#include "json.hpp"
#include <map>

struct RetentionOptions {
    bool preview = false;
    bool compact = false;
    bool countFirst = false;
    bool automatic = false;
    std::size_t budget = 8;
};

class RuntimeRetentionService {
  public:
    using ConfigSnapshot = std::function<std::map<int, Config>()>;
    using ToolResolver =
        std::function<ExternalToolResolution(const std::filesystem::path &, const AppPaths &, std::stop_token)>;
    RuntimeRetentionService(HistoryRepository &, std::filesystem::path, std::map<int, Config>, AppPaths = {},
                            ArchiveRunner::ProcessExecutor = {}, ToolResolver = {}, ConfigSnapshot = {});
    void Request(const BackupRequest &, const HistoryEntry &);
    void Enforce(const BackupRequest &, const HistoryEntry &, std::stop_token = {});
    nlohmann::json Run(const std::wstring &configId, const std::wstring &world, RetentionOptions,
                       std::stop_token = {});
    nlohmann::json Status(const std::wstring &configId, const std::wstring &world) const;
    static std::shared_ptr<void> Foreground();
    void Recover(bool reopen = false);
    void Pump(std::stop_token = {}) noexcept;

  private:
    HistoryRepository &history_;
    std::filesystem::path historyFile_;
    std::map<int, Config> configs_;
    AppPaths paths_;
    ArchiveRunner::ProcessExecutor processExecutor_;
    ToolResolver toolResolver_;
    ConfigSnapshot liveConfigs_;
};
