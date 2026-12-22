# Arke File Picker 4.0（Arke 原生内置 GPUI 文件选择器 + 全局 Windhawk 模组）

直接修改开源 **Arke**（Rust + GPUI）源码，在常驻的 `arke.exe` 进程内原生新增了一体化的 **GPUI 文件选择器窗口**，并配合极简全局 Windhawk 模组拦截 Windows 全部标准文件对话框：

- **100% 原生 Arke 界面与性能**：复用 Arke 自己的侧边栏、地址栏、搜索、GPU 加速文件列表、缩略图、Mica 材质与主题配色，窗口底部用 Arke 原生 GPUI 组件（`TextInput`、`field`、`Button`、`theme`）渲染一体化选择栏；
- **零外挂窗口、零 `WM_COPYDATA` 轮询、零卡顿**：直接同进程内存同步当前目录与选中项，双击文件直接确认返回，关闭 Picker 窗口后 `arke.exe` 继续常驻后台不退出；
- **全局支持三种模式**：打开文件（单选/多选）、保存/另存为（含自动补扩展名与底栏内联覆盖确认）、选择文件夹。

## 改动清单（Arke 源码）
- `crates/app/src/picker_host.rs`：常驻 `arke.exe` 内的会话 Named Pipe 服务（`\\.\pipe\ArkeFilePickerHost_S<session>`）
- `crates/app/src/workspace/picker.rs`：一体化 GPUI 文件选择底栏、文件类型下拉切换、内联覆盖确认与快捷键
- `crates/app/src/app_windows.rs`、`lib.rs`、`explorer.rs`、`explorer/selection.rs`、`workspace.rs`、`workspace/events.rs`、`workspace/render.rs`、`workspace/session_save.rs`：最小侵入钩子（Picker 窗口创建、双击文件直接确认、不污染用户会话标签页）

## 一键部署与启用
1. 运行 [Install.ps1](file:///C:/Users/18501/Documents/Codex/2026-12-23/sessions/20261223-0257-arke-windhawk-mod/Install.ps1)（自动备份原版 `arke.exe`、部署新版 `arke.exe` 并后台常驻拉起、复制 v4.0 模组代码到剪贴板）：
   ```powershell
   powershell -ExecutionPolicy Bypass -File "C:\Users\18501\Documents\Codex\2026-12-23\sessions\20261223-0257-arke-windhawk-mod\Install.ps1"
   ```
2. 打开 **Windhawk** → 编辑 **Arke File Picker** → 全选粘贴 → 点击 **Compile mod** 并退出编辑（若同时启用了 `Explorer Picker` 请先停用）。
