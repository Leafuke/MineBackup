#include "InteropV3Protocol.h"
#include "AtomicFileWriter.h"
#include "FolderRewindFormat.h"
#include "NativePath.h"
#include "text_to_text.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <mutex>
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <pwd.h>
#include <unistd.h>
#endif

namespace minebackup::interop {
Json Decode(std::string_view bytes, std::size_t limit) {
    if (bytes.empty() || bytes.size() > limit || bytes.starts_with("\xef\xbb\xbf"))
        throw Error("invalid_message");
    std::vector<std::set<std::string>> keys;
    const auto parser = [&](int depth, Json::parse_event_t event, Json& node) {
        if (depth > 16)
            throw Error("invalid_message");
        if (event == Json::parse_event_t::object_start)
            keys.emplace_back();
        if (event == Json::parse_event_t::key && !keys.back().insert(node.get<std::string>()).second)
            throw Error("invalid_message");
        if (event == Json::parse_event_t::object_end)
            keys.pop_back();
        return true;
    };
    auto json = Json::parse(bytes, parser, false);
    if (!json.is_object())
        throw Error("invalid_message");
    return json;
}

std::string Encode(const Json& value, std::size_t limit) {
    std::string bytes = value.dump();
    std::string wire;
    wire.reserve(bytes.size());
    for (char c : bytes) {
        if (c == '&')
            wire += "\\u0026";
        else
            wire.push_back(c);
        if (wire.size() > limit)
            throw Error("invalid_message");
    }
    return wire;
}
bool IsId(std::string_view s) {
    if (s.size() != 36)
        return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        auto c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-')
                return false;
        } else if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f'))
            return false;
    }
    return true;
}
std::string NewId() {
    auto id = wstring_to_utf8(FolderRewindFormat::GenerateGuidString());
    std::transform(id.begin(), id.end(), id.begin(),
                   [](char c) { return c >= 'A' && c <= 'F' ? char(c + 32) : c; });
    if (!IsId(id))
        throw Error("invalid_message");
    return id;
}
std::string Text(const Json& object, const char* key) {
    if (!object.contains(key) || !object.at(key).is_string())
        throw Error("invalid_message");
    return object.at(key).get<std::string>();
}
std::string Id(const Json& object, const char* key) {
    auto id = Text(object, key);
    if (!IsId(id))
        throw Error("invalid_message");
    return id;
}
void Fields(const Json& object, std::initializer_list<std::string_view> allowed) {
    if (!object.is_object())
        throw Error("invalid_message");
    for (const auto& [name, value] : object.items())
        if (value.is_null() || std::find(allowed.begin(), allowed.end(), name) == allowed.end())
            throw Error("unsupported_option");
}
Path UserDirectory() {
#ifdef _WIN32
    PWSTR value = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &value)))
        throw Error("target_unverified");
    Path root(value);
    CoTaskMemFree(value);
    return root / L"FolderRewind" / L"interop-v3";
#else
    struct passwd entry{}, *found = nullptr;
    std::vector<char> buffer(16384);
    if (getpwuid_r(getuid(), &entry, buffer.data(), buffer.size(), &found) || !found || !entry.pw_dir)
        throw Error("target_unverified");
    Path home(entry.pw_dir);
#ifdef __APPLE__
    return home / "Library/Application Support/FolderRewind/interop-v3";
#else
    return home / ".local/state/folderrewind/interop-v3";
#endif
#endif
}
std::string PathUtf8(const Path& path) {
    auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}
Path FromUtf8(std::string_view s) { return std::filesystem::u8path(s.begin(), s.end()); }
std::string DomainId(const Path& stateRoot) {
    static std::mutex profileLock;
    std::lock_guard lock(profileLock);
    if (!stateRoot.is_absolute())
        throw Error("target_unverified");
    auto file = stateRoot / "interop-v3" / "domain.json";
    if (!NativeFs::exists(file))
        Persist(file, {{"domainId", NewId()}});
    return Id(ReadRecord(file), "domainId");
}
void Persist(const Path& file, const Json& data) {
    if (!AtomicFileWriter::WriteText(file, data.dump(), {.keepBackup = false}).IsDurable())
        throw Error("busy");
}
Json ReadRecord(const Path& file) {
    std::ifstream input(NativePath::Io(file), std::ios::binary);
    if (!input)
        throw Error("recovery_required");
    if (NativeFs::file_size(file) > 2 * MessageLimit)
        throw Error("recovery_required");
    std::string bytes((std::istreambuf_iterator<char>(input)), {});
    auto record = Decode(bytes, 2 * MessageLimit);
    if (!record.is_object())
        throw Error("recovery_required");
    return record;
}
} // namespace minebackup::interop
