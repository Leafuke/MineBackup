#include "NativePath.h"
#include "FileUse.h"

#include <system_error>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

FileUseResult ProbeFileUse(const NativeFs::path& path) {
    std::error_code error;
    const auto status = NativeFs::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory
        || (!error && !NativeFs::exists(status))) return {};
    if (error || !NativeFs::is_regular_file(status))
        return {FileUseState::Unknown, path, error.value(), "Could not inspect a regular lock file."};
#ifdef _WIN32
    HANDLE file = CreateFileW(NativePath::Io(path).c_str(), GENERIC_READ, 0, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return {};
        const bool occupied = code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION;
        return {occupied ? FileUseState::Occupied : FileUseState::Unknown,
            path, static_cast<int>(code), occupied ? "The file is in use." : "Could not query file use."};
    }
    CloseHandle(file);
    return {};
#else
    const int file = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) {
        const int code = errno;
        if (code == ENOENT) return {};
        return {FileUseState::Unknown, path, code, "Could not open a lock file for inspection."};
    }
    struct flock record{};
    record.l_type = F_WRLCK;
    record.l_whence = SEEK_SET;
    const int queried = fcntl(file, F_GETLK, &record);
    const int queryError = queried < 0 ? errno : 0;
    if (queried == 0 && record.l_type != F_UNLCK) {
        close(file);
        return {FileUseState::Occupied, path, 0, "A record lock is held."};
    }
    // flock and fcntl are independent on Linux: check both even when F_GETLK succeeds.
    const int acquired = flock(file, LOCK_EX | LOCK_NB);
    const int flockError = acquired < 0 ? errno : 0;
    if (acquired == 0) flock(file, LOCK_UN);
    close(file);
    if (flockError == EWOULDBLOCK || flockError == EAGAIN)
        return {FileUseState::Occupied, path, flockError, "An advisory file lock is held."};
    if (queryError || flockError)
        return {FileUseState::Unknown, path, queryError ? queryError : flockError,
            "Could not complete both file lock queries."};
    return {};
#endif
}
