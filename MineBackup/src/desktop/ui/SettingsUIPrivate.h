#pragma once

#include "Globals.h"
#include "MainUI.h"
#include "ConfigManager.h"
#include "i18n.h"
#include "imgui-all.h"
#include "text_to_text.h"
#include "DesktopServices.h"
#include "JobDocument.h"
#include "FolderRewindFormat.h"
#include "UIHelpers.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <thread>
#include <vector>

#include "DesktopPlatform.h"

#ifdef _WIN32
#include <windows.h>
#endif

// UTF-8 editing space for the full Windows extended path range. Keep existing
// longer values intact on other filesystems and allocate buffers on the heap.
inline std::vector<char> MakePathInputBuffer(const std::wstring& value) {
    const auto text=wstring_to_utf8(value);
    std::vector<char> buffer((std::max)(text.size()+1,std::size_t(128*1024)), '\0');
    std::copy(text.begin(),text.end(),buffer.begin());
    return buffer;
}

inline void GetCompressionLevelRange(const std::wstring& method, int& minLevel, int& maxLevel) {
	minLevel = 1;
	maxLevel = 9;
	if (_wcsicmp(method.c_str(), L"zstd") == 0) {
		maxLevel = 22;
	}
}

inline void ClampCompressionLevel(const std::wstring& method, int& level) {
	int minLevel = 1;
	int maxLevel = 9;
	GetCompressionLevelRange(method, minLevel, maxLevel);
	if (level < minLevel) level = minLevel;
	if (level > maxLevel) level = maxLevel;
}

void DrawConfigManagementPanel();
void DrawApplicationSettings();
void NotifySettingsPersistenceCompleted();
void SuppressSettingsAutoSaveForCurrentFrame();
void DrawPathSettings(Config& cfg);
void DrawSystemIntegrationSettings();
void DrawWorldEditSettings(Config& cfg);
void DrawWorldManagement(Config& cfg);
void DrawBackupBehavior(Config& cfg);
void DrawBlacklistSettings(Config& cfg);
void DrawRestoreBehavior(Config& cfg);
void DrawAppearanceSettings(Config& cfg);
void DrawCloudSyncSettings(Config& cfg);
bool IsWEIntegrationPathValidForSave(const Config& cfg);
void DrawJobSettings();
