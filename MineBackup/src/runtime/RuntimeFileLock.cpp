#include "NativePath.h"
#include "RuntimeFileLock.h"

#include <system_error>

using namespace std;

bool IsRuntimeFileLocked(const NativeFs::path& path) {
    return !ProbeFileUse(path).IsFree();
}

FileUseResult ProbeRuntimeWorldUse(const NativeFs::path& worldPath) {
    try {
        error_code error;
        const auto status = NativeFs::symlink_status(worldPath, error);
        if (error == errc::no_such_file_or_directory || (!error && !NativeFs::exists(status))) return {};
        if (error || !NativeFs::is_directory(status))
            return {FileUseState::Unknown, worldPath, error.value(), "Could not inspect the world directory."};
        for (const auto& candidate : {worldPath / "session.lock", worldPath / "level.dat", worldPath / "db" / "LOCK"}) {
            auto result = ProbeFileUse(candidate);
            if (!result.IsFree()) return result;
        }
        size_t count = 0;
        for (const auto& entry : NativeFs::recursive_directory_iterator(worldPath)) {
            if (++count > 1000000)
                return {FileUseState::Unknown, worldPath, 0, "World inventory exceeds the safety limit."};
            const auto entryStatus = entry.symlink_status();
            if (NativeFs::is_symlink(entryStatus))
                return {FileUseState::Unknown, entry.path(), 0, "World inspection does not follow links."};
            if (!NativeFs::is_regular_file(entryStatus)) continue;
            const auto name = entry.path().filename();
            if (name == "session.lock" || name == "level.dat" || entry.path().parent_path().filename() == "db") {
                auto result = ProbeFileUse(entry.path());
                if (!result.IsFree()) return result;
            }
        }
        return {};
    } catch (const NativeFs::filesystem_error& exception) {
        return {FileUseState::Unknown, worldPath, exception.code().value(), exception.what()};
    } catch (const exception& exception) {
        return {FileUseState::Unknown, worldPath, 0, exception.what()};
    }
}

bool IsRuntimeWorldOccupied(const NativeFs::path& worldPath) {
    return !ProbeRuntimeWorldUse(worldPath).IsFree();
}
