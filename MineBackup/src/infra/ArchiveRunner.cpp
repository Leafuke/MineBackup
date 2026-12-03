#include "NativePath.h"
#include "ArchiveRunner.h"

#include "Logging.h"
#include "text_to_text.h"
#include <sstream>
#include <algorithm>
#include <cctype>
#include <limits>
#include <charconv>
#include <map>
#include <set>
#include <stdexcept>

using namespace std;

ArchiveRunner ArchiveRunner::Resolve(
	const NativeFs::path& configuredExecutable,
	const AppPaths& paths,
	stop_token stopToken,
	ProcessExecutor executor) {
	return ArchiveRunner(
		ExternalToolManager::ResolveSevenZip(configuredExecutable, paths, stopToken),
		stopToken,
		std::move(executor));
}

ArchiveRunner::ArchiveRunner(
	ExternalToolResolution resolution,
	stop_token stopToken,
	ProcessExecutor executor)
	: resolution_(std::move(resolution)),
	  stopToken_(stopToken),
	  executor_(executor ? std::move(executor) : ProcessRunner::Run) {
}

bool ArchiveRunner::IsAvailable() const {
	return resolution_.available && !resolution_.executable.empty();
}

const ExternalToolResolution& ArchiveRunner::Resolution() const {
	return resolution_;
}

ProcessResult ArchiveRunner::Execute(
	vector<wstring> arguments,
	const NativeFs::path& workingDirectory,
	bool useLowPriority,
	size_t maximumCapturedBytes,
	chrono::milliseconds timeout) const {
	ProcessResult unavailable;
	if (!IsAvailable()) {
		unavailable.status = ProcessStatus::FailedToStart;
		unavailable.error = resolution_.diagnostic.empty()
			? L"No verified 7-Zip executable is available."
			: resolution_.diagnostic;
		return unavailable;
	}

	ProcessSpec spec;
	spec.executable = resolution_.executable;
	spec.arguments = std::move(arguments);
	spec.workingDirectory = workingDirectory;
	spec.useLowPriority = useLowPriority;
	spec.maximumCapturedBytes = maximumCapturedBytes;
	spec.timeout = timeout;
	return executor_(spec, stopToken_);
}

ArchiveInventory ArchiveRunner::ParseMemberListing(const string& listing) {
    ArchiveInventory inventory;
    inventory.status = ProcessStatus::Succeeded;
    try {
        if (listing.size() > 64u * 1024u * 1024u) throw runtime_error("Archive member listing exceeds 64 MiB.");
        istringstream input(listing);
        string line;
        bool members = false;
        bool zipArchive = false;
        map<string, string> record;
        map<wstring, bool> paths;
        set<wstring> explicitDirectories;
        auto addPath = [&](const wstring& path, bool directory) {
            auto [position, inserted] = paths.emplace(path, directory);
            if (!inserted && (!directory || !position->second))
                throw runtime_error("Duplicate or conflicting archive member: " + wstring_to_utf8(path));
            if (paths.size() > 1000000) throw runtime_error("Archive inventory exceeds the safety limit.");
        };
        auto finish = [&] {
            if (record.empty()) return;
            if (!record.count("Path")) throw runtime_error("Archive record has no path.");
            string raw = record.at("Path");
            if (raw.empty() || raw.front() == '/' || raw.front() == '\\' || raw.find(':') != string::npos)
                throw runtime_error("Unsupported absolute archive member: " + raw);
            for (unsigned char ch : raw) if (ch < 32 || ch == 127)
                throw runtime_error("Control characters are not supported in archive names.");
            replace(raw.begin(), raw.end(), '\\', '/');
            const auto attributes = record.contains("Attributes") ? record.at("Attributes") : string{};
            if (record.contains("Folder") && record.at("Folder") != "+" && record.at("Folder") != "-")
                throw runtime_error("Unrecognized archive member type: " + raw);
            if (!record.contains("Folder") && attributes.empty())
                throw runtime_error("Archive member type is missing: " + raw);
            istringstream modes(attributes);
            string mode;
            // ZIP writers may supply Unix permissions without a file type.
            const bool zipFile = zipArchive && record.contains("Folder") && record.at("Folder") == "-";
            while (modes >> mode) {
                if (mode.size() >= 10 && (mode[1] == 'r' || mode[1] == '-')
                    && (mode[2] == 'w' || mode[2] == '-') && mode[0] != '-' && mode[0] != 'd'
                    && !(zipFile && mode[0] == '0'))
                    throw runtime_error("Archive special files are not supported: " + raw);
            }
            if ((record.contains("Anti") && record.at("Anti") == "+")
                || (record.contains("Alternate Stream") && record.at("Alternate Stream") == "+"))
                throw runtime_error("Archive anti-items and alternate streams are not supported: " + raw);
            const bool directory = (record.contains("Folder") && record.at("Folder") == "+")
                || attributes.starts_with("D") || attributes.find(" d") != string::npos || raw.back() == '/';
            if (directory && raw.back() == '/') raw.pop_back();
            if (raw.empty()) throw runtime_error("Empty archive member.");
            if (record.contains("Symbolic Link") || record.contains("Hard Link")
                || attributes.find('l') != string::npos)
                throw runtime_error("Archive links are not supported.");
            uintmax_t size = 0;
            if (!record.contains("Size")) throw runtime_error("Archive member size is missing: " + raw);
            const auto& number = record.at("Size");
            auto parsed = from_chars(number.data(), number.data() + number.size(), size);
            if (parsed.ec != errc{} || parsed.ptr != number.data() + number.size())
                throw runtime_error("Archive member size is invalid: " + raw);
            wstring path = utf8_to_wstring(raw);
            if (wstring_to_utf8(path) != raw) throw runtime_error("Archive member is not valid UTF-8.");
            size_t start = 0;
            for (;;) {
                auto slash = path.find(L'/', start);
                const auto part = path.substr(start, slash == wstring::npos ? slash : slash - start);
                if (part.empty() || part == L"." || part == L"..")
                    throw runtime_error("Unsafe archive member: " + raw);
                if (slash == wstring::npos) break;
                addPath(path.substr(0, slash), true);
                start = slash + 1;
            }
            addPath(path, directory);
            // A parent implied by a child is distinct from an explicit directory record.
            if (directory && !explicitDirectories.insert(path).second)
                inventory.hasDuplicateDirectories = true;
            else
                inventory.members.push_back({std::move(path), directory, size});
            record.clear();
        };
        while (getline(input, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line == "----------" && !members) { members = true; continue; }
            if (!members) {
                if (line.starts_with("Type = ")) zipArchive = line == "Type = zip";
                continue;
            }
            if (line.empty()) { finish(); continue; }
            const auto separator = line.find(" = ");
            if (separator == string::npos) throw runtime_error("Unrecognized archive listing record.");
            const auto key = line.substr(0, separator);
            if (!record.emplace(key, line.substr(separator + 3)).second)
                throw runtime_error("Repeated archive listing field: " + key);
        }
        finish();
        if (!members || inventory.members.empty()) throw runtime_error("Archive member listing is missing or unrecognized.");
    } catch (const exception& exception) {
        inventory.members.clear();
        inventory.status = ProcessStatus::ExitedWithError;
        inventory.error = exception.what();
    }
    return inventory;
}

bool ArchiveRunner::ValidateMemberListing(const string& listing, string& error) {
    const auto inventory = ParseMemberListing(listing);
    error = inventory.error;
    return inventory.IsValid();
}

ArchiveInventory ArchiveRunner::InspectMembers(const NativeFs::path& archive, bool lowPriority) const {
    const auto listed = Execute({L"l", L"-slt", L"-sccUTF-8", archive.wstring()}, {}, lowPriority,
        64u * 1024u * 1024u, chrono::seconds(60));
    if (listed.status != ProcessStatus::Succeeded || listed.outputTruncated)
        return {{}, listed.status == ProcessStatus::Cancelled ? ProcessStatus::Cancelled : ProcessStatus::ExitedWithError,
            "Could not obtain a complete archive member listing."};
    return ParseMemberListing(listed.standardOutput);
}

bool ArchiveRunner::ValidateMembers(const NativeFs::path& archive, string& error, bool lowPriority) const {
    const auto inventory = InspectMembers(archive, lowPriority);
    error = inventory.error;
    return inventory.IsValid();
}

bool ArchiveRunner::ExecuteLogged(
	vector<wstring> arguments,
	const NativeFs::path& workingDirectory,
	bool useLowPriority) const {
	minebackup::logging::ScopedLogContext context{{
		"executable", wstring_to_utf8(resolution_.executable.filename().wstring())},
		{"working_directory", workingDirectory.empty() ? "default" : "custom"}};
	MB_LOG_DEBUG(minebackup::logging::LogCategory::Process,
		"process.started", "External process started.");
	const auto result = Execute(std::move(arguments), workingDirectory, useLowPriority);
	if (!result.standardOutput.empty()) {
		minebackup::logging::LogRaw(
			minebackup::logging::LogCategory::Process,
			"process.stdout",
			result.standardOutput,
			minebackup::logging::LogLevel::Debug,
			MB_LOG_SOURCE);
	}
	if (!result.standardError.empty()) {
		minebackup::logging::LogRaw(
			minebackup::logging::LogCategory::Process,
			"process.stderr",
			result.standardError,
			minebackup::logging::LogLevel::Debug,
			MB_LOG_SOURCE);
	}
	if (result.status == ProcessStatus::Succeeded) {
		MB_LOG_INFO(
			minebackup::logging::LogCategory::Process,
			"process.completed",
			"External process completed successfully.");
		return true;
	}
	MB_LOG_ERROR(
		minebackup::logging::LogCategory::Process,
		"process.failed",
		"External process failed with exit code {}: {}",
		result.exitCode,
		wstring_to_utf8(result.error));
	return false;
}

vector<wstring> ArchiveRunner::BuildCreateArguments(
	const Config& config,
	int compressionLevel,
	const NativeFs::path& archive) {
	return {
		L"a",
		L"-t" + config.zipFormat,
		L"-m0=" + config.zipMethod,
		L"-mx=" + to_wstring(compressionLevel),
		config.cpuThreads == 0 ? L"-mmt" : L"-mmt" + to_wstring(config.cpuThreads),
		L"-ssw",
		archive.wstring()
	};
}
