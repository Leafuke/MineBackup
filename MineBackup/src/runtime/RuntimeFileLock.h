#pragma once

#include <filesystem>
#include "FileUse.h"

FileUseResult ProbeRuntimeWorldUse(const std::filesystem::path& worldPath);

bool IsRuntimeFileLocked(const std::filesystem::path& path);
bool IsRuntimeWorldOccupied(const std::filesystem::path& worldPath);
