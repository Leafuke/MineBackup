#pragma once

#include "ArchiveRunner.h"
#include <array>
#include <cstdint>
#include <map>
#include <optional>

namespace RestoreTree {
using Inventory = std::map<std::wstring, ArchiveMember>;
using ObjectIdentity = std::array<std::uint64_t, 3>;

std::optional<ObjectIdentity> Identity(const std::filesystem::path& path);
// Explicit, scoped I/O probe; never called from a per-frame capability query.
std::optional<bool> SameProspectivePath(const std::filesystem::path& left,
    const std::filesystem::path& right, std::string& error);
bool CopyDirectoryProperties(const std::filesystem::path& source,
    const std::filesystem::path& target, std::string& error);
bool Capture(const std::filesystem::path& root, Inventory& output,
    std::string& error, std::stop_token token = {});
bool Merge(Inventory& tree, const std::vector<ArchiveMember>& members,
    std::string& error, const std::filesystem::path& existingTarget = {}, std::stop_token token = {});
bool ValidateNames(const Inventory& tree, const std::filesystem::path& target,
    std::string& error, std::stop_token token = {});
bool ValidateOutput(const Inventory& expected, const std::filesystem::path& root,
    std::string& error, std::stop_token token = {});
bool ApplyChanges(Inventory& expected, const std::filesystem::path& root,
    const std::vector<std::filesystem::path>& removed,
    const std::vector<ArchiveMember>& installed, std::string& error, std::stop_token token = {});
}
