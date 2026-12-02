#include "NativePath.h"
#include "HistoryImportService.h"
#include "MainUI.h"
#include "ApplicationActions.h"
#include "AppearanceRuntime.h"
#include "Globals.h"
#include "ImGuiRuntime.h"
#include "MainUiController.h"
#include "SettingsUI.h"
#include "SettingsUIHotkeys.h"
#include "UIHelpers.h"
#include "ThemePalette.h"
#include "imgui-all.h"
#include "i18n.h"
#include "AppState.h"
#include "AppPaths.h"
#include "DesktopServices.h"
#include "CommandConsole.h"
#include "ConfigManager.h"
#include "text_to_text.h"
#include "HistoryManager.h"
#include "BackupManager.h"
#include "CloudSyncService.h"
#include "CoreValidation.h"
#include "FileName.h"
#include "GameSessionManager.h"
#include "LogPanel.h"
#include "Logging.h"
#include "RemoteContentService.h"
#include "DesktopPlatform.h"
#include "TaskCoordinator.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace std;

#define APP_PRINTF_INFO(eventId, ...) \
	MB_LOG_PRINTF_INFO(minebackup::logging::LogCategory::Application, eventId, __VA_ARGS__)
#define APP_PRINTF_WARNING(eventId, ...) \
	MB_LOG_PRINTF_WARNING(minebackup::logging::LogCategory::Application, eventId, __VA_ARGS__)
#define APP_PRINTF_ERROR(eventId, ...) \
	MB_LOG_PRINTF_ERROR(minebackup::logging::LogCategory::Application, eventId, __VA_ARGS__)
#define PLATFORM_PRINTF_INFO(eventId, ...) \
	MB_LOG_PRINTF_INFO(minebackup::logging::LogCategory::Platform, eventId, __VA_ARGS__)
#define PLATFORM_PRINTF_WARNING(eventId, ...) \
	MB_LOG_PRINTF_WARNING(minebackup::logging::LogCategory::Platform, eventId, __VA_ARGS__)
#define PLATFORM_PRINTF_ERROR(eventId, ...) \
	MB_LOG_PRINTF_ERROR(minebackup::logging::LogCategory::Platform, eventId, __VA_ARGS__)


namespace {
	std::unique_ptr<MainUiController> controller;

	bool ApplyGuiAutostartSetting(DesktopServices& desktopServices, bool enabled) {
		const auto status = desktopServices.SetAutostart(enabled);
		if (!status.IsAvailable()) {
			PLATFORM_PRINTF_WARNING("platform.autostart.update_failed",
				"Could not %s the GUI login startup entry: %s",
				enabled ? "enable" : "disable",
				wstring_to_utf8(status.diagnostic).c_str());
			MessageBoxWin("MineBackup", L("AUTOSTART_UPDATE_FAILED"), 1);
			return false;
		}

		if (SaveConfigs()) return true;

		// 配置文件写入失败时回滚系统启动项，避免出现“注册表已启用但
		// 配置仍显示关闭”（或反过来）的不一致状态。
		const auto rollback = desktopServices.SetAutostart(!enabled);
		if (!rollback.IsAvailable()) {
			PLATFORM_PRINTF_ERROR("platform.autostart.rollback_failed",
				"Could not roll back the GUI login startup entry after configuration save failure: %s",
				wstring_to_utf8(rollback.diagnostic).c_str());
		}
		return false;
	}
}

void MainUiController::ResetForClose() {
	showAboutWindow = false;
	showImportConfigConfirm = false;
	showImportHistoryConfirm = false;
	pendingImportPath.clear();
	waitingForHotkey = false;
	worldList.ResetSelection();
}

MainUiController& GetMainUiController() {
	if (!controller) {
		controller = std::make_unique<MainUiController>();
	}
	return *controller;
}

void ReleaseMainUiResources()
{
	if (!controller) {
		return;
	}
	ReleaseMainUiGraphicsResources();
	controller.reset();
}

void ReleaseMainUiGraphicsResources()
{
	if (controller) ReleaseWorldListUiResources();
}

void DrawMainUiFrame(const MainUiFrameContext& context)
{
	auto* desktopServices = context.desktopServices;
	auto* frameWindow = context.window;
	const AppPaths& paths = *context.paths;
	const auto& currentGlobalHotkeys = context.currentGlobalHotkeys;
MainUiController& mainUi = GetMainUiController();
WorldListController& worldUi = mainUi.worldList;
auto& showAboutWindow = mainUi.showAboutWindow;
auto& showImportConfigConfirm = mainUi.showImportConfigConfirm;
auto& showImportHistoryConfirm = mainUi.showImportHistoryConfirm;
auto& pendingImportPath = mainUi.pendingImportPath;
auto& waitingForHotkey = mainUi.waitingForHotkey;
auto& whichFunc = mainUi.selectedNoticeAction;
auto& open_update_popup = mainUi.openUpdatePopup;
auto& notice_popup_opened = mainUi.noticePopupOpened;
auto& notice_snoozed_this_session = mainUi.noticeSnoozedThisSession;
auto& tempRememberChoice = mainUi.rememberNoticeChoice;
auto& first_time_layout = mainUi.firstDockLayout;
auto& selectedWorldIndex = worldUi.selectedWorldIndex;
auto& displayWorlds = worldUi.displayWorlds;
auto& cachedConfigIndex = worldUi.cachedConfigIndex;
auto& cachedSpecialSetting = worldUi.cachedSpecialSetting;
auto& cachedWorldCount = worldUi.cachedWorldCount;
auto& lastDisplayWorldsRefresh = worldUi.lastDisplayWorldsRefresh;
auto& cachedOpenTimes = worldUi.cachedOpenTimes;
auto& cachedBackupTimes = worldUi.cachedBackupTimes;
auto& cachedNeedsBackup = worldUi.cachedNeedsBackup;
auto& lastTimeCacheRefresh = worldUi.lastTimeCacheRefresh;
auto& cachedTaskRunning = worldUi.cachedTaskRunning;
auto& showAddConfigPopup = worldUi.showAddConfigPopup;
auto& showDeleteConfigPopup = worldUi.showDeleteConfigPopup;
auto& config_type = worldUi.configType;
auto& tempExportConfig = worldUi.temporaryExportConfig;
auto& selectedBlacklistItem = worldUi.selectedBlacklistItem;
auto& selectedFormat = worldUi.selectedFormat;
char (&backupComment)[1024] = worldUi.backupComment;
char (&new_config_name)[128] = worldUi.newConfigName;
char (&mods_comment)[256] = worldUi.modsComment;
auto& buf = worldUi.pathBuffer;
char (&others_comment)[1024] = worldUi.othersComment;
auto& outputPathBuf = worldUi.outputPath;
char (&descBuf)[2048] = worldUi.description;
char (&blacklistAddItemBuf)[1024] = worldUi.blacklistItem;
ImGuiViewport* viewport = ImGui::GetMainViewport();
ImGui::SetNextWindowPos(viewport->WorkPos);
ImGui::SetNextWindowSize(viewport->WorkSize);
ImGui::SetNextWindowViewport(viewport->ID);
ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

ImGuiWindowFlags host_window_flags = ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking;
host_window_flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;
host_window_flags |= ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;

ImGui::Begin("MainDockSpaceHost", nullptr, host_window_flags);
ImGui::PopStyleVar(3);

// --- 顶部菜单栏 ---
if (ImGui::BeginMenuBar()) {

	if (ImGui::BeginMenu(L("MENU_FILE"))) {
		// 导出配置
		if (ImGui::MenuItem(L("MENU_EXPORT_CONFIG"))) {
			wstring exportPath = desktopServices->SelectSaveFile(
				{L"config_export.ini",{{L"INI",{L"ini"}}},L"ini"}).path.wstring();
			if (!exportPath.empty()) {
                if (SaveConfigs(exportPath)) {
                    MB_LOG_I18N_INFO(minebackup::logging::LogCategory::Application,
                        "application.config.exported", "LOG_CONFIG_EXPORTED",
                        wstring_to_utf8(exportPath).c_str());
                } else {
                    MB_LOG_I18N_ERROR(minebackup::logging::LogCategory::Application,
                        "application.config.export_failed", "LOG_CONFIG_EXPORT_FAILED");
                }
			}
		}
		// 导入配置
		if (ImGui::MenuItem(L("MENU_IMPORT_CONFIG"))) {
			wstring importPath = desktopServices->SelectFile().path.wstring();
			if (!importPath.empty() && NativeFs::exists(importPath)) {
				pendingImportPath = importPath;
				showImportConfigConfirm = true;
			}
		}
		ImGui::Separator();

		// 导出历史记录
		if (ImGui::MenuItem(L("MENU_EXPORT_HISTORY"))) {
			wstring exportPath = desktopServices->SelectSaveFile(
				{L"history_export.json",{{L"JSON",{L"json"}}},L"json"}).path.wstring();
			if (!exportPath.empty()) {
				try {
					if (ExportHistoryToFile(exportPath)) {
						MB_LOG_I18N_INFO(minebackup::logging::LogCategory::History,
							"history.export.completed", "LOG_HISTORY_EXPORTED",
							wstring_to_utf8(exportPath).c_str());
					}
					else {
						MB_LOG_ERROR(minebackup::logging::LogCategory::History,

							"history.export.failed", "Failed to export history");
					}
				} catch (const exception& e) {
					MB_LOG_ERROR(minebackup::logging::LogCategory::History,
						"history.export.failed",

						"Failed to export history: {}", e.what());
				}
			}
		}
		// 导入历史记录
		if (ImGui::MenuItem(L("MENU_IMPORT_HISTORY"))) {
			wstring importPath = desktopServices->SelectFile().path.wstring();
			if (!importPath.empty() && NativeFs::exists(importPath)) {
				pendingImportPath = importPath;
				showImportHistoryConfirm = true;
			}
		}
		ImGui::Separator();
		if (ImGui::MenuItem(L("EXIT"))) {
			if (frameWindow != nullptr) {
				glfwHideWindow(frameWindow);
			}
			g_appState.done = true;
		}
		ImGui::EndMenu();
	}

	// 导入配置确认对话框
	if (showImportConfigConfirm) {
		ImGui::OpenPopup(L("CONFIRM_IMPORT_CONFIG_TITLE"));
	}
	ImGui::SetNextWindowViewport(viewport->ID);
	if (ImGui::BeginPopupModal(L("CONFIRM_IMPORT_CONFIG_TITLE"), &showImportConfigConfirm, ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::TextWrapped("%s", L("CONFIRM_IMPORT_CONFIG_MSG"));
		ImGui::Separator();
		float importBtnW = CalcPairButtonWidth(L("BUTTON_CONFIRM"), L("BUTTON_CANCEL"));
		if (ImGui::Button(L("BUTTON_CONFIRM"), ImVec2(importBtnW, 0))) {
			LoadConfigs(NativeFs::path(pendingImportPath));
			if (LastConfigLoadHasFatalDiagnostics()) {
				MessageBoxWin("MineBackup", L("PROFILE_CONFIG_LOAD_FAILED"), 2);
			}
			else {
				FinalizeUiScaleMigration(ImGui::GetMainViewport()->DpiScale);
				ApplyTheme();
				if (SaveConfigs()) {
					MB_LOG_I18N_INFO(minebackup::logging::LogCategory::Application,
						"application.config.imported", "LOG_CONFIG_IMPORTED",
						wstring_to_utf8(pendingImportPath).c_str());
				}
				else {
					MessageBoxWin("MineBackup", L("PROFILE_CONFIG_IMPORT_SAVE_FAILED"), 2);
				}
			}
			showImportConfigConfirm = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (ImGui::Button(L("BUTTON_CANCEL"), ImVec2(importBtnW, 0))) {
			showImportConfigConfirm = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

    // The source paths are opaque identifiers, including paths from another OS.
    static bool historyImportOpen=false;
    static HistoryImportSource historySource;
    static vector<HistoryImportBinding> historyTargets;
    static vector<string> historyLabels;
    static vector<int> historySelections;
    static optional<HistoryImportPlan> historyPreview;
    if(showImportHistoryConfirm && !historyImportOpen) {
        historySource=HistoryImportService::Read(pendingImportPath);
        historyTargets.clear();historyLabels.clear();historyPreview.reset();
        for(const auto& [index,c]:SnapshotConfigState().configs)for(const auto& world:c.worlds) {
            historyTargets.push_back({0,c.configId,world.first});
            historyLabels.push_back(c.name+" / "+wstring_to_utf8(world.first));
        }
        historySelections.assign(historySource.groups.size(),-1);
        historyImportOpen=true;
    }
    if(showImportHistoryConfirm) ImGui::OpenPopup(L("CONFIRM_IMPORT_HISTORY_TITLE"));
    ImGui::SetNextWindowViewport(viewport->ID);
    if(ImGui::BeginPopupModal(L("CONFIRM_IMPORT_HISTORY_TITLE"),&showImportHistoryConfirm,ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped("%s",L("HISTORY_REBIND_WARNING"));
        if(!historySource.error.empty())ImGui::TextWrapped("%s",historySource.error.c_str());
        ImGui::BeginChild("history-mappings",ImVec2(650,260),true);
        ImGuiListClipper clipper;clipper.Begin(static_cast<int>(historySource.groups.size()),ImGui::GetTextLineHeightWithSpacing()+ImGui::GetFrameHeightWithSpacing());
        while(clipper.Step())for(int row=clipper.DisplayStart;row<clipper.DisplayEnd;++row) {
            ImGui::PushID(row);const auto& group=historySource.groups[row];
            auto sourceLabel=wstring_to_utf8(group.sourceConfigId+L" / "+(group.sourceWorldPath.empty()?group.sourceWorldName:group.sourceWorldPath));
            for(auto& ch:sourceLabel)if(ch=='\n'||ch=='\r'||ch=='\t')ch=' ';
            ImGui::Text("%s: %s (%zu)",L("HISTORY_REBIND_SOURCE"),sourceLabel.c_str(),group.entries.size());
            if(ImGui::IsItemHovered())ImGui::SetTooltip("%s",sourceLabel.c_str());
            int& selected=historySelections[row];
            if(ImGui::BeginCombo(L("HISTORY_REBIND_TARGET"),selected<0?L("HISTORY_REBIND_SKIP"):historyLabels[selected].c_str())) {
                if(ImGui::Selectable(L("HISTORY_REBIND_SKIP"),selected<0)){selected=-1;historyPreview.reset();}
                for(size_t t=0;t<historyTargets.size();++t)if(ImGui::Selectable(historyLabels[t].c_str(),selected==static_cast<int>(t))) {
                    selected=static_cast<int>(t);historyPreview.reset();
                }
                ImGui::EndCombo();
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        if(ImGui::Button(L("HISTORY_REBIND_PREVIEW"))) {
            vector<HistoryImportBinding> bindings;
            for(size_t i=0;i<historySelections.size();++i)if(historySelections[i]>=0) {
                auto binding=historyTargets[historySelections[i]];binding.group=i;bindings.push_back(binding);
            }
            historyPreview=HistoryImportService::Preview(historySource,bindings,SnapshotConfigState().configs,
                GetHistoryRepository(),GetAppPaths().HistoryFile());
        }
        if(historyPreview) {
            ImGui::Text(L("HISTORY_REBIND_COUNTS"),historyPreview->added,historyPreview->unchanged,historyPreview->skipped);
            if(!historyPreview->error.empty())ImGui::TextWrapped("%s",historyPreview->error.c_str());
            for(size_t i=0;i<(min)(historyPreview->warnings.size(),size_t(8));++i)ImGui::TextWrapped("%s",historyPreview->warnings[i].c_str());
        }
        ImGui::BeginDisabled(!historyPreview || !historyPreview->valid
            || g_appState.profileRecoveryRequired.load());
        if(ImGui::Button(L("BUTTON_CONFIRM"))) {
            string error;
            std::unique_lock historyLock(HistoryRepository::ArchiveMutationMutex(),std::try_to_lock);
            if(!historyLock.owns_lock()) {historyPreview->error="History is busy; retry after the operation completes.";}
            else {
            auto configs=g_appState.configuration.Write();
            const auto result=HistoryImportService::Apply(*historyPreview,configs.ReadConfigs(),GetHistoryRepository(),error);
            if(result.persisted) {showImportHistoryConfirm=false;ImGui::CloseCurrentPopup();}
            else {historyPreview->error=error;historyPreview->valid=false;}
            }
        }
        ImGui::EndDisabled();ImGui::SameLine();
        if(ImGui::Button(L("BUTTON_CANCEL"))) {showImportHistoryConfirm=false;ImGui::CloseCurrentPopup();}
        ImGui::EndPopup();
    }
    if(!showImportHistoryConfirm)historyImportOpen=false;

	if (ImGui::BeginMenu(L("SETTINGS"))) {
		const auto desktopCapabilities = desktopServices->Capabilities();

		const bool autostartAvailable = desktopCapabilities.autostart.state!=CapabilityState::Unavailable;
		if (!autostartAvailable) ImGui::BeginDisabled();
		const bool previousRunOnStartup = SettingsState().runOnStartup;
		if (ImGui::Checkbox(L("RUN_ON_WINDOWS_STARTUP"), &SettingsState().runOnStartup)
			&& !ApplyGuiAutostartSetting(*desktopServices, SettingsState().runOnStartup)) {
			SettingsState().runOnStartup = previousRunOnStartup;
		}
		if (!autostartAvailable) ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
			ImGui::SetTooltip("%s", L("TIP_GLOBAL_STARTUP"));
		}
		if (!autostartAvailable) {
			ImGui::TextDisabled("%s", L("AUTOSTART_UNAVAILABLE_NOTICE"));
		}

		if(autostartAvailable && !desktopCapabilities.autostart.diagnostic.empty())ImGui::TextWrapped("%s",wstring_to_utf8(desktopCapabilities.autostart.diagnostic).c_str());
        if(autostartAvailable && SettingsState().runOnStartup && ImGui::SmallButton(L("AUTOSTART_ENABLE_AGAIN")))
            (void)ApplyGuiAutostartSetting(*desktopServices,true);
        const bool previousSilentStartupToTray = SettingsState().silentStartupToTray;
		if (ImGui::Checkbox(L("START_TO_TRAY_ON_AUTOSTART"), &SettingsState().silentStartupToTray)
			&& !SaveConfigs()) {
			SettingsState().silentStartupToTray = previousSilentStartupToTray;
		}
		if (ImGui::IsItemHovered()) {
			ImGui::SetTooltip("%s", L("TIP_START_TO_TRAY_ON_AUTOSTART"));
		}
		if (ImGui::BeginMenu(L("LOG_FILE_LEVEL"))) {
			const struct {
				minebackup::logging::LogFileLevel value;
				const char* label;
			} levels[] = {
				{minebackup::logging::LogFileLevel::Off, "LOG_FILE_LEVEL_OFF"},
				{minebackup::logging::LogFileLevel::Info, "LOG_FILE_LEVEL_INFO"},
				{minebackup::logging::LogFileLevel::Debug, "LOG_FILE_LEVEL_DEBUG"},
			};
			for (const auto& level : levels) {
				if (ImGui::MenuItem(L(level.label), nullptr, SettingsState().logFileLevel == level.value)) {
					SettingsState().logFileLevel = level.value;
					minebackup::logging::SetFileLevel(level.value);
				}
			}
			ImGui::EndMenu();
		}
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_LOG_FILE_LEVEL"));
		ImGui::Checkbox(L("RECEIVE_NOTICES"), &SettingsState().receiveNotices);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_RECEIVE_NOTICES"));
        if(ImGui::Checkbox(L("DESKTOP_TASK_NOTIFICATIONS"),&SettingsState().desktopTaskNotifications)) SaveConfigs();
        if(ImGui::IsItemHovered()) ImGui::SetTooltip("%s",L("TIP_DESKTOP_TASK_NOTIFICATIONS"));
		ImGui::Checkbox(L("STOP_AUTOBACKUP_ON_EXIT"), &SettingsState().stopAutoBackupOnExit);
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_STOP_AUTOBACKUP_ON_EXIT"));
		ImGui::Separator();
		// 热键设置右拉栏（鼠标放上去会向右展开两个）
        if (ImGui::BeginMenu(L("HOTKEY_SETTINGS"))) {
            for (const auto& binding : desktopServices->HotkeyStates()) {
                const auto text = wstring_to_utf8(binding.trigger.empty() ? binding.status.diagnostic : binding.trigger);
                ImGui::TextWrapped("%s: %s", binding.id == 1 ? L("BUTTON_BACKUP_SELECTED") : L("BUTTON_RESTORE_SELECTED"), text.c_str());
            }
            if (desktopServices->HasPendingHotkeys()) {
                ImGui::TextUnformatted(L("WAITING"));
                if (ImGui::MenuItem(L("BUTTON_CANCEL"))) desktopServices->CancelRequest(desktopServices->PendingHotkeyRequest());
            } else {
                if (ImGui::MenuItem(L("BUTTON_RETRY"))) (void)desktopServices->BeginConfigureHotkeys(currentGlobalHotkeys(), true);
                if (ImGui::MenuItem(L("BUTTON_BACKUP_SELECTED"))) { waitingForHotkey=true; whichFunc=1; }
                if (ImGui::MenuItem(L("BUTTON_RESTORE_SELECTED"))) { waitingForHotkey=true; whichFunc=2; }
            }
            if (waitingForHotkey) {
                ImGui::TextUnformatted(L("WAITING"));
                for (int key=ImGuiKey_0;key<=ImGuiKey_Z;++key) if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(key))) {
                    const auto platformKey=ImGuiKeyToPlatformHotkey(static_cast<ImGuiKey>(key));
                    if (!platformKey) continue;
                    waitingForHotkey=false;
                    if (whichFunc==1) SettingsState().hotKeyBackupId=platformKey;
                    else SettingsState().hotKeyRestoreId=platformKey;
                    (void)desktopServices->BeginConfigureHotkeys(currentGlobalHotkeys(),true);
                    break;
                }
            }
            ImGui::EndMenu();
        }
		if (!desktopCapabilities.globalHotkeys.IsAvailable()
			&& ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
			ImGui::SetTooltip("%s", wstring_to_utf8(desktopCapabilities.globalHotkeys.diagnostic).c_str());
		}
		ImGui::Separator();
		ImGui::Checkbox(L("CHECK_FOR_UPDATES_ON_STARTUP"), &SettingsState().checkForUpdates);

		ImGui::Separator();
		if (ImGui::MenuItem(L("DETAILED_SETTINGS_BUTTON"))) {
			UiState().showSettings = true;
		}

		ImGui::EndMenu();
	}

	if (ImGui::BeginMenu(L("MENU_TOOLS"))) {
		const bool validationRunning = CoreValidationState().running.load();
		if (validationRunning) ImGui::BeginDisabled();
		if (ImGui::MenuItem(L("MENU_CORE_VALIDATION"))) {
			StartCoreValidationAsync(false);
		}
		if (validationRunning) ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
			ImGui::SetTooltip("%s", validationRunning ? L("TIP_CORE_VALIDATION_RUNNING") : L("TIP_CORE_VALIDATION"));
		}
		ImGui::Separator();
		if (ImGui::MenuItem(L("HISTORY_BUTTON"))) { UiState().showHistoryWindow = true; }
		ImGui::EndMenu();
	}
	if (ImGui::BeginMenu(L("MENU_HELP"))) {
		if (ImGui::MenuItem(L("MENU_GITHUB"))) {
			(void)desktopServices->BeginOpenUri(L"https://github.com/Leafuke/MineBackup");
		}
		if (ImGui::MenuItem(L("MENU_ISSUE"))) {
			(void)desktopServices->BeginOpenUri(L"https://github.com/Leafuke/MineBackup/issues");
		}
		if (ImGui::MenuItem(L("HELP_DOCUMENT"))) {
			(void)desktopServices->BeginOpenUri(L"https://folderrewind.top/docs/guides/minebackup-v1/overview");
		}
		if (ImGui::MenuItem(L("SPONSOR_ME"))) {
			(void)desktopServices->BeginOpenUri(L"https://afdian.com/a/MineBackup");
		}
		if (ImGui::MenuItem(L("MENU_ABOUT"))) {
			showAboutWindow = true;
			ImGui::OpenPopup(L("MENU_ABOUT"));
		}
		ImGui::EndMenu();
	}


	// 在菜单栏右侧显示更新按钮
	if (UpdateState().newVersionAvailable) {
		ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::CalcTextSize(L("UPDATE_AVAILABLE_BUTTON")).x - ImGui::GetStyle().FramePadding.x * 2 - 100);
		ImGui::PushStyleColor(ImGuiCol_Button, ThemePalette::GetSuccessButtonColor());
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ThemePalette::GetSuccessButtonHoveredColor());
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ThemePalette::GetSuccessButtonActiveColor());
		if (ImGui::Button(L("UPDATE_AVAILABLE_BUTTON"))) {
			ImGui::OpenPopup(L("UPDATE_POPUP_TITLE"));
			open_update_popup = true;
		}
		ImGui::PopStyleColor(3);
		ImGui::SetNextWindowViewport(viewport->ID);
		const UiMetrics updateMetrics = GetUiMetrics();
		const ImGuiStyle& updateStyle = ImGui::GetStyle();
		const float maxUpdateWidth = (std::max)(
			1.0f, viewport->WorkSize.x * 0.90f);
		const float maxUpdateHeight = (std::max)(
			1.0f, viewport->WorkSize.y * 0.90f);
		ImGui::SetNextWindowPos(
			viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowSize(
			ImVec2(
				(std::min)(updateMetrics.Em(40.0f), maxUpdateWidth),
				(std::min)(updateMetrics.Em(34.0f), maxUpdateHeight)),
			ImGuiCond_Appearing);
		ImGui::SetNextWindowSizeConstraints(
			ImVec2(
				(std::min)(updateMetrics.Em(28.0f), maxUpdateWidth),
				(std::min)(updateMetrics.Em(22.0f), maxUpdateHeight)),
			ImVec2(maxUpdateWidth, maxUpdateHeight));
		if (ImGui::BeginPopupModal(
			L("UPDATE_POPUP_TITLE"), &open_update_popup,
			ImGuiWindowFlags_NoResize)) {
			ImGui::TextWrapped(L("UPDATE_POPUP_HEADER"), UpdateState().latestVersion.c_str());
			ImGui::Separator();
			ImGui::TextWrapped("%s", L("UPDATE_POPUP_NOTES"));

			const float footerReserve = updateMetrics.frameHeight * 2.0f
				+ updateStyle.ItemSpacing.y * 3.0f + updateMetrics.spacingY + 2.0f;
			const float releaseNotesHeight = (std::max)(
				1.0f, (std::min)(updateMetrics.Em(24.0f),
					ImGui::GetContentRegionAvail().y - footerReserve));
			ImGui::BeginChild(
				"ReleaseNotes", ImVec2(0.0f, releaseNotesHeight), true);
			ImGui::TextWrapped("%s", UpdateState().releaseNotes.c_str());
			ImGui::EndChild();
			ImGui::Separator();
			const MineBackupUpdateLinks updateLinks = BuildMineBackupUpdateLinks(UpdateState().latestVersion);
			const float splitActionWidth = (std::max)(
				1.0f, (ImGui::GetContentRegionAvail().x - updateStyle.ItemSpacing.x) * 0.5f);
			auto openUpdateLink = [&](const string& url) {
				if (url.empty()) return;
				(void)desktopServices->BeginOpenUri(utf8_to_wstring(url));
				open_update_popup = false;
				ImGui::CloseCurrentPopup();
			};
			ImGui::BeginDisabled(!updateLinks.supported);
			if (ImGui::Button(
				L("UPDATE_POPUP_DOWNLOAD_BUTTON"), ImVec2(splitActionWidth, 0))) {
				openUpdateLink(updateLinks.officialDownloadUrl);
			}
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::BeginDisabled(!updateLinks.supported);
			if (ImGui::Button(
				L("UPDATE_POPUP_ACCELERATED_DOWNLOAD_BUTTON"), ImVec2(-1.0f, 0))) {
				openUpdateLink(updateLinks.acceleratedDownloadUrl);
			}
			ImGui::EndDisabled();
			const float secondRowWidth = (std::max)(
				1.0f, (ImGui::GetContentRegionAvail().x - updateStyle.ItemSpacing.x) * 0.5f);
			if (ImGui::Button(
				L("UPDATE_POPUP_CHANGELOG_BUTTON"), ImVec2(secondRowWidth, 0))) {
				openUpdateLink(updateLinks.changelogUrl);
			}
			ImGui::SameLine();
			if (ImGui::Button(
				L("BUTTON_CANCEL"), ImVec2(-1.0f, 0))) {
				open_update_popup = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
	}

	if (SettingsState().receiveNotices && UpdateState().noticeCheckDone && UpdateState().newNoticeAvailable && !notice_popup_opened && !notice_snoozed_this_session) {
		ImGui::OpenPopup(L("NOTICE_POPUP_TITLE"));
		notice_popup_opened = true;
	}

	ImGui::SetNextWindowViewport(viewport->ID);
	if (ImGui::BeginPopupModal(L("NOTICE_POPUP_TITLE"), &notice_popup_opened, ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::TextWrapped("%s", L("NOTICE_POPUP_DESC"));
		ImGui::Separator();
		const UiMetrics noticeMetrics = GetUiMetrics();
		ImGui::BeginChild("NoticeContent", ImVec2(noticeMetrics.Em(22.0f), noticeMetrics.Em(16.0f)), true);
		ImGui::TextWrapped("%s", UpdateState().noticeContent.c_str());
		ImGui::EndChild();
		ImGui::Separator();
		float noticeBtnWidth = CalcPairButtonWidth(L("NOTICE_CONFIRM"), L("NOTICE_LATER"));
		if (noticeBtnWidth < 250) noticeBtnWidth = 250;
		if (ImGui::Button(L("NOTICE_CONFIRM"), ImVec2(noticeBtnWidth, 0))) {
			UpdateState().noticeLastSeenVersion = UpdateState().noticeUpdatedAt;
			UpdateState().newNoticeAvailable = false;
			notice_snoozed_this_session = true;
			SaveConfigs();
			notice_popup_opened = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (ImGui::Button(L("NOTICE_LATER"), ImVec2(noticeBtnWidth, 0))) {
			notice_snoozed_this_session = true;
			notice_popup_opened = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}




	ImGui::EndMenuBar();
}

// 关闭确认对话框
if (UiState().showCloseConfirmDialog) {
	ImGui::OpenPopup(L("CLOSE_CONFIRM_TITLE"));
	UiState().showCloseConfirmDialog = false;
}

ImGui::SetNextWindowViewport(viewport->ID);
if (ImGui::BeginPopupModal(L("CLOSE_CONFIRM_TITLE"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
	ImGui::TextWrapped("%s", L("CLOSE_CONFIRM_MSG"));
	ImGui::Separator();

	ImGui::Checkbox(L("CLOSE_REMEMBER_CHOICE"), &tempRememberChoice);

	ImGui::Dummy(ImVec2(0, 10));

	const bool canHideToTray = CanHideToTray(desktopServices->Capabilities());
	const char* minimizeLabel = canHideToTray
		? L("CLOSE_MINIMIZE_TO_TRAY") : L("CLOSE_MINIMIZE_WINDOW");
	if (ImGui::Button(minimizeLabel, ImVec2(200, 0))) {
		if (tempRememberChoice) {
			UiState().closeAction = 1;
			UiState().rememberCloseAction = true;
		}
		if (canHideToTray) {
			const auto created = desktopServices->EnsureTrayReachable();
            if (created.IsAvailable()) {
                g_appState.showMainApp = false;
                glfwHideWindow(frameWindow);
            } else {
                PostDesktopNotice({L"MineBackup", created.diagnostic});
            }
		}
		else {
			glfwIconifyWindow(frameWindow);
		}
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine();
	if (ImGui::Button(L("CLOSE_EXIT_APP"), ImVec2(200, 0))) {
		if (tempRememberChoice) {
			UiState().closeAction = 2;
			UiState().rememberCloseAction = true;
		}
		if (frameWindow != nullptr) {
			glfwHideWindow(frameWindow);
		}
		g_appState.done = true;
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine();
	if (ImGui::Button(L("BUTTON_CANCEL"), ImVec2(100, 0))) {
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

if (showAboutWindow)
	ImGui::OpenPopup(L("MENU_ABOUT"));


ImGui::SetNextWindowViewport(viewport->ID);
ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
if (ImGui::BeginPopupModal(L("MENU_ABOUT"), &showAboutWindow, ImGuiWindowFlags_AlwaysAutoResize))
{
	ImGui::Text("MineBackup v%s", ApplicationVersion().c_str());
	ImGui::Separator();
	ImGui::TextWrapped("%s", wstring_to_utf8(MineFormatMessage("ABOUT_DESCRIPTION", (char)SettingsState().hotKeyBackupId, (char)SettingsState().hotKeyRestoreId)).c_str());
	ImGui::Text("%s", L("ABOUT_AUTHOR"));

	ImGui::Dummy(ImVec2(0.0f, 10.0f));

	if (ImGui::Button(L("ABOUT_VISIT_GITHUB")))
	{
		(void)desktopServices->BeginOpenUri(L"https://github.com/Leafuke/MineBackup");
	}
	ImGui::SameLine();
	if (ImGui::Button(L("ABOUT_VISIT_BILIBILI")))

	{
		(void)desktopServices->BeginOpenUri(L"https://space.bilibili.com/545429962");
	}

	if (ImGui::Button(L("ABOUT_VISIT_KNOTLINK")))
	{
		(void)desktopServices->BeginOpenUri(L"https://github.com/hxh230802/KnotLink");
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("ABOUT_VISIT_KNOTLINK_TIP"));
	if (ImGui::Button(L("ABOUT_VISIT_FOLDERREWIND")))
	{
		(void)desktopServices->BeginOpenUri(L"https://github.com/Leafuke/FolderRewind");
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("ABOUT_VISIT_FOLDERREWIND_TIP"));
	if (ImGui::Button(L("ABOUT_VISIT_MINEBACKUP-MOD")))
	{
		(void)desktopServices->BeginOpenUri(L"https://modrinth.com/mod/minebackup");
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("ABOUT_VISIT_MINEBACKUP-MOD_TIP"));

	ImGui::Dummy(ImVec2(0.0f, 10.0f));
	ImGui::TextUnformatted(L("ABOUT_QQ_GROUP"));
	ImGui::Dummy(ImVec2(0.0f, 10.0f));
	ImGui::SeparatorText(L("ABOUT_LICENSE_HEADER"));
	ImGui::Text("%s", L("ABOUT_LICENSE_TYPE"));
	ImGui::Text("%s", L("ABOUT_LICENSE_COPYRIGHT"));
	ImGui::Text("%s", L("ABOUT_LICENSE_TEXT"));

	ImGui::Dummy(ImVec2(0.0f, 10.0f));
	if (ImGui::Button(L("BUTTON_OK"), ImVec2(250, 0)))
	{
		showAboutWindow = false;
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}



ImGuiID dockspace_id = ImGui::GetID("MainDockSpace");
ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_NoTabBar);

if (first_time_layout) {
	first_time_layout = false;
	ImGui::DockBuilderRemoveNode(dockspace_id); // clear any previous layout
	ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace);
	ImGui::DockBuilderSetNodeSize(dockspace_id, viewport->WorkSize);

	ImGuiID dock_main_id = dockspace_id;
	ImGuiID dock_right_id = ImGui::DockBuilderSplitNode(dock_main_id, ImGuiDir_Right, 0.4f, nullptr, &dock_main_id);
	ImGuiID dock_middle_id = ImGui::DockBuilderSplitNode(dock_main_id, ImGuiDir_Right, 0.45f, nullptr, &dock_main_id);
	ImGuiID dock_left_id = dock_main_id;

	ImGui::DockBuilderDockWindow(L("WORLD_LIST"), dock_left_id);
	ImGui::DockBuilderDockWindow(L("WORLD_DETAILS_PANE_TITLE"), dock_middle_id);
	ImGui::DockBuilderDockWindow(L("CONSOLE_TITLE"), dock_right_id);
	ImGui::DockBuilderFinish(dockspace_id);
}

ImGui::End(); // End of MainDockSpaceHost
	DrawWorldListUiFrame(context);
if (ImGui::Begin(L("CONSOLE_TITLE"), nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
	if (ImGui::BeginTabBar("##logging-tabs")) {
		if (ImGui::BeginTabItem(L("TAB_LOG_PANEL"))) {
			DrawLogPanel();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(L("TAB_COMMAND_CONSOLE"))) {
			DrawCommandConsole();
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
}
ImGui::End();


if (UiState().showSettings) {
	ShowSettingsWindowV2();  // 使用新版横向标签页设置窗口
}
if (UiState().showHistoryWindow) {
	ShowHistoryWindow(UiSelectedConfigIndex());
}
}
