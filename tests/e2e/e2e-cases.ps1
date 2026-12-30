# vim: set ft=ps1 fenc=utf-8 bomb ff=unix sw=4 ts=4 et :
# ==================================================
# E2E テストの本体
# docs/gui-regression-test.md の項目のうち、見えないデスクトップで確かめられるものを実行する。
# 利用者のデスクトップで前面を奪わないよう、直接起動せずに e2e-run.ps1 から起動する。
#
# 引数:
#   -Exe     : テスト対象の実行ファイル
#   -WorkDir : sysmeters.local.toml の控え（local.bak）があるディレクトリ
#   -Result  : 結果を 1 行 1 項目で書き出すファイル
# ==================================================
param(
    [Parameter(Mandatory)][string]$Exe,
    [Parameter(Mandatory)][string]$WorkDir,
    [Parameter(Mandatory)][string]$Result
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing, System.Windows.Forms

Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Text;

// ウィンドウの矩形
public struct Rect { public int l, t, r, b; }

// 音声セッションの音量を読むための Core Audio のインターフェイス
[Guid("BCDE0395-E52F-467C-8E3D-C4579291692E"), ComImport] class DeviceEnumerator {}
[Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IDeviceEnumerator {
    int EnumAudioEndpoints();
    [PreserveSig] int GetDefaultAudioEndpoint(int flow, int role, out IDevice device);
}
[Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IDevice {
    [PreserveSig] int Activate(ref Guid iid, int ctx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object o);
}
[Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface ISessionManager {
    int GetAudioSessionControl(); int GetSimpleAudioVolume();
    [PreserveSig] int GetSessionEnumerator(out ISessionEnumerator e);
}
[Guid("E2F5BB11-0570-40CA-ACDD-3AA01277DEE8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface ISessionEnumerator {
    [PreserveSig] int GetCount(out int n);
    [PreserveSig] int GetSession(int i, [MarshalAs(UnmanagedType.IUnknown)] out object s);
}
[Guid("bfb7ff88-7239-4fc9-8fa2-07c950be9c6d"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface ISessionControl {
    int m1(); int m2(); int m3(); int m4(); int m5(); int m6(); int m7(); int m8(); int m9(); int m10(); int m11();
    [PreserveSig] int GetProcessId(out uint pid);
}
[Guid("C02216F6-8C67-4B5B-9D00-D008E73E0064"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IMeter { [PreserveSig] int GetPeakValue(out float peak); }

// 使用する Win32 API と音量の読み取り
public static class Native {
    [StructLayout(LayoutKind.Sequential)]
    public struct GuiThreadInfo { public int cb, flags; public IntPtr active, focus, capture, menu, moveSize, caret; public Rect rc; }

    [DllImport("user32.dll")] static extern bool GetGUIThreadInfo(uint tid, ref GuiThreadInfo g);
    [DllImport("user32.dll")] static extern IntPtr GetWindow(IntPtr h, uint cmd);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr wp, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out Rect r);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out Rect r);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();

    // 重なり順が上にあるかの判定
    public static bool IsAbove(IntPtr upper, IntPtr lower) {
        for (var h = GetWindow(lower, 3); h != IntPtr.Zero; h = GetWindow(h, 3))
            if (h == upper) return true;
        return false;
    }

    // アクティブかの判定
    public static bool IsActive(IntPtr h) {
        uint pid;
        var g = new GuiThreadInfo();
        g.cb = Marshal.SizeOf(typeof(GuiThreadInfo));
        return GetGUIThreadInfo(GetWindowThreadProcessId(h, out pid), ref g) && g.active == h;
    }

    // プロセスが出している音の最大音量
    public static float GetPeak(uint pid) {
        IDevice device;
        if (((IDeviceEnumerator)new DeviceEnumerator()).GetDefaultAudioEndpoint(0, 1, out device) != 0) return 0;
        object manager;
        var iid = typeof(ISessionManager).GUID;
        if (device.Activate(ref iid, 23, IntPtr.Zero, out manager) != 0) return 0;
        ISessionEnumerator sessions;
        if (((ISessionManager)manager).GetSessionEnumerator(out sessions) != 0) return 0;
        int n;
        float best = 0;
        sessions.GetCount(out n);
        for (int i = 0; i < n; i++) {
            object s;
            uint owner;
            float peak;
            if (sessions.GetSession(i, out s) != 0) continue;
            ((ISessionControl)s).GetProcessId(out owner);
            if (owner == pid && ((IMeter)s).GetPeakValue(out peak) == 0 && peak > best) best = peak;
        }
        return best;
    }
}
"@
[void][Native]::SetProcessDPIAware()

$WM_CLOSE       = 0x10
$WM_COMMAND     = 0x111
$WM_TRAYICON    = 0x401
$WM_LBUTTONUP   = 0x202
$ID_EXIT        = 101
$ID_TOPMOST     = 102
$ID_FULLSCREEN  = 107
$ID_COMPACT     = 108
$COMPACT_SCALE  = 0.6
$MEM_ALERT_FROM = 10
$MEM_ALERT_TO   = 18
$SILENCE        = 0.001
$REG_PATH       = "HKCU:\Software\sysmeters"
$local          = Join-Path (Split-Path $Exe) "sysmeters.local.toml"
$backup         = Join-Path $WorkDir "local.bak"

# 結果の 1 行の書き出し
function Write-Result([string]$status, [string]$id, [string]$detail) {
    Add-Content $Result "$status $id $detail" -Encoding utf8
}

# 合否の記録
function Test-Case([string]$id, [bool]$ok, [string]$detail) {
    Write-Result $(if ($ok) { "PASS" } else { "FAIL" }) $id $detail
}

# sysmeters のウィンドウの検索（なければ 0）
function Find-AppWindow { [Native]::FindWindowW("SystemMetersWnd", [NullString]::Value) }

# sysmeters のプロセス ID の取得
function Get-AppPid {
    $id = [uint32]0
    [void][Native]::GetWindowThreadProcessId((Find-AppWindow), [ref]$id)
    $id
}

# sysmeters の起動とウィンドウが出るまでの待機
function Start-App {
    $info = New-Object Diagnostics.ProcessStartInfo $Exe
    $info.UseShellExecute = $false
    $proc = [Diagnostics.Process]::Start($info)
    foreach ($i in 1..60) {
        Start-Sleep -Milliseconds 250
        if ((Get-AppPid) -eq $proc.Id) {
            Start-Sleep -Milliseconds 1200
            return $proc
        }
    }
    throw "sysmeters のウィンドウが出ない"
}

# トレイメニューの項目の選択
function Select-Menu([int]$id) {
    [void][Native]::PostMessage((Find-AppWindow), $WM_COMMAND, [IntPtr]$id, [IntPtr]::Zero)
    Start-Sleep -Milliseconds 850
}

# クライアント領域の寸法の取得
function Get-ClientSize {
    $r = New-Object Rect
    [void][Native]::GetClientRect((Find-AppWindow), [ref]$r)
    $r
}

# ウィンドウの位置と寸法の取得
function Get-WindowBounds {
    $r = New-Object Rect
    [void][Native]::GetWindowRect((Find-AppWindow), [ref]$r)
    $r
}

# レジストリに保存した設定 1 項目の取得
function Get-Setting([string]$name) { (Get-ItemProperty $REG_PATH).$name }

# 控えた設定に 1 項目を足して sysmeters.local.toml へ書く
function Set-LocalConfig([string]$section, [string]$line) {
    $text   = [IO.File]::ReadAllText($backup)
    $key    = ($line -split "=")[0].Trim()
    $header = "(?m)^\[$section\][^\n]*"
    $body   = "(?ms)(^\[$section\](?:(?!^\[).)*?)^[^\S\n]*$key\s*=[^\n]*(\n|\z)"
    $text   = [regex]::Replace($text, $body, '$1')
    if ($text -match $header) {
        $text = ([regex]$header).Replace($text, "`$0`n$line", 1)
    }
    else {
        $text = "$text`n[$section]`n$line`n"
    }
    [IO.File]::WriteAllText($local, $text)
}

# mem_pct を指定した値にして起動し、RAM の警告音が鳴る時間帯の最大音量を返す
# 起動直後は稼働時間など別の項目の警告音が鳴るため、その時間帯は測らない
function Get-AlertPeak([int]$memPct) {
    Set-LocalConfig "threshold" "mem_pct = $memPct"
    $proc = Start-App
    $peak = 0
    while (((Get-Date) - $proc.StartTime).TotalSeconds -lt $MEM_ALERT_TO) {
        if (((Get-Date) - $proc.StartTime).TotalSeconds -ge $MEM_ALERT_FROM) {
            $peak = [math]::Max($peak, [Native]::GetPeak([uint32]$proc.Id))
        }
        Start-Sleep -Milliseconds 60
    }
    $peak
}

try {
    # GUI-1
    $first  = Start-App
    $second = Start-App
    $count  = @(Get-Process sysmeters -ErrorAction SilentlyContinue).Count
    Test-Case "GUI-1" ($first.HasExited -and -not $second.HasExited -and $count -eq 1) "旧プロセスの終了=$($first.HasExited) プロセス数=$count"
    Start-Sleep 2

    # GUI-4
    $before = Get-ClientSize
    Select-Menu $ID_COMPACT
    $toggled = Get-ClientSize
    Select-Menu $ID_COMPACT
    $after = Get-ClientSize
    $big   = if ($before.b -gt $toggled.b) { $before } else { $toggled }
    $small = if ($before.b -gt $toggled.b) { $toggled } else { $before }
    $ok = [math]::Abs($small.b - $big.b * $COMPACT_SCALE) -le 2 -and
          [math]::Abs($small.r - $big.r * $COMPACT_SCALE) -le 2 -and $after.b -eq $before.b
    Test-Case "GUI-4" $ok "通常=$($big.r)x$($big.b) 縮小=$($small.r)x$($small.b) 往復後の高さ=$($after.b)"

    # GUI-6
    $sections = [ordered]@{ CPU = 110; GPU = 111; RAM = 112; Disk = 113; Network = 114; ClaudeMain = 115; ClaudeSub = 116 }
    foreach ($name in $sections.Keys) {
        $h0 = (Get-ClientSize).b
        Select-Menu $sections[$name]
        $h1 = (Get-ClientSize).b
        Select-Menu $sections[$name]
        $h2 = (Get-ClientSize).b
        Test-Case "GUI-6/$name" ($h1 -ne $h0 -and $h2 -eq $h0) "高さ=$h0 切替=$h1 復帰=$h2"
    }

    # GUI-5
    if (Get-Setting "Topmost") { Select-Menu $ID_TOPMOST }
    $r = Get-WindowBounds
    $cover = New-Object Windows.Forms.Form
    $cover.FormBorderStyle = "None"
    $cover.StartPosition   = "Manual"
    $cover.Bounds = New-Object Drawing.Rectangle ($r.l - 5), ($r.t - 5), ($r.r - $r.l + 10), ($r.b - $r.t + 10)
    $cover.Show()
    $cover.Activate()
    [Windows.Forms.Application]::DoEvents()
    Start-Sleep -Milliseconds 400
    $hwnd    = Find-AppWindow
    $covered = [Native]::IsAbove($cover.Handle, $hwnd)
    [void][Native]::PostMessage($hwnd, $WM_TRAYICON, [IntPtr]1, [IntPtr]$WM_LBUTTONUP)
    Start-Sleep -Milliseconds 500
    [Windows.Forms.Application]::DoEvents()
    $raised = [Native]::IsAbove($hwnd, $cover.Handle)
    $active = [Native]::IsActive($hwnd)
    Test-Case "GUI-5" ($covered -and $raised -and -not $active) "覆われた=$covered 前に出た=$raised アクティブ化=$active"
    $cover.Close()

    # GUI-7
    $items = [ordered]@{ Topmost = 102; AlertToast = 105; FullscreenMute = 107; Compact = 108; TopProcess = 109
                         ClaudeResetNotify = 117; Visible_Memory = 112; Visible_Disk_C = 202; AlwaysAlert_CPU = 120 }
    foreach ($name in $items.Keys) { Select-Menu $items[$name] }
    $stored = @{}
    foreach ($name in $items.Keys) { $stored[$name] = Get-Setting $name }
    $h0 = (Get-ClientSize).b
    [void](Start-App)
    Start-Sleep 1
    $h1   = (Get-ClientSize).b
    $kept = @($items.Keys | Where-Object { $null -eq $stored[$_] -or (Get-Setting $_) -ne $stored[$_] }).Count -eq 0
    foreach ($name in $items.Keys) { Select-Menu $items[$name] }
    $loaded = @($items.Keys | Where-Object { (Get-Setting $_) -eq $stored[$_] }).Count -eq 0
    Test-Case "GUI-7" ($kept -and $loaded -and $h0 -eq $h1) "保存=$kept 読み込み=$loaded 高さ=$h0/$h1"

    # GUI-2
    $proc = Get-Process -Id (Get-AppPid)
    Select-Menu $ID_EXIT
    $exited = $proc.WaitForExit(20000)
    Test-Case "GUI-2" ($exited -and (Find-AppWindow) -eq [IntPtr]::Zero) "プロセスの終了=$exited（トレイアイコンは対象外）"

    # GUI-3
    Set-LocalConfig "window" "x = 99999"
    [void](Start-App)
    $r    = Get-WindowBounds
    $work = [Windows.Forms.Screen]::FromHandle((Find-AppWindow)).WorkingArea
    $ok   = $r.l -ge $work.Left - 8 -and $r.t -ge $work.Top -and $r.r -le $work.Right + 8 -and $r.b -le $work.Bottom + 8
    Test-Case "GUI-3" $ok "位置=$($r.l),$($r.t),$($r.r),$($r.b) 作業領域=$work"

    # GUI-13
    # 見えないデスクトップでは OS が全画面表示中と同じ状態を返すため、抑制を切って確かめる
    if ((Get-Setting "FullscreenMute") -ne 0) { Select-Menu $ID_FULLSCREEN }
    $quiet = Get-AlertPeak 100
    $loud  = Get-AlertPeak 1
    $detail = "起動の $MEM_ALERT_FROM 秒後から $MEM_ALERT_TO 秒後までの最大音量：閾値 100%=$quiet 閾値 1%=$loud（赤表示と Toast 通知は対象外）"
    Test-Case "GUI-13" ($quiet -le $SILENCE -and $loud -gt $SILENCE) $detail
    Test-Case "COMPLETED" $true "最後の項目まで実行"
}
catch {
    Test-Case "SCRIPT" $false "$_ $($_.InvocationInfo.PositionMessage)"
}
finally {
    $hwnd = Find-AppWindow
    if ($hwnd -ne [IntPtr]::Zero) {
        $proc = Get-Process -Id (Get-AppPid)
        [void][Native]::PostMessage($hwnd, $WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero)
        [void]$proc.WaitForExit(90000)
    }
}
