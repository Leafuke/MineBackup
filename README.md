# MineBackup · Archive Time Machine 🗂️

[简体中文](README_zh.md) · **English**

[![Latest release](https://img.shields.io/github/v/release/Leafuke/MineBackup?style=flat-square)](https://github.com/Leafuke/MineBackup/releases)
[![Issues](https://img.shields.io/github/issues/Leafuke/MineBackup?style=flat-square)](https://github.com/Leafuke/MineBackup/issues)

![MineBackup banner](MineBackup/MineBackup.png)

> **Easy backups · Quick restores · Smart compression**<br>
> Back up your Minecraft worlds, game data, or any folder on your computer with one click.

---

**A note from the maintainer**

If you use Windows 10 or later, I recommend trying FolderRewind with the MineRewind plugin first. FolderRewind is the second generation of Archive Time Machine, with a newer interface and more features. Most of my development work now goes into FolderRewind. I’ll continue to fix critical bugs and security issues in MineBackup for the players who rely on it, though updates will usually come later. [FolderRewind](https://github.com/Leafuke/FolderRewind) · [MineRewind plugin](https://github.com/Leafuke/FolderRewind-Plugin-Minecraft)

---

## ✨ Why MineBackup?

- 🎯 **Native packages.** Run a single signed executable on Windows, choose a DEB package or AppImage on Linux, or install the arm64 DMG on macOS.
- 🖥 **Desktop interface.** The ImGui interface keeps your worlds and backup controls together.
- 💾 **One-click backups.** Save a copy of a Minecraft world before making changes you might want to undo.
- 🔄 **Quick restores.** Choose a saved version from a `.7z` archive or your local backup directory.
- 📦 **7-Zip compression.** The bundled 7-Zip tool compresses your backups to save disk space.
- 🧠 **Smart mode.** After a full backup, MineBackup archives what changed, so later backups can take less time and space.
- 📁 **Custom locations.** Store your backups on a drive of your choice, including an external drive.
- 🌏 **English and Chinese.** Both languages are available in the desktop app. Contributions in other languages are welcome.

💡 You can use MineBackup for any folder, including folders outside Minecraft.

---

## 🚀 Quick start

### Download and run

1. Open the [GitHub releases page](https://github.com/Leafuke/MineBackup/releases).
2. Choose the desktop package for your system. For 1.17.1, the Windows file is `MineBackup-windows-x64.exe` and the Apple Silicon Mac file is `MineBackup-1.17.1-macos-arm64.dmg`. On Linux, choose the Ubuntu `.deb` or the AppImage.
3. Check the file’s SHA-256 hash against `SHA256SUMS` from the same release, then install or run it.

### Back up and restore your first world

1. **Find your saves.** On first launch, the setup wizard scans common Minecraft Java and Bedrock save locations and looks for instances from HMCL, Prism Launcher, and the Modrinth App. If it misses yours, choose **Add Manually** and select the game or saves directory. Use the wizard’s advanced option to back up an ordinary folder.
2. **Choose a backup location.** Select the instances to include and choose a backup location outside the saves directory. The default is `MineBackup-Backups` in your Documents folder. If Documents is unavailable, the wizard uses `backups` in the application data directory. When you confirm, MineBackup creates a backup configuration (Config) for each instance with its save location, backup directory, and backup rules. To scan again later, open **Settings → Application**.
3. **Back up a world.** Select the world, add an optional note, and click **Backup**. When the backup finishes, open **History & Restore** to see the new entry. You can mark it as important to keep it during automatic cleanup.
4. **Restore a version.** Save and exit the world first. If the world is hosted on a server, stop the server. In **History & Restore**, find the backup by time or note, choose **Restore**, and confirm. With **Backup Before Restore** enabled, MineBackup saves your current progress and starts the restore only after that backup succeeds.

For detailed instructions, see the [MineBackup user guide](https://folderrewind.top/en/docs/guides/minebackup-v1/overview/).

### Automatic backups and in-game controls

The desktop app can back up at regular intervals or when it detects that Minecraft has closed. You can use these default shortcuts while playing.

| Shortcut | Action |
| --- | --- |
| `Ctrl + Alt + S` | Back up the active world |
| `Ctrl + Alt + Z` | Request a restore of the active world to its latest backup |

Install KnotLinkService and a MineBackup mod that supports **Minecraft interop v3** to have the game save before a backup, or leave the world and reopen it after a restore. Once you’re in the world, choose **Check game link** in MineBackup settings. [Companion mod](https://github.com/Leafuke/MineBackup-Mod) · [Protocol and compatibility](docs/knotlink-v2.md)

---

## Server use

For command-line setup and server operation, see the [CLI and server mode overview](https://folderrewind.top/en/docs/guides/minebackup-v1/cli/overview/).

## ⚙️ Installation and build

**Build requirements**

- Windows with MSVC, Ubuntu 24.04+ on x86_64 (or an equivalent distribution with glibc 2.39+), or macOS 15+ on Apple Silicon.
- CMake 3.22 or later and a C++20 compiler. The Windows preset requires a CMake version that supports the Visual Studio 2026 generator.
- The development dependencies listed in the verification guide for [Windows](packaging/windows/VERIFY.md), [Linux](packaging/linux/VERIFY.md), or [macOS](packaging/macos/VERIFY.md).

**Build from source**

```sh
git clone https://github.com/Leafuke/MineBackup.git
cd MineBackup
```

From the repository root, run the configure and build commands for your platform.

| Platform | Configure | Build |
| --- | --- | --- |
| Windows | `cmake --preset windows-msvc-x64` | `cmake --build --preset windows-msvc-x64-release` |
| Linux | `cmake --preset linux-x64` | `cmake --build build/linux-x64 --parallel` |
| macOS | `cmake --preset macos-arm64` | `cmake --build build/macos-arm64 --parallel` |

---

## Code signing policy

<table>
  <tr>
    <td><img alt="SignPath" src="https://signpath.org/assets/favicon-50x50.png" /></td>
    <td>Free Windows code signing is provided by <a href="https://signpath.io">SignPath.io</a>. The <a href="https://signpath.org/">SignPath Foundation</a> provides the certificate.</td>
  </tr>
</table>

- **Committers and reviewers** — [Project contributors](https://github.com/Leafuke/MineBackup/graphs/contributors)
- **Signing approver** — [Leafuke](https://github.com/Leafuke)

---

## 🤝 Contributing and support

- **Report a bug or request a feature** through [GitHub Issues](https://github.com/Leafuke/MineBackup/issues).
- **Help translate the app** by editing the [desktop translation strings](MineBackup/src/desktop/adapters/i18n.cpp).
- **Suggest a documentation improvement** through the [official documentation site](https://folderrewind.top/en/).

---

## 📄 Project dependencies

- [7-Zip](https://github.com/ip7z/7zip) — archive compression
- [7-Zip-zstd](https://github.com/mcmilk/7-Zip-zstd) — Zstandard compression support
- [Dear ImGui](https://github.com/ocornut/imgui) — desktop interface
- [stb](https://github.com/nothings/stb) — image loading
- [KnotLink](https://github.com/KnotLink-Protocol/KnotLink) — messaging between processes
- [Font Awesome](https://github.com/FortAwesome/Font-Awesome) — icons

---

If you enjoy using MineBackup, give the project a ⭐ on GitHub!
