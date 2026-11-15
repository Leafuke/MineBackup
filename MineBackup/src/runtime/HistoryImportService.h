#pragma once
#include "HistoryRepository.h"

struct HistoryImportGroup {
  std::wstring sourceConfigId, sourceWorldPath, sourceWorldName;
  std::vector<HistoryEntry> entries;
};
struct HistoryImportSource {
  std::filesystem::path path;
  std::string fingerprint, error;
  std::vector<HistoryImportGroup> groups;
};
struct HistoryImportBinding {
  std::size_t group = 0;
  std::wstring configId, world;
};
struct HistoryImportPlan {
  bool valid = false;
  std::string error, sourceFingerprint, historyFingerprint, configFingerprint;
  std::filesystem::path source, historyFile;
  std::uint64_t revision = 0;
  std::size_t added = 0, unchanged = 0, skipped = 0;
  std::vector<std::string> warnings;
  FolderRewindHistoryStore::HistoryByConfigId replacement;
};
class HistoryImportService {
public:
  static HistoryImportSource Read(const std::filesystem::path &path);
  static HistoryImportPlan Preview(const HistoryImportSource &,
                                   const std::vector<HistoryImportBinding> &,
                                   const std::map<int, Config> &,
                                   const HistoryRepository &,
                                   const std::filesystem::path &historyFile);
  static HistoryMutationResult Apply(const HistoryImportPlan &,
                                     const std::map<int, Config> &,
                                     HistoryRepository &, std::string &error);
};
