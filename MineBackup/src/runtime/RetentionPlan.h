#pragma once

#include "ArchiveRunner.h"
#include "FolderRewindFormat.h"
#include "HistoryRepository.h"
#include "RestoreService.h"
#include <map>
#include <limits>
#include <set>

namespace retention {
using Name = std::wstring;
struct Source {
    Config config;
    Name world;
    Name path;
    bool auxiliary = false;
    FolderRewindFormat::StoragePaths storage;
};
struct Plan {
    Source source;
    std::map<Name, HistoryEntry> entries;
    std::map<Name, FolderRewindFormat::ChangeRecord> records;
    std::map<Name, std::set<Name>> parents;
    std::vector<Name> newestFirst;
    std::set<Name> roots, protectedFiles, invalid;
    std::vector<Name> deletions;
    std::map<Name, std::string> witnesses, recordDigests;
    std::string stateDigest;
    std::map<Name, std::string> reasons;
    std::vector<Name> promotions;
    std::map<Name, std::set<Name>> promotionKeeps;
    std::map<Name, std::uintmax_t> replacementEstimates;
    std::size_t directoryScans = 0, checkedArchives = 0, cacheHits = 0;
    int healthy = 0;
    bool blocked = false;
    bool unlimited = false;
    bool moreDeletions = false;
    std::string detail;
};
std::vector<Source> Sources(const Config &, const std::vector<HistoryEntry> &, const Name &world = {});
Plan Analyze(const Source &, const std::vector<HistoryEntry> &, ArchiveRunner &, const AppPaths &,
             std::stop_token, bool prepareCompaction = true,
             std::size_t deleteBudget = std::numeric_limits<std::size_t>::max(),
             const std::set<Name> &otherIndependentArchives = {});
std::string Digest(const std::filesystem::path &, std::stop_token = {});
bool CloudCopy(const HistoryEntry &);
bool Held(const std::filesystem::path &);
std::shared_ptr<void> Hold(const std::filesystem::path &);
} // namespace retention
