#pragma once
#include "AppPaths.h"
#include <chrono>
#include <memory>
#include <vector>

enum class RestartProgress
{
    Waiting,
    Ready,
    Failed
};
class DesktopRestart
{
  public:
    DesktopRestart();
    ~DesktopRestart();
    bool Start(const std::filesystem::path &executable, const std::vector<std::wstring> &arguments,
               const AppPaths &expected, std::wstring &error,
               std::chrono::milliseconds readyTimeout = std::chrono::seconds(10));
    RestartProgress Poll(std::wstring &error);
    bool Commit(std::wstring &error);
    // GUI-only bootstrap; runs before writable AppPaths initialization or instance acquisition.
    static bool Accept(const std::wstring &channel, const AppPathRequest &request,
                       const std::filesystem::path &executable, std::wstring &error,
                       std::chrono::milliseconds parentTimeout = std::chrono::seconds(60));

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
