#pragma once

#include "ExternalToolManager.h"

ExternalToolResolution ResolveCliSevenZip(
	const std::filesystem::path& configuredExecutable,
	const AppPaths& paths,
	std::stop_token stopToken = {});
