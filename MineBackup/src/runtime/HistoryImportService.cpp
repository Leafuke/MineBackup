#include "HistoryImportService.h"
#include "FolderRewindFormat.h"
#include "NativePath.h"
#include "PathIdentity.h"
#include "Sha256.h"
#include "WorldIdentity.h"
#include "json.hpp"
#include "text_to_text.h"
#include <algorithm>
#include <set>
#include <tuple>
using namespace std;
namespace fs = NativeFs;
namespace {
string Fingerprint(const fs::path &path) {
  if (!fs::exists(path))
    return "absent";
  string hash;
  wstring error;
  if (!Sha256::FileHex(path, hash, error))
    throw runtime_error(wstring_to_utf8(error));
  return hash;
}
string ConfigFingerprint(const map<int, Config> &configs) {
  nlohmann::json data = nlohmann::json::array();
  for (const auto &[index, c] : configs) {
    nlohmann::json worlds = nlohmann::json::array();
    for (const auto &w : c.worlds)
      worlds.push_back(wstring_to_utf8(w.first));
    data.push_back({wstring_to_utf8(c.configId), wstring_to_utf8(c.saveRoot),
                    wstring_to_utf8(c.backupPath), worlds,
                    c.pendingLocalBinding});
  }
  return data.dump();
}
} // namespace
HistoryImportSource HistoryImportService::Read(const fs::path &path) {
  HistoryImportSource result;
  result.path = path;
  try {
    if (!fs::is_regular_file(path) || fs::file_size(path) > 64u * 1024u * 1024u)
      throw runtime_error("History source is missing or exceeds 64 MiB.");
    result.fingerprint = Fingerprint(path);
    fs::ifstream in(path, ios::binary);
    auto root = nlohmann::json::parse(
        in, [](int depth, nlohmann::json::parse_event_t, nlohmann::json &) {
          if (depth > 64)
            throw runtime_error("History nesting exceeds the safety limit.");
          return true;
        });
    if (!root.is_array() || root.size() > 1000000)
      throw runtime_error("History source must be a bounded array.");
    map<tuple<wstring, wstring, wstring>, size_t> grouped;
    for (const auto &item : root) {
      HistoryEntry entry;
      wstring sourceId;
      int legacy = -1;
      if (!FolderRewindHistoryStore::TryParseHistoryItem(item, entry,
                                                         sourceId)) {
        if (!FolderRewindHistoryStore::TryParseLegacyHistoryItem(item, entry,
                                                                 legacy))
          throw runtime_error("History contains an unrecognized record; no "
                              "records were imported.");
        sourceId = L"legacy-index:" + to_wstring(legacy);
      }
      if (!FolderRewindFormat::IsSafeSinglePathSegment(entry.backupFile))
        throw runtime_error("History contains an unsafe archive filename.");
      const auto key = make_tuple(sourceId, entry.worldPath, entry.worldName);
      auto [it, added] = grouped.emplace(key, result.groups.size());
      if (added)
        result.groups.push_back(
            {sourceId, entry.worldPath, entry.worldName, {}});
      result.groups[it->second].entries.push_back(std::move(entry));
    }
    if (Fingerprint(path) != result.fingerprint)
      throw runtime_error("History source changed while being read.");
  } catch (const exception &e) {
    result.error = e.what();
    result.groups.clear();
  }
  return result;
}
HistoryImportPlan
HistoryImportService::Preview(const HistoryImportSource &source,
                              const vector<HistoryImportBinding> &bindings,
                              const map<int, Config> &configs,
                              const HistoryRepository &repository,
                              const fs::path &historyFile) {
  HistoryImportPlan plan;
  plan.source = source.path;
  plan.sourceFingerprint = source.fingerprint;
  plan.historyFile = historyFile;
  try {
    if (!source.error.empty())
      throw runtime_error(source.error);
    if (Fingerprint(source.path) != source.fingerprint)
      throw runtime_error("History source changed; reopen the preview.");
    if (PathIdentity::PathsEqual(source.path, historyFile))
      throw runtime_error(
          "Export the source history to a separate file before importing it.");
    plan.configFingerprint = ConfigFingerprint(configs);
    plan.historyFingerprint = Fingerprint(historyFile);
    const auto snapshot = repository.Snapshot();
    plan.revision = snapshot->revision;
    for (const auto &[id, entries] : snapshot->byConfigId)
      plan.replacement[id] = *entries;
    map<size_t, HistoryImportBinding> mapped;
    for (const auto &binding : bindings)
      if (binding.group >= source.groups.size() ||
          !mapped.emplace(binding.group, binding).second)
        throw runtime_error(
            "History mapping contains an invalid or duplicate source group.");
    for (size_t i = 0; i < source.groups.size(); ++i) {
      const auto found = mapped.find(i);
      if (found == mapped.end()) {
        plan.skipped += source.groups[i].entries.size();
        continue;
      }
      const auto &binding = found->second;
      const Config *config = nullptr;
      for (const auto &[index, c] : configs)
        if (c.configId == binding.configId) {
          if (config)
            throw runtime_error("Target ConfigId is ambiguous.");
          config = &c;
        }
      if (!config || config->pendingLocalBinding)
        throw runtime_error(
            "Target configuration is missing or not locally bound.");
      WorldIdentity::Value world;
      if (!WorldIdentity::TryBuild(*config, binding.world, world) ||
          world.relativeWorldPath != binding.world)
        throw runtime_error("Target world is not configured.");
      for (const auto &conflict :
           WorldIdentity::FindStorageConflicts(configs)) {
        if ((conflict.leftConfigId == binding.configId &&
             conflict.leftWorldPath == binding.world) ||
            (conflict.rightConfigId == binding.configId &&
             conflict.rightWorldPath == binding.world))
          throw runtime_error("Target world shares an ambiguous backup store.");
      }
      FolderRewindFormat::StoragePaths storage;
      if (!FolderRewindFormat::TryResolveStoragePaths(
              config->backupPath, binding.world, world.sourcePath.wstring(),
              storage))
        throw runtime_error("Target storage is invalid.");
      auto &entries = plan.replacement[binding.configId];
      for (auto entry : source.groups[i].entries) {
        entry.configId = binding.configId;
        entry.worldPath = world.sourcePath.wstring();
        entry.worldName = storage.folderName;
        auto old =
            find_if(entries.begin(), entries.end(), [&](const auto &value) {
              const bool sameWorld = value.worldPath == entry.worldPath ||
                                     (!value.worldPath.empty() &&
                                      PathIdentity::PathsEqual(
                                          value.worldPath, entry.worldPath)) ||
                                     (value.worldPath.empty() &&
                                      value.worldName == entry.worldName);
              if (!sameWorld)
                return false;
              const auto archive = PathIdentity::Compare(
                  storage.backupSubDir / value.backupFile,
                  storage.backupSubDir / entry.backupFile, true);
              if (archive.relation == PathIdentity::Relation::Unknown)
                throw runtime_error(
                    "Cannot establish target archive name semantics: " +
                    archive.diagnostic);
              return archive.relation == PathIdentity::Relation::Same;
            });
        if (old != entries.end()) {
          if (FolderRewindHistoryStore::SerializeHistoryItem(*config, *old) !=
              FolderRewindHistoryStore::SerializeHistoryItem(*config, entry))
            throw runtime_error("A different history record already owns the "
                                "target world/archive identity.");
          ++plan.unchanged;
          continue;
        }
        if (!fs::is_regular_file(storage.backupSubDir / entry.backupFile))
          plan.warnings.push_back("Missing local archive: " +
                                  wstring_to_utf8(entry.backupFile));
        entries.push_back(std::move(entry));
        ++plan.added;
      }
    }
    if (bindings.empty())
      throw runtime_error("Select at least one source-to-world mapping.");
    plan.valid = true;
  } catch (const exception &e) {
    plan.error = e.what();
  }
  return plan;
}
HistoryMutationResult
HistoryImportService::Apply(const HistoryImportPlan &plan,
                            const map<int, Config> &configs,
                            HistoryRepository &repository, string &error) {
  error.clear();
  unique_lock operation(HistoryRepository::ArchiveMutationMutex(), try_to_lock);
  if (!operation.owns_lock()) {
    error = "History is busy.";
    return {false, false, false};
  }
  try {
    if (!plan.valid)
      throw runtime_error(plan.error.empty() ? "Preview is not valid."
                                             : plan.error);
    if (Fingerprint(plan.source) != plan.sourceFingerprint ||
        ConfigFingerprint(configs) != plan.configFingerprint ||
        Fingerprint(plan.historyFile) != plan.historyFingerprint ||
        repository.Snapshot()->revision != plan.revision)
      throw runtime_error("Source, configuration or target history changed; "
                          "rebuild the preview.");
    if (!plan.added)
      return {};
    const auto result = repository.ReplaceAllChecked(
        plan.replacement, plan.revision, plan.historyFile, configs);
    if (!result.persisted)
      error =
          result.committed
              ? "History was committed but durability could not be confirmed."
              : "History could not be committed; no partial import was "
                "applied.";
    return result;
  } catch (const exception &e) {
    error = e.what();
    return {false, false, false};
  }
}
