$ErrorActionPreference = 'Stop'

$scriptDir  = Split-Path -Parent $MyInvocation.MyCommand.Path
$candidates = @(
    (Join-Path $scriptDir 'arke.exe'),
    (Join-Path $scriptDir '..\target\release\arke.exe'),
    (Join-Path $scriptDir 'Arke\target\release\arke.exe')
)
$builtExe = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $builtExe) {
    throw "未找到 arke.exe。请先从 Release 下载压缩包解压后运行，或先执行 cargo build --release -p arke-app --bin arke。"
}

$modFile   = Join-Path $scriptDir 'arke-file-picker.wh.cpp'
$arkeDir   = Join-Path $env:LOCALAPPDATA 'Programs\Arke'
$targetExe = Join-Path $arkeDir 'arke.exe'
$backupExe = Join-Path $arkeDir 'arke.exe.orig.bak'

Write-Host "=== Arke File Picker 4.0 (原生 GPUI 内置选择器) 部署脚本 ===" -ForegroundColor Cyan

Write-Host "[1/4] 正在停止当前常驻的 arke.exe ..."
if (Test-Path $targetExe) {
    try { Start-Process -FilePath $targetExe -ArgumentList '--quit' -NoNewWindow -Wait -ErrorAction SilentlyContinue } catch {}
}
Start-Sleep -Milliseconds 600
Get-Process -Name arke -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 400

New-Item -ItemType Directory -Force -Path $arkeDir | Out-Null
if ((Test-Path $targetExe) -and -not (Test-Path $backupExe)) {
    Write-Host "[2/4] 备份原版 arke.exe -> arke.exe.orig.bak ..."
    Copy-Item -Force $targetExe $backupExe
} else {
    Write-Host "[2/4] 已有原版备份，跳过备份。"
}

Write-Host "[3/4] 正在部署新版 arke.exe 并启动常驻服务 ..."
Copy-Item -Force $builtExe $targetExe
Start-Process -FilePath $targetExe -ArgumentList '--background'

if (Test-Path $modFile) {
    Get-Content -Raw -Encoding UTF8 $modFile | Set-Clipboard
    Write-Host "[4/4] 已将 Arke File Picker 4.0 模组源码复制到剪贴板！" -ForegroundColor Green
}

Write-Host ""
Write-Host "部署完成！最后一步：" -ForegroundColor Cyan
Write-Host "  打开 Windhawk -> 创建或编辑 Arke File Picker -> 全选粘贴 v4.0 代码 -> 点击「Compile mod / 编译模组」并退出编辑。"
Write-Host "  (若同时开着 Explorer Picker，请先停用以免冲突。)"
Write-Host ""
Write-Host "如需还原原版 Arke，只需把 $backupExe 重命名回 arke.exe 即可。" -ForegroundColor Yellow
