#pragma once

#include "json.hpp"
#include <filesystem>
#include <string>
#include <string_view>

namespace minebackup::interop {
using Json = nlohmann::json;
using Path = std::filesystem::path;

struct Error : std::runtime_error {
    explicit Error(const char* code) : std::runtime_error(code) {}
};
constexpr std::size_t MessageLimit = 256 * 1024;
constexpr std::size_t SignalLimit = 4096;
Json Decode(std::string_view bytes, std::size_t limit = MessageLimit);
std::string Encode(const Json& value, std::size_t limit = MessageLimit);
bool IsId(std::string_view value);
std::string NewId();
std::string Text(const Json& object, const char* key);
std::string Id(const Json& object, const char* key);
void Fields(const Json& object, std::initializer_list<std::string_view> allowed);
Path UserDirectory();
std::string PathUtf8(const Path& path);
Path FromUtf8(std::string_view path);
std::string DomainId(const Path& stateRoot);
void Persist(const Path& file, const Json& data);
Json ReadRecord(const Path& file);
} // namespace minebackup::interop
