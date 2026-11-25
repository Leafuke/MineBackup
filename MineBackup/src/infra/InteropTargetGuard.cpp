#include "InteropTargetGuard.h"
#include "NativePath.h"
#include "PathIdentity.h"
#include <mutex>
#include <chrono>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#endif

namespace minebackup::interop {
namespace {
std::mutex admissionMutex;
bool Includes(const Path& candidate, const Path& ancestor) {
    std::error_code ec;
    bool exists = NativeFs::exists(ancestor, ec);
    if (ec)
        throw Error("target_unverified");
    if (!exists)
        return PathIdentity::IsEqualOrDescendant(candidate, ancestor);
    for (auto cursor = candidate; !cursor.empty();) {
        bool present = NativeFs::exists(cursor, ec);
        if (ec)
            throw Error("target_unverified");
        if (present) {
            auto rel = PathIdentity::Compare(cursor, ancestor).relation;
            if (rel == PathIdentity::Relation::Unknown)
                throw Error("target_unverified");
            if (rel == PathIdentity::Relation::Same)
                return true;
        }
        auto parent = cursor.parent_path();
        if (parent == cursor)
            break;
        cursor = parent;
    }
    return false;
}
class AdmissionLock {
    std::unique_lock<std::mutex> process_{admissionMutex};
#ifdef _WIN32
    HANDLE handle_;
    OVERLAPPED position_{};
#else
    int fd_;
#endif
  public:
    explicit AdmissionLock(const Path& dir) {
        NativeFs::create_directories(dir);
        auto file = dir / "admission.lock";
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
#ifdef _WIN32
        handle_ =
            CreateFileW(NativePath::Io(file).c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE)
            throw Error("world_in_use");
        while (!LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &position_)) {
            if (GetLastError() != ERROR_LOCK_VIOLATION || std::chrono::steady_clock::now() >= deadline) {
                CloseHandle(handle_);
                throw Error("world_in_use");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#else
        fd_ = open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd_ < 0)
            throw Error("world_in_use");
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        lock.l_len = 1;
        while (fcntl(fd_, F_SETLK, &lock) != 0) {
            if ((errno != EAGAIN && errno != EACCES && errno != EINTR) ||
                std::chrono::steady_clock::now() >= deadline) {
                close(fd_);
                throw Error("world_in_use");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#endif
    }
    ~AdmissionLock() {
#ifdef _WIN32
        UnlockFileEx(handle_, 0, 1, 0, &position_);
        CloseHandle(handle_);
#else
        close(fd_);
#endif
    }
};
} // namespace

// A per-record liveness handle may retire only our own app's abandoned read.
struct TargetGuard::Owner {
    Path path;
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    explicit Owner(Path file) : path(std::move(file)) {
        path += ".owner";
#ifdef _WIN32
        handle = CreateFileW(NativePath::Io(path).c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            throw Error("world_in_use");
#else
        fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0)
            throw Error("world_in_use");
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            close(fd);
            throw Error("world_in_use");
        }
#endif
    }
    ~Owner() {
#ifdef _WIN32
        CloseHandle(handle);
#else
        // Called within admission, or after the marker was safely removed.
        unlink(path.c_str());
        close(fd);
#endif
    }
};

thread_local TargetGuard* TargetGuard::current_ = nullptr;

TargetGuard::TargetGuard(Path target, std::string operation, std::string domain, Path directory, bool readOnly)
    : directory_(std::move(directory)) {
    if (!IsId(operation) || !IsId(domain) || !target.is_absolute())
        throw Error("target_unverified");
    root_ = PathIdentity::NormalizeExistingOrProspectivePath(target);
    if (root_.empty() || !root_.is_absolute())
        throw Error("target_unverified");
    AdmissionLock lock(directory_);
    for (const auto& entry : NativeFs::directory_iterator(directory_)) {
        if (entry.path().extension() != ".json")
            continue;
        auto guard = ReadRecord(entry.path());
        if (guard.at("format") != 1 || !guard.at("roots").is_array() || guard.at("roots").empty() ||
            Id(guard, "operationId") != PathUtf8(entry.path().stem()) || !IsId(Text(guard, "domainId")))
            throw Error("recovery_required");
        if (Text(guard, "product").empty())
            throw Error("recovery_required");
        for (const auto& ref : guard.at("roots"))
            if (!FromUtf8(ref.get<std::string>()).is_absolute())
                throw Error("recovery_required");
        const auto access = guard.value("access", std::string("write"));
        if (access != "write" && access != "read")
            throw Error("target_unverified");
        if (access == "read" && guard.value("product", std::string{}) == "minebackup" &&
            guard.at("domainId") == domain) {
            std::unique_ptr<Owner> abandoned;
            try {
                abandoned = std::make_unique<Owner>(entry.path());
            } catch (const Error&) {
            }
            if (abandoned) {
                NativeFs::remove(entry.path());
                continue;
            }
        }
        if (access == "read" && readOnly)
            continue;
        for (const auto& ref : guard.at("roots")) {
            auto other = FromUtf8(ref.get<std::string>());
            if (!other.is_absolute())
                throw Error("recovery_required");
            if (Includes(root_, other) || Includes(other, root_))
                throw Error("world_in_use");
        }
    }
    file_ = directory_ / (operation + ".json");
    if (NativeFs::exists(file_))
        throw Error("request_conflict");
    record_ = {{"format", 1},
               {"operationId", operation},
               {"domainId", domain},
               {"product", "minebackup"},
               {"roots", Json::array({PathUtf8(root_)})}};
    if (readOnly)
        record_["access"] = "read";
    owner_ = std::make_unique<Owner>(file_);
    Persist(file_, record_);
    previous_ = current_;
    current_ = this;
}
std::unique_ptr<TargetGuard> TargetGuard::Admit(const Path& target, const Path& stateRoot, bool readOnly) {
    if (current_ && current_->Covers(target))
        return {};
    return std::make_unique<TargetGuard>(target, NewId(), DomainId(stateRoot), UserDirectory() / "guards",
                                         readOnly);
}
bool TargetGuard::ReleaseLaunch(const Path& directory, const std::string& op, const std::string& domain,
                                const Path& target) {
    AdmissionLock lock(directory);
    if (!IsId(op) || !IsId(domain))
        return false;
    auto file = directory / (op + ".json");
    if (!NativeFs::exists(file))
        return false;
    std::unique_ptr<Owner> owner;
    try {
        owner = std::make_unique<Owner>(file);
    } catch (const Error&) {
        return false;
    }
    auto record = ReadRecord(file);
    if (record.at("format") != 1 || record.at("product") != "minebackup" || record.at("operationId") != op ||
        record.at("domainId") != domain || !record.at("roots").is_array() || record.at("roots").size() != 1 ||
        !PathIdentity::PathsEqual(target, FromUtf8(record.at("roots").at(0).get<std::string>())))
        return false;
    return NativeFs::remove(file);
}
bool TargetGuard::Covers(const Path& target) const { return PathIdentity::PathsEqual(root_, target); }
TargetGuard::~TargetGuard() {
    current_ = previous_;
    if (retain_)
        return;
    try {
        AdmissionLock lock(directory_);
        if (ReadRecord(file_) == record_)
            NativeFs::remove(file_);
    } catch (...) {
        // Leave the persisted guard in place when ownership cannot be verified.
    }
}
} // namespace minebackup::interop
