#include "NativePath.h"
#include "ExternalToolManager.h"

#include "AtomicFileWriter.h"
#include "NetworkService.h"
#include "ProcessRunner.h"
#include "Sha256.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace std;

namespace {

struct RcloneManifest {
    const char* url;
    const char* sha256;
    const wchar_t* archiveDirectory;
    const wchar_t* executableName;
};

RcloneManifest CurrentRcloneManifest() {
#ifdef _WIN32
    return {
        "https://downloads.rclone.org/v1.76.0/rclone-v1.76.0-windows-amd64.zip",
        "8b4fd2737ade4e70c057ef4a49deb7cffe94b0fb9d7587c189d149823f21a1dc",
        L"rclone-v1.76.0-windows-amd64",
        L"rclone.exe"};
#elif defined(__APPLE__)
    return {
        "https://downloads.rclone.org/v1.76.0/rclone-v1.76.0-osx-arm64.zip",
        "e72dc90b70f4947a7b72b61bde4a4fbba5777b2874fb448951ffdde67ebd0ab7",
        L"rclone-v1.76.0-osx-arm64",
        L"rclone"};
#else
    return {
        "https://downloads.rclone.org/v1.76.0/rclone-v1.76.0-linux-amd64.zip",
        "b00f00b3266c3764413afe599d3ec316f6f43b3e0ea8a0bc1d186d2133e46df7",
        L"rclone-v1.76.0-linux-amd64",
        L"rclone"};
#endif
}

wstring Utf8ToWideLossy(const string& text) {
    if (text.empty()) return {};
#ifdef _WIN32
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0) return wstring(text.begin(), text.end());
    wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), count);
    return result;
#else
    return wstring(text.begin(), text.end());
#endif
}

string LowerAscii(string text) {
    transform(text.begin(), text.end(), text.begin(), [](unsigned char value) {
        return static_cast<char>(tolower(value));
    });
    return text;
}

string NarrowAscii(const wstring& text) {
    string result;
    result.reserve(text.size());
    for (const wchar_t value : text) {
        if (value < 0 || value > 0x7f) return {};
        result.push_back(static_cast<char>(value));
    }
    return result;
}

bool IsAbsoluteRegularFile(const NativeFs::path& path) {
    if (path.empty() || !path.is_absolute()) return false;
    error_code error;
    return NativeFs::is_regular_file(path, error) && !error;
}

ExternalToolProbe FailedProbe(const NativeFs::path& executable, wstring diagnostic) {
    ExternalToolProbe result;
    result.executable = executable;
    result.diagnostic = std::move(diagnostic);
    return result;
}

vector<NativeFs::path> SevenZipBundledCandidates(const AppPaths& paths) {
#ifdef _WIN32
    return {paths.toolsRoot / L"7zip" / ExternalToolManager::SevenZipVersion / L"7za.exe"};
#elif defined(__APPLE__)
    return {
        paths.resourcesRoot / L"tools" / L"7zip" / ExternalToolManager::SevenZipVersion / L"7zz",
        paths.resourcesRoot / L"7zz"};
#else
    return {
        paths.resourcesRoot / L"tools" / L"7zip" / ExternalToolManager::SevenZipVersion / L"7zz",
        paths.resourcesRoot / L"usr" / L"lib" / L"minebackup" / L"7zz",
        paths.resourcesRoot / L"7zz"};
#endif
}

vector<NativeFs::path> SevenZipSystemCandidates() {
#ifdef _WIN32
    vector<NativeFs::path> result;
    if (const wchar_t* programFiles = _wgetenv(L"ProgramFiles")) {
        result.emplace_back(NativeFs::path(programFiles) / L"7-Zip" / L"7z.exe");
    }
    return result;
#elif defined(__APPLE__)
    return {L"/opt/homebrew/bin/7zz", L"/usr/local/bin/7zz", L"/opt/local/bin/7zz", L"/usr/bin/7z"};
#else
    return {L"/usr/bin/7zz", L"/usr/bin/7z", L"/usr/local/bin/7zz", L"/usr/local/bin/7z"};
#endif
}

vector<NativeFs::path> RcloneSystemCandidates() {
#ifdef _WIN32
    vector<NativeFs::path> result;
    const wchar_t* pathValue = _wgetenv(L"PATH");
    if (!pathValue) return result;
    wstringstream stream(pathValue);
    wstring segment;
    while (getline(stream, segment, L';')) {
        if (!segment.empty()) result.emplace_back(NativeFs::path(segment) / L"rclone.exe");
    }
    return result;
#elif defined(__APPLE__)
    return {L"/opt/homebrew/bin/rclone", L"/usr/local/bin/rclone", L"/opt/local/bin/rclone", L"/usr/bin/rclone"};
#else
    return {L"/usr/bin/rclone", L"/usr/local/bin/rclone", L"/snap/bin/rclone"};
#endif
}

NativeFs::path ManagedRcloneExecutable(const AppPaths& paths, const wchar_t* version) {
    const auto manifest = CurrentRcloneManifest();
    return paths.toolsRoot / L"rclone" / L"versions" / version / manifest.executableName;
}

struct ToolCandidate {
    ExternalToolSource source;
    NativeFs::path executable;
    wstring expectedRcloneVersion;
};

enum class ToolKind { SevenZip, SevenZipWithZstd, Rclone };

ExternalToolProbe ProbeSevenZip(const NativeFs::path& executable, stop_token stopToken,
    bool requireZstdInSevenZip);

ExternalToolResolution ResolveFromCandidates(
    const NativeFs::path& userPath,
    const vector<ToolCandidate>& candidates,
    ToolKind kind,
    stop_token stopToken) {
    ExternalToolResolution result;
    result.fellBackFromUserPath = !userPath.empty();
    wstring firstFailure;
    for (const auto& [source, candidate, expectedRcloneVersion] : candidates) {
        if (stopToken.stop_requested()) {
            result.diagnostic = L"Tool resolution was cancelled.";
            return result;
        }
        if (!IsAbsoluteRegularFile(candidate)) {
            if (source == ExternalToolSource::User && !userPath.empty()) {
                firstFailure = L"The configured tool path is not an existing absolute file.";
            }
            continue;
        }
        auto probe = kind == ToolKind::Rclone
            ? ExternalToolManager::ProbeRclone(candidate, expectedRcloneVersion, stopToken)
            : ProbeSevenZip(candidate, stopToken, kind == ToolKind::SevenZipWithZstd);
        if (!probe.available) {
            if (firstFailure.empty()) firstFailure = probe.diagnostic;
            continue;
        }
        static_cast<ExternalToolProbe&>(result) = std::move(probe);
        result.source = source;
        result.fellBackFromUserPath = !userPath.empty() && source != ExternalToolSource::User;
        if (result.fellBackFromUserPath && !firstFailure.empty()) {
            result.diagnostic = firstFailure + L" MineBackup selected a verified fallback.";
        }
        return result;
    }
    result.diagnostic = firstFailure.empty() ? L"No verified tool installation is available." : firstFailure;
    return result;
}

wstring UniqueTransactionId() {
    return to_wstring(chrono::steady_clock::now().time_since_epoch().count());
}

class ScopedDirectoryCleanup {
public:
    explicit ScopedDirectoryCleanup(NativeFs::path path) : path_(std::move(path)) {}
    ~ScopedDirectoryCleanup() {
        error_code ignored;
        NativeFs::remove_all(path_, ignored);
    }
private:
    NativeFs::path path_;
};

ExternalToolProbe ProbeSevenZip(const NativeFs::path& executable, stop_token stopToken,
    bool requireZstdInSevenZip) {
    if (!IsAbsoluteRegularFile(executable)) {
        return FailedProbe(executable, L"7-Zip must be an existing absolute executable path.");
    }
    ProcessSpec spec;
    spec.executable = executable;
    spec.arguments = {L"i"};
    spec.timeout = chrono::seconds(15);
    spec.maximumCapturedBytes = 2u * 1024u * 1024u;
    const auto process = ProcessRunner::Run(spec, stopToken);
    if (process.status != ProcessStatus::Succeeded) {
        return FailedProbe(executable, process.error.empty() ? L"7-Zip capability probe failed." : process.error);
    }
    const string output = LowerAscii(process.standardOutput + "\n" + process.standardError);
    const pair<const char*, const wchar_t*> requirements[] = {
        {"7z", L"7z format"}, {"zip", L"ZIP format"}, {"lzma2", L"LZMA2"},
        {"deflate", L"Deflate"}, {"bzip2", L"BZip2"}, {"zstd", L"zstd"}};
    for (const auto& [needle, label] : requirements) {
        if (output.find(needle) == string::npos) {
            return FailedProbe(executable, wstring(L"7-Zip is missing required capability: ") + label + L".");
        }
    }
    if (requireZstdInSevenZip && (process.outputTruncated ||
        !ExternalToolManager::SupportsZstdInSevenZip(process.standardOutput))) {
        return FailedProbe(executable, L"7-Zip cannot encode and decode ZSTD in .7z archives.");
    }
    ExternalToolProbe result;
    result.available = true;
    result.executable = executable;
    const auto lineEnd = output.find('\n');
    result.version = Utf8ToWideLossy(process.standardOutput.substr(0, lineEnd));
    return result;
}

} // namespace

namespace ExternalToolManager {

bool SupportsZstdInSevenZip(string_view info) {
    istringstream listing{string(info)};
    bool inCodecs = false;
    for (string line; getline(listing, line);) {
        const auto start = line.find_first_not_of(" \t\r");
        if (start == string::npos) continue;
        const auto end = line.find_last_not_of(" \t\r");
        const auto row = string_view(line).substr(start, end - start + 1);
        if (row == "Codecs:") {
            inCodecs = true;
            continue;
        }
        if (!inCodecs) continue;
        if (row.ends_with(':')) break;

        istringstream fields{string(row)};
        string flags, method;
        if (!(fields >> flags >> method)) continue;
        // Some builds print a library index before the codec flags.
        if (flags.find_first_not_of("0123456789") == string::npos) {
            flags = std::move(method);
            if (!(fields >> method)) continue;
        }
        method.erase(0, method.find_first_not_of('0'));
        if (flags == "ED" && LowerAscii(method) == "4f71101") return true;
    }
    return false;
}

ExternalToolProbe ProbeSevenZip(const NativeFs::path& executable, stop_token stopToken) {
    return ::ProbeSevenZip(executable, stopToken, false);
}

ExternalToolProbe ProbeRclone(const NativeFs::path& executable, const wstring& requiredVersion, stop_token stopToken) {
    if (!IsAbsoluteRegularFile(executable)) {
        return FailedProbe(executable, L"rclone must be an existing absolute executable path.");
    }
    ProcessSpec spec;
    spec.executable = executable;
    spec.arguments = {L"version"};
    spec.timeout = chrono::seconds(15);
    spec.maximumCapturedBytes = 512u * 1024u;
    const auto process = ProcessRunner::Run(spec, stopToken);
    if (process.status != ProcessStatus::Succeeded) {
        return FailedProbe(executable, process.error.empty() ? L"rclone version probe failed." : process.error);
    }
    const string output = process.standardOutput + "\n" + process.standardError;
    constexpr string_view versionPrefix = "rclone v";
    const auto banner = output.find(versionPrefix);
    if (banner == string::npos) {
        return FailedProbe(executable, L"The executable did not identify itself as rclone.");
    }
    if (!requiredVersion.empty()) {
        const auto version = string_view(output).substr(banner + versionPrefix.size());
        if (version.substr(0, version.find_first_of(" \t\r\n")) != NarrowAscii(requiredVersion)) {
            return FailedProbe(executable, L"The managed rclone version does not match the pinned version.");
        }
    }
    ExternalToolProbe result;
    result.available = true;
    result.executable = executable;
    const auto lineEnd = output.find('\n');
    result.version = Utf8ToWideLossy(output.substr(0, lineEnd));
    return result;
}

ExternalToolResolution ResolveSevenZip(const NativeFs::path& userPath, const AppPaths& paths, stop_token stopToken) {
    vector<ToolCandidate> candidates;
    if (!userPath.empty()) candidates.push_back({ExternalToolSource::User, userPath, {}});
    for (const auto& path : SevenZipBundledCandidates(paths)) candidates.push_back({ExternalToolSource::Bundled, path, {}});
    for (const auto& path : SevenZipSystemCandidates()) candidates.push_back({ExternalToolSource::System, path, {}});
    return ResolveFromCandidates(userPath, candidates, ToolKind::SevenZip, stopToken);
}

ExternalToolResolution ResolveSystemSevenZipWithZstd(stop_token stopToken) {
    vector<ToolCandidate> candidates;
    for (const auto& path : SevenZipSystemCandidates()) candidates.push_back({ExternalToolSource::System, path, {}});
    return ResolveFromCandidates({}, candidates, ToolKind::SevenZipWithZstd, stopToken);
}

ExternalToolResolution ResolveRclone(const NativeFs::path& userPath, const AppPaths& paths, stop_token stopToken) {
    vector<ToolCandidate> candidates;
    if (!userPath.empty()) candidates.push_back({ExternalToolSource::User, userPath, {}});
    constexpr wchar_t previousManagedVersion[] = L"1.74.4";
    candidates.push_back({ExternalToolSource::Managed, ManagedRcloneExecutable(paths, RcloneVersion), RcloneVersion});
    candidates.push_back({ExternalToolSource::Managed,
        ManagedRcloneExecutable(paths, previousManagedVersion), previousManagedVersion});
    for (const auto& path : RcloneSystemCandidates()) candidates.push_back({ExternalToolSource::System, path, {}});
    return ResolveFromCandidates(userPath, candidates, ToolKind::Rclone, stopToken);
}

ManagedToolInstallResult InstallBundledSevenZipForWindows(
    const void* data, size_t size, const AppPaths& paths, stop_token stopToken) {
    ManagedToolInstallResult result;
    if (!data || size == 0 || stopToken.stop_requested()) {
        result.error = L"The embedded 7-Zip resource is unavailable or installation was cancelled.";
        return result;
    }
    Sha256 embeddedHash;
    embeddedHash.Update(data, size);
    if (embeddedHash.FinalHex() != SevenZipWindowsSha256) {
        result.error = L"The embedded 7-Zip resource does not match the pinned SHA-256.";
        return result;
    }
    const NativeFs::path target = paths.toolsRoot / L"7zip" / SevenZipVersion / L"7za.exe";
    string existingHash;
    wstring hashError;
    bool needsWrite = !Sha256::FileHex(target, existingHash, hashError) || existingHash != SevenZipWindowsSha256;
    if (needsWrite) {
        AtomicFileWriter::WriteOptions options;
        options.keepBackup = false;
        const string content(static_cast<const char*>(data), size);
        const auto write = AtomicFileWriter::WriteText(target, content, options);
        if (!write.success) {
            result.error = write.error;
            return result;
        }
        // Only probe a freshly written binary. When the pinned hash already
        // matches, the file is byte-identical to the verified resource, and
        // launching 7za.exe on every startup only slows the boot sequence.
        const auto probe = ProbeSevenZip(target, stopToken);
        if (!probe.available) {
            result.error = probe.diagnostic;
            return result;
        }
    }
    result.success = true;
    result.executable = target;
    return result;
}

ManagedToolInstallResult InstallPinnedRclone(
    const NetworkService& network,
    const NativeFs::path& sevenZipExecutable,
    const AppPaths& paths,
    stop_token stopToken) {
    ManagedToolInstallResult result;
    const auto sevenZip = ProbeSevenZip(sevenZipExecutable, stopToken);
    if (!sevenZip.available) {
        result.error = L"A verified 7-Zip installation is required to install rclone. " + sevenZip.diagnostic;
        return result;
    }

    const auto manifest = CurrentRcloneManifest();
    const NativeFs::path finalExecutable = ManagedRcloneExecutable(paths, RcloneVersion);
    const auto existing = ProbeRclone(finalExecutable, RcloneVersion, stopToken);
    if (existing.available) {
        result.success = true;
        result.executable = finalExecutable;
        return result;
    }

    const NativeFs::path rcloneRoot = paths.toolsRoot / L"rclone";
    const NativeFs::path staging = rcloneRoot / (L".staging-" + UniqueTransactionId());
    ScopedDirectoryCleanup cleanup(staging);
    error_code error;
    NativeFs::create_directories(staging, error);
    if (error) {
        result.error = L"Unable to create the rclone staging directory: " + Utf8ToWideLossy(error.message());
        return result;
    }

    NetworkRequest request;
    request.url = manifest.url;
    request.totalTimeout = chrono::minutes(5);
    const NativeFs::path archive = staging / L"rclone.zip";
    const auto download = network.Download(request, archive, manifest.sha256, stopToken);
    if (download.status != NetworkStatus::Succeeded) {
        result.error = download.error.empty() ? L"The pinned rclone download failed verification." : download.error;
        return result;
    }

    const NativeFs::path extracted = staging / L"extracted";
    ProcessSpec extraction;
    extraction.executable = sevenZipExecutable;
    extraction.arguments = {L"x", archive.wstring(), L"-o" + extracted.wstring(), L"-y"};
    extraction.timeout = chrono::minutes(2);
    const auto extractedResult = ProcessRunner::Run(extraction, stopToken);
    if (extractedResult.status != ProcessStatus::Succeeded) {
        result.error = extractedResult.error.empty() ? L"Unable to extract the verified rclone archive." : extractedResult.error;
        return result;
    }

    const NativeFs::path stagedExecutable = extracted / manifest.archiveDirectory / manifest.executableName;
    const auto probe = ProbeRclone(stagedExecutable, RcloneVersion, stopToken);
    if (!probe.available) {
        result.error = probe.diagnostic;
        return result;
    }

    const NativeFs::path finalDirectory = finalExecutable.parent_path();
    error.clear();
    if (NativeFs::exists(finalDirectory, error)) {
        result.error = L"An invalid managed rclone version directory already exists; it was left unchanged.";
        return result;
    }
    if (error) {
        result.error = L"Unable to inspect the managed rclone version directory: " + Utf8ToWideLossy(error.message());
        return result;
    }
    NativeFs::create_directories(finalDirectory.parent_path(), error);
    if (error) {
        result.error = L"Unable to create the managed rclone versions directory: " + Utf8ToWideLossy(error.message());
        return result;
    }
    NativeFs::rename(stagedExecutable.parent_path(), finalDirectory, error);
    if (error) {
        result.error = L"Unable to atomically activate the verified rclone version: " + Utf8ToWideLossy(error.message());
        return result;
    }
    const auto activated = ProbeRclone(finalExecutable, RcloneVersion, stopToken);
    if (!activated.available) {
        result.error = L"The activated managed rclone failed its final version probe.";
        return result;
    }
    result.success = true;
    result.executable = finalExecutable;
    return result;
}

} // namespace ExternalToolManager
