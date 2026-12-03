#pragma once

#include "AppPaths.h"
#include "DataModels.h"
#include "ExternalToolManager.h"
#include "ProcessRunner.h"

#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

struct ArchiveMember {
    std::wstring path;
    bool directory = false;
    std::uintmax_t size = 0;
};

struct ArchiveInventory {
    std::vector<ArchiveMember> members;
    ProcessStatus status = ProcessStatus::FailedToStart;
    std::string error;
    bool hasDuplicateDirectories = false;
    bool IsValid() const noexcept { return status == ProcessStatus::Succeeded && error.empty(); }
};

class ArchiveRunner {
public:
	using ProcessExecutor = std::function<ProcessResult(const ProcessSpec&, std::stop_token)>;

	static ArchiveRunner Resolve(
		const std::filesystem::path& configuredExecutable,
		const AppPaths& paths,
		std::stop_token stopToken = {},
		ProcessExecutor executor = {});

	// 测试入口：调用方可以提供已解析的工具和纯内存进程执行器。
	ArchiveRunner(
		ExternalToolResolution resolution,
		std::stop_token stopToken = {},
		ProcessExecutor executor = {});

	bool IsAvailable() const;
	const ExternalToolResolution& Resolution() const;

	ProcessResult Execute(
		std::vector<std::wstring> arguments,
		const std::filesystem::path& workingDirectory = {},
		bool useLowPriority = false,
		std::size_t maximumCapturedBytes = 4u * 1024u * 1024u,
		std::chrono::milliseconds timeout = {}) const;
	bool ValidateMembers(const std::filesystem::path& archive, std::string& error, bool lowPriority = false) const;
	ArchiveInventory InspectMembers(const std::filesystem::path& archive, bool lowPriority = false) const;
	static ArchiveInventory ParseMemberListing(const std::string& listing);
	static bool ValidateMemberListing(const std::string& listing, std::string& error);

	bool ExecuteLogged(
		std::vector<std::wstring> arguments,
		const std::filesystem::path& workingDirectory = {},
		bool useLowPriority = false) const;

	static std::vector<std::wstring> BuildCreateArguments(
		const Config& config,
		int compressionLevel,
		const std::filesystem::path& archive);

private:
	ExternalToolResolution resolution_;
	std::stop_token stopToken_;
	ProcessExecutor executor_;
};
