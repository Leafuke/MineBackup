#include "DesktopFeatures.h"
#include "AtomicFileWriter.h"
#include "FolderRewindFormat.h"
#include "NativePath.h"
#include "TaskCoordinator.h"
#include "text_to_text.h"
#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <sstream>

using namespace std;
namespace fs = NativeFs;
bool ValidateSavePath(const SaveFileOptions &options, fs::path &path,
                      wstring &error) {
  error.clear();
  if (path.empty()) {
    error = L"A destination is required.";
    return false;
  }
  auto extension = path.extension().wstring();
  if (extension.empty() && !options.defaultExtension.empty()) {
    path += L"." + options.defaultExtension;
    extension = path.extension().wstring();
  }
  transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
  for (const auto &type : options.types)
    for (auto allowed : type.extensions) {
      transform(allowed.begin(), allowed.end(), allowed.begin(), ::towlower);
      if (extension == L"." + allowed)
        return true;
    }
  if (options.types.empty())
    return true;
  error = L"The destination extension must be ." + options.defaultExtension +
          L". No file was written.";
  return false;
}
namespace LinuxAutostart {
fs::path EntryPath() {
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  fs::path base = xdg ? fs::path(xdg) : fs::path{};
  if (!base.is_absolute())
    base = home ? fs::path(home) / ".config" : fs::path{};
  return base.is_absolute()
             ? base / "autostart" / "io.github.leafuke.MineBackup.desktop"
             : fs::path{};
}
fs::path Executable(const fs::path &current) {
  const char *image = getenv("APPIMAGE");
  if (image && *image) {
    fs::path path(image);
    return path.is_absolute() && fs::is_regular_file(path) ? path : fs::path{};
  }
  if (getenv("APPDIR"))
    return {}; // Never persist a temporary AppImage mount.
  return current;
}
CapabilityStatus Update(const fs::path &entry, const fs::path &executable,
                        bool enabled, bool manual) {
  try {
    if (entry.empty() || !entry.is_absolute())
      return CapabilityStatus::Unavailable(
          L"No absolute XDG autostart directory is available.");
    if (fs::is_symlink(fs::symlink_status(entry)))
      return CapabilityStatus::Failed(
          L"The autostart entry is a symbolic link and was preserved.");
    const bool exists = fs::exists(entry);
    string previous;
    if (exists) {
      if (!fs::is_regular_file(entry) || fs::file_size(entry) > 65536)
        return CapabilityStatus::Failed(
            L"The autostart entry is invalid and was preserved.");
      fs::ifstream in(entry, ios::binary);
      previous.assign(istreambuf_iterator<char>(in), {});
      if (!in.eof() && in.fail())
        return CapabilityStatus::Failed(L"Could not read the autostart entry.");
      bool section = false, managed = false;
      {
        istringstream lines(previous);
        string line;
        while (getline(lines, line)) {
          if (!line.empty() && line.back() == '\r')
            line.pop_back();
          if (!line.empty() && line.front() == '[')
            section = line == "[Desktop Entry]";
          if (section && line == "X-MineBackup-Managed=true")
            managed = true;
        }
      }
      if (!managed)
        return CapabilityStatus::Failed(
            L"An unmanaged autostart entry exists and was preserved.");
    }
    bool disabled = !exists;
    {
      istringstream input(previous);
      string line;
      bool section = false;
      while (getline(input, line)) {
        if (!line.empty() && line.back() == '\r')
          line.pop_back();
        if (!line.empty() && line.front() == '[')
          section = line == "[Desktop Entry]";
        if (section && (line == "Hidden=true" ||
                        line == "X-GNOME-Autostart-enabled=false"))
          disabled = true;
      }
    }
    if (!manual && !exists)
      return enabled ? CapabilityStatus::PermissionRequired(
                           L"Login startup is not registered or was removed. "
                           L"Use Enable again to register it.")
                     : CapabilityStatus::Ready();
    if (!manual && disabled)
      enabled = false;
    if (!exists && !enabled)
      return CapabilityStatus::Ready();
    if (executable.empty() || !executable.is_absolute() ||
        !fs::is_regular_file(executable))
      return CapabilityStatus::Failed(
          L"A stable executable path is required for login startup.");
    const auto raw = wstring_to_utf8(executable.wstring());
    if (raw.find_first_of("\r\n=") == string::npos &&
        raw.find('\0') == string::npos) {
      // GIO checks the executable before expanding literal percent escapes.
      // Pass the real path as an argument to env so it is expanded first.
      string quoted = raw.find('%') != string::npos ? "/usr/bin/env -- \"" : "\"";
      // Exec escaping followed by Desktop Entry string-value escaping.
      for (char ch : raw) {
        if (ch == '%')
          quoted += "%%";
        else if (ch == '\\')
          quoted += "\\\\\\\\";
        else if (ch == '\"' || ch == '`' || ch == '$') {
          quoted += "\\\\";
          quoted += ch;
        } else
          quoted += ch;
      }
      quoted += "\" --autostart";
      string content =
          "[Desktop "
          "Entry]\nType=Application\nName=MineBackup\nTerminal=false\nIcon=io."
          "github.leafuke.MineBackup\nX-MineBackup-Managed=true\nExec=" +
          quoted + "\nHidden=" + (enabled ? "false" : "true") + "\n";
      if (!manual && exists) {
        string preserved;
        istringstream lines(previous);
        string line;
        bool section = false, exec = false, hidden = false;
        auto complete = [&] {
          if (!exec)
            preserved += "Exec=" + quoted + "\n";
          if (!enabled && !hidden)
            preserved += "Hidden=true\n";
        };
        while (getline(lines, line)) {
          if (!line.empty() && line.back() == '\r')
            line.pop_back();
          if (!line.empty() && line.front() == '[') {
            if (section)
              complete();
            section = line == "[Desktop Entry]";
          }
          if (section && line.rfind("Exec=", 0) == 0) {
            line = "Exec=" + quoted;
            exec = true;
          }
          if (section && line.rfind("Hidden=", 0) == 0) {
            hidden = true;
            if (!enabled)
              line = "Hidden=true";
          }
          preserved += line + "\n";
        }
        if (section)
          complete();
        content = std::move(preserved);
      }
      if (content != previous) {
        auto result = AtomicFileWriter::WriteText(entry, content);
        if (!result.success)
          return CapabilityStatus::Failed(result.error);
      }
      return !manual && disabled
                 ? CapabilityStatus::PermissionRequired(
                       L"Login startup remains disabled by the desktop. Use "
                       L"Enable again to restore it.")
                 : CapabilityStatus::Ready();
    }
    return CapabilityStatus::Failed(
        L"The executable path cannot be represented in a Desktop Entry. Rename "
        L"or move the program.");
  } catch (const exception &e) {
    return CapabilityStatus::Failed(utf8_to_wstring(e.what()));
  }
}
} // namespace LinuxAutostart
namespace {
thread_local unsigned noticeDepth = 0;
}
DesktopTaskNotice::DesktopTaskNotice(wstring kind, wstring target, bool silent)
    : id_(FolderRewindFormat::GenerateGuidString()), kind_(std::move(kind)),
      target_(std::move(target)), outer_(noticeDepth++ == 0 && !silent) {}
DesktopTaskNotice::~DesktopTaskNotice() {
  --noticeDepth;
  if (!outer_ || TaskCoordinator::CurrentStopToken().stop_requested() ||
      code_ == OperationCode::Cancelled || code_ == OperationCode::NoChanges)
    return;
  try {
    TaskCoordinator::Instance().PostEvent(
        {L"desktop-task-complete",
         target_,
         {{L"id", id_},
          {L"kind", kind_},
          {L"success", IsSuccessful(code_) ? L"1" : L"0"}}});
  } catch (...) {
  }
}
bool DesktopNotificationPolicy::Deliver(const wstring &id, bool enabled,
                                        bool background) {
  if (id.empty() || !seen_.insert(id).second)
    return false;
  order_.push_back(id);
  if (order_.size() > 256) {
    seen_.erase(order_.front());
    order_.pop_front();
  }
  return enabled && background;
}
