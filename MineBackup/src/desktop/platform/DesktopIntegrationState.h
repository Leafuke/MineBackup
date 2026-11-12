#pragma once
#include "DesktopServices.h"
#include <chrono>
#include <deque>
#include <set>

// Applies independent bindings and reports only resources actually acquired.
CapabilityStatus ApplyDesktopHotkeys(std::map<int, int> &effective,
                                     const std::vector<GlobalHotkeyBinding> &requested,
                                     const std::function<bool(int, int)> &acquire,
                                     const std::function<void(int)> &release);

// Profile-local interaction policy. Never exported as portable configuration.
class DesktopIntegrationState
{
  public:
    explicit DesktopIntegrationState(std::filesystem::path file = {});
    bool AllowsAutomatic(int id) const;
    void Suppress(const std::vector<int> &ids);
    void Granted(const std::vector<int> &ids);
    const std::wstring &Diagnostic() const
    {
        return diagnostic_;
    }

  private:
    void Save();
    std::filesystem::path file_;
    std::set<int> suppressed_;
    bool writable_ = true;
    bool automatic_ = true;
    std::wstring diagnostic_;
};

class TrayReachability
{
  public:
    using Clock = std::chrono::steady_clock;
    bool Tick(bool hidden, bool present, bool exiting, Clock::time_point now);

  private:
    bool recovering_ = false;
    Clock::time_point deadline_{};
};

class NotificationQueue
{
  public:
    using Clock = std::chrono::steady_clock;
    struct Item
    {
        std::wstring title, message;
        Clock::time_point created;
    };
    bool Push(std::wstring title, std::wstring message, Clock::time_point now);
    std::vector<Item> Take(Clock::time_point now);
    void Clear()
    {
        items_.clear();
    }

  private:
    std::deque<Item> items_;
};
