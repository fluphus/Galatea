# Galatea

把正在运行的游戏放到 Windows 桌面图标下方。你可以把游戏缩到屏幕一角，直接在桌面上点按、拖动，也可以把它临时置顶，随时切回原窗口。

**[下载 Windows x64 版](https://github.com/fluphus/Galatea/releases/latest)** · [控制面板指南](docs/control-panel.md) · [添加其他游戏](docs/game-packs.md) · [与 Wallpaper Engine 共用](docs/wallpaper-engine.md)

支持 Windows 11 24H2 及以上版本。内置《棕色尘埃 2》和《明日方舟》适配。游戏需要自行安装，其他程序可以手动添加，后台输入支持情况取决于客户端。

## 第一次使用

1. 下载发布页的 `Galatea-版本号-windows-x64.zip`，完整解压到一个固定目录。打开 `Galatea.exe`，保留同目录的其他文件。
2. 在左侧选择游戏。找不到时，把游戏的 `.exe` 拖入面板，或从正在运行的窗口添加。
3. 游戏启动后点「设为壁纸」。按住 `Alt` 拖动画面，用滚轮缩放。松开 `Alt` 就能操作游戏。
4. 点「停止壁纸」恢复原窗口。关闭面板默认收进托盘。要完全退出，在托盘菜单选择「退出并还原」。

需要管理员权限的游戏可以使用随包提供的高权限宿主。仅在需要时到「通用设置 → 接管权限」配置计划任务。控制面板本身按普通权限启动。

## 常用操作

| 想做什么 | 默认操作 |
| --- | --- |
| 调整位置、缩放 | `Alt` + 左键拖动、`Alt` + 滚轮 |
| 进入或结束布局编辑 | `Ctrl + Alt + F9` |
| 在壁纸和游戏原窗口间切换 | `Ctrl + Alt + F10` |
| 开关鼠标交互 | `Ctrl + Alt + F12` |
| 置顶或放回当前游戏 | `Ctrl + Alt + F8` |
| 置顶或放回全部游戏 | `Ctrl + Alt + F7` |
| 暂停所有窗口的键盘接管 | `Ctrl + Alt + F5` |
| 隐藏并静音，或恢复 | `Ctrl + Alt + F11` |

**键盘接管默认关闭。** 在单款游戏的「游戏设置」里打开「鼠标移入接管键盘」后，鼠标停在露出的游戏画面上时，普通按键会发给游戏。要在其他窗口打字，先移开鼠标或暂停接管。暂停后可在「壁纸控制」中为需要的窗口重新开启。

## 画面和性能

Galatea 通过 Windows Graphics Capture 获取游戏画面，用 DirectComposition 合成桌面。缩放壁纸不会反复缩放上一帧，也无需虚拟显示器或向游戏注入代码。

- 壁纸被挡住后不再刷新时，检查「通用设置」中的「遮挡时节能」。
- 游戏和前台程序共用显卡。负载高时，可关闭「显示器全分辨率」，让游戏保留接管前的客户区尺寸。部分游戏失焦后仍会限帧。
- 遇到需要真实前台输入的界面，用 `Ctrl + Alt + F10` 切回原窗口。更多排查方法见[画面和交互](docs/interaction.md)。

## 更新和移除

更新前先从托盘退出，再将新版解压到原目录。设置和布局保存在 `%LOCALAPPDATA%\Galatea`。换目录后，如启用了开机启动或接管权限计划任务，请在设置中更新对应入口。

移除前先在设置中关闭已启用的开机启动、移除接管权限计划任务，再退出并删除程序目录。保留数据目录即可保留配置。

## 从源码构建

需要 Visual Studio 2022 的「使用 C++ 的桌面开发」工作负载、Windows 11 SDK 和 CMake 3.25 或更高版本。以下命令在仓库根目录运行。

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix dist
```

从 `dist\Galatea.exe` 启动。安装步骤会把游戏清单、权限设置脚本和文档一起放进 `dist`。
