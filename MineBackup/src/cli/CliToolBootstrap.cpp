#include "CliToolBootstrap.h"

#ifdef _WIN32
#include <windows.h>
#endif

using namespace std;

#ifdef _WIN32
namespace {

ManagedToolInstallResult InstallEmbeddedSevenZip(const AppPaths& paths, stop_token stopToken) {
	HRSRC resource = FindResourceW(
		GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101), L"EXE");
	if (!resource) {
		return {.error = L"The CLI 7-Zip resource is missing."};
	}
	HGLOBAL loaded = LoadResource(GetModuleHandleW(nullptr), resource);
	const void* data = loaded ? LockResource(loaded) : nullptr;
	const DWORD size = SizeofResource(GetModuleHandleW(nullptr), resource);
	return ExternalToolManager::InstallBundledSevenZipForWindows(
		data, static_cast<size_t>(size), paths, stopToken);
}

} // namespace
#endif

ExternalToolResolution ResolveCliSevenZip(
	const filesystem::path& configuredExecutable,
	const AppPaths& paths,
	stop_token stopToken) {
#ifdef _WIN32
	if (configuredExecutable.empty()) {
		auto install = InstallEmbeddedSevenZip(paths, stopToken);
		if (install.success) {
			const auto probe = ExternalToolManager::ProbeSevenZip(install.executable, stopToken);
			if (probe.available) {
				ExternalToolResolution result;
				static_cast<ExternalToolProbe&>(result) = probe;
				result.source = ExternalToolSource::Bundled;
				return result;
			}
			install.error = probe.diagnostic;
		}
		auto fallback = ExternalToolManager::ResolveSystemSevenZipWithZstd(stopToken);
		if (!fallback.available && !stopToken.stop_requested() && !install.error.empty()) {
			fallback.diagnostic = install.error + L" " + fallback.diagnostic;
		}
		return fallback;
	}
#endif

	auto resolution = ExternalToolManager::ResolveSevenZip(configuredExecutable, paths, stopToken);
	if (resolution.available || stopToken.stop_requested()) return resolution;
#ifdef _WIN32
	const auto install = InstallEmbeddedSevenZip(paths, stopToken);
	if (install.success) {
		return ExternalToolManager::ResolveSevenZip(configuredExecutable, paths, stopToken);
	}
	resolution.diagnostic = install.error;
#else
	resolution.diagnostic = L"No supported 7zz executable was found.";
#endif
	return resolution;
}
