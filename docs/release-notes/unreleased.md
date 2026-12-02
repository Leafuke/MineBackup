# 下一版 / Unreleased

- 自动清理按来源保留可还原版本及依赖，备份回执指向已提交的归档。桌面、serve 和一次性 CLI 支持分批回收、仅云端历史与中断恢复；新增可预览的手动整理和按来源的结果报告。
- Retention preserves verified local restore points and their dependencies. Desktop, serve and one-shot CLI runs reclaim expired archives in batches, preserve cloud-only history and recover interrupted transactions. Manual cleanup supports preview, optional compaction and per-source reports.

- 托管 rclone 升级至 1.76.0。仅安装过托管 1.74.4 的用户可以继续云同步。请在云同步设置中确认安装新版，安装成功后 MineBackup 会优先使用 1.76.0。
- Managed rclone has been updated to 1.76.0. Cloud sync can continue using an existing managed 1.74.4 installation. Confirm the upgrade in the cloud sync settings to switch to 1.76.0.
