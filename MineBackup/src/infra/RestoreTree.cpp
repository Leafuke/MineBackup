#include "NativePath.h"
#include "RestoreTree.h"
#include "FolderRewindFormat.h"
#include "text_to_text.h"

#include <fstream>
#include <set>
#include <stdexcept>
#include <system_error>
#include <cerrno>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#endif

namespace fs = NativeFs;
using namespace std;
namespace RestoreTree {
namespace {
constexpr size_t EntryLimit = 1000000;

void CheckCancelled(stop_token token) {
    if (token.stop_requested()) throw runtime_error("Restore cancelled.");
}
void RejectLink(const fs::path& path) {
    error_code error;
    const auto status = fs::symlink_status(path, error);
    if (error == errc::no_such_file_or_directory) return;
    if (error) throw system_error(error, "Could not inspect restore path");
    if (fs::is_symlink(status)) throw runtime_error("Restore paths cannot contain symbolic links.");
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(NativePath::Io(path).c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        throw runtime_error("Restore paths cannot contain reparse points.");
#endif
}
void RejectLinkedAncestors(const fs::path& root) {
    fs::path current;
    for (const auto& part : fs::absolute(root).lexically_normal()) { current /= part; RejectLink(current); }
}
bool Add(Inventory& tree, const ArchiveMember& member, string& error) {
    const fs::path path(member.path);
    if (member.path.empty() || path.is_absolute() || path.has_root_name()) {
        error = "Invalid relative restore member."; return false;
    }
    fs::path parent;
    for (const auto& segment : path) {
        if (segment == "." || segment == ".." || segment.empty()) {
            error = "Invalid relative restore member."; return false;
        }
        parent /= segment;
        if (parent == path) break;
        const auto key = parent.generic_wstring();
        auto [it, added] = tree.emplace(key, ArchiveMember{key, true, 0});
        if (!it->second.directory) { error = "A file conflicts with a restore directory: " + wstring_to_utf8(key); return false; }
    }
    auto it = tree.find(member.path);
    if (it != tree.end() && it->second.directory != member.directory) {
        error = "File/directory restore conflict: " + wstring_to_utf8(member.path); return false;
    }
    tree[member.path] = member;
    if (tree.size() > EntryLimit) { error = "Restore inventory exceeds the safety limit."; return false; }
    return true;
}

#ifdef _WIN32
void MatchDirectoryCaseSensitivity(const fs::path& source, const fs::path& target) {
    struct CaseInformation { ULONG flags; } info{};
    HANDLE sourceHandle = CreateFileW(NativePath::Io(source).c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (sourceHandle == INVALID_HANDLE_VALUE) throw runtime_error("Could not inspect directory name semantics.");
    const bool caseKnown = GetFileInformationByHandleEx(sourceHandle,
        static_cast<FILE_INFO_BY_HANDLE_CLASS>(23), &info, sizeof(info)) != FALSE;
    const DWORD caseError = caseKnown ? ERROR_SUCCESS : GetLastError();
    CloseHandle(sourceHandle);
    if (!caseKnown) {
        if (caseError != ERROR_INVALID_PARAMETER && caseError != ERROR_NOT_SUPPORTED
            && caseError != ERROR_INVALID_FUNCTION) throw runtime_error("Unknown directory name semantics.");
        return;
    }
    const auto targetPath = NativePath::Io(target);
    HANDLE targetHandle = CreateFileW(targetPath.c_str(), FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (targetHandle == INVALID_HANDLE_VALUE) throw runtime_error("Could not preserve directory name semantics.");
    CaseInformation actual{};
    const bool same = GetFileInformationByHandleEx(targetHandle, static_cast<FILE_INFO_BY_HANDLE_CLASS>(23),
        &actual, sizeof(actual)) && actual.flags == info.flags;
    const bool copied = same || SetFileInformationByHandle(targetHandle,
        static_cast<FILE_INFO_BY_HANDLE_CLASS>(23), &info, sizeof(info));
    CloseHandle(targetHandle);
    if (!copied) throw runtime_error("Could not preserve directory case sensitivity.");
}
#endif
}

optional<ObjectIdentity> Identity(const fs::path& path) {
#ifdef _WIN32
    HANDLE handle = CreateFileW(NativePath::Io(path).c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return nullopt;
    BY_HANDLE_FILE_INFORMATION information{};
    const bool ok = GetFileInformationByHandle(handle, &information) != FALSE;
    CloseHandle(handle);
    if (!ok) return nullopt;
    return ObjectIdentity{information.dwVolumeSerialNumber, information.nFileIndexHigh, information.nFileIndexLow};
#else
    struct stat information{};
    if (lstat(path.c_str(), &information) != 0) return nullopt;
    return ObjectIdentity{static_cast<uint64_t>(information.st_dev), static_cast<uint64_t>(information.st_ino), 0};
#endif
}

bool CopyDirectoryProperties(const fs::path& source, const fs::path& target, string& error) {
    try {
        if (!fs::is_directory(source)) return true;
        RejectLink(source); RejectLink(target);
#ifdef _WIN32
        DWORD needed = 0;
        GetFileSecurityW(NativePath::Io(source).c_str(), OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, nullptr, 0, &needed);
        if (!needed) throw runtime_error("Could not read source directory security.");
        vector<unsigned char> security(needed);
        if (!GetFileSecurityW(NativePath::Io(source).c_str(), OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                security.data(), needed, &needed)) throw runtime_error("Could not read source directory security.");
        PSID owner = nullptr; BOOL defaulted = FALSE;
        if (!GetSecurityDescriptorOwner(security.data(), &owner, &defaulted)) throw runtime_error("Could not inspect directory owner.");
        DWORD targetNeeded = 0;
        GetFileSecurityW(NativePath::Io(target).c_str(), OWNER_SECURITY_INFORMATION, nullptr, 0, &targetNeeded);
        vector<unsigned char> targetSecurity(targetNeeded);
        PSID targetOwner = nullptr;
        if (!targetNeeded || !GetFileSecurityW(NativePath::Io(target).c_str(), OWNER_SECURITY_INFORMATION,
                targetSecurity.data(), targetNeeded, &targetNeeded)
            || !GetSecurityDescriptorOwner(targetSecurity.data(), &targetOwner, &defaulted)
            || !EqualSid(owner, targetOwner)) throw runtime_error("Cannot preserve the restore directory owner.");
        SECURITY_DESCRIPTOR_CONTROL control{}; DWORD revision = 0;
        if (!GetSecurityDescriptorControl(security.data(), &control, &revision)) throw runtime_error("Could not inspect directory access control.");
        const DWORD flags = DACL_SECURITY_INFORMATION
            | ((control & SE_DACL_PROTECTED) ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
        if (!SetFileSecurityW(NativePath::Io(target).c_str(), flags, security.data())) throw runtime_error("Could not preserve directory access control.");
        MatchDirectoryCaseSensitivity(source, target);
#else
        struct stat sourceInfo{}, targetInfo{};
        if (stat(source.c_str(), &sourceInfo) || stat(target.c_str(), &targetInfo)) throw runtime_error("Could not inspect directory permissions.");
        if ((sourceInfo.st_uid != targetInfo.st_uid || sourceInfo.st_gid != targetInfo.st_gid)
            && chown(target.c_str(), sourceInfo.st_uid, sourceInfo.st_gid)) throw runtime_error("Cannot preserve directory ownership.");
        if (chmod(target.c_str(), sourceInfo.st_mode & 07777)) throw runtime_error("Cannot preserve directory permissions.");
#ifdef __APPLE__
        if (copyfile(source.c_str(), target.c_str(), nullptr, COPYFILE_ACL)) throw runtime_error("Cannot preserve directory access control.");
#else
        for (const char* name : {"system.posix_acl_access", "system.posix_acl_default"}) {
            const ssize_t size = getxattr(source.c_str(), name, nullptr, 0);
            if (size < 0) {
                if (errno != ENODATA && errno != ENOTSUP) throw runtime_error("Cannot read directory ACL.");
                if (removexattr(target.c_str(), name) && errno != ENODATA && errno != ENOTSUP)
                    throw runtime_error("Cannot clear inherited directory ACL.");
            } else {
                vector<char> value(static_cast<size_t>(size));
                if (getxattr(source.c_str(), name, value.data(), value.size()) != size
                    || setxattr(target.c_str(), name, value.data(), value.size(), 0)) throw runtime_error("Cannot preserve directory ACL.");
            }
        }
#endif
#endif
        return true;
    } catch (const exception& exception) { error = exception.what(); return false; }
}

bool Capture(const fs::path& root, Inventory& output, string& error, stop_token token) {
    output.clear(); error.clear();
    try {
        RejectLinkedAncestors(root);
        if (!fs::exists(root)) return true;
        if (!fs::is_directory(root)) throw runtime_error("Restore root is not a directory.");
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            CheckCancelled(token); RejectLink(entry.path());
            const auto status = entry.symlink_status();
            const bool directory = fs::is_directory(status);
            if (!directory && (!fs::is_regular_file(status) || fs::hard_link_count(entry.path()) > 1))
                throw runtime_error("Restore tree contains a linked or special file.");
            const auto relative = entry.path().lexically_relative(root).generic_wstring();
            if (!Add(output, {relative, directory, directory ? 0 : entry.file_size()}, error)) return false;
        }
        return true;
    } catch (const exception& exception) { error = exception.what(); return false; }
}

namespace {
enum class ProjectionMode { Restore, CompareNames };

// A physical namespace projection follows the destination's actual name rules,
// including directory-local case sensitivity and Unicode normalization.
class NameProjection {
    fs::path probe_;
    fs::path target_;
    ProjectionMode mode_;
    map<ObjectIdentity, wstring> names_;

    void PrepareDirectory(const fs::path& source, const fs::path& destination) {
        if (!fs::is_directory(source)) return;
        if (mode_ == ProjectionMode::Restore) {
            string error;
            if (!CopyDirectoryProperties(source, destination, error)) throw runtime_error(error);
            return;
        }
        RejectLink(source);
        RejectLink(destination);
#ifdef _WIN32
        MatchDirectoryCaseSensitivity(source, destination);
#endif
    }

public:
    explicit NameProjection(const fs::path& target, ProjectionMode mode = ProjectionMode::Restore)
        : target_(target), mode_(mode) {
        RejectLinkedAncestors(target);
        fs::path parent = mode == ProjectionMode::CompareNames ? target : target.parent_path();
        while (!parent.empty() && !fs::exists(parent)) parent = parent.parent_path();
        if (parent.empty() || !fs::is_directory(parent)) throw runtime_error("No target directory is available for name inspection.");
        probe_ = parent / (L".minebackup-name-probe-" + FolderRewindFormat::GenerateGuidString());
        if (!fs::create_directory(probe_)) { probe_.clear(); throw runtime_error("Could not exclusively create a name probe."); }
    }
    ~NameProjection() {
        if (!probe_.empty()) { error_code ignored; fs::remove_all(probe_, ignored); }
    }
    void Initialize() {
        PrepareDirectory(target_, probe_);
    }
    wstring Insert(const ArchiveMember& member, bool allowUpdate) {
        const auto& name = member.path;
        const auto destination = probe_ / fs::path(name);
#ifdef _WIN32
        for (const auto& component : fs::path(name)) {
            if (!FolderRewindFormat::IsSafeSinglePathSegment(component.wstring()))
                throw runtime_error("Name cannot be restored unchanged: " + wstring_to_utf8(name));
        }
#endif
        if (const auto identity = Identity(destination)) {
            const auto found = names_.find(*identity);
            if (!allowUpdate || found == names_.end() || fs::is_directory(destination) != member.directory)
                throw runtime_error("Target name collision: " + wstring_to_utf8(name));
            return found->second;
        }
        if (member.directory) {
            if (!fs::create_directory(destination)) throw runtime_error("Target directory name collision: " + wstring_to_utf8(name));
            PrepareDirectory(target_ / fs::path(name), destination);
        } else {
#ifdef _WIN32
            HANDLE file = CreateFileW(NativePath::Io(destination).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) throw runtime_error("Target file name is ambiguous or unsupported: " + wstring_to_utf8(name));
            CloseHandle(file);
#else
            const int file = open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (file < 0) throw runtime_error("Target file name is ambiguous or unsupported: " + wstring_to_utf8(name));
            close(file);
#endif
        }
        const auto identity = Identity(destination);
        if (!identity || !names_.emplace(*identity, name).second) throw runtime_error("Could not identify a unique target name.");
        return name;
    }
    void Populate(const Inventory& tree, stop_token token = {}) {
        for (const auto& [name, member] : tree) { CheckCancelled(token); Insert(member, false); }
    }
    void Finish() { fs::remove_all(probe_); probe_.clear(); }
};

struct ProspectiveDirectory {
    fs::path parent;
    fs::path suffix;
    ObjectIdentity parentIdentity;
};

ProspectiveDirectory ResolveProspectiveDirectory(fs::path path) {
    fs::path suffix;
    while (!path.empty()) {
        RejectLink(path);
        const auto status = fs::status(path);
        if (fs::exists(status)) {
            if (!fs::is_directory(status))
                throw runtime_error("A parent of the directory path is a file.");
            RejectLinkedAncestors(path);
            auto identity = Identity(path);
            if (!identity) throw runtime_error("Could not identify the existing parent directory.");
            return {path, suffix, *identity};
        }
        auto parent = path.parent_path();
        if (parent == path) break;
        suffix = suffix.empty() ? path.filename() : path.filename() / suffix;
        path = std::move(parent);
    }
    throw runtime_error("No existing parent directory could be verified.");
}
}

optional<bool> SameProspectivePath(const fs::path& left, const fs::path& right, string& error) {
    error.clear();
    try {
        const auto a=fs::absolute(left).lexically_normal(), b=fs::absolute(right).lexically_normal();
        if(a==b) return true;
        if(fs::exists(a) && fs::exists(b)) return fs::equivalent(a,b);
        const auto first = ResolveProspectiveDirectory(a), second = ResolveProspectiveDirectory(b);
        // Each missing suffix can only be created beneath its own existing parent.
        if (first.parentIdentity != second.parentIdentity) {
            for (const auto* path : {&first, &second}) {
                if (Identity(path->parent) != path->parentIdentity ||
                    (!path->suffix.empty() && fs::exists(path->parent / *path->suffix.begin())))
                    throw runtime_error("The existing parent changed during directory name inspection.");
            }
            return false;
        }
        if (first.suffix == second.suffix) return true;
        if (first.suffix.empty() || second.suffix.empty()) return false;

        NameProjection projection(first.parent, ProjectionMode::CompareNames);
        projection.Initialize();
        auto insert = [&](const fs::path& suffix) {
            wstring resolved;
            for (const auto& part : suffix) {
                if (part.empty()) continue;
                auto next = (fs::path(resolved) / part).generic_wstring();
                resolved = projection.Insert({next, true, 0}, true);
            }
            return resolved;
        };
        const auto leftName = insert(first.suffix), rightName = insert(second.suffix);
        projection.Finish();
        return leftName == rightName;
    } catch(const exception& e) {error=e.what();return nullopt;}
}

bool Merge(Inventory& tree, const vector<ArchiveMember>& members, string& error, const fs::path& existingTarget, stop_token token) {
    if (existingTarget.empty()) {
        for (const auto& member : members) if (!Add(tree, member, error)) return false;
        return true;
    }
    try {
        Inventory incoming;
        for (const auto& member : members) if (!Add(incoming, member, error)) return false;
        NameProjection projection(existingTarget);
        projection.Initialize();
        projection.Populate(tree, token);
        map<wstring, wstring> directories;
        for (const auto& [name, member] : incoming) {
            CheckCancelled(token);
            auto update = member;
            const auto parent = fs::path(name).parent_path().generic_wstring();
            if (!parent.empty()) update.path = directories.at(parent) + L"/" + fs::path(name).filename().wstring();
            update.path = projection.Insert(update, true);
            if (member.directory) directories[name] = update.path;
            tree[update.path] = std::move(update);
            if (tree.size() > EntryLimit) throw runtime_error("Restore inventory exceeds the safety limit.");
        }
        projection.Finish();
        return true;
    } catch (const exception& exception) { error = exception.what(); return false; }
}

bool ValidateNames(const Inventory& tree, const fs::path& target, string& error, stop_token token) {
    try {
        NameProjection projection(target);
        projection.Initialize();
        projection.Populate(tree, token);
        projection.Finish();
        return true;
    } catch (const exception& exception) { error = exception.what(); return false; }
}

bool ApplyChanges(Inventory& expected, const fs::path& root, const vector<fs::path>& removed,
    const vector<ArchiveMember>& installed, string& error, stop_token token) {
    try {
        set<ObjectIdentity> deletedObjects;
        set<wstring> deletedNames;
        for (const auto& path : removed) {
            CheckCancelled(token);
            deletedNames.insert(path.generic_wstring());
            if (const auto id = Identity(root / path)) deletedObjects.insert(*id);
        }
        for (auto it = expected.begin(); it != expected.end();) {
            CheckCancelled(token);
            const auto id = deletedObjects.empty() ? nullopt : Identity(root / fs::path(it->first));
            if (deletedNames.contains(it->first) || (id && deletedObjects.contains(*id))) it = expected.erase(it);
            else ++it;
        }
        return installed.empty() || Merge(expected, installed, error, root, token);
    } catch (const exception& exception) { error = exception.what(); return false; }
}

bool ValidateOutput(const Inventory& expected, const fs::path& root, string& error, stop_token token) {
    Inventory actual;
    if (!Capture(root, actual, error, token)) return false;
    if (actual.size() != expected.size()) { error = "Extracted member count differs from the restore plan."; return false; }
    set<ObjectIdentity> consumed;
    for (const auto& [name, member] : expected) {
        try {
            CheckCancelled(token);
            const auto path = root / fs::path(name);
            const auto status = fs::symlink_status(path);
            if ((member.directory && !fs::is_directory(status)) || (!member.directory && !fs::is_regular_file(status))
                || (!member.directory && fs::file_size(path) != member.size))
                throw runtime_error("Extracted member differs from the restore plan: " + wstring_to_utf8(name));
            const auto identity = Identity(path);
            if (!identity || !consumed.insert(*identity).second)
                throw runtime_error("Restore members do not map one-to-one: " + wstring_to_utf8(name));
        } catch (const exception& exception) { error = exception.what(); return false; }
    }
    return true;
}
}
