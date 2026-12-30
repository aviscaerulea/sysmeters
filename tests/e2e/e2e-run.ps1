# vim: set ft=ps1 fenc=utf-8 bomb ff=unix sw=4 ts=4 et :
# ==================================================
# E2E テストの実行スクリプト
# 見えないデスクトップを作り、その中で e2e-cases.ps1 を実行する。
# 利用者のデスクトップにウィンドウを出さず、前面も奪わない（実行中に計測して確かめる）。
# 稼働中の sysmeters を終了させ、設定（レジストリと sysmeters.local.toml）を控える。
# 終わったら設定を戻し、稼働していた sysmeters を起動し直す。
#
# 引数:
#   -Exe : テスト対象の実行ファイル（既定：out/sysmeters.exe）
#
# 終了コード:
#   0 : すべて合格
#   1 : 不合格の項目がある、または実行できなかった
# ==================================================
param(
    [string]$Exe = (Join-Path $PSScriptRoot "..\..\out\sysmeters.exe")
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Text;

// 使用する Win32 API
public static class Native {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct StartupInfo {
        public int cb; public string reserved, desktop, title;
        public int x, y, w, h, cx, cy, fill, flags;
        public short show, cbReserved2;
        public IntPtr reserved2, stdIn, stdOut, stdErr;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct ProcessInfo { public IntPtr process, thread; public int pid, tid; }

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr CreateDesktopW(string name, IntPtr device, IntPtr mode, int flags, uint access, IntPtr sa);
    [DllImport("user32.dll")] public static extern bool CloseDesktop(IntPtr desktop);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool CreateProcessW(string app, StringBuilder cmd, IntPtr psa, IntPtr tsa, bool inherit,
                                             uint flags, IntPtr env, string dir, ref StartupInfo si, out ProcessInfo pi);
    [DllImport("kernel32.dll")] public static extern uint WaitForSingleObject(IntPtr handle, uint ms);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr handle);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hwnd, uint msg, IntPtr wp, IntPtr lp);
}
"@

$WM_CLOSE         = 0x10
$GENERIC_ALL      = 0x10000000
$CREATE_NO_WINDOW = 0x08000000
$TIMEOUT_SEC      = 150
$REG_PATH         = "HKCU:\Software\sysmeters"

# sysmeters のウィンドウの検索（なければ 0）
function Find-AppWindow { [Native]::FindWindowW("SystemMetersWnd", [NullString]::Value) }

# ウィンドウを持つプロセスの ID の取得
function Get-WindowPid([IntPtr]$hwnd) {
    $id = [uint32]0
    [void][Native]::GetWindowThreadProcessId($hwnd, [ref]$id)
    $id
}

# レジストリに保存した設定の読み取り
function Get-Settings {
    $values = [ordered]@{}
    if (Test-Path $REG_PATH) {
        $key = Get-Item $REG_PATH
        foreach ($name in ($key.GetValueNames() | Sort-Object)) {
            $values[$name] = @{ value = $key.GetValue($name); kind = $key.GetValueKind($name) }
        }
    }
    $values
}

# レジストリの設定の復元
function Restore-Settings($saved) {
    foreach ($name in (Get-Settings).Keys) {
        if (-not $saved.Contains($name)) { Remove-ItemProperty $REG_PATH -Name $name }
    }
    foreach ($name in $saved.Keys) {
        Set-ItemProperty $REG_PATH -Name $name -Value $saved[$name].value -Type $saved[$name].kind
    }
}

# sysmeters を終了させ、終了したプロセスの実行ファイルのパスを返す（稼働していなければ $null）
function Stop-RunningApp {
    $hwnd = Find-AppWindow
    if ($hwnd -eq [IntPtr]::Zero) { return $null }
    $proc = Get-Process -Id (Get-WindowPid $hwnd)
    $path = $proc.Path
    [void][Native]::PostMessage($hwnd, $WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero)
    if (-not $proc.WaitForExit(90000)) { throw "稼働中の sysmeters が終了しない" }
    $path
}

# 見えないデスクトップでテスト本体を実行し、利用者のデスクトップへの影響を数えて返す
function Invoke-Cases([string]$exePath, [string]$workDir, [string]$resultPath) {
    $name    = "sysmeters-e2e"
    $desktop = [Native]::CreateDesktopW($name, [IntPtr]::Zero, [IntPtr]::Zero, 0, $GENERIC_ALL, [IntPtr]::Zero)
    if ($desktop -eq [IntPtr]::Zero) { throw "デスクトップを作れない" }

    $si = New-Object Native+StartupInfo
    $si.cb      = [Runtime.InteropServices.Marshal]::SizeOf($si)
    $si.desktop = "WinSta0\$name"
    $pi    = New-Object Native+ProcessInfo
    $cases = Join-Path $PSScriptRoot "e2e-cases.ps1"
    $cmd   = New-Object Text.StringBuilder ("pwsh.exe -NoProfile -ExecutionPolicy Bypass -File `"$cases`" " +
                                            "-Exe `"$exePath`" -WorkDir `"$workDir`" -Result `"$resultPath`"")
    $begin   = Get-Date
    $started = [Native]::CreateProcessW([NullString]::Value, $cmd, [IntPtr]::Zero, [IntPtr]::Zero, $false,
                                        $CREATE_NO_WINDOW, [IntPtr]::Zero, [NullString]::Value, [ref]$si, [ref]$pi)
    if (-not $started) {
        [void][Native]::CloseDesktop($desktop)
        throw "テスト本体を起動できない"
    }

    $isOurs  = @{}
    $shown   = 0
    $stolen  = 0
    try {
        while ([Native]::WaitForSingleObject($pi.process, 5) -ne 0) {
            if ((Find-AppWindow) -ne [IntPtr]::Zero) { $shown++ }
            $id = Get-WindowPid ([Native]::GetForegroundWindow())
            if (-not $isOurs.ContainsKey($id)) {
                $proc = Get-Process -Id $id -ErrorAction SilentlyContinue
                $isOurs[$id] = $proc -and $proc.Name -in "sysmeters", "pwsh" -and $proc.StartTime -ge $begin
            }
            if ($isOurs[$id]) { $stolen++ }
            if (((Get-Date) - $begin).TotalSeconds -gt $TIMEOUT_SEC) {
                Add-Content $resultPath "FAIL TIMEOUT $TIMEOUT_SEC 秒で打ち切り" -Encoding utf8
                break
            }
        }
    }
    finally {
        # Ctrl+C はテスト本体に届かない。残すと、設定を戻した後に書き換えられる
        if ([Native]::WaitForSingleObject($pi.process, 0) -ne 0) {
            taskkill.exe /PID $pi.pid /T /F | Out-Null
            [void][Native]::WaitForSingleObject($pi.process, 10000)
        }
        # 見えないデスクトップに残った sysmeters は多重起動の排他を握り続け、元のアプリを起動できなくする
        Get-Process sysmeters -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exePath } | ForEach-Object {
            $_.Kill()
            [void]$_.WaitForExit(10000)
        }
        [void][Native]::CloseHandle($pi.thread)
        [void][Native]::CloseHandle($pi.process)
        [void][Native]::CloseDesktop($desktop)
    }
    @{ shown = $shown; stolen = $stolen }
}

$Exe      = (Resolve-Path $Exe).Path
$local    = Join-Path (Split-Path $Exe) "sysmeters.local.toml"
$hasLocal = Test-Path $local
$workDir  = (New-Item -ItemType Directory (Join-Path ([IO.Path]::GetTempPath()) "sysmeters-e2e_$(Get-Date -Format yyyyMMdd_HHmmss)_$PID")).FullName
$result   = Join-Path $workDir "result.txt"
$backup   = Join-Path $workDir "local.bak"

$saved = Get-Settings
if (Test-Path $REG_PATH) { reg.exe export "HKCU\Software\sysmeters" (Join-Path $workDir "settings.reg") /y | Out-Null }
if ($hasLocal) { Copy-Item $local $backup } else { New-Item -ItemType File $backup | Out-Null }

$running = Stop-RunningApp
try {
    $impact = Invoke-Cases $Exe $workDir $result
}
finally {
    try {
        if ($hasLocal) { Copy-Item $backup $local -Force } else { Remove-Item $local -ErrorAction SilentlyContinue }
    }
    finally {
        try { Restore-Settings $saved }
        finally { if ($running) { Start-Process $running } }
    }
}

$lines = @(Get-Content $result)
$lines += "$(if ($impact.shown + $impact.stolen) { 'FAIL' } else { 'PASS' }) DESKTOP 利用者のデスクトップへの影響：ウィンドウの出現=$($impact.shown) 前面の奪取=$($impact.stolen)"
$lines
Write-Host "控えと結果：$workDir"
if (-not ($lines -match "^PASS COMPLETED") -or ($lines -match "^FAIL ")) { exit 1 }
