#pragma once

#include <filesystem>
#include <string>

enum class FileUseState { Free, Occupied, Unknown };

struct FileUseResult {
    FileUseState state = FileUseState::Free;
    std::filesystem::path path;
    int nativeError = 0;
    std::string detail;
    bool IsFree() const noexcept { return state == FileUseState::Free; }
};

// A missing file is free. An inaccessible or uninspectable file is unknown.
FileUseResult ProbeFileUse(const std::filesystem::path& path);
