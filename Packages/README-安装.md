# CSP 流畅调色：Windows x64 安装包

当前 Windows x64 完整安装包适用于本分支的「应用后期层」。[直接下载 ZIP](https://github.com/HQiuzi/ClipStudioPaint-Smooth-Color-Adjustment/raw/refs/heads/master/Packages/CSP流畅调色-8cc9306-win-x64.zip) · [对应源码 8cc9306](https://github.com/HQiuzi/ClipStudioPaint-Smooth-Color-Adjustment/commit/8cc930609744f57f42006ec607de2bbb823eef1b)

「应用后期层」会自动在临时画布逐层合并，再将结果放回原稿，保留组内结构和已有缩时摄影。「检查功能」中的「保留原图层备份」默认开启。关闭后，结果组和各子层沿用原名。包内包含独立的 `ClipCleanup.exe`。此版本已在优动漫 PAINT 3.0.7 上验证合并和图层命名。

「在当前画布直接应用（会录制过程）」可使用修订 r4 提供的「整理应用后期层的撤销记录」选项，默认关闭。开启后会尝试归并主要合并步骤。关闭图层备份时，最后移除原图层的操作可单独撤销。

修订 r3 为“应用后期层”新增逐层合并进度和剩余时间估算。整理撤销记录时，进度窗口会显示当前步骤、预计剩余秒数和预计完成时刻。

修订 r1：已修复安装包中嵌入式界面资源的目录层级；优动漫 PAINT 3.0.7 已验证“帮助 → 遇到问题”可以正常打开插件菜单。

修订 r2：恢复优动漫对“应用后期层”所需的逐层合并调用顺序，避免“操作未能完整执行”；对于已经收起的图层组不再重复写入收起状态，减少无意义的宿主刷新。

## 独立清理工具（Windows x64）

下载 [ClipCleanup.exe](./ClipCleanup.exe)，在 GitHub 文件页点击「Download raw file」。双击运行，先选择已保存的 `.clip` 作品，再为清理副本指定新的文件名。工具可单独使用，无需安装插件或 Python。

工具回收作品数据库中的空闲空间，并校验图层和缩时摄影数据。原稿保留，没有可回收空间时不会生成副本。

## 安装（CLIP STUDIO PAINT / 优动漫 PAINT）

1. 完全退出绘图软件；可在任务管理器确认没有 `CLIPStudioPaint.exe`、`UDMPaintPRO.exe` 或 `UDMPaintEX.exe` 残留进程。
2. 将此压缩包**全部解压到 PAINT 程序所在目录**，保留压缩包内的目录结构。例如优动漫默认目录为 `C:\Program Files (x86)\Unicorn\UDMPaint\`，其中应有 `UDMPaintPRO.exe` 或 `UDMPaintEX.exe`。
3. 在该目录运行 `CSPPatchTool.exe` 一次。成功后会生成 `CSPAddrTable.json`；若提示无写入权限，请右键选择“以管理员身份运行”。
4. 启动 PAINT，在“帮助 → 遇到问题”（或命令栏入口）打开本插件菜单。

压缩包内的 `PlugIn\PAINT\` 已包含 `AAload.dll` 及全部 `SmoothFilter_*.dll`，因此只需整体解压，无需分别移动滤镜。

## 卸载

退出软件后删除程序根目录中的 `CSPMOD.dll`、`CSPPatchTool.exe`、`CSPAddrTable.json`，以及 `PlugIn\PAINT\` 中的 `AAload.dll` 和 `SmoothFilter_*.dll`。不要删除官方原有的 `PlugIn\PAINT\` 文件夹。

此包仅适用于 64 位 Windows。首次用于不同版本的 CSP / 优动漫时，请先在副本文件上验证各功能。
