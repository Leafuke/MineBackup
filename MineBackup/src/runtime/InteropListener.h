#pragma once
#include "MinecraftInterop.h"
#include <memory>

namespace minebackup::interop {
struct Ports {
    int responder = 6378, querier = 6376, publisher = 6370;
};
class Listener {
  public:
    Listener(Backend backend, Path directory, Ports ports = {});
    ~Listener();
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
    Json Status() const;
    bool Online() const;
    static bool Bound(const AppPaths&, const Path& target);
    static std::optional<BackupResult> LocalBackup(const AppPaths&, const BackupRequest&,
                                                   const MinecraftInterop::BackupRun&, std::stop_token);
    static std::optional<RestoreResult> LocalRestore(const AppPaths&, const RestoreRequest&,
                                                     const MinecraftInterop::RestoreRun&, std::stop_token);

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace minebackup::interop
