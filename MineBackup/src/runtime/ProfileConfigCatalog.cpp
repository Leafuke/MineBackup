#include "NativePath.h"
#include "ProfileConfigCatalog.h"
#include "ConfigIniCodec.h"
#include "ProfileTransaction.h"

#include "WorldIdentity.h"
#include "text_to_text.h"

#include <fstream>

using namespace std;

const Config* ProfileConfigCatalog::FindConfig(const wstring& configId) const {
	for (const auto& [index, config] : configs) {
		(void)index;
		if (config.configId == configId) return &config;
	}
	return nullptr;
}

ProfileCatalogLoadResult ProfileConfigCatalogLoader::Load(
	const NativeFs::path& configFile) {
	ProfileCatalogLoadResult result;
    if (!ProfileTransaction::Inspect(configFile, result.diagnostics)) {
        result.status = ProfileCatalogStatus::Invalid;
        return result;
    }

	NativeFs::ifstream input(configFile, ios::binary);
	if (!input.is_open()) {
		result.status = ProfileCatalogStatus::Missing;
		result.diagnostics.push_back({"profile.config.missing", DiagnosticSeverity::Error, wstring_to_utf8(configFile.wstring())});
		return result;
	}
    auto decoded = ConfigIniCodec::Parse(string(istreambuf_iterator<char>(input), {}));
    result.catalog.configs = std::move(decoded.configs);
    result.diagnostics = std::move(decoded.diagnostics);
    bool invalid = !decoded.valid;
	for (const auto& conflict : WorldIdentity::FindStorageConflicts(result.catalog.configs)) {
		invalid = true;
		result.diagnostics.push_back({"config.storage.collision", DiagnosticSeverity::Error,
			wstring_to_utf8(conflict.backupRoot + L":" + conflict.storageFolderName
				+ L" (" + conflict.leftConfigId + L":" + conflict.leftWorldPath
				+ L", " + conflict.rightConfigId + L":" + conflict.rightWorldPath + L")")});
	}
	if (invalid) result.status = ProfileCatalogStatus::Invalid;
	else result.status = ProfileCatalogStatus::Loaded;
	return result;
}
