#include "HistoryImportService.h"
#include "FolderRewindMetadataStore.h"
#include "NativePath.h"
#include "ProcessRunner.h"
#include "ProfileManifest.h"
#include "ProfileRuntime.h"
#include "json.hpp"
#include "text_to_text.h"
#include <iostream>
using namespace std;
namespace fs = NativeFs;
using Json = nlohmann::json;
static void Require(bool ok, const string &message) {
  if (!ok)
    throw runtime_error(message);
}
static void Write(const fs::path &p, const string &bytes) {
  fs::create_directories(p.parent_path());
  fs::ofstream out(p, ios::binary);
  out << bytes;
  Require(bool(out), "fixture write failed");
}
static Json ReadJson(const fs::path &p) {
  fs::ifstream in(p, ios::binary);
  return Json::parse(in);
}
static Json Snapshot(const fs::path &world) {
  Json result = Json::object();
  for (const auto &entry : fs::recursive_directory_iterator(world))
    if (entry.is_regular_file()) {
      fs::ifstream in(entry.path(), ios::binary);
      string bytes{istreambuf_iterator<char>(in), {}};
      result[wstring_to_utf8(
          entry.path().lexically_relative(world).generic_wstring())] = bytes;
    }
  return result;
}
static pair<AppPaths, Config> Setup(const fs::path &root,
                                    const fs::path &backup,
                                    const fs::path &tool, const string &id,
                                    const string &method) {
  AppPathRequest request;
  request.dataDirectory = root / "profile";
  AppPaths paths;
  wstring error;
  Require(ResolveAppPaths(request, GetExecutablePath(), paths, error),
          wstring_to_utf8(error));
  auto manifest = ProfileManifest::CreateTemplate();
  auto &c = manifest.configs.front();
  c.configId = utf8_to_wstring(id);
  c.name = "Cross-platform fixture";
  c.saveRoot = (root / "worlds").wstring();
  c.backupPath = backup.wstring();
  c.zipPath = tool.wstring();
  c.zipFormat = L"7z";
  c.zipMethod = utf8_to_wstring(method);
  c.zipLevel = 1;
  c.cpuThreads = 1;
  c.keepCount = 0;
  c.backupMode = 2;
  c.backupBefore = false;
  c.useLowPriority = false;
  c.skipIfUnchanged = true;
  c.cloudSyncEnabled = false;
  c.blacklist.clear();
  c.worlds = {{L"world", L"Portable world"}};
  manifest.jobs.jobs.clear();
  const auto plan = ProfileManifest::Plan(paths, manifest, false);
  Require(IsSuccessful(plan.code), "manifest plan failed");
  Require(IsSuccessful(ProfileManifest::Apply(paths, plan).code),
          "manifest apply failed");
  return {paths, c};
}
static void Produce(const fs::path &root, const fs::path &tool,
                    const string &method) {
  Require(!fs::exists(root), "producer refuses to reuse a fixture directory");
  fs::create_directories(root);
  auto [paths, c] = Setup(root / "origin", root / "backups", tool,
                          "b9999999-9999-4999-8999-999999999999", method);
  const auto world = fs::path(c.saveRoot) / "world";
  Write(world / "level.dat", string(4096, 'A'));
  Write(world / "region" / "r.0.0.mca", string(8192, 'B'));
  Write(world / "removed.txt", "delete me");
  ProfileRuntime runtime(paths, {.noNetwork = true});
  Require(IsSuccessful(runtime.Reload().code), "producer runtime failed");
  const auto full =
      runtime.RunBackup(c.configId, L"world", L"portable Full", {}, true);
  Require(IsSuccessful(full.code), "Full creation failed");
  Require(runtime.SetBackupImportant(c.configId, L"world",
                                     full.archivePath.filename().wstring(),
                                     true),
          "pinning fixture history failed");
  Write(world / "level.dat", string(5000, 'C'));
  fs::remove(world / "removed.txt");
  Write(world / fs::path(L"新文件 with spaces.txt"), "portable UTF-8 contents");
  const auto smart =
      runtime.RunBackup(c.configId, L"world", L"portable Smart", {}, true);
  Require(IsSuccessful(smart.code) && smart.historyEntry &&
              smart.historyEntry->backupType == L"Smart",
          "Smart creation failed");
  fs::copy_file(paths.HistoryFile(), root / "history-export.json");
  Write(
      root / "fixture.json",
      Json{{"schemaVersion", 1},
           {"configId", wstring_to_utf8(c.configId)},
           {"method", method},
           {"latest", wstring_to_utf8(smart.archivePath.filename().wstring())},
           {"expected", Snapshot(world)}}
          .dump(2));
}
static Json RunCli(const fs::path &cli, const AppPaths &paths,
                   vector<wstring> args) {
  ProcessSpec spec;
  spec.executable = cli;
  spec.arguments = {L"--data-dir", paths.configRoot.parent_path().wstring(),
                    L"--json", L"--no-network"};
  spec.arguments.insert(spec.arguments.end(), args.begin(), args.end());
  spec.timeout = chrono::seconds(60);
  auto result = ProcessRunner::Run(spec, {});
  Require(result.status == ProcessStatus::Succeeded,
          "packaged CLI failed: " + result.standardOutput +
              result.standardError);
  auto json = Json::parse(result.standardOutput);
  Require(json.value("ok", false), "CLI reported failure");
  return json;
}
static void Consume(const fs::path &input, const fs::path &work,
                    const fs::path &cli, const fs::path &tool) {
  Require(!fs::exists(work), "consumer refuses to reuse a target directory");
  const auto fixture = ReadJson(input / "fixture.json");
  Require(fixture.at("schemaVersion") == 1, "unsupported fixture");
  auto receivingTool = fs::path{};
#ifdef __APPLE__
  receivingTool = tool;
#endif
  auto [paths, c] = Setup(work, work / "backups", receivingTool,
                          fixture.at("configId").get<string>(),
                          fixture.at("method").get<string>());
  fs::copy(input / "backups", work / "backups",
           fs::copy_options::recursive | fs::copy_options::overwrite_existing);
  HistoryRepository history;
  const auto source = HistoryImportService::Read(input / "history-export.json");
  vector<HistoryImportBinding> bindings;
  for (size_t i = 0; i < source.groups.size(); ++i)
    bindings.push_back({i, c.configId, L"world"});
  const map<int, Config> configs{{1, c}};
  auto preview = HistoryImportService::Preview(source, bindings, configs,
                                               history, paths.HistoryFile());
  Require(preview.valid && preview.added == 2, preview.error);
  string error;
  Require(
      HistoryImportService::Apply(preview, configs, history, error).persisted,
      error);
  const auto world = fs::path(c.saveRoot) / "world";
  Write(world / "must-disappear.txt", "live target");
  const vector<wstring> select = {L"--config", c.configId, L"--world", L"world",
                                  L"--latest"};
  auto args = select;
  args.insert(args.begin(), L"verify");
  RunCli(cli, paths, args);
  args = select;
  args.insert(args.begin(), L"restore");
  args.push_back(L"--confirm");
  RunCli(cli, paths, args);
  Require(Snapshot(world) == fixture.at("expected"),
          "restored paths or bytes differ from the producer snapshot");
  const auto importedImportance = history.QueryImportance(
      c, L"world", source.groups.front().entries.front().backupFile);
  Require(importedImportance.success && importedImportance.important,
          "imported Full importance was not retained");
  // Reuse the imported state/record chain for another real incremental backup.
  Write(world / "receiver-change.txt", "receiver modifies the restored world");
  RunCli(cli, paths,
         {L"backup", L"--config", c.configId, L"--world", L"world"});
  Require(history.Load(paths.HistoryFile(), configs) &&
              history.EntriesForConfig(c.configId)->size() == 3,
          "continued Smart chain/history is invalid");
  const auto all = history.EntriesForConfig(c.configId);
  const auto& next = all->back();
  Require(next.backupType==L"Smart", "receiver silently fell back to a Full backup");
  const auto metadata=work/"backups"/"_metadata"/"world";
  FolderRewindFormat::MetadataState state;
  FolderRewindFormat::ChangeRecord record;
  Require(FolderRewindMetadataStore::LoadState(metadata,state)
      && FolderRewindMetadataStore::LoadRecord(metadata,next.backupFile,record)
      && state.lastBackupFileName==next.backupFile && record.backupType==L"Smart"
      && record.previousBackupFileName==utf8_to_wstring(fixture.at("latest").get<string>())
      && !state.basedOnFullBackup.empty() && record.basedOnFullBackup==state.basedOnFullBackup,
      "receiver state/record does not extend the imported chain");
  Write(work / "validation.json", Json{{"ok", true},
                                       {"method", fixture.at("method")},
                                       {"source", input.generic_string()},
                                       {"historyCount", 3}}
                                      .dump(2));
}
int main(int argc, char **argv) {
  try {
    if (argc == 5 && string(argv[1]) == "produce")
      Produce(fs::absolute(argv[2]), fs::absolute(argv[3]), argv[4]);
    else if (argc == 6 && string(argv[1]) == "consume")
      Consume(fs::absolute(argv[2]), fs::absolute(argv[3]),
              fs::absolute(argv[4]), fs::absolute(argv[5]));
    else
      throw runtime_error("usage: driver produce bundle 7zip method | consume "
                          "bundle work cli 7zip");
    cout << "product restore fixture passed\n";
    return 0;
  } catch (const exception &e) {
    cerr << e.what() << '\n';
    return 1;
  }
}
