#include "NativePath.h"
#include "RuntimeRetentionService.h"
#include "ProfileTransaction.h"
#include "HistoryManager.h"
#include <mutex>
#include <set>
#include "SettingsUIPrivate.h"

#include "ApplicationActions.h"
#include "AppPaths.h"
#include "Broadcast.h"
#include "ConfigFactory.h"
#include "ExternalToolManager.h"
#include "KnotLinkServerManager.h"
#include "KnotLinkService.h"
#include "json.hpp"
#include "MainUI.h"
#include "DesktopPlatform.h"
#include "TaskCoordinator.h"
#include "ThemePalette.h"

using namespace std;

namespace {
struct CleanupView {
    std::mutex mutex;
    std::map<std::wstring, nlohmann::json> reports;
    std::set<std::wstring> running;
};
CleanupView &CleanupResults() {
    static CleanupView view;
    return view;
}
void LoadCleanup(const std::wstring &id, bool status, bool preview, bool compact, bool countFirst) {
    auto &view = CleanupResults();
    {
        std::lock_guard guard(view.mutex);
        if (!view.running.insert(id).second)
            return;
    }
    auto name = L"retention-ui-" + id;
    if (!TaskCoordinator::Instance().Submit(name, {}, [=](std::stop_token token) {
            nlohmann::json report;
            try {
                const auto paths = GetAppPaths();
                std::vector<Diagnostic> checks;
                if (g_appState.profileRecoveryRequired.load() ||
                    !ProfileTransaction::Inspect(paths.ConfigFile(), checks))
                    throw std::runtime_error("profile_recovery_required");
                RuntimeRetentionService service(GetHistoryRepository(), paths.HistoryFile(),
                                                SnapshotConfigState().configs, paths, {}, {},
                                                [] { return SnapshotConfigState().configs; });
                report = status
                             ? service.Status(id, {})
                             : service.Run(id, {},
                                           {.preview = preview, .compact = compact, .countFirst = countFirst},
                                           token);
            } catch (const std::exception &e) {
                report = {{"error", e.what()}};
            }
            auto &result = CleanupResults();
            std::lock_guard guard(result.mutex);
            result.reports[id] = std::move(report);
            result.running.erase(id);
        })) {
        std::lock_guard guard(view.mutex);
        view.running.erase(id);
    }
}
void DrawRetentionControls(const std::wstring &id) {
    if (!ImGui::TreeNode(L("RETENTION_TITLE")))
        return;
    ImGui::TextWrapped("%s", L("RETENTION_EXPLAIN"));
    static bool compact = false, countFirst = false;
    ImGui::Checkbox(L("RETENTION_COMPACT"), &compact);
    if (compact)
        ImGui::Checkbox(L("RETENTION_COUNT"), &countFirst);
    nlohmann::json report;
    bool running;
    {
        auto &view = CleanupResults();
        std::lock_guard guard(view.mutex);
        running = view.running.contains(id);
        if (auto i = view.reports.find(id); i != view.reports.end())
            report = i->second;
    }
    ImGui::BeginDisabled(running);
    if (ImGui::Button(L("RETENTION_PREVIEW")))
        LoadCleanup(id, false, true, compact, countFirst);
    ImGui::SameLine();
    if (ImGui::Button(L("RETENTION_RUN")))
        ImGui::OpenPopup("##retention-confirm");
    ImGui::SameLine();
    if (ImGui::Button(L("RETENTION_REPORT")))
        LoadCleanup(id, true, false, false, false);
    if (ImGui::BeginPopup("##retention-confirm")) {
        ImGui::TextWrapped("%s", L("RETENTION_CONFIRM"));
        if (ImGui::Button(L("RETENTION_RUN"))) {
            LoadCleanup(id, false, false, compact, countFirst);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::EndDisabled();
    if (running)
        ImGui::TextUnformatted(L("RETENTION_WORKING"));
    if (report.contains("error"))
        ImGui::TextWrapped("%s", report["error"].get<std::string>().c_str());
    if (report.contains("sources"))
        for (const auto &row : report["sources"]) {
            const auto status = "RETENTION_" + row.at("status").get<std::string>();
            ImGui::TextWrapped("%s  %s", row.at("source").get<std::string>().c_str(), L(status.c_str()));
            ImGui::Text("%s  %d / %d", L("RETENTION_HEALTHY"), row.at("healthyCount").get<int>(),
                        row.at("targetCount").get<int>());
            ImGui::Text("%s  %llu / %llu", L("RETENTION_COUNTS"),
                        row.at("deletedCount").get<unsigned long long>(),
                        row.at("rewrittenCount").get<unsigned long long>());
            ImGui::Text("%s  %llu / %llu", L("RETENTION_BYTES"),
                        row.at("reclaimedBytes").get<unsigned long long>(),
                        row.at("createdBytes").get<unsigned long long>());
            ImGui::Text("%s  %lld", L("RETENTION_NET"), row.at("netReleasedBytes").get<long long>());
            if (row.contains("estimatedReclaimableBytes"))
                ImGui::Text("%s  %llu", L("RETENTION_ESTIMATE"),
                            row.at("estimatedReclaimableBytes").get<unsigned long long>());
            if (row.contains("promote")) {
                ImGui::Text("%s  %llu", L("RETENTION_NEW_ESTIMATE"),
                            row.at("estimatedCreatedBytes").get<unsigned long long>());
                ImGui::Text("%s  %lld", L("RETENTION_NET_ESTIMATE"),
                            row.at("estimatedNetReleasedBytes").get<long long>());
            }
            for (const auto *field : {"detail", "recoveryPath", "promote"})
                if (row.contains(field))
                    ImGui::TextWrapped("%s", row.at(field).get<std::string>().c_str());
            for (const auto &[file, reason] : row.at("reasons").items()) {
                const auto key = "RETENTION_" + reason.get<std::string>();
                ImGui::TextWrapped("%s  %s", file.c_str(), L(key.c_str()));
            }
        }
    ImGui::TreePop();
}
} // namespace

static bool IsAsciiOnlyPath(const wstring& value) {
	for (wchar_t ch : value) {
		if (static_cast<unsigned int>(ch) > 127u) {
			return false;
		}
	}
	return true;
}

bool IsWEIntegrationPathValidForSave(const Config& cfg) {
	if (!cfg.enableWEIntegration) return true;
	if (cfg.weSnapshotPath.empty()) return true;
	return IsAsciiOnlyPath(cfg.weSnapshotPath);
}

void DrawConfigManagementPanel() {
	string currentLabel = L("NO_CONFIG");
	UiState().specialSetting = false;
	if (const auto it = UiConfigView().find(UiSelectedConfigIndex());
		it != UiConfigView().end()) {
		currentLabel = "[No." + to_string(it->first) + "] " + it->second.name;
	}

	const UiMetrics metrics = GetUiMetrics();
	const float actionWidth = CalcButtonWidth(L("CONFIG_ACTIONS"), metrics.Em(7.0f));
	ImGui::SetNextItemWidth((std::max)(metrics.Em(12.0f),
		ImGui::GetContentRegionAvail().x - actionWidth - metrics.spacingX));
	if (ImGui::BeginCombo("##CurrentConfig", currentLabel.c_str())) {
		for (const auto& [index, config] : UiConfigView()) {
			const bool selected = UiSelectedConfigIndex() == index;
			const string label = "[No." + to_string(index) + "] " + config.name;
			if (ImGui::Selectable(label.c_str(), selected)) {
				UiSelectedConfigIndex() = index;
			}
			if (selected) ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	ImGui::SameLine();

	static bool pendingCreate = false;
	static bool requestDelete = false;
	static char newConfigName[128] = "New Config";
	if (ImGui::Button(L("CONFIG_ACTIONS"), ImVec2(actionWidth, 0.0f))) {
		ImGui::OpenPopup("##ConfigActions");
	}
	if (ImGui::BeginPopup("##ConfigActions")) {
		if (ImGui::MenuItem(L("CONFIG_NEW_NORMAL"))) pendingCreate = true;
		const bool canCopy = UiConfigView().contains(UiSelectedConfigIndex());
		ImGui::BeginDisabled(!canCopy);
		if (ImGui::MenuItem(L("CONFIG_COPY_CURRENT"))) {
			const int sourceIndex = UiSelectedConfigIndex();
			const Config source = UiConfigView().at(sourceIndex);
			Config copied = source;
			ConfigDraft identityDraft;
			identityDraft.name = source.name + " - Copy";
			copied.name = identityDraft.name;
			// 即使默认根目录解析失败，也不能继续引用 source.backupPath。
			copied.backupPath.clear();
			const auto resolved = ResolveUniqueConfigDrafts(
				{identityDraft}, GetEffectiveDefaultBackupRoot(), UiConfigView());
			if (!resolved.empty()) {
				copied.name = resolved.front().name;
				copied.backupPath = resolved.front().backupPath.wstring();
			}

			const int newIndex = CreateNewNormalConfig(copied.name);
			copied.configId = UiConfigView().at(newIndex).configId;
			EditUiConfig(newIndex) = std::move(copied);
			UiSelectedConfigIndex() = newIndex;
			UiState().specialSetting = false;
			ImGui::MarkItemEdited(ImGui::GetItemID());
		}
		ImGui::EndDisabled();
		ImGui::Separator();
		const bool canDelete = UiConfigView().size() > 1
			&& UiConfigView().contains(UiSelectedConfigIndex());
		ImGui::BeginDisabled(!canDelete);
		if (ImGui::MenuItem(L("CONFIG_DELETE_CURRENT"))) requestDelete = true;
		ImGui::EndDisabled();
		ImGui::EndPopup();
	}

	if (pendingCreate) ImGui::OpenPopup(L("ADD_NEW_CONFIG_POPUP_TITLE"));
	ImGui::SetNextWindowViewport(ImGui::GetWindowViewport()->ID);
	if (ImGui::BeginPopupModal(L("ADD_NEW_CONFIG_POPUP_TITLE"), nullptr,
		ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::TextWrapped("%s", L("CONFIG_TYPE_NORMAL_DESC"));
		ImGui::SetNextItemWidth(metrics.Em(22.0f));
		ImGui::InputText(L("NEW_CONFIG_NAME_LABEL"), newConfigName, IM_ARRAYSIZE(newConfigName));
		const float buttonWidth = CalcPairButtonWidth(L("CREATE_BUTTON"), L("BUTTON_CANCEL"));
		ImGui::BeginDisabled(newConfigName[0] == '\0');
		if (ImGui::Button(L("CREATE_BUTTON"), ImVec2(buttonWidth, 0.0f))) {
			const int newIndex = CreateNewNormalConfig(newConfigName);
			UiSelectedConfigIndex() = newIndex;
			pendingCreate = false;
			ImGui::MarkItemEdited(ImGui::GetItemID());
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Button(L("BUTTON_CANCEL"), ImVec2(buttonWidth, 0.0f))) {
			pendingCreate = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	if (requestDelete) ImGui::OpenPopup(L("CONFIRM_DELETE_TITLE"));
	ImGui::SetNextWindowViewport(ImGui::GetWindowViewport()->ID);
	if (ImGui::BeginPopupModal(L("CONFIRM_DELETE_TITLE"), nullptr,
		ImGuiWindowFlags_AlwaysAutoResize)) {
		requestDelete = false;
		const string name = UiConfigView().at(UiSelectedConfigIndex()).name;
		ImGui::TextWrapped(L("CONFIRM_DELETE_MSG"), UiSelectedConfigIndex(), name.c_str());
		const float buttonWidth = CalcPairButtonWidth(L("BUTTON_OK"), L("BUTTON_CANCEL"));
		if (ImGui::Button(L("BUTTON_OK"), ImVec2(buttonWidth, 0.0f))) {
			DeleteUiConfig(UiSelectedConfigIndex());
			if (!UiConfigView().empty()) {
				UiSelectedConfigIndex() = UiConfigView().begin()->first;
				UiState().specialSetting = false;
			}
			ImGui::MarkItemEdited(ImGui::GetItemID());
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (ImGui::Button(L("BUTTON_CANCEL"), ImVec2(buttonWidth, 0.0f))) {
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}
}

static void DrawResponsivePathField(
	const char* labelKey,
	const char* id,
	wstring& value,
	bool selectFile,
	const char* browseTooltipKey) {
	const UiMetrics metrics = GetUiMetrics();
	ImGui::TextUnformatted(L(labelKey));
	auto buffer=MakePathInputBuffer(value);
	const float browseWidth = metrics.Em(2.5f);
	ImGui::SetNextItemWidth((std::max)(metrics.Em(6.0f),
		ImGui::GetContentRegionAvail().x - browseWidth - metrics.spacingX));
	if (ImGui::InputText(id, buffer.data(), buffer.size())) {
		value = utf8_to_wstring(buffer.data());
	}
	ImGui::SameLine();
	const string browseId = string("...##Browse") + id;
	if (ImGui::Button(browseId.c_str(), ImVec2(browseWidth, 0.0f))) {
		const auto selected = selectFile
			? GetDesktopServices()->SelectFile()
			: GetDesktopServices()->SelectFolder();
		if (!selected.path.empty()) value = selected.path.wstring();
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L(browseTooltipKey));

	if (value.empty()) {
		ImGui::TextDisabled("%s", L("PATH_STATUS_EMPTY"));
		return;
	}
	error_code error;
	const bool exists = NativeFs::exists(value, error) && !error;
	ImGui::TextColored(exists
		? ThemePalette::GetStatusColor(ThemePalette::StatusColor::Success)
		: ThemePalette::GetStatusColor(ThemePalette::StatusColor::Warning),
		"%s", L(exists ? "PATH_STATUS_VALID" : "PATH_STATUS_NOT_FOUND"));
}

void DrawPathSettings(Config& cfg) {
	if (cfg.pendingLocalBinding) {
		ImGui::PushStyleColor(ImGuiCol_Text, ThemePalette::GetStatusColor(ThemePalette::StatusColor::Warning));
		ImGui::TextWrapped("%s", L("PORTABLE_BINDING_NOTICE"));
		ImGui::PopStyleColor();
	}
	DrawResponsivePathField("SAVES_ROOT_PATH", "##SavesRoot", cfg.saveRoot, false,
		"BUTTON_SELECT_SAVES_DIR");

	ImGui::Spacing();

	DrawResponsivePathField("BACKUP_DEST_PATH_LABEL", "##BackupPath", cfg.backupPath,
		false, "BUTTON_SELECT_BACKUP_DIR");

	ImGui::Spacing();

	if (cfg.zipPath.empty()) {
		const auto detected = ExternalToolManager::ResolveSevenZip({}, GetAppPaths());
		if (detected.available) {
			cfg.zipPath = detected.executable.wstring();
			ImGui::Text("%s", L("AUTODETECTED_7Z"));
		}
	}
	DrawResponsivePathField("7Z_PATH_LABEL", "##ZipPath", cfg.zipPath, true,
		"BUTTON_SELECT_7Z");
	static wstring toolStatus;
	static bool toolStatusOk = false;
	if (ImGui::Button(L("BUTTON_VERIFY_COMPRESSION_TOOL"),
		ImVec2(CalcButtonWidth(L("BUTTON_VERIFY_COMPRESSION_TOOL")), 0))) {
		const auto verified = ExternalToolManager::ResolveSevenZip(cfg.zipPath, GetAppPaths());
		toolStatusOk = verified.available;
		if (verified.available) {
			if (verified.fellBackFromUserPath) {
				cfg.zipPath = verified.executable.wstring();
			}
			toolStatus = verified.fellBackFromUserPath
				? MineFormatMessage("TOOL_FALLBACK_FORMAT", wstring_to_utf8(verified.executable.wstring()).c_str())
				: MineFormatMessage("TOOL_FORMATS_VERIFIED", wstring_to_utf8(verified.executable.wstring()).c_str());
		}
		else {
			toolStatus = verified.diagnostic;
		}
	}
	ImGui::SameLine();
	if (ImGui::Button(L("BUTTON_OPEN_CONFIG_FOLDER"),
		ImVec2(CalcButtonWidth(L("BUTTON_OPEN_CONFIG_FOLDER")), 0))) {
		(void)GetDesktopServices()->BeginOpenFolder(GetAppPaths().configRoot);
	}
	if (!toolStatus.empty()) {
		ImGui::PushStyleColor(ImGuiCol_Text, toolStatusOk
			? ThemePalette::GetStatusColor(ThemePalette::StatusColor::Success)
			: ThemePalette::GetStatusColor(ThemePalette::StatusColor::Error));
		ImGui::TextWrapped("%s", wstring_to_utf8(toolStatus).c_str());
		ImGui::PopStyleColor();
	}
	if (cfg.pendingLocalBinding) {
		error_code bindingError;
		const NativeFs::path saveRoot = cfg.saveRoot;
		const NativeFs::path backupRoot = cfg.backupPath;
		const bool saveRootValid = saveRoot.is_absolute() && NativeFs::is_directory(saveRoot, bindingError) && !bindingError;
		bindingError.clear();
		bool backupRootValid = backupRoot.is_absolute() && NativeFs::is_directory(backupRoot, bindingError) && !bindingError;
		if (!backupRootValid && backupRoot.is_absolute() && !backupRoot.parent_path().empty()) {
			bindingError.clear();
			backupRootValid = NativeFs::is_directory(backupRoot.parent_path(), bindingError) && !bindingError;
		}
		const bool canCompleteBinding = saveRootValid && backupRootValid && !cfg.zipPath.empty();
		ImGui::BeginDisabled(!canCompleteBinding);
		if (ImGui::Button(L("BUTTON_CONFIRM_LOCAL_BINDING"),
			ImVec2(CalcButtonWidth(L("BUTTON_CONFIRM_LOCAL_BINDING")), 0))) {
			const auto verifiedTool = ExternalToolManager::ResolveSevenZip(cfg.zipPath, GetAppPaths());
			if (verifiedTool.available) {
				cfg.zipPath = verifiedTool.executable.wstring();
				cfg.pendingLocalBinding = false;
				cfg.cloudSyncEnabled = false;
				toolStatusOk = true;
				toolStatus = utf8_to_wstring(L("LOCAL_BINDING_COMPLETED"));
			}
			else {
				toolStatusOk = false;
				toolStatus = verifiedTool.diagnostic;
			}
		}
		ImGui::EndDisabled();
	}

	ImGui::Spacing();

	DrawResponsivePathField("SNAPSHOT_PATH", "##SnapshotPath", cfg.snapshotPath, false,
		"BUTTON_SELECT_SNAPSHOT_DIR");
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_SNAPSHOT_PATH"));
}

void DrawSystemIntegrationSettings() {
	ImGui::SeparatorText(L("GROUP_MINEBACKUP_MOD_INTEGRATION"));
	ImGui::TextWrapped("%s", L("TIP_MINEBACKUP_MOD_INTEGRATION_SUMMARY"));
	ImGui::Spacing();

	if (ImGui::Checkbox(L("ENABLE_KNOTLINK"), &SettingsState().enableKnotLink)) {
		if (!SettingsState().enableKnotLink) {
			CleanupKnotLink();
			minebackup::knotlink::GetKnotLinkServerManager().Refresh(false);
			SaveConfigs();
		}
		else {
			const bool submitted = TaskCoordinator::Instance().Submit(
				L"knotlink-settings-enable", {L"service:knotlink"}, [](stop_token) {
					const bool success = InitKnotLink();
					if (success) {
						BroadcastEvent("app_startup", {{"version", ApplicationVersion()}});
					}
					TaskEvent event{L"knotlink-settings-enable-complete", {}};
					event.values[L"success"] = success ? L"1" : L"0";
					TaskCoordinator::Instance().PostEvent(std::move(event));
				});
			if (!submitted) SettingsState().enableKnotLink = false;
		}
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_ENABLE_KNOTLINK"));

	ImGui::Checkbox(L("KNOTLINK_AUTO_START_SERVER"), &SettingsState().autoStartKnotLinkServer);
	auto serverStatus = minebackup::knotlink::GetKnotLinkServerManager().GetStatus();
	ImGui::Text("%s: %s", L("KNOTLINK_CLIENT_STATUS"),
		minebackup::knotlink::GetKnotLinkService().IsRunning()
			? L("KNOTLINK_STATUS_READY")
			: L("KNOTLINK_STATUS_STOPPED"));
        static nlohmann::json linkStatus;
        if (ImGui::Button(L("INTEROP_CHECK"))) {
            linkStatus = nlohmann::json::parse(minebackup::knotlink::GetKnotLinkService().InteropStatus());
        }
        if (linkStatus.contains("domainId")) {
            const auto domain = linkStatus.at("domainId").get<std::string>().substr(0, 8);
            ImGui::TextWrapped("%s: MineBackup / %s", L("INTEROP_PROFILE"), domain.c_str());
            for (const auto& item : linkStatus.at("pendingOperations")) {
                const auto id = item.at("operationId").get<std::string>().substr(0, 8);
                const auto reason =
                    item.value("recoveryPending", false)                       ? "INTEROP_KEEP_CLOSED"
                    : item.at("state") == "unresolved"                         ? "INTEROP_UNCONFIRMED"
                    : item.value("followUp", std::string{}) == "unconfirmed"   ? "INTEROP_SCRIPT_UNKNOWN"
                    : item.value("followUp", std::string{}) == "scriptStarted" ? "INTEROP_SCRIPT_STARTED"
                                                                               : "INTEROP_RUNNING";
                ImGui::TextWrapped("%s: %s", id.c_str(), L(reason));
            }
        }
        ImGui::Text("%s: %s", L("KNOTLINK_SERVER_STATUS"),
		minebackup::knotlink::KnotLinkServerManager::StateName(serverStatus.state));
	ImGui::Text("%s: %s", L("KNOTLINK_SERVER_VERSION"),
		serverStatus.version.empty() ? L("KNOTLINK_VERSION_UNKNOWN") : serverStatus.version.c_str());
	ImGui::Text("%s: 6370=%s, 6378=%s", L("KNOTLINK_PORT_STATUS"),
		serverStatus.signalPortReady ? L("KNOTLINK_PORT_READY") : L("KNOTLINK_PORT_CLOSED"),
		serverStatus.responderPortReady ? L("KNOTLINK_PORT_READY") : L("KNOTLINK_PORT_CLOSED"));
	if (!serverStatus.message.empty()) {
		ImGui::TextWrapped("%s", serverStatus.message.c_str());
	}

	if (ImGui::Button(L("KNOTLINK_START_RETRY"), ImVec2(-1, 0))) {
		TaskCoordinator::Instance().Submit(
			L"knotlink-settings-start", {L"service:knotlink"}, [](stop_token) {
				const auto status =
					minebackup::knotlink::GetKnotLinkServerManager().StartCompatibleServer();
				if (status.state == minebackup::knotlink::KnotLinkServerState::Ready) {
					if (InitKnotLink()) {
						BroadcastEvent("app_startup", {{"version", ApplicationVersion()}});
					}
				}
			});
	}
	if (ImGui::Button(L("KNOTLINK_REFRESH_STATUS"), ImVec2(-1, 0))) {
		serverStatus =
			minebackup::knotlink::GetKnotLinkServerManager().Refresh(true);
	}
	ImGui::BeginDisabled(ExternalToolState().knotLinkInstallRunning);
	if (ImGui::Button(L("KNOTLINK_DOWNLOAD_INSTALLER"), ImVec2(-1, 0))) {
		(void)StartKnotLinkInstallerDownload();
	}
	ImGui::EndDisabled();
	if (!ExternalToolState().knotLinkInstallMessage.empty()) {
		ImGui::TextWrapped(
			"%s", wstring_to_utf8(ExternalToolState().knotLinkInstallMessage).c_str());
	}

	if (ImGui::Button(L("MOD_LINK_MINEBACKUP_MODRINTH"), ImVec2(-1, 0))) {
		(void)GetDesktopServices()->BeginOpenUri(L"https://modrinth.com/mod/minebackup");
	}
	if (ImGui::Button(L("MOD_LINK_KNOTLINK_HOME"), ImVec2(-1, 0))) {
		(void)GetDesktopServices()->BeginOpenUri(
			L"https://github.com/KnotLink-Protocol/KnotLinkService");
	}
	if (ImGui::Button(L("MOD_LINK_KNOTLINK_DOWNLOAD"), ImVec2(-1, 0))) {
		(void)GetDesktopServices()->BeginOpenUri(
			L"https://github.com/KnotLink-Protocol/KnotLinkService/releases");
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_KNOTLINK_DOWNLOAD_LINK"));
}

void DrawWorldEditSettings(Config& cfg) {
	ImGui::SeparatorText(L("GROUP_WE_INTEGRATION"));
	ImGui::TextWrapped("%s", L("TIP_WE_INTEGRATION_SUMMARY"));
	ImGui::Spacing();

	ImGui::Checkbox(L("ENABLE_WE_INTEGRATION"), &cfg.enableWEIntegration);

	auto weSnapshotPathBuf=MakePathInputBuffer(cfg.weSnapshotPath);
	ImGui::Text("%s", L("WE_SNAPSHOT_PATH_LABEL"));
	if (ImGui::Button(L("BUTTON_SELECT_WE_SNAPSHOT_DIR"))) {
		wstring sel = GetDesktopServices()->SelectFolder().path.wstring();
		if (!sel.empty()) {
			cfg.weSnapshotPath = sel;
		}
	}
	ImGui::SameLine();
	ImGui::SetNextItemWidth(-1);
	if (ImGui::InputText("##WESnapshotPath", weSnapshotPathBuf.data(), weSnapshotPathBuf.size())) {
		cfg.weSnapshotPath = utf8_to_wstring(weSnapshotPathBuf.data());
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_WE_SNAPSHOT_PATH"));

	ImGui::TextDisabled("%s", L("WE_ASCII_PATH_REQUIRED"));
	if (!IsWEIntegrationPathValidForSave(cfg)) {
		ImGui::TextColored(ThemePalette::GetStatusColor(ThemePalette::StatusColor::Error), "%s", L("ERROR_NON_ASCII_PATH"));
	}
}

void DrawWorldManagement(Config& cfg) {
	if (ImGui::Button(L("BUTTON_SCAN_SAVES"))) {
		cfg.worlds.clear();
		if (NativeFs::exists(cfg.saveRoot))
			for (auto& e : NativeFs::directory_iterator(cfg.saveRoot))
				if (e.is_directory())
					cfg.worlds.push_back({ e.path().filename().wstring(), L"" });
	}

	ImGui::Separator();
	ImGui::Text("%s", L("WORLD_NAME_AND_DESC"));

	if (ImGui::BeginTable("WorldsTable", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
		ImGui::TableSetupColumn(L("WORLD_NAME"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupColumn(L("WORLD_DESC"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupColumn("##Actions", ImGuiTableColumnFlags_WidthFixed, 60);
		ImGui::TableHeadersRow();

		for (size_t i = 0; i < cfg.worlds.size(); ++i) {
			ImGui::TableNextRow();
			ImGui::PushID(static_cast<int>(i));

			char name[256], desc[256];
			strncpy_s(name, wstring_to_utf8(cfg.worlds[i].first).c_str(), sizeof(name));
			strncpy_s(desc, wstring_to_utf8(cfg.worlds[i].second).c_str(), sizeof(desc));

			ImGui::TableSetColumnIndex(0);
			ImGui::SetNextItemWidth(-1);
			if (ImGui::InputText("##name", name, 256))
				cfg.worlds[i].first = utf8_to_wstring(name);

			ImGui::TableSetColumnIndex(1);
			ImGui::SetNextItemWidth(-1);
			if (ImGui::InputText("##desc", desc, 256))
				cfg.worlds[i].second = utf8_to_wstring(desc);

			ImGui::TableSetColumnIndex(2);
			const bool hidden = (cfg.worlds[i].second == L"#");
			if (ImGui::Button(hidden ? ICON_FA_EYE : ICON_FA_EYE_SLASH, ImVec2(-1, 0))) {
				// 描述为 # 时，主界面会隐藏该世界；再次点击恢复为空描述。
				cfg.worlds[i].second = hidden ? L"" : L"#";
			}
			if (ImGui::IsItemHovered()) {
				ImGui::SetTooltip("%s", hidden ? L("TIP_SHOW_WORLD") : L("TIP_HIDE_WORLD"));
			}

			ImGui::PopID();
		}

		ImGui::EndTable();
	}
}

void DrawBackupBehavior(Config& cfg) {
	static int format_choice = (cfg.zipFormat == L"zip") ? 1 : 0;
	ImGui::Text("%s", L("COMPRESSION_FORMAT")); ImGui::SameLine();
	if (ImGui::RadioButton("7z", &format_choice, 0)) { cfg.zipFormat = L"7z"; } ImGui::SameLine();
	if (ImGui::RadioButton("zip", &format_choice, 1)) { cfg.zipFormat = L"zip"; }

	ImGui::Spacing();

	ImGui::Text("%s", L("TEXT_BACKUP_MODE")); ImGui::SameLine();
	ImGui::RadioButton(L("BUTTOM_BACKUP_MODE_NORMAL"), &cfg.backupMode, 1);
	ImGui::SameLine();
	ImGui::RadioButton(L("BUTTOM_BACKUP_MODE_SMART"), &cfg.backupMode, 2);
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_SMART_BACKUP"));
	ImGui::SameLine();
	ImGui::RadioButton(L("BUTTOM_BACKUP_MODE_OVERWRITE"), &cfg.backupMode, 3);
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_OVERWRITE_BACKUP"));

	if (ImGui::BeginTable("BackupOptions", 2)) {
		ImGui::TableNextColumn();
		ImGui::Checkbox(L("BACKUP_ON_START"), &cfg.backupOnGameStart);
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_BACKUP_ON_START"));

		ImGui::TableNextColumn();
		ImGui::Checkbox(L("USE_LOW_PRIORITY"), &cfg.useLowPriority);
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_LOW_PRIORITY"));

		ImGui::TableNextColumn();
		ImGui::Checkbox(L("SKIP_IF_UNCHANGED"), &cfg.skipIfUnchanged);
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_SKIP_IF_UNCHANGED"));

		ImGui::EndTable();
	}

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	const char* zip_methods[] = { "LZMA2", "Deflate", "BZip2", "zstd" };
	int method_idx = 0;
	for (int i = 0; i < IM_ARRAYSIZE(zip_methods); ++i) {
		if (_wcsicmp(cfg.zipMethod.c_str(), utf8_to_wstring(zip_methods[i]).c_str()) == 0) {
			method_idx = i;
			break;
		}
	}

	SetStandardControlWidth();
	if (ImGui::Combo(L("COMPRESSION_METHOD"), &method_idx, zip_methods, IM_ARRAYSIZE(zip_methods))) {
		cfg.zipMethod = utf8_to_wstring(zip_methods[method_idx]);
		ClampCompressionLevel(cfg.zipMethod, cfg.zipLevel);
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_COMPRESSION_METHOD"));

	int max_threads = thread::hardware_concurrency();
	SetStandardControlWidth();
	ImGui::SliderInt(L("CPU_THREAD_COUNT"), &cfg.cpuThreads, 0, max_threads);
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_CPU_THREADS"));

	SetStandardControlWidth();
	int minLevel = 1;
	int maxLevel = 9;
	GetCompressionLevelRange(cfg.zipMethod, minLevel, maxLevel);
	ClampCompressionLevel(cfg.zipMethod, cfg.zipLevel);
	ImGui::SliderInt(L("COMPRESSION_LEVEL"), &cfg.zipLevel, minLevel, maxLevel);

	const bool keepAndSafeDeleteInline =
		ImGui::GetContentRegionAvail().x >= GetUiMetrics().Em(31.0f);
	SetStandardControlWidth();
	ImGui::InputInt(L("BACKUPS_TO_KEEP"), &cfg.keepCount);
	if (keepAndSafeDeleteInline) ImGui::SameLine();
	ImGui::Checkbox(L("IS_SAFE_DELETE"), &SettingsState().safeDelete);
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("IS_SAFE_DELETE_TIP"));

	SetStandardControlWidth();
	DrawRetentionControls(cfg.configId);
	const int previousSmartCount = cfg.maxSmartBackupsPerFull;
    if (ImGui::InputInt(L("MAX_SMART_BACKUPS"), &cfg.maxSmartBackupsPerFull, 1, 5)
        && !BackupPolicy::IsValidSmartCount(cfg.maxSmartBackupsPerFull)) {
        cfg.maxSmartBackupsPerFull = previousSmartCount;
        ImGui::SetTooltip("%s", L("BACKUP_POLICY_INVALID"));
    }
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_MAX_SMART_BACKUPS"));


}

static void DrawRuleListBox(const char* listId, vector<wstring>& rules, int& selectedItem, const char* emptyKey) {
	if (ImGui::BeginListBox(listId, ImVec2(-FLT_MIN, 5 * ImGui::GetTextLineHeightWithSpacing()))) {
		if (rules.empty()) {
			ImGui::TextDisabled("%s", L(emptyKey));
		}
		else {
			for (int n = 0; n < static_cast<int>(rules.size()); n++) {
				string label = wstring_to_utf8(rules[n]);
				if (ImGui::Selectable(label.c_str(), selectedItem == n)) {
					selectedItem = n;
				}
				if (ImGui::IsItemHovered()) {
					ImGui::SetTooltip("%s", label.c_str());
				}
			}
		}
		ImGui::EndListBox();
	}
}

void DrawBlacklistSettings(Config& cfg) {
	static int sel_bl_item = -1;
	const int toolbarColumns = ImGui::GetContentRegionAvail().x >= GetUiMetrics().Em(38.0f)
		? 4 : 2;
	if (ImGui::BeginTable("##BlacklistToolbar", toolbarColumns,
		ImGuiTableFlags_SizingStretchSame)) {
	ImGui::TableNextColumn();
	if (ImGui::Button(L("BUTTON_ADD_FILE_BLACKLIST"), ImVec2(-FLT_MIN, 0.0f))) {
		wstring sel = GetDesktopServices()->SelectFile().path.wstring();
		if (!sel.empty()) cfg.blacklist.push_back(sel);
	}
	ImGui::TableNextColumn();
	if (ImGui::Button(L("BUTTON_ADD_FOLDER_BLACKLIST"), ImVec2(-FLT_MIN, 0.0f))) {
		wstring sel = GetDesktopServices()->SelectFolder().path.wstring();
		if (!sel.empty()) cfg.blacklist.push_back(sel);
	}
	ImGui::TableNextColumn();
	if (ImGui::Button(L("BUTTON_ADD_REGEX_BLACKLIST"), ImVec2(-FLT_MIN, 0.0f))) {
		ImGui::OpenPopup(L("ADD_REGEX_RULE_TITLE"));
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("%s", L("TIP_USE_REGEX"));
	ImGui::TableNextColumn();
	ImGui::BeginDisabled(sel_bl_item < 0
		|| sel_bl_item >= static_cast<int>(cfg.blacklist.size()));
	if (ImGui::Button(L("BUTTON_REMOVE_BLACKLIST"), ImVec2(-FLT_MIN, 0.0f))) {
		cfg.blacklist.erase(cfg.blacklist.begin() + sel_bl_item);
		sel_bl_item = -1;
	}
	ImGui::EndDisabled();
	ImGui::EndTable();
	}

	ImGui::SetNextWindowViewport(ImGui::GetWindowViewport()->ID);
	if (ImGui::BeginPopupModal(L("ADD_REGEX_RULE_TITLE"), NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
		static char regex_buf[256] = "regex:";
		ImGui::InputText(L("REGEX_PATTERN_LABEL"), regex_buf, IM_ARRAYSIZE(regex_buf));
		ImGui::Separator();
		float regexBtnW = CalcPairButtonWidth(L("BUTTON_OK"), L("BUTTON_CANCEL"));
		if (ImGui::Button(L("BUTTON_OK"), ImVec2(regexBtnW, 0))) {
			if (strlen(regex_buf) > 6) {
				cfg.blacklist.push_back(utf8_to_wstring(regex_buf));
			}
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (ImGui::Button(L("BUTTON_CANCEL"), ImVec2(regexBtnW, 0))) {
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	static char blacklist_add_buf[256] = "";
	const float addRuleWidth = CalcButtonWidth(L("BUTTON_ADD_RULE"));
	ImGui::SetNextItemWidth((std::max)(80.0f, ImGui::GetContentRegionAvail().x - addRuleWidth - ImGui::GetStyle().ItemSpacing.x));
	ImGui::InputTextWithHint("##blacklist_add", L("RULE_TEXT_HINT"), blacklist_add_buf, IM_ARRAYSIZE(blacklist_add_buf));
	ImGui::SameLine();
	if (ImGui::Button(L("BUTTON_ADD_RULE"), ImVec2(addRuleWidth, 0)) && strlen(blacklist_add_buf) > 0) {
		cfg.blacklist.push_back(utf8_to_wstring(blacklist_add_buf));
		strcpy_s(blacklist_add_buf, "");
	}

	DrawRuleListBox("##blacklist", cfg.blacklist, sel_bl_item, "BLACKLIST_EMPTY");
}

void DrawRestoreBehavior(Config& cfg) {
	ImGui::Checkbox(L("BACKUP_BEFORE_RESTORE"), &cfg.backupBefore);

	ImGui::Spacing();
	ImGui::SeparatorText(L("RESTORE_WHITELIST_HEADER"));
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", L("TIP_RESTORE_WHITELIST"));

	static char whitelist_add_buf[256] = "";
	const float addWhitelistRuleWidth = CalcButtonWidth(L("BUTTON_ADD_RULE"));
	ImGui::SetNextItemWidth((std::max)(80.0f, ImGui::GetContentRegionAvail().x - addWhitelistRuleWidth - ImGui::GetStyle().ItemSpacing.x));
	ImGui::InputTextWithHint("##whitelist_add", L("RULE_TEXT_HINT"), whitelist_add_buf, IM_ARRAYSIZE(whitelist_add_buf));
	ImGui::SameLine();
	if (ImGui::Button(L("BUTTON_ADD_RULE"), ImVec2(addWhitelistRuleWidth, 0)) && strlen(whitelist_add_buf) > 0) {
		SettingsState().restoreWhitelist.push_back(utf8_to_wstring(whitelist_add_buf));
		strcpy_s(whitelist_add_buf, "");
	}

	static int sel_wl_item = -1;
	ImGui::SameLine();
	if (ImGui::Button(L("BUTTON_REMOVE_WHITELIST")) && sel_wl_item >= 0 && sel_wl_item < static_cast<int>(SettingsState().restoreWhitelist.size())) {
		SettingsState().restoreWhitelist.erase(SettingsState().restoreWhitelist.begin() + sel_wl_item);
		sel_wl_item = -1;
	}

	DrawRuleListBox("##whitelist", SettingsState().restoreWhitelist, sel_wl_item, "WHITELIST_EMPTY");
}
