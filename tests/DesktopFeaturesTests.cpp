#include "DesktopFeatures.h"
#include "NativePath.h"
#include "TaskCoordinator.h"
#include "TestSupport.h"
#ifdef __linux__
#include <gio/gdesktopappinfo.h>
#include <thread>
#endif
using namespace std;
namespace fs = NativeFs;
static string Read(const fs::path &p) {
  fs::ifstream in(p, ios::binary);
  return {istreambuf_iterator<char>(in), {}};
}
int main() {
  TestContext test;
  TemporaryDirectory temp;
  SaveFileOptions options{L"history.json", {{L"JSON", {L"json"}}}, L"json"};
  wstring error;
  fs::path path = temp.path / "history";
  test.Expect(ValidateSavePath(options, path, error) &&
                  path.extension() == L".json",
              "missing extension is completed before final overwrite check");
  path = temp.path / "history.JSON";
  test.Expect(ValidateSavePath(options, path, error),
              "extension case is accepted");
  path = temp.path / "history.txt";
  test.Expect(!ValidateSavePath(options, path, error) &&
                  path.filename() == L"history.txt",
              "explicit mismatched extension is preserved and rejected");
  const auto executable = temp.path / L"App 中文 % $ `.AppImage",
             entry = temp.path / "xdg" / "autostart" / "minebackup.desktop";
  {
    fs::ofstream out(executable);
    out << "fixture";
  }
  test.Expect(LinuxAutostart::Update(entry, executable, true, false).state ==
                      CapabilityState::PermissionRequired &&
                  !fs::exists(entry),
              "passive startup cannot recreate an externally removed entry");
  test.Expect(
      LinuxAutostart::Update(entry, executable, true, true).IsAvailable(),
      "manual enable creates a managed entry");
  auto content = Read(entry);
  test.Expect(
      content.find("Exec=/usr/bin/env -- \"") != string::npos &&
          content.find("%%") != string::npos &&
          content.find("--autostart") != string::npos &&
          content.find("Hidden=false") != string::npos,
      "Exec uses literal field-code escaping and only the login marker");
#ifdef __linux__
  // Let the real Desktop Entry parser launch only an isolated fixture script;
  // this needs neither a graphical session nor an actual login startup entry.
  const auto script = temp.path / L"引号 % $ ` \\ \".AppImage";
  const auto output = temp.path / "autostart-argv.txt";
  {
    fs::ofstream out(script);
    out << "#!/bin/sh\nprintf '%s\\n' \"$#\" \"$1\" > "
           "\"$MB_AUTOSTART_PROBE_RESULT\"\n";
  }
  fs::permissions(script, fs::perms::owner_exec, fs::perm_options::add);
  g_setenv("MB_AUTOSTART_PROBE_RESULT", output.c_str(), TRUE);
  test.Expect(LinuxAutostart::Update(entry, script, true, true).IsAvailable(),
              "Desktop Entry represents Linux quote/backslash metacharacters");
  auto *application = g_desktop_app_info_new_from_filename(entry.c_str());
  GError *launchError = nullptr;
  const bool launched =
      application && g_app_info_launch(G_APP_INFO(application), nullptr,
                                       nullptr, &launchError);
  if (launchError) {
    cerr << launchError->message << '\n';
    g_error_free(launchError);
  }
  if (application)
    g_object_unref(application);
  for (int attempt = 0; launched && attempt < 100 && Read(output) != "1\n--autostart\n";
       ++attempt)
    this_thread::sleep_for(chrono::milliseconds(20));
  test.Expect(launched && Read(output) == "1\n--autostart\n",
              "GIO executes the literal path and exactly the login marker "
              "without a shell");
  g_unsetenv("MB_AUTOSTART_PROBE_RESULT");
#endif
  test.Expect(
      LinuxAutostart::Update(entry, executable, false, true).IsAvailable(),
      "manual disable succeeds");
  test.Expect(LinuxAutostart::Update(entry, executable, true, false).state ==
                      CapabilityState::PermissionRequired &&
                  Read(entry).find("Hidden=true") != string::npos,
              "passive reconciliation respects desktop disable");
  const auto moved = temp.path / "moved.AppImage";
  {
    fs::ofstream out(moved);
    out << "new";
  }
  LinuxAutostart::Update(entry, moved, true, false);
  test.Expect(Read(entry).find("moved.AppImage") != string::npos &&
                  Read(entry).find("Hidden=true") != string::npos,
              "move repair retains disabled state");
  test.Expect(LinuxAutostart::Update(entry, moved, true, true).IsAvailable() &&
                  Read(entry).find("Hidden=false") != string::npos,
              "explicit enable restores disabled entry");
  {
    fs::ofstream out(entry);
    out << "[Desktop Entry]\nExec=unrelated\n";
  }
  test.Expect(!LinuxAutostart::Update(entry, moved, true, true).IsAvailable() &&
                  Read(entry).find("unrelated") != string::npos,
              "foreign desktop entry is not overwritten");
  {
    fs::ofstream out(entry);
    out << "[Other]\nX-MineBackup-Managed=true\n[Desktop "
           "Entry]\nExec=foreign\n";
  }
  test.Expect(!LinuxAutostart::Update(entry, moved, true, true).IsAvailable(),
              "marker in another group does not establish ownership");
  {
    fs::ofstream out(entry);
    out << "[Desktop "
           "Entry]\nX-MineBackup-Managed=true\nOnlyShowIn=GNOME;\nX-GNOME-"
           "Autostart-enabled=false\n[Desktop Action Test]\nExec=keep-action\n";
  }
  LinuxAutostart::Update(entry, moved, true, false);
  content = Read(entry);
  test.Expect(content.find("OnlyShowIn=GNOME;") != string::npos &&
                  content.find("Hidden=true") <
                      content.find("[Desktop Action Test]") &&
                  content.find("Exec=keep-action") != string::npos &&
                  content.find("moved.AppImage") != string::npos,
              "passive repair preserves desktop restrictions and inserts "
              "missing Exec in the main group");
  DesktopNotificationPolicy policy;
  test.Expect(!policy.Deliver(L"front", true, false) &&
                  !policy.Deliver(L"front", true, true),
              "foreground completion cannot be replayed later");
  test.Expect(policy.Deliver(L"back", true, true) &&
                  !policy.Deliver(L"back", true, true),
              "background result delivers once");
  test.Expect(!policy.Deliver(L"disabled", false, true),
              "disabled task notifications do not deliver");
  TaskCoordinator::Instance().PollEvents();
  {
    DesktopTaskNotice outer(L"restore", L"world");
    {
      DesktopTaskNotice inner(L"backup", L"safety");
      inner.Finish(true);
    }
    outer.Finish(true);
  }
  auto events = TaskCoordinator::Instance().PollEvents();
  test.Expect(
      events.size() == 1 && events.front().values.at(L"kind") == L"restore",
      "internal safety backup does not duplicate terminal notification");
  {
    DesktopTaskNotice notice(L"backup", L"world");
    notice.Finish(OperationCode::NoChanges);
  }
  {
    DesktopTaskNotice notice(L"restore", L"world");
    notice.Finish(OperationCode::Cancelled);
  }
  test.Expect(TaskCoordinator::Instance().PollEvents().empty(),
              "no changes and cancellation are quiet");
  {
    DesktopTaskNotice quiet(L"validation", L"", true);
    {
      DesktopTaskNotice inner(L"backup", L"diagnostic");
      inner.Finish(true);
    }
    quiet.Finish(true);
  }
  test.Expect(TaskCoordinator::Instance().PollEvents().empty(),
              "diagnostic and prepared safety backup scopes stay quiet");
  return test.failures ? 1 : 0;
}
