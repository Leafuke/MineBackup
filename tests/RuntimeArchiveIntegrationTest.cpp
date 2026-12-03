#include "ArchiveRunner.h"
#include "FolderRewindFormat.h"
#include "ProfileManifest.h"
#include "ProfileRuntime.h"
#include "MinecraftInterop.h"
#include "InteropListener.h"
#include "ProfileKnotLinkCommands.h"
#include "KnotLinkCommandDispatcher.h"
#include "KnotLinkProtocol.h"
#include "RuntimeIntegration.h"
#include "FolderRewindMetadataStore.h"
#include <mutex>
#include <thread>
#include <atomic>
#include "text_to_text.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;

class ArchiveIntegrationTest {
public:
    int checks = 0;
    int failures = 0;

    void Expect(bool condition, const std::string& message) {
        ++checks;
        if (!condition) {
            ++failures;
            std::cerr << "[FAIL] " << message << '\n';
        }
    }

    void Diagnostics(const std::vector<Diagnostic>& diagnostics) {
        for (const auto& diagnostic : diagnostics) {
            if (diagnostic.severity == DiagnosticSeverity::Error)
                std::cerr << "[DETAIL] " << diagnostic.eventId << ": " << diagnostic.detail << '\n';
        }
    }
};

fs::path Utf8Path(const std::string& value) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
}

void WriteFile(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << content;
    if (!output) throw std::runtime_error("Could not write integration fixture");
}

std::string ReadFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not read integration fixture");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

using FileSnapshot = std::map<fs::path, std::string>;

FileSnapshot Snapshot(const fs::path& world) {
    FileSnapshot snapshot;
    for (const auto& entry : fs::recursive_directory_iterator(world)) {
        if (entry.is_regular_file() && entry.path().filename() != "session.lock"
                && entry.path().filename() != "operator-note.txt") {
            snapshot[entry.path().lexically_relative(world)] = ReadFile(entry.path());
        }
    }
    return snapshot;
}

struct Fixture {
    AppPaths paths;
    ServerProfileManifest manifest;
    fs::path world;

    Fixture(const fs::path& root, const fs::path& sevenZip,
        const std::string& worldName = "world", const std::string& saveName = "server",
        const std::string& backupName = "backups") {
        AppPathRequest request;
        request.dataDirectory = root / "profile";
        std::wstring error;
        if (!ResolveAppPaths(request, GetExecutablePath(), paths, error))
            throw std::runtime_error(wstring_to_utf8(error));
        manifest = ProfileManifest::CreateTemplate();
        auto& config = manifest.configs.front();
        config.saveRoot = (saveName == "." ? root : root / Utf8Path(saveName)).wstring();
        config.backupPath = (root / Utf8Path(backupName)).wstring();
        config.zipPath = sevenZip.wstring();
        config.zipFormat = L"7z";
        config.zipMethod = L"LZMA2";
        config.zipLevel = 1;
        config.cpuThreads = 1;
        config.keepCount = 0;
        config.backupMode = 2;
        config.maxSmartBackupsPerFull = 5;
        config.backupBefore = false;
        config.useLowPriority = false;
        config.skipIfUnchanged = true;
        config.cloudSyncEnabled = false;
        config.blacklist.clear();
        config.worlds = {{utf8_to_wstring(worldName), L"Integration world"}};
        for (auto& job : manifest.jobs.jobs) {
            for (auto& stage : job.stages) {
                for (auto& step : stage.steps) {
                    if (step.type == JobStepType::Backup) {
                        step.backup.configId = config.configId;
                        step.backup.worldPath = utf8_to_wstring(worldName);
                    }
                }
            }
        }
        world = root / Utf8Path(saveName) / Utf8Path(worldName);
        WriteFile(world / "level.dat", std::string(10000, 'A'));
        WriteFile(world / "region" / "r.0.0.mca", std::string(20000, 'B'));
    }

    const Config& Configuration() const { return manifest.configs.front(); }
    const std::wstring& WorldName() const { return Configuration().worlds.front().first; }

    bool Apply(ArchiveIntegrationTest& test) {
        const auto plan = ProfileManifest::Plan(paths, manifest, false);
        test.Expect(plan.code == OperationCode::Success, "manifest plan succeeds");
        if (plan.code != OperationCode::Success) return false;
        const auto result = ProfileManifest::Apply(paths, plan);
        test.Expect(result.code == OperationCode::Success, "manifest apply succeeds");
        if (result.code != OperationCode::Success) return false;
        const auto exported = ProfileManifest::Export(paths);
        test.Expect(exported.IsLoaded(), "manifest export succeeds");
        if (exported.IsLoaded()) {
            test.Expect(ProfileManifest::Plan(paths, exported.manifest, false).code == OperationCode::Success,
                "exported manifest can be planned again");
        }
        return true;
    }

    RestoreRequest RestoreFrom(const fs::path& archive) const {
        RestoreRequest request;
        request.config = Configuration();
        request.world = {Configuration().configId, WorldName()};
        request.archive = archive;
        request.restorePreserve = {L"session.lock", L"operator-note.txt"};
        return request;
    }
};

// An explicit test harness for actual SDKs. It never registers a product route
// on the installed relay, and it won't reuse or delete a caller's existing directory.
int RunIsolatedListener(const fs::path& dir, const fs::path& sevenZip, const fs::path& portFile) {
    using namespace minebackup::interop;
    if (!dir.is_absolute() || !fs::create_directories(dir))
        throw std::runtime_error("A fresh fixture directory is required");
    auto mapping = ReadRecord(portFile);
    Ports ports{mapping.at("6378").get<int>(), mapping.at("6376").get<int>(), mapping.at("6370").get<int>()};
    for (int port : {ports.responder, ports.querier, ports.publisher, mapping.at("6372").get<int>()}) {
        if (port <= 1024 || port > 65535 || port == 6370 || port == 6372 || port == 6376 || port == 6378)
            throw std::runtime_error("Only private test ports are allowed");
    }
    ArchiveIntegrationTest checks;
    Fixture fixture(dir, sevenZip, "source", ".");
    if (!fixture.Apply(checks))
        return 1;
    WriteFile(dir / "acceptance-owner", "isolated interop fixture");
    WriteFile(fixture.world / "marker.txt", "before");
    WriteFile(fixture.world / "session.lock", "");
    ProfileRuntime runtime(fixture.paths, {.noNetwork = true});
    if (runtime.Reload().code != OperationCode::Success)
        return 1;
    auto backend = runtime.CreateMinecraftInteropBackend();
    auto backup = backend.backup;
    backend.backup = [&](const BackupRequest& r, BackupExecutionOptions options, std::stop_token stop) {
        auto result = backup(r, std::move(options), stop);
        if (!IsSuccessful(result.code)) {
            std::cerr << "backup: " << ToString(result.code) << "\\n";
            checks.Diagnostics(result.diagnostics);
        }
        return result;
    };
    Listener endpoint(std::move(backend), dir / "interop", ports);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!endpoint.Online() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!endpoint.Online())
        throw std::runtime_error("Private relay did not respond");
    Persist(dir / "ready.json", endpoint.Status());
    deadline = std::chrono::steady_clock::now() + std::chrono::minutes(8);
    while (!fs::exists(dir / "stop") && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    return 0;
}

void TestInteropArchive(ArchiveIntegrationTest& checks, Fixture& f) {
    using namespace minebackup::interop;
    auto second = f.Configuration();
    second.configId = L"second-project";
    second.name = "Second project";
    second.backupPath = (fs::path(second.backupPath).parent_path() / "daily" / "second-store").wstring();
    fs::create_directories(fs::path(f.Configuration().backupPath));
    fs::create_directories(fs::path(second.backupPath));
    const auto secondArchive = fs::path(second.backupPath) / f.WorldName();
    f.manifest.configs.push_back(second);
    if (!f.Apply(checks))
        return;
    ProfileRuntime runtime(f.paths, {.noNetwork = true});
    if (runtime.Reload().code != OperationCode::Success)
        throw std::runtime_error("V3 fixture failed to load");
    MinecraftInterop api(runtime.CreateMinecraftInteropBackend(), f.paths.stateRoot / "isolated-discovery");
    const auto session = NewId();
    auto call = [&](const std::string& type, const Json& body) {
        auto reply = Decode(api.Handle(
            Encode({{"v", 3}, {"type", type}, {"rid", NewId()}, {"instanceId", api.Instance()}, {"body", body}})));
        if (!reply.at("ok").get<bool>())
            throw std::runtime_error(reply.dump());
        return reply.at("body");
    };
    Json world = {{"sessionId", session}, {"worldRoot", PathUtf8(f.world)}, {"environment", "integrated"}};
    auto targets = call("match", world).at("targets");
    checks.Expect(targets.size() == 2 && runtime.HistorySnapshot(f.Configuration().configId).empty()
        && runtime.HistorySnapshot(second.configId).empty(), "Matching both projects has no archive side effects");
    auto selected = std::find_if(targets.begin(), targets.end(), [](const Json& item) {
        return item.at("label").get<std::string>().starts_with("Second project/");
    });
    if (selected == targets.end()) throw std::runtime_error("Second project is missing from match");
    auto match = *selected;
    world["targetRef"] = match.at("targetRef");
    auto binding = call("bind", world);
    checks.Expect(!fs::exists(secondArchive) &&
                      call("catalog", {{"view", "backups"}, {"targetRef", match.at("targetRef")}}).at("items").empty(),
                  "Discovery and catalog do not create the prospective archive directory");
    auto perform = [&](const std::string& kind, Json options) {
        auto op = NewId();
        call("submit", {{"operationId", op},
                        {"admissionRef", binding.at("admissionRef")},
                        {"sessionId", session},
                        {"bindingId", binding.at("bindingId")},
                        {"kind", kind},
                        {"targetRef", match.at("targetRef")},
                        {"options", options}});
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(45);
        std::string lastStep;
        do {
            auto snapshot = call("get", {{"operationId", op}, {"sessionId", session}});
            if (snapshot.contains("step")) {
                const auto& action = snapshot.at("step");
                if (action.at("stepId") != lastStep) {
                    lastStep = action.at("stepId").get<std::string>();
                    auto k = action.at("kind").get<std::string>();
                    Json reply = {
                        {"operationId", op}, {"stepId", lastStep}, {"sessionId", session}, {"verb", "claim"}};
                    call("step", reply);
                    reply["verb"] = "ack";
                    reply["outcome"] = k == "saveAndFreeze" ? "frozen"
                                       : k == "thaw"        ? "thawed"
                                       : k == "saveAndExit" ? "released"
                                                            : "opened";
                    if (k == "thaw")
                        reply["continuous"] = true;
                    call("step", reply);
                }
            } else if (snapshot.at("state") == "unresolved")
                throw std::runtime_error(snapshot.dump());
            else if (snapshot.at("state") == "finished" &&
                     (kind != "restore" || snapshot.value("followUp", std::string{}) != "waiting")) {
                if (snapshot.at("result").at("outcome") != "succeeded")
                    throw std::runtime_error(snapshot.dump());
                return snapshot;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now() < end);
        throw std::runtime_error("Timed out awaiting isolated v3 operation");
    };
    WriteFile(f.world / "proof.txt", "before");
    auto created = perform("backup", {{"protect", true}, {"comment", "Before the city"}});
    const auto history = runtime.HistorySnapshot(second.configId);
    checks.Expect(runtime.HistorySnapshot(f.Configuration().configId).empty() && history.size() == 1 &&
                      fs::is_regular_file(secondArchive / history.front().backupFile),
                  "The first backup creates a real archive in the selected project's new directory");
    checks.Expect(created.at("result").at("important") && created.at("result").at("effect") == "created",
                  "v3 protected 7-Zip backup");
    auto reused = perform("backup", {{"protect", true}});
    checks.Expect(reused.at("result").at("effect") == "reused" &&
                      reused.at("result").at("backupRef") == created.at("result").at("backupRef"),
                  "v3 reuses exact verified archive");
    WriteFile(f.world / "proof.txt", "changed");
    auto restored = perform("restore", {{"backupRef", created.at("result").at("backupRef")}});
    checks.Expect(ReadFile(f.world / "proof.txt") == "before" && restored.at("disk") == "committed" &&
                      restored.at("followUp") == "opened",
                  "v3 real restore commits expected content");
}

void TestRoundTrip(ArchiveIntegrationTest& test, Fixture& fixture, bool unicodeFile) {
    if (unicodeFile) WriteFile(fixture.world / Utf8Path("你好世界.txt"), "Unicode fixture contents");
    WriteFile(fixture.world / "CaseName.txt", "case-only rename fixture");
    if (!fixture.Apply(test)) return;
    ProfileRuntime runtime(fixture.paths, {.noNetwork = true});
    const auto initialized = runtime.Reload();
    test.Expect(initialized.code == OperationCode::Success, "runtime reload succeeds");
    if (initialized.code != OperationCode::Success) return;
    const auto& id = fixture.Configuration().configId;
    const auto full = runtime.RunBackup(id, fixture.WorldName(), L"Full integration", {}, true);
    test.Expect(full.code == OperationCode::Success && fs::is_regular_file(full.archivePath),
        "real Full archive is created");
    test.Diagnostics(full.diagnostics);
    if (full.code != OperationCode::Success) return;
    test.Expect(full.historyEntry && full.historyEntry->backupType == L"Full", "first history entry is Full");
    test.Expect(fs::is_regular_file(fixture.paths.HistoryFile()), "history is persisted");
    test.Expect(runtime.RunBackup(id, fixture.WorldName(), {}, {}, true).code == OperationCode::NoChanges,
        "unchanged world returns no_changes");

    WriteFile(fixture.world / "level.dat", std::string(9000, 'C'));
    fs::rename(fixture.world / "CaseName.txt", fixture.world / "casename.txt");
    fs::remove(fixture.world / "region" / "r.0.0.mca");
    WriteFile(fixture.world / "region" / "r.1.0.mca", std::string(12000, 'D'));
    const auto expected = Snapshot(fixture.world);
    const auto smart = runtime.RunBackup(id, fixture.WorldName(), L"Smart integration", {}, true);
    test.Expect(smart.code == OperationCode::Success && fs::is_regular_file(smart.archivePath),
        "real Smart archive is created");
    test.Diagnostics(smart.diagnostics);
    if (smart.code != OperationCode::Success) return;
    test.Expect(smart.historyEntry && smart.historyEntry->backupType == L"Smart", "delta history entry is Smart");
    auto request = fixture.RestoreFrom(smart.archivePath);
    const auto verified = runtime.Verify(request);
    test.Expect(verified.code == OperationCode::Success && verified.checkedArchiveCount == 2,
        "7zz verifies the complete Full plus Smart chain");
    test.Diagnostics(verified.diagnostics);

    WriteFile(fixture.world / "level.dat", "corrupted");
    WriteFile(fixture.world / "extra.txt", "remove during clean restore");
    WriteFile(fixture.world / "operator-note.txt", "preserve this note");
    const auto beforeDryRun = Snapshot(fixture.world);
    const auto dryRun = runtime.Restore(request, true, {}, true);
    test.Expect(dryRun.code == OperationCode::Success && Snapshot(fixture.world) == beforeDryRun,
        "dry run leaves all world bytes unchanged");
    const auto restored = runtime.Restore(request, false, {}, true);
    test.Expect(restored.code == OperationCode::Success, "real clean restore succeeds");
    test.Diagnostics(restored.diagnostics);
    test.Expect(Snapshot(fixture.world) == expected,
        "clean restore reproduces exact bytes, additions and deletions without extras");
    test.Expect(ReadFile(fixture.world / "operator-note.txt") == "preserve this note",
        "clean restore preserves the requested local note");

    WriteFile(fixture.world / "level.dat", "broken again");
    WriteFile(fixture.world / "extra.txt", "keep during overwrite");
    request.mode = RestoreMode::Overwrite;
    const auto overwritten = runtime.Restore(request, false, {}, true);
    test.Expect(overwritten.code == OperationCode::Success
            && expected.at("level.dat") == ReadFile(fixture.world / "level.dat")
            && ReadFile(fixture.world / "extra.txt") == "keep during overwrite",
        "overwrite restore recovers data while retaining unarchived files");
    test.Diagnostics(overwritten.diagnostics);

    const auto archiveBytes = ReadFile(smart.archivePath);
    WriteFile(smart.archivePath, "invalid archive");
    const auto beforeCorruptRestore = Snapshot(fixture.world);
    test.Expect(runtime.Verify(request).code != OperationCode::Success, "corrupt archive fails verification");
    request.mode = RestoreMode::Clean;
    const auto corruptRestore = runtime.Restore(request, false, {}, true);
    test.Expect(corruptRestore.code != OperationCode::Success && Snapshot(fixture.world) == beforeCorruptRestore,
        "a corrupt archive cannot mutate the existing world");
    WriteFile(smart.archivePath, archiveBytes);
}

void TestLegacySelections(ArchiveIntegrationTest& test, Fixture& fixture, const std::wstring& format) {
    if (!fixture.Apply(test)) return;
    const auto base = fixture.world.parent_path().parent_path();
    const auto fullInput = base / "full-input", smartInput = base / "smart-input";
    WriteFile(fullInput / "level.dat", "full-level");
    WriteFile(fullInput / "folder" / "item.txt", "full-item");
    WriteFile(fullInput / "Case.txt", "full-case");
    WriteFile(smartInput / "level.dat", "smart-level");
    WriteFile(smartInput / "folder" / "item.txt", "smart-item");
    WriteFile(smartInput / "folder" / "added.txt", "smart-added");
    WriteFile(smartInput / "case.txt", "smart-case");
    const auto backups = fs::path(fixture.Configuration().backupPath) / fixture.WorldName();
    fs::create_directories(backups);
    const auto full = backups / (L"[Full]legacy." + format);
    const auto smart = backups / (L"[Smart]legacy." + format);
    auto runner = ArchiveRunner::Resolve(fixture.Configuration().zipPath, fixture.paths);
    auto archive = [&](const fs::path& source, const fs::path& destination, const wchar_t* caseName) {
        const auto result = runner.Execute({L"a", L"-t" + format, destination.wstring(), L"--",
            L"level.dat", L"folder", caseName}, source, false);
        if (result.status != ProcessStatus::Succeeded) throw std::runtime_error("Could not create legacy selection fixture");
    };
    archive(fullInput, full, L"Case.txt"); archive(smartInput, smart, L"case.txt");
    fs::last_write_time(full, fs::file_time_type::clock::now() - std::chrono::hours(2));
    fs::last_write_time(smart, fs::file_time_type::clock::now() - std::chrono::hours(1));
    RestoreServiceDependencies dependencies; dependencies.paths = fixture.paths;
    RestoreService service(dependencies);
    auto request = fixture.RestoreFrom(base / (L"foreign-source." + format));
    fs::copy_file(full, request.archive);
    request.standaloneArchive = true;
    const auto standalone = service.Run(request, false);
    test.Expect(IsSuccessful(standalone.code) && ReadFile(fixture.world / "level.dat") == "full-level",
        "external archive adapter uses isolated clean installation");
    test.Diagnostics(standalone.diagnostics);
    WriteFile(fixture.world / "level.dat", "live-level");
    WriteFile(fixture.world / "local.txt", "live-local");
    request.standaloneArchive = false; request.archive = smart;
    request.mode = RestoreMode::Overwrite; request.verificationMode = RestoreVerificationMode::LegacyForward;
    request.selectors = {L"folder/", L"case.*"};
#ifdef _WIN32
    request.selectors.front() = L"FOLDER/";
#endif
    const auto selected = service.Run(request, false);
    test.Expect(IsSuccessful(selected.code) && ReadFile(fixture.world / "level.dat") == "live-level"
        && ReadFile(fixture.world / "folder" / "item.txt") == "smart-item"
        && ReadFile(fixture.world / "folder" / "added.txt") == "smart-added"
        && ReadFile(fixture.world / "case.txt") == "smart-case" && ReadFile(fixture.world / "local.txt") == "live-local",
        "legacy custom directory and wildcard selection uses fixed members and retains unselected live data");
    test.Diagnostics(selected.diagnostics);
    request.selectors = {L"absent-*"};
    test.Expect(!IsSuccessful(service.Run(request, true).code) && ReadFile(fixture.world / "level.dat") == "live-level",
        "unmatched custom selectors fail without changing live data");
    request.selectors.clear(); request.archive = full; request.verificationMode = RestoreVerificationMode::Reverse;
    const auto pinned = service.Verify(request);
    test.Expect(IsSuccessful(pinned.code) && pinned.archiveChain.size() == 2, "reverse plan retains its historical chain order");
    const auto future = backups / (L"[Full]future." + format);
    fs::copy_file(smart, future);
    RestoreExecutionOptions options; options.preparedPlan = &pinned;
    const auto reversed = service.Run(request, false, {}, options);
    test.Expect(IsSuccessful(reversed.code) && reversed.plan.archiveChain.size() == 2
        && ReadFile(fixture.world / "level.dat") == "full-level"
        && ReadFile(fixture.world / "folder" / "item.txt") == "full-item"
        && ReadFile(fixture.world / "folder" / "added.txt") == "smart-added"
        && ReadFile(fixture.world / "local.txt") == "live-local",
        "reverse staged restore applies newest to oldest and ignores a later-created archive in a pinned plan");
    test.Diagnostics(reversed.diagnostics);
}

std::string BigEndian(unsigned value, unsigned bytes) {
    std::string output(bytes, '\0');
    for (unsigned index = 0; index < bytes; ++index)
        output[bytes - index - 1] = static_cast<char>(value >> (index * 8));
    return output;
}

std::string NbtTag(unsigned char type, const std::string& name, const std::string& payload) {
    return std::string(1, static_cast<char>(type)) + BigEndian(static_cast<unsigned>(name.size()), 2) + name + payload;
}

std::string LevelData(unsigned worldTime) {
    const auto data = NbtTag(3, "DataVersion", BigEndian(4671, 4))
        + NbtTag(3, "Time", BigEndian(worldTime, 4)) + '\0';
    return NbtTag(10, "", NbtTag(10, "Data", data) + '\0');
}

std::string PlayerData(unsigned playerLevel, unsigned unselectedValue) {
    const auto text = "rollback-" + std::to_string(unselectedValue);
    const auto item = NbtTag(1, "Slot", std::string(1, '\0'))
        + NbtTag(3, "count", BigEndian(playerLevel, 4)) + '\0';
    const std::string uuid("\x00\x11\x22\x33\x44\x55\x66\x77\x88\x99\xaa\xbb\xcc\xdd\xee\xff", 16);
    return NbtTag(10, "", NbtTag(9, "Inventory", std::string(1, 10) + BigEndian(1, 4) + item)
        + NbtTag(11, "UUID", BigEndian(4, 4) + uuid)
        + NbtTag(8, "Unselected", BigEndian(static_cast<unsigned>(text.size()), 2) + text)
        + NbtTag(3, "XpLevel", BigEndian(playerLevel, 4)) + '\0');
}

void TestRealPlayerPreservation(ArchiveIntegrationTest& test, Fixture& fixture) {
    auto runner = ArchiveRunner::Resolve(fs::path(fixture.Configuration().zipPath), fixture.paths);
    const auto player = fixture.world / "playerdata" / "00112233-4455-6677-8899-aabbccddeeff.dat";
    auto writeGzip = [&](const fs::path& destination, const std::string& bytes) {
        const auto raw = fixture.paths.runtimeRoot / "input.nbt";
        WriteFile(raw, bytes);
        const auto gzip = runner.Execute({L"a", L"-tgzip", L"-so", L"-an", L"--", raw.wstring()}, {}, false,
            1024 * 1024, std::chrono::seconds(15));
        if (gzip.status != ProcessStatus::Succeeded) throw std::runtime_error("Real gzip fixture creation failed");
        WriteFile(destination, gzip.standardOutput);
    };
    auto decoded = [&](const fs::path& source) {
        const auto result = runner.Execute({L"x", L"-tgzip", L"-so", L"--", source.wstring()},
            {}, false, 1024 * 1024, std::chrono::seconds(15));
        if (result.status != ProcessStatus::Succeeded) throw std::runtime_error("Real gzip fixture decode failed");
        return result.standardOutput;
    };
    writeGzip(fixture.world / "level.dat", LevelData(100));
    writeGzip(player, PlayerData(2, 2));
    WriteFile(fixture.world / "ftbquests" / "same.txt", "backup quest");
    WriteFile(fixture.world / "ftbquests" / "deleted.txt", "deleted after backup");
    WriteFile(fixture.world / "ftbteams" / "team.txt", "backup team");
    if (!fixture.Apply(test)) return;
    ProfileRuntime runtime(fixture.paths, {.noNetwork = true});
    test.Expect(runtime.Reload().code == OperationCode::Success, "player fixture loads");
    const auto backup = runtime.RunBackup(fixture.Configuration().configId, fixture.WorldName(), {}, {}, true);
    test.Expect(backup.code == OperationCode::Success, "real gzip NBT and FTB fixture is backed up");
    if (backup.code != OperationCode::Success) return;
    writeGzip(fixture.world / "level.dat", LevelData(200));
    writeGzip(player, PlayerData(9, 9));
    WriteFile(fixture.world / "region" / "r.0.0.mca", "current region must roll back");
    WriteFile(fixture.world / "ftbquests" / "same.txt", "current quest");
    WriteFile(fixture.world / "ftbquests" / "new.txt", "new quest");
    fs::remove(fixture.world / "ftbquests" / "deleted.txt");
    WriteFile(fixture.world / "ftbteams" / "team.txt", "current team");
    auto request = fixture.RestoreFrom(backup.archivePath);
    request.preservePlayerData = true;
    request.restorePreservePaths = {L"ftbquests/", L"ftbteams/"};
    const auto restored = runtime.Restore(request, false, {}, true);
    test.Expect(restored.code == OperationCode::Success, "real clean archive restore preserves player and FTB state");
    test.Diagnostics(restored.diagnostics);
    test.Expect(decoded(player) == PlayerData(9, 2),
        "real gzip roundtrip keeps current UUID player inventory and XP while unselected fields roll back");
    test.Expect(decoded(fixture.world / "level.dat") == LevelData(100), "world time rolls back independently of player preservation");
    test.Expect(ReadFile(fixture.world / "region" / "r.0.0.mca") == std::string(20000, 'B'),
        "player-preserving restore still restores archived region bytes");
    test.Expect(ReadFile(fixture.world / "ftbquests" / "same.txt") == "current quest"
            && ReadFile(fixture.world / "ftbquests" / "new.txt") == "new quest"
            && !fs::exists(fixture.world / "ftbquests" / "deleted.txt")
            && ReadFile(fixture.world / "ftbteams" / "team.txt") == "current team",
        "operation-scoped FTB directory preservation keeps current changes, additions and deletions");

    request.preservePlayerData = false;
    request.restorePreservePaths.clear();
    const auto ordinary = runtime.Restore(request, false, {}, true);
    test.Expect(ordinary.code == OperationCode::Success, "explicitly disabled player preservation restores normally");
    test.Diagnostics(ordinary.diagnostics);
    test.Expect(decoded(player) == PlayerData(2, 2), "preservePlayerData=false restores archived inventory and XP");
    test.Expect(ReadFile(fixture.world / "ftbquests" / "same.txt") == "backup quest"
            && fs::is_regular_file(fixture.world / "ftbquests" / "deleted.txt")
            && !fs::exists(fixture.world / "ftbquests" / "new.txt")
            && ReadFile(fixture.world / "ftbteams" / "team.txt") == "backup team",
        "operation-scoped FTB preservation does not leak into later restores");
}

void TestDeletionAndJob(ArchiveIntegrationTest& test, Fixture& fixture) {
    if (!fixture.Apply(test)) return;
    ProfileRuntime runtime(fixture.paths, {.noNetwork = true});
    test.Expect(runtime.Reload().code == OperationCode::Success, "deletion fixture loads");
    const auto& id = fixture.Configuration().configId;
    const auto full = runtime.RunBackup(id, fixture.WorldName(), {}, {}, true);
    test.Expect(full.code == OperationCode::Success, "deletion fixture Full backup succeeds");
    if (full.code != OperationCode::Success) return;
    fs::remove(fixture.world / "region" / "r.0.0.mca");
    const auto deletion = runtime.RunBackup(id, fixture.WorldName(), {}, {}, true);
    test.Expect(deletion.code == OperationCode::Success, "deletion-only Smart archive succeeds");
    if (deletion.code != OperationCode::Success) return;
    WriteFile(fixture.world / "region" / "r.0.0.mca", "wrong regenerated data");
    const auto restored = runtime.Restore(fixture.RestoreFrom(deletion.archivePath), false, {}, true);
    test.Expect(restored.code == OperationCode::Success && !fs::exists(fixture.world / "region" / "r.0.0.mca"),
        "deletion-only Smart restore removes the deleted file");
    test.Expect(IsSuccessful(runtime.RunJob(fixture.manifest.jobs.jobs.front().jobId, {}, true).code),
        "manifest backup Job runs through the real runtime");
}

#ifndef _WIN32
void TestExcludedLinuxPaths(ArchiveIntegrationTest& test, Fixture& fixture, bool symlink) {
    fixture.manifest.configs.front().blacklist = {L"cache"};
    if (symlink) {
        const auto outside = fixture.world.parent_path().parent_path() / "outside.txt";
        WriteFile(outside, "outside contents must not enter the archive");
        fs::create_directories(fixture.world / "cache");
        fs::create_symlink(outside, fixture.world / "cache" / "linked.txt");
    }
    else {
        WriteFile(fixture.world / "cache" / "namespace:data.txt", "excluded Linux filename");
    }
    if (!fixture.Apply(test)) return;
    ProfileRuntime runtime(fixture.paths, {.noNetwork = true});
    test.Expect(runtime.Reload().code == OperationCode::Success, "excluded-path fixture loads");
    const auto backup = runtime.RunBackup(fixture.Configuration().configId, fixture.WorldName(), {}, {}, true);
    test.Expect(backup.code == OperationCode::Success,
        "excluded unsafe Linux path must not abort the world backup");
    test.Diagnostics(backup.diagnostics);
    if (backup.code != OperationCode::Success) return;
    test.Expect(runtime.Verify(fixture.RestoreFrom(backup.archivePath)).code == OperationCode::Success,
        "archive from excluded-path fixture verifies");
    auto runner = ArchiveRunner::Resolve(fs::path(fixture.Configuration().zipPath), fixture.paths);
    const auto listing = runner.Execute({L"l", L"-slt", backup.archivePath.wstring()}, {}, false,
        1024 * 1024, std::chrono::seconds(15));
    test.Expect(listing.status == ProcessStatus::Succeeded && listing.standardOutput.find("Path = cache") == std::string::npos,
        "excluded directory contents are absent from the real archive");
}
#endif







void TestProtectedLocalReceipt(ArchiveIntegrationTest& test, Fixture& fixture) {
    if (!fixture.Apply(test)) return;
    HistoryRepository history;
    BackupServiceDependencies dependencies;
    dependencies.paths = fixture.paths; dependencies.history = &history;
    dependencies.historyConfigs = {{0, fixture.Configuration()}};
    int localReceipts = 0;
    bool cloudStartedAfterReceipt = false;
    dependencies.cloudPost = std::make_shared<CallbackCloudPostHook>([&](const auto&, const auto&, auto) -> CloudPostResult {
        cloudStartedAfterReceipt = localReceipts == 1;
        throw std::runtime_error("synthetic slow-cloud failure after local commit");
    });
    BackupRequest request;
    request.config = fixture.Configuration(); request.world = {request.config.configId, fixture.WorldName()};
    request.sourcePath = fixture.world; request.protect = true;
    BackupExecutionOptions options;
    options.onProtectedCommit = [&](const BackupResult& result) {
        ++localReceipts;
        test.Expect(result.code == OperationCode::Success && result.historyEntry && result.historyEntry->isImportant
            && fs::is_regular_file(result.archivePath), "local receipt follows verified archive and pinned history commit");
        HistoryRepository reloaded;
        test.Expect(reloaded.Load(fixture.paths.HistoryFile(), dependencies.historyConfigs)
            && reloaded.QueryImportance(request.config, fixture.WorldName(), result.historyEntry->backupFile).important,
            "local receipt's important flag is already visible after disk reload");
    };
    const auto result = BackupService(dependencies).Run(request, {}, options);
    test.Expect(cloudStartedAfterReceipt && localReceipts == 1, "protected local receipt is emitted once before cloud post-processing");
    test.Expect(result.code == OperationCode::Success && result.cloud.status == CloudPostStatus::Failed
        && result.historyEntry && result.historyEntry->isImportant,
        "cloud exception becomes a warning without retracting the committed protected result");
}

void TestProtectedProfileRecovery(ArchiveIntegrationTest& test, Fixture& fixture) {
    if (!fixture.Apply(test)) return;
    HistoryRepository history;
    BackupServiceDependencies dependencies;
    dependencies.paths = fixture.paths; dependencies.history = &history;
    dependencies.historyConfigs = {{0, fixture.Configuration()}};
    bool writable = false;
    dependencies.canPersistHistory = [&] { return writable; };
    BackupRequest request;
    request.config = fixture.Configuration(); request.world = {request.config.configId, fixture.WorldName()};
    request.sourcePath = fixture.world; request.protect = true;
    const auto blocked = BackupService(dependencies).Run(request);
    test.Expect(blocked.code == OperationCode::InvalidProfile && !blocked.historyEntry,
        "profile recovery guard rejects protected backup before creation");
    writable = true;
    dependencies.processExecutor = [&](const ProcessSpec& process, std::stop_token token) {
        auto result = ProcessRunner::Run(process, token);
        if (!process.arguments.empty() && process.arguments.front() == L"a"
            && result.status == ProcessStatus::Succeeded) writable = false;
        return result;
    };
    const auto midOperationBlocked = BackupService(dependencies).Run(request);
    test.Expect(midOperationBlocked.code == OperationCode::InvalidProfile && !midOperationBlocked.historyEntry,
        "profile recovery guard is rechecked after compression before protected commit");
    FolderRewindFormat::StoragePaths storage;
    FolderRewindFormat::TryResolveStoragePaths(request.config.backupPath, fixture.WorldName(), fixture.world.wstring(), storage);
    test.Expect(!fs::exists(storage.statePath) && history.EntriesForConfig(request.config.configId)->empty()
        && fs::is_empty(storage.backupSubDir), "mid-operation recovery guard preserves state and removes uncommitted archive");
    writable = true; dependencies.processExecutor = {};
    const auto created = BackupService(dependencies).Run(request);
    test.Expect(created.historyEntry && created.historyEntry->isImportant, "a writable profile permits protected creation");
    if (!created.historyEntry) return;
    history.SetImportance(request.config, fixture.WorldName(), created.historyEntry->backupFile, false,
        fixture.paths.HistoryFile(), dependencies.historyConfigs);
    dependencies.processExecutor = [&](const ProcessSpec& process, std::stop_token token) {
        auto result = ProcessRunner::Run(process, token);
        if (!process.arguments.empty() && process.arguments.front() == L"x") writable = false;
        return result;
    };
    const auto reused = BackupService(dependencies).Run(request);
    test.Expect(reused.code == OperationCode::InvalidProfile
        && !history.QueryImportance(request.config, fixture.WorldName(), created.historyEntry->backupFile).important,
        "profile recovery guard is rechecked after reuse verification without pinning");
}

void TestProtectedRetention(ArchiveIntegrationTest& test, Fixture& fixture) {
    fixture.manifest.configs.front().keepCount = 1;
    fixture.manifest.configs.front().backupMode = 1;
    if (!fixture.Apply(test)) return;
    ProfileRuntime runtime(fixture.paths, {.noNetwork = true});
    test.Expect(runtime.Reload().code == OperationCode::Success, "protected retention profile loads");
    auto request = *runtime.ResolveBackup(fixture.Configuration().configId, fixture.WorldName());
    request.protect = true;
    const auto pinned = runtime.RunBackupRequest(request);
    test.Expect(pinned.historyEntry && pinned.historyEntry->isImportant, "retention fixture commits protected backup");
    if (!pinned.historyEntry) return;
    request.protect = false;
    WriteFile(fixture.world / "region" / "r.0.0.mca", "second full");
    const auto second = runtime.RunBackupRequest(request);
    test.Expect(second.outcome == BackupOutcome::Created && fs::is_regular_file(pinned.archivePath)
        && runtime.QueryBackupImportance(request.config.configId, fixture.WorldName(), pinned.historyEntry->backupFile).important,
        "ordinary keep-one retention preserves exact protected archive");
    test.Expect(runtime.SetBackupImportant(request.config.configId, fixture.WorldName(), pinned.historyEntry->backupFile, false),
        "explicit unpin commits before later cleanup");
    WriteFile(fixture.world / "region" / "r.0.0.mca", "third full");
    const auto third = runtime.RunBackupRequest(request);
    runtime.PumpRetention({});
    test.Expect(third.outcome == BackupOutcome::Created && !fs::exists(pinned.archivePath)
        && runtime.HistorySnapshot(request.config.configId).size() == 1,
        "retention may clean an archive only after its explicit unpin");
}

void TestProtectedCancelBeforePin(ArchiveIntegrationTest& test, Fixture& fixture) {
    if (!fixture.Apply(test)) return;
    HistoryRepository history;
    BackupServiceDependencies dependencies;
    dependencies.paths = fixture.paths; dependencies.history = &history;
    dependencies.historyConfigs = {{0, fixture.Configuration()}};
    std::stop_source cancellation;
    dependencies.processExecutor = [&](const ProcessSpec& process, std::stop_token token) {
        auto result = ProcessRunner::Run(process, token);
        if (!process.arguments.empty() && process.arguments.front() == L"a"
            && result.status == ProcessStatus::Succeeded) cancellation.request_stop();
        return result;
    };
    BackupRequest request;
    request.config = fixture.Configuration(); request.world = {request.config.configId, fixture.WorldName()};
    request.sourcePath = fixture.world; request.protect = true;
    const auto result = BackupService(dependencies).Run(request, cancellation.get_token());
    test.Expect(result.code == OperationCode::Cancelled && !result.historyEntry,
        "cancellation after compression but before pin remains cancelled, never success");
    FolderRewindFormat::StoragePaths storage;
    FolderRewindFormat::TryResolveStoragePaths(request.config.backupPath, fixture.WorldName(), fixture.world.wstring(), storage);
    test.Expect(!fs::exists(storage.statePath) && history.EntriesForConfig(request.config.configId)->empty(),
        "cancel-before-pin never advances state or history");
    test.Expect(fs::is_empty(storage.backupSubDir), "cancel-before-pin cleans its staged archive");
    cancellation = std::stop_source{};
    dependencies.processExecutor = {};
    dependencies.canPersistHistory = [&] {
        if (fs::exists(storage.statePath)) cancellation.request_stop();
        return true;
    };
    int receipts = 0;
    BackupExecutionOptions options;
    options.onProtectedCommit = [&](const BackupResult&) { ++receipts; };
    const auto late = BackupService(dependencies).Run(request, cancellation.get_token(), options);
    test.Expect(late.code == OperationCode::Cancelled && !late.historyEntry && receipts == 0,
        "cancellation after metadata staging but before pin retains cancelled terminal semantics");
    test.Expect(!fs::exists(storage.statePath) && fs::is_empty(storage.backupSubDir)
        && history.EntriesForConfig(request.config.configId)->empty(),
        "late pre-pin cancellation restores baseline and cleans uncommitted archive");

}

void TestProtectedCommitDurability(ArchiveIntegrationTest& test, Fixture& fixture) {
    if (!fixture.Apply(test)) return;
    HistoryRepository uncertain([](const fs::path& path, const std::string& content) {
        AtomicFileWriter::WriteOptions options;
        options.directorySyncOverride = [](const auto&) { return false; };
        return AtomicFileWriter::WriteText(path, content, options);
    });
    BackupServiceDependencies dependencies;
    dependencies.paths = fixture.paths;
    dependencies.history = &uncertain;
    dependencies.historyConfigs = {{0, fixture.Configuration()}};
    BackupRequest request;
    request.config = fixture.Configuration(); request.world = {request.config.configId, fixture.WorldName()};
    request.sourcePath = fixture.world; request.protect = true;
    const auto result = BackupService(dependencies).Run(request);
    test.Expect(!IsSuccessful(result.code) && result.historyEntry && result.historyEntry->isImportant,
        "post-replacement durability uncertainty cannot emit protected success");
    test.Expect(fs::is_regular_file(result.archivePath),
        "uncertain committed history never triggers deletion of its referenced archive");
    HistoryRepository reload;
    test.Expect(reload.Load(fixture.paths.HistoryFile(), dependencies.historyConfigs),
        "uncertain history is still a parseable committed document");
    if (result.historyEntry) {
        const auto disk = reload.QueryImportance(request.config, fixture.WorldName(), result.historyEntry->backupFile);
        test.Expect(disk.success && disk.important, "committed pin and archive remain aligned after reload");
        const auto failedUnpin = uncertain.SetImportance(request.config, fixture.WorldName(), result.historyEntry->backupFile,
            false, fixture.paths.HistoryFile(), dependencies.historyConfigs);
        test.Expect(!failedUnpin.success && !failedUnpin.important,
            "post-commit unpin uncertainty is reported without pretending memory rollback");
        test.Expect(!uncertain.QueryImportance(request.config, fixture.WorldName(), result.historyEntry->backupFile).important,
            "memory reflects the actual post-replacement unpin state");
    }
}

void TestProtectedBackup(ArchiveIntegrationTest& test, Fixture& fixture) {
    WriteFile(fixture.world / "session.lock", "internal lock excluded");
    if (!fixture.Apply(test)) return;
    ProfileRuntime runtime(fixture.paths, {.noNetwork = true});
    test.Expect(runtime.Reload().code == OperationCode::Success, "protected runtime loads");
    auto request = *runtime.ResolveBackup(fixture.Configuration().configId, fixture.WorldName(), L"original protected comment");
    request.protect = true;
    const auto created = runtime.RunBackupRequest(request);
    test.Diagnostics(created.diagnostics);
    test.Expect(created.code == OperationCode::Success && created.outcome == BackupOutcome::Created
        && created.historyEntry && created.historyEntry->isImportant,
        "protected creation returns committed important archive");
    if (!created.historyEntry) return;
    const auto name = created.historyEntry->backupFile;
    test.Expect(created.historyEntry->backupType == L"Full", "protected creation establishes complete Full checkpoint");
    test.Expect(runtime.Reload().code == OperationCode::Success
        && runtime.QueryBackupImportance(request.config.configId, fixture.WorldName(), name).important,
        "protected pin survives runtime restart");
    request.comment = L"must not replace original comment";
    const auto reused = runtime.RunBackupRequest(request);
    test.Diagnostics(reused.diagnostics);
    test.Expect(reused.code == OperationCode::NoChanges && reused.historyEntry
        && reused.historyEntry->isImportant && reused.archivePath == created.archivePath,
        "unchanged protected request reuses exact verified archive");
    test.Expect(reused.historyEntry && reused.historyEntry->comment == L"original protected comment",
        "protected reuse retains original filename and comment");
    test.Expect(runtime.HistorySnapshot(request.config.configId).size() == 1,
        "protected reuse never creates duplicate archive history");
    test.Expect(runtime.SetBackupImportant(request.config.configId, fixture.WorldName(), name, false),
        "exact existing archive can be unpinned");
    const auto originalTime = fs::last_write_time(fixture.world / "level.dat");
    WriteFile(fixture.world / "level.dat", std::string(10000, 'Z'));
    fs::last_write_time(fixture.world / "level.dat", originalTime);
    const auto falseUnchanged = runtime.RunBackupRequest(request);
    test.Expect(!IsSuccessful(falseUnchanged.code) && !falseUnchanged.historyEntry
        && !runtime.QueryBackupImportance(request.config.configId, fixture.WorldName(), name).important,
        "timestamp-size no-change hint cannot pin archive with different source bytes");
    WriteFile(fixture.world / "level.dat", std::string(10000, 'A'));
    fs::last_write_time(fixture.world / "level.dat", originalTime);
    auto filtered = request; filtered.config.blacklist = {L"region"};
    test.Expect(!IsSuccessful(runtime.RunBackupRequest(filtered).code),
        "protected request refuses user-filtered sources");
    auto partial = request; partial.backupWhitelist = {L"level.dat"};
    test.Expect(!IsSuccessful(runtime.RunBackupRequest(partial).code),
        "protected request refuses partial selection");
    test.Expect(runtime.HistorySnapshot(request.config.configId).size() == 1,
        "rejected protection has no archive or history side effects");

    // Real Smart reuse verifies its whole reconstructed source, including deletions.
    WriteFile(fixture.world / "region" / "r.0.0.mca", "new Smart region");
    auto ordinary = request; ordinary.protect = false; ordinary.comment = L"keep Smart comment";
    const auto smart = runtime.RunBackupRequest(ordinary);
    test.Expect(smart.historyEntry && smart.historyEntry->backupType == L"Smart", "Smart reuse fixture created");
    const auto reuseSmart = runtime.RunBackupRequest(request);
    test.Diagnostics(reuseSmart.diagnostics);
    test.Expect(reuseSmart.code == OperationCode::NoChanges && reuseSmart.historyEntry
        && reuseSmart.historyEntry->isImportant && reuseSmart.archivePath == smart.archivePath
        && reuseSmart.historyEntry->comment == L"keep Smart comment", "complete Smart chain can be verified and pinned unchanged");

    FolderRewindFormat::StoragePaths storage;
    FolderRewindFormat::TryResolveStoragePaths(request.config.backupPath, fixture.WorldName(), fixture.world.wstring(), storage);
    const auto stateBefore = ReadFile(storage.statePath);
    const auto historyBefore = ReadFile(fixture.paths.HistoryFile());
    const auto countBefore = runtime.HistorySnapshot(request.config.configId).size();
    fs::rename(fixture.paths.HistoryFile(), fixture.paths.HistoryFile().string() + ".saved");
    fs::create_directory(fixture.paths.HistoryFile());
    const auto failedPin = runtime.RunBackupRequest(request);
    test.Expect(!IsSuccessful(failedPin.code) && !failedPin.historyEntry,
        "reuse persistence failure never returns protected success");
    WriteFile(fixture.world / "new-file.txt", "create rollback fixture");
    const auto failedCreate = runtime.RunBackupRequest(request);
    test.Expect(!IsSuccessful(failedCreate.code) && !failedCreate.historyEntry,
        "new protection persistence failure never returns success");
    test.Expect(ReadFile(storage.statePath) == stateBefore
        && runtime.HistorySnapshot(request.config.configId).size() == countBefore,
        "failed protected history commit rolls back Smart baseline and memory");
    std::size_t archiveCount = 0;
    for (const auto& entry : fs::directory_iterator(storage.backupSubDir)) if (entry.is_regular_file()) ++archiveCount;
    test.Expect(archiveCount == countBefore, "failed protected creation removes uncommitted archive");
    fs::remove(fixture.paths.HistoryFile());
    fs::rename(fixture.paths.HistoryFile().string() + ".saved", fixture.paths.HistoryFile());
    test.Expect(ReadFile(fixture.paths.HistoryFile()) == historyBefore, "failed protection preserves persisted history bytes");
    fs::remove(fixture.world / "new-file.txt");

    struct CapturingSink : IRuntimeEventSink {
        std::mutex mutex;
        std::vector<BackupRuntimeEvent> events;
        void Publish(const BackupRuntimeEvent& event) override { std::lock_guard lock(mutex); events.push_back(event); }
    };
    auto sink = std::make_shared<CapturingSink>();
    ProfileKnotLinkCommands commands(runtime, sink);
    minebackup::knotlink::KnotLinkCommandDispatcher dispatcher(
        [&](const auto& context) { return commands.Handle(context); });
    auto runCommand = [&](const std::string& id, const std::string& result, bool expectSuccess) {
        const auto response = dispatcher.Dispatch("cmd=BACKUP;from=Time-Machine;request_id=" + id
            + ";config_id=" + wstring_to_utf8(request.config.configId) + ";folder="
            + wstring_to_utf8(fixture.WorldName()) + ";protect=true");
        test.Expect(response.find("status=ok") != std::string::npos, "protected command accepted without claiming completion");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (commands.ActiveOperationCount() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        test.Expect(commands.ActiveOperationCount() == 0, "protected command reaches terminal state");
        int completed = 0, failed = 0;
        std::lock_guard lock(sink->mutex);
        for (const auto& event : sink->events) {
            std::map<std::string,std::string> fields(event.fields.begin(), event.fields.end());
            if (fields["request_id"] != id) continue;
            if (event.eventId == "command_completed") {
                ++completed;
                test.Expect(fields["from"] == "Time-Machine" && fields["command"] == "BACKUP"
                    && fields["result"] == result && fields["important"] == "true" && !fields["file"].empty(),
                    "final protected receipt preserves exact correlation, result, file, and pin");
                const auto query = runtime.QueryBackupImportance(request.config.configId, fixture.WorldName(), utf8_to_wstring(fields["file"]));
                test.Expect(query.success && query.important, "receipt only refers to existing persisted pinned archive");
            }
            if (event.eventId == "command_failed") ++failed;
        }
        test.Expect(completed == (expectSuccess ? 1 : 0) && failed == (expectSuccess ? 0 : 1),
            "protected command has exactly one correlated terminal receipt");
    };
    runCommand("protected-reused", "reused", true);
    WriteFile(fixture.world / "new-file.txt", "command creation");
    runCommand("protected-created", "created", true);
    test.Expect(runtime.HistorySnapshot(request.config.configId).back().backupType == L"Smart",
        "protected command honors Smart mode for changed source");
    fs::remove(fixture.world / "new-file.txt");
    const auto deletionOnly = runtime.RunBackupRequest(request);
    test.Expect(deletionOnly.historyEntry && deletionOnly.historyEntry->backupType == L"Smart"
        && deletionOnly.historyEntry->isImportant, "protected deletion-only Smart verifies complete surviving source");
    auto overwrite = request; overwrite.config.backupMode = 3;
    WriteFile(fixture.world / "overwrite.txt", "protected overwrite");
    const auto overwritten = runtime.RunBackupRequest(overwrite);
    test.Expect(overwritten.historyEntry && overwritten.historyEntry->backupType == L"Overwrite"
        && overwritten.historyEntry->isImportant, "protected creation honors Overwrite without replacing existing pinned archive");
    const auto latest = runtime.HistorySnapshot(request.config.configId).back();
    WriteFile(storage.backupSubDir / latest.backupFile, "corrupted archive");
    runCommand("protected-corrupt", "", false);
}

fs::path CreateFixtureRoot(const fs::path& requestedRoot) {
#ifdef _WIN32
    // A checkout-relative root plus archive GUIDs exceeded MAX_PATH in Windows
    // CI. Exercise the same workflows under a compact system-temp root; this
    // test does not assert production support for extended-length Win32 paths.
    const auto base = fs::canonical(fs::temp_directory_path());
    // Leave room for scenario, staging GUID and generated archive names. Fail
    // setup explicitly on unusually long TEMP/TMP roots rather than skipping
    // any archive assertions or reporting misleading backup failures.
    constexpr std::size_t maximumRootLength = 64;
    if (base.native().size() + 1 + 16 > maximumRootLength)
        throw std::runtime_error("Windows archive integration requires a shorter TEMP/TMP directory");
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const auto id = FolderRewindFormat::GenerateGuidString();
        const auto root = base / (L"mbi-" + id.substr(0, 8) + id.substr(9, 4));
        std::error_code error;
        if (fs::create_directory(root, error)) return root;
        if (error) throw fs::filesystem_error("Could not create archive integration fixture root", root, error);
    }
    throw std::runtime_error("Could not allocate a unique archive integration fixture root");
#else
    return requestedRoot / (L"runtime-archive-" + FolderRewindFormat::GenerateGuidString());
#endif
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 5 && std::string(argv[3]) == "--interop-listen") {
        try {
            return RunIsolatedListener(fs::absolute(argv[2]), fs::absolute(argv[1]), fs::absolute(argv[4]));
        } catch (const std::exception& error) {
            std::cerr << error.what() << "\\n";
            return 1;
        }
    }
    if (argc != 3 && argc != 4) {
        std::cerr << "usage: minebackup_runtime_archive_integration_tests <7zz-path> <temporary-work-root>\n";
        return 2;
    }
    const auto sevenZip = fs::absolute(argv[1]);
    // Only our unique fixture child is removed, never either parent directory.
    const auto requestedRoot = fs::absolute(argv[2]);
    fs::path root;
    ArchiveIntegrationTest test;
    struct Case { const char* name; const char* world; const char* saves; const char* backups; };
    const std::vector<Case> cases = {
        {"ascii", "world", "server", "backups"},
        {"unicode-world", "我的世界", "server", "backups"},
        {"unicode-save", "world", "游戏 存档", "backups"},
        {"unicode-backup", "world", "server", "备份 目录"},
        {"unicode-file", "world", "server", "backups"},
        {"spaces", "world name", "server folder", "backup folder"}
    };
    try {
        root = CreateFixtureRoot(requestedRoot);
        std::cout << "[ENV] 7-Zip executable: " << sevenZip << '\n';
        std::cout << "[ENV] temporary fixture root: " << root << '\n';
        std::cout << "[ENV] requested work root: " << requestedRoot << '\n';
        if (argc == 4 && std::string(argv[3]) == "--interop-only") {
            Fixture interop(root / "interop", sevenZip);
            TestInteropArchive(test, interop);
            fs::remove_all(root);
            std::cout << test.checks << " isolated v3 checks, " << test.failures << " failures\\n";
            return test.failures ? 1 : 0;
        }
        for (const auto& item : cases) {
            std::cout << "[SCENARIO] " << item.name << '\n';
            Fixture fixture(root / item.name, sevenZip, item.world, item.saves, item.backups);
            TestRoundTrip(test, fixture, std::string(item.name) == "unicode-file");
        }
        for (const auto* format : {L"7z", L"zip"}) {
            Fixture legacy(root / (L"legacy-" + std::wstring(format)), sevenZip);
            TestLegacySelections(test, legacy, format);
        }
        Fixture protectedCloud(root / "protected-cloud", sevenZip);
        TestProtectedLocalReceipt(test, protectedCloud);
        Fixture protectedRecovery(root / "protected-recovery", sevenZip);
        TestProtectedProfileRecovery(test, protectedRecovery);
        Fixture protectedRetention(root / "protected-retention", sevenZip);
        TestProtectedRetention(test, protectedRetention);
        Fixture protectedCancellation(root / "protected-cancellation", sevenZip);
        TestProtectedCancelBeforePin(test, protectedCancellation);
        Fixture protectedDurability(root / "protected-durability", sevenZip);
        TestProtectedCommitDurability(test, protectedDurability);
        Fixture protectedBackup(root / "protected-backups", sevenZip);
        TestProtectedBackup(test, protectedBackup);
        Fixture player(root / "real-player-preservation", sevenZip);
        TestRealPlayerPreservation(test, player);
        Fixture deletion(root / "deletion-and-job", sevenZip);
        TestDeletionAndJob(test, deletion);
#ifndef _WIN32
        Fixture excludedName(root / "excluded-linux-name", sevenZip);
        TestExcludedLinuxPaths(test, excludedName, false);
        Fixture excludedSymlink(root / "excluded-symlink", sevenZip);
        TestExcludedLinuxPaths(test, excludedSymlink, true);
#endif
    }
    catch (const std::exception& exception) {
        test.Expect(false, std::string("integration exception: ") + exception.what());
    }
    std::cout << test.checks << " assertions; " << test.failures << " failures\n";
    if (test.failures == 0 && !root.empty()) {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    else if (!root.empty()) {
        std::cerr << "Fixtures retained at " << root << '\n';
    }
    return test.failures ? 1 : 0;
}
