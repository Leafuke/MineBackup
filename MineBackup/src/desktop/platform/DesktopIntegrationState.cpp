#include "NativePath.h"
#include "DesktopIntegrationState.h"
#include "AtomicFileWriter.h"
#include "text_to_text.h"
#include <fstream>
#include <json.hpp>
#include <system_error>

CapabilityStatus ApplyDesktopHotkeys(std::map<int, int> &effective,
                                     const std::vector<GlobalHotkeyBinding> &requested,
                                     const std::function<bool(int, int)> &acquire,
                                     const std::function<void(int)> &release)
{
    const auto previous = effective;
    std::map<int, int> desired;
    for (const auto &binding : requested)
        desired[binding.hotkeyId] = binding.key;
    for (const auto &[id, key] : previous)
    {
        if (!desired.contains(id) || desired.at(id) != key)
        {
            release(id);
            effective.erase(id);
        }
    }
    std::vector<int> failed;
    for (const auto &[id, key] : desired)
    {
        if (effective.contains(id))
            continue;
        if (acquire(id, key))
            effective[id] = key;
        else
            failed.push_back(id);
    }
    // A failed new binding may keep its old resource, but recovery itself can fail.
    // Restore after all new attempts so an old key cannot block another new binding.
    for (int id : failed)
    {
        if (previous.contains(id) && acquire(id, previous.at(id)))
            effective[id] = previous.at(id);
    }
    return failed.empty() ? CapabilityStatus::Ready()
                          : CapabilityStatus::Failed(
                                L"Some requested shortcuts could not be registered. See each action's actual "
                                L"binding; recovery of previous bindings was attempted.");
}

DesktopIntegrationState::DesktopIntegrationState(NativeFs::path file) : file_(std::move(file))
{
    if (file_.empty())
        return;
    try
    {
        std::error_code error;
        if (!NativeFs::exists(file_, error) && !error)
            return;
        if (error || NativeFs::file_size(file_) > 65536)
            throw std::runtime_error("Invalid desktop state file");
        NativeFs::ifstream input(file_, std::ios::binary);
        auto data = nlohmann::json::parse(input);
        if (data.at("schemaVersion") != 1)
            throw std::runtime_error("Unknown desktop state version");
        const auto &ids = data.at("wayland").at("suppressedShortcutIds");
        if (!ids.is_array())
            throw std::runtime_error("Invalid shortcut policy");
        for (const auto &id : ids)
        {
            if (id == "backup")
                suppressed_.insert(1);
            else if (id == "restore")
                suppressed_.insert(2);
            else
                throw std::runtime_error("Unknown shortcut identifier");
        }
    }
    catch (...)
    {
        automatic_ = false;
        writable_ = false;
        diagnostic_ = L"Desktop interaction state is unreadable or unsupported. Automatic authorization is "
                      L"disabled; manual retry is available. The file was preserved.";
    }
}
bool DesktopIntegrationState::AllowsAutomatic(int id) const
{
    return automatic_ && !suppressed_.contains(id);
}
void DesktopIntegrationState::Suppress(const std::vector<int> &ids)
{
    for (int id : ids)
        suppressed_.insert(id);
    Save();
}
void DesktopIntegrationState::Granted(const std::vector<int> &ids)
{
    for (int id : ids)
        suppressed_.erase(id);
    Save();
}
void DesktopIntegrationState::Save()
{
    if (!writable_ || file_.empty())
        return;
    nlohmann::json ids = nlohmann::json::array();
    for (int id : suppressed_)
        ids.push_back(id == 1 ? "backup" : "restore");
    const auto result = AtomicFileWriter::WriteText(
        file_, nlohmann::json{{"schemaVersion", 1}, {"wayland", {{"suppressedShortcutIds", ids}}}}.dump(2));
    if (!result.success)
        diagnostic_ = L"Could not persist desktop authorization preferences: " + result.error;
    else
        diagnostic_.clear();
}
bool TrayReachability::Tick(bool hidden, bool present, bool exiting, Clock::time_point now)
{
    if (exiting || !hidden || present)
    {
        recovering_ = false;
        return false;
    }
    if (!recovering_)
    {
        recovering_ = true;
        deadline_ = now + std::chrono::seconds(3);
    }
    if (now < deadline_)
        return false;
    recovering_ = false;
    return true;
}
bool NotificationQueue::Push(std::wstring title, std::wstring message, Clock::time_point now)
{
    bool dropped = items_.size() == 8;
    if (dropped)
        items_.pop_front();
    items_.push_back({std::move(title), std::move(message), now});
    return dropped;
}
std::vector<NotificationQueue::Item> NotificationQueue::Take(Clock::time_point now)
{
    std::vector<Item> result;
    for (auto &item : items_)
        if (now - item.created <= std::chrono::seconds(60))
            result.push_back(std::move(item));
    items_.clear();
    return result;
}
