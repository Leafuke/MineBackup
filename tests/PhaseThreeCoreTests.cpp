#include "AppPaths.h"
#include "AtomicFileWriter.h"
#include "HistoryImportService.h"
#include "NativePath.h"
#include "PathIdentity.h"
#include "RestoreTree.h"
#ifdef _WIN32
#include <windows.h>
#endif
#include "SingleInstanceService.h"
#include "TaskCoordinator.h"
#include "TestSupport.h"
#include "json.hpp"
using namespace std;
namespace fs = NativeFs;
static void Write(const fs::path &p, const string &value) {
  fs::create_directories(p.parent_path());
  fs::ofstream out(p, ios::binary);
  out << value;
  if (!out)
    throw runtime_error("fixture write failed");
}
int main() {
  TestContext test;
  TemporaryDirectory temp;
  try {
    auto deep = temp.path;
    for (int i = 0; i < 7; ++i)
      deep /= wstring(45, L'x');
    const auto target = deep / L"状态.json";
    auto result = AtomicFileWriter::WriteText(target, "first");
    test.Expect(
        result.IsDurable(),
        "actual atomic writer handles long paths without machine opt-in");
    result = AtomicFileWriter::WriteText(target, "second");
    test.Expect(result.IsDurable() && fs::file_size(target) == 6 &&
                    fs::file_size(target.wstring() + L".bak") == 5,
                "long atomic replacement preserves previous bytes");
    size_t files = 0;
    for (const auto &entry : fs::recursive_directory_iterator(deep))
      if (entry.is_regular_file()) {
        ++files;
        test.Expect(entry.path().wstring().rfind(L"\\\\?\\", 0) != 0,
                    "iterator paths remain logical");
      }
    test.Expect(files == 2, "long directory enumeration is complete");
    AppPathRequest request;
    request.dataDirectory = deep / "profile";
    AppPaths paths, alias;
    wstring error;
    test.Expect(ResolveAppPaths(request, GetExecutablePath(), paths, error),
                "long Profile initializes");
#ifdef _WIN32
    request.dataDirectory = NativePath::Io(*request.dataDirectory);
    test.Expect(ResolveAppPaths(request, GetExecutablePath(), alias, error) &&
                    paths.profileIdentity == alias.profileIdentity,
                "extended syntax does not fork Profile identity");
    SingleInstanceService instance, second;
    test.Expect(instance.Acquire(paths.profileIdentity, paths.runtimeRoot,
                                 error) == InstanceAcquireResult::Acquired,
                "long Profile acquires single instance");
    test.Expect(second.Acquire(alias.profileIdentity, alias.runtimeRoot,
                               error) == InstanceAcquireResult::AlreadyRunning,
                "extended alias cannot become a second writer");
    test.Expect(
        NativePath::Logical(NativePath::Io(L"\\\\server\\share\\目录")) ==
            fs::path(L"\\\\server\\share\\目录"),
        "UNC syntax round trips without leaking prefixes");
    test.Expect(NativePath::Logical(L"\\\\?\\unc\\server\\share") ==
                    fs::path(L"\\\\server\\share"),
                "lowercase UNC namespace does not fork logical identity");
#endif
#ifdef _WIN32
    test.Expect(
        TaskCoordinator::WorldResourceKey(
            L"id", paths.configRoot.parent_path().wstring()) ==
            TaskCoordinator::WorldResourceKey(
                L"id",
                NativePath::Io(paths.configRoot.parent_path()).wstring()),
        "native path spelling cannot fork world task resources");
    const auto caseDir = temp.path / "sensitive";
    fs::create_directory(caseDir);
    HANDLE caseHandle = CreateFileW(
        NativePath::Io(caseDir).c_str(),
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    struct CaseInformation {
      ULONG flags;
    } caseInformation{1};
    const bool caseEnabled =
        caseHandle != INVALID_HANDLE_VALUE &&
        SetFileInformationByHandle(caseHandle,
                                   static_cast<FILE_INFO_BY_HANDLE_CLASS>(23),
                                   &caseInformation, sizeof(caseInformation));
    if (caseHandle != INVALID_HANDLE_VALUE)
      CloseHandle(caseHandle);
    if (caseEnabled) {
      test.Expect(PathIdentity::BuildPathIdentityKey(caseDir / "A") !=
                      PathIdentity::BuildPathIdentityKey(caseDir / "a"),
                  "Windows sensitive directory keeps distinct prospective "
                  "resource keys");
      test.Expect(
          PathIdentity::Compare(caseDir / "A", caseDir / "a", true).relation ==
              PathIdentity::Relation::Different,
          "Windows local sensitivity is copied into the name probe");
      test.Expect(!PathIdentity::IsEqualOrDescendant(caseDir/"A"/"child",caseDir/"a"),"prospective containment respects Windows local sensitivity");
    } else
      cout << "SKIP: host does not allow a per-directory case-sensitive "
              "fixture\n";
#endif
    auto names = temp.path / "names";
    fs::create_directories(names / "CaseProbe");
    const bool sensitive = !fs::exists(names / "caseprobe");
    auto same = PathIdentity::Compare(names / "CaseProbe" / "future",
                                      names / "caseprobe" / "future", true);
    test.Expect(same.relation == (sensitive ? PathIdentity::Relation::Different
                                            : PathIdentity::Relation::Same),
                "prospective names use the actual directory semantics");
    test.Expect(PathIdentity::IsEqualOrDescendant(names/"Future"/"child",names/"future")==!sensitive,"prospective containment uses actual volume semantics");
    test.Expect(PathIdentity::Compare(names / "unknown1", names / "unknown2")
                        .relation == PathIdentity::Relation::Unknown,
                "read-only query does not invent a prospective identity");
    fs::create_directory(names / "other-archive");
    test.Expect(PathIdentity::Compare(names / "CaseProbe" / "future", names / "other-archive" / "future", true)
                    .relation == PathIdentity::Relation::Different,
                "distinct existing archive parents separate prospective directories");
    Write(names / "obstruction", "file");
    test.Expect(PathIdentity::Compare(names / "future", names / "obstruction" / "future", true)
                    .relation == PathIdentity::Relation::Unknown,
                "a non-directory parent cannot establish the prospective directory identity");
    auto key = PathIdentity::BuildPathIdentityKey(names / "replace");
    fs::create_directories(names / "replace");
    fs::rename(names / "replace", names / "old");
    fs::create_directory(names / "replace");
    test.Expect(key == PathIdentity::BuildPathIdentityKey(names / "replace"),
                "directory replacement preserves logical resource key");

    Config config;
    config.configId = L"target-id";
    config.name = "target";
    config.saveRoot = (temp.path / "worlds").wstring();
    config.backupPath = (temp.path / "backups").wstring();
    config.worlds = {{L"world", L"World"}};
    map<int, Config> configs{{1, config}};
    HistoryEntry original;
    original.configId = L"foreign-id";
    original.worldPath = L"C:\\AnotherMachine\\世界";
    original.worldName = L"old-world";
    original.backupFile = L"[Full]fixture.7z";
    original.backupType = L"Full";
    original.comment = L"keep this";
    original.isImportant = true;
    original.cloudArchiveRemotePath = L"remote:unchanged/file.7z";
    auto json = nlohmann::json::array(
        {FolderRewindHistoryStore::SerializeHistoryItem(config, original)});
    const auto source = temp.path / "export.json",
               history = temp.path / "local" / "history.json";
    Write(source, json.dump());
    const auto legacySource = temp.path / "old-history.json";
    Write(legacySource, R"([{"configIndex":1,"worldName":"world","backupFile":"full.7z"}])");
    const auto rejectedSource = HistoryImportService::Read(legacySource);
    test.Expect(!rejectedSource.error.empty() && rejectedSource.groups.empty(),
                "explicit history mapping rejects pre-FolderRewind records");
    auto parsed = HistoryImportService::Read(source);
    test.Expect(parsed.error.empty() && parsed.groups.size() == 1 &&
                    parsed.groups[0].sourceWorldPath == original.worldPath,
                "foreign paths are grouped as opaque source identities");
    HistoryRepository repository;
    vector<HistoryImportBinding> bindings{{0, config.configId, L"world"}};
    auto plan = HistoryImportService::Preview(parsed, bindings, configs,
                                              repository, history);
    if (!plan.valid)
      cerr << "history preview: " << plan.error << '\n';
    test.Expect(plan.valid && plan.added == 1 && !plan.warnings.empty(),
                "explicit mapping previews missing local archive without "
                "pretending it is restorable");
    auto imported =
        HistoryImportService::Apply(plan, configs, repository, plan.error);
    test.Expect(imported.persisted && imported.committed,
                "history mapping commits atomically");
    auto entries = repository.EntriesForConfig(config.configId);
    test.Expect(entries->size() == 1 &&
                    entries->front().worldPath ==
                        (fs::path(config.saveRoot) / "world").wstring() &&
                    entries->front().isImportant &&
                    entries->front().comment == original.comment &&
                    entries->front().cloudArchiveRemotePath ==
                        original.cloudArchiveRemotePath,
                "rebind preserves flags/comments/cloud locations and replaces "
                "only local identity");
#ifdef _WIN32
    SetFileAttributesW(NativePath::Io(history).c_str(), FILE_ATTRIBUTE_HIDDEN);
    auto another = parsed;
    another.groups[0].entries[0].backupFile = L"another.7z";
    auto hiddenPlan = HistoryImportService::Preview(another, bindings, configs,
                                                    repository, history);
    test.Expect(HistoryImportService::Apply(hiddenPlan, configs, repository,
                                            hiddenPlan.error)
                    .persisted,
                "import replaces an existing hidden history file");
    // Restore the original one-entry fixture for the idempotence checks.
    repository.ReplaceAll({{config.configId, {entries->front()}}}, history,
                          configs, true);
#endif
    fs::ifstream input(source);
    auto unchanged = nlohmann::json::parse(input);
    test.Expect(unchanged == json, "original export is unchanged");
    plan = HistoryImportService::Preview(parsed, bindings, configs, repository,
                                         history);
    test.Expect(plan.valid && plan.unchanged == 1 && plan.added == 0,
                "repeated import is idempotent");
    auto changed = configs;
    changed[1].saveRoot += L"-changed";
    test.Expect(
        !HistoryImportService::Apply(plan, changed, repository, plan.error)
             .persisted,
        "changed target invalidates preview");
    auto conflict = parsed;
    conflict.groups[0].entries[0].comment = L"different";
    test.Expect(!HistoryImportService::Preview(conflict, bindings, configs,
                                               repository, history)
                     .valid,
                "different records cannot overwrite an owned target identity");
    HistoryRepository failed([](const auto &, const auto &) {
      return AtomicFileWriter::WriteResult{};
    });
    auto failedPlan = HistoryImportService::Preview(
        parsed, bindings, configs, failed, temp.path / "fail-history.json");
    test.Expect(
        !HistoryImportService::Apply(failedPlan, configs, failed, plan.error)
                .persisted &&
            failed.EntriesForConfig(config.configId)->empty(),
        "write failure does not partially mutate repository");
    HistoryRepository uncertain([](const auto &file, const auto &bytes) {
      AtomicFileWriter::WriteOptions options;
      options.directorySyncOverride = [](const auto &) { return false; };
      return AtomicFileWriter::WriteText(file, bytes, options);
    });
    auto uncertainPlan = HistoryImportService::Preview(
        parsed, bindings, configs, uncertain, temp.path / "uncertain.json");
    auto uncertainResult = HistoryImportService::Apply(
        uncertainPlan, configs, uncertain, uncertainPlan.error);
    test.Expect(
        uncertainResult.committed && !uncertainResult.persisted &&
            uncertain.EntriesForConfig(config.configId)->size() == 1,
        "post-commit sync failure retains the committed in-memory history");
    auto revisionPlan = HistoryImportService::Preview(parsed, bindings, configs,
                                                      repository, history);
    repository.ReplaceAll(
        {{config.configId, *repository.EntriesForConfig(config.configId)}},
        history, configs, false);
    test.Expect(!HistoryImportService::Apply(revisionPlan, configs, repository,
                                             revisionPlan.error)
                     .persisted,
                "repository revision change invalidates preview");
    const auto nested = temp.path / "nested.json";
    Write(nested, string(100, '[') + string(100, ']'));
    test.Expect(!HistoryImportService::Read(nested).error.empty(),
                "untrusted history nesting is bounded");
    auto stale = HistoryImportService::Preview(parsed, bindings, configs,
                                               repository, history);
    Write(source, "[]");
    test.Expect(
        !HistoryImportService::Apply(stale, configs, repository, plan.error)
             .persisted,
        "source replacement invalidates preview");
    fs::remove_all(deep); // the std-only temporary-directory owner need not
                          // enumerate deep Windows paths
  } catch (const exception &e) {
    cerr << e.what() << '\n';
    test.Expect(false, "unexpected core contract exception");
  }
  return test.failures ? 1 : 0;
}
