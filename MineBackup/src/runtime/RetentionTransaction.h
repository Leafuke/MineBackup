#pragma once
#include "RetentionPlan.h"
#include "json.hpp"

namespace retention {
struct Outcome {
    std::size_t deleted = 0, rewritten = 0;
    std::uintmax_t retired = 0, created = 0;
    bool noBenefit = false;
    std::uintmax_t peakTemporaryBytes = 0;
};
bool Pending(const FolderRewindFormat::StoragePaths &, const AppPaths & = {});
bool Pending(const Source &, const AppPaths & = {});
void Recover(const Source &, HistoryRepository &, const std::filesystem::path &historyFile,
             const std::map<int, Config> &configs, const AppPaths &);
Outcome Execute(const Plan &, const std::vector<Name> &, const Name &promote, bool spaceFirst, ArchiveRunner &,
                const AppPaths &, HistoryRepository &, const std::filesystem::path &historyFile,
                const std::map<int, Config> &configs, std::stop_token,
                const std::function<void(std::string_view)> &checkpoint = {},
                const std::function<std::uintmax_t(const std::filesystem::path &)> &available = {});
} // namespace retention
