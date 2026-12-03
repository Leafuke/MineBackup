# MineBackup · 存档时光机 🗂️

[![Latest Release](https://img.shields.io/github/v/release/Leafuke/MineBackup?style=flat-square)](https://github.com/Leafuke/MineBackup/releases)
[![Issues](https://img.shields.io/github/issues/Leafuke/MineBackup?style=flat-square)](https://github.com/Leafuke/MineBackup/issues)

![MineBackup Banner](MineBackup/MineBackup.png)

> **轻松备份 · 快速还原 · 智能压缩**  
> 为你的 Minecraft 世界存档、游戏数据，甚至电脑上的任何文件夹提供一键保护。  


---

**写在前面**：

针对 Windows10 以上的用户，建议优先考虑 [FolderRewind](https://github.com/Leafuke/FolderRewind) + [MineRewind插件](https://github.com/Leafuke/FolderRewind-Plugin-Minecraft) 的组合——[二代时光机](https://github.com/Leafuke/FolderRewind)具有更现代的UI和更强大的功能，并且是将来主要的维护对象。不过考虑到已经有不少用户在使用它，所以我会继续维护 MineBackup，修复一些关键的 bug 和安全问题，但往往会滞后于二代时光机。

---

## ✨ 为什么选择 MineBackup？
- 🎯 **原生分发** — 提供签名 Windows 单 EXE、Linux deb/AppImage 和 arm64 macOS DMG。
- 🖥 **简洁直观的 GUI** — 基于 ImGui，功能布局清晰、响应迅速。
- 💾 **安全备份** — 一键备份 Minecraft 存档，避免数据丢失。
- 🔄 **快速还原** — 支持从 `.7z` 文件或本地目录恢复任意版本。
- 📦 **高压缩率** — 内置 7-Zip 核心，节省存储空间。
- 🧠 **智能模式** — 类 Git 增量备份，节省时间与空间。
- 📁 **自定义路径** — 将备份保存到任意磁盘或外接设备。
- 🌏 **多语言支持** — 已支持中/英双语，欢迎贡献更多翻译。

💡 **不仅仅是 Minecraft**：你可以用它来备份任何文件夹，完全不局限于游戏存档。

---

## 🚀 快速开始

### 下载 & 运行
1. 前往 [最新发布页](https://github.com/Leafuke/MineBackup/releases)。
2. 下载 `MineBackup-windows-x64.exe`、Ubuntu `.deb`、Linux AppImage 或
   `MineBackup-1.16.4-macos-arm64.dmg`。
3. 使用 `SHA256SUMS` 核对文件后再正常安装或运行。

### 第一次备份与还原

1. **找到存档。** 首次启动时，向导会扫描 Java 版和基岩版的常用目录，也能识别 HMCL、Prism Launcher 和 Modrinth App 的实例。如果向导没找到你的存档目录，点击“手动添加”选择游戏目录或存档目录。备份普通文件夹时可以使用向导里的高级选项。
2. **选择备份位置。** 勾选需要的实例，在存档目录之外选择备份位置。默认位置是“文档”下的 `MineBackup-Backups`。如果系统没有可用的文档目录，向导会改用应用数据目录下的 `backups`。确认后，MineBackup 会给每个实例创建一份备份配置（Config），用来记录这个实例的存档位置、备份目录和备份规则。以后可以在“设置 → 应用”中重新扫描。
3. **备份一个世界。** 在世界列表中选中存档，填写可选的备注，然后点击“备份”。完成后打开“历史记录 & 还原”，就能看到刚才的备份。如果想长期保留这个版本，可以在历史记录里将它标记为重要。
4. **还原到选定版本。** 先保存并退出世界。如果世界由服务器托管，就先停服。在“历史记录 & 还原”中按时间或备注选中备份，点击“还原”并确认。启用“还原前备份”后，MineBackup 会先保存当前进度，备份成功才开始还原。

详细操作说明可以查阅官方文档：[MineBackup 使用指南](https://folderrewind.top/docs/guides/minebackup-v1/overview/)。


### 自动备份与游戏联动

桌面端可以定时备份，也可以在检测到游戏退出后备份。在游戏中可使用以下默认热键。

| 热键 | 操作 |
| --- | --- |
| `Ctrl + Alt + S` | 备份当前世界 |
| `Ctrl + Alt + Z` | 请求将当前世界还原到最近的备份 |

要让游戏在备份前保存，或在还原时退出世界并在完成后重新进入，请安装 KnotLinkService 和支持 **Minecraft 联动协议 v3** 的 MineBackup 模组。进入游戏后，可以在 MineBackup 的设置中点击“检查游戏联动”。[联动模组](https://github.com/Leafuke/MineBackup-Mod) · [协议与兼容性](docs/knotlink-v2.md)

---

## 在服务器上使用

查阅官方文档：[CLI 与服务器模式概览](https://folderrewind.top/docs/guides/minebackup-v1/cli/overview/)

## ⚙️ 安装与编译

**运行环境**：
- Windows + MSVC、Ubuntu 24.04+ x86_64（或同等的 glibc 2.39+ 发行版），
  或 Apple Silicon macOS 15+
- CMake 3.22+ 与 C++20 编译器
- 对应平台验证文档中列出的开发依赖

**编译步骤**：
```bash
# 克隆仓库
git clone https://github.com/Leafuke/MineBackup.git
cd MineBackup

cmake --preset <windows-msvc-x64|linux-x64|macos-arm64>
cmake --build --preset windows-msvc-x64-release  # Windows
# Linux/macOS: cmake --build build/<preset> --parallel
```



---

## 代码签名策略

<table>
  <tr>
    <td>
      <img alt="SignPath" src="https://signpath.org/assets/favicon-50x50.png" />
    </td>
    <td>
    Free code signing on Windows provided by <a href="https://signpath.io">SignPath.io</a>, certficate by <a href="https://signpath.org/">SignPath Foundation</a>
    </td>
  </tr> 
</table>

- 由 [SignPath.io](https://about.signpath.io/) 提供免费代码签名，由 [SignPath Foundation](https://signpath.org/) 提供证书。
- 提交者和审阅者：[团队成员](https://github.com/Leafuke/MineBackup/graphs/contributors)
- 审批人：[Leafuke](https://github.com/Leafuke)

---

## 🤝 贡献与支持

* **报告问题 / 提交建议**：[GitHub Issues](https://github.com/Leafuke/MineBackup/issues)
* **多语言支持**：翻译 [`i18n.h`](MineBackup/src/desktop/adapters/i18n.h)，让更多玩家用上自己的语言。
* **文档改进**：访问 [官方文档](https://folderrewind.top) 提交改进建议。

---

## 📄 项目依赖

* [**7-Zip**](https://github.com/ip7z/7zip) — 压缩核心
* [**7-Zip-zstd**](https://github.com/mcmilk/7-Zip-zstd) - Zstd 压缩支持
* [**ImGui**](https://github.com/ocornut/imgui) — GUI 框架
* [**stb**](https://github.com/nothings/stb) — 图片加载
* [**KnotLink**](https://github.com/KnotLink-Protocol/KnotLink) — 程序间消息通信框架
* [**Font-Awesome**](https://github.com/FortAwesome/Font-Awesome) - Icons

---

如果你喜欢它，请点一个 ⭐ 支持！

