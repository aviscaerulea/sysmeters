// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#include "window.hpp"
#include "logger.hpp"
#include "resource.h"
#include "config.hpp"
#include "metrics.hpp"
#include "renderer.hpp"
#include "alert.hpp"
#include "collector_cpu.hpp"
#include "collector_gpu.hpp"
#include "collector_mem.hpp"
#include "collector_disk.hpp"
#include "collector_net.hpp"
#include "collector_topproc.hpp"
#include "collector_claude.hpp"
#include "collector_ip.hpp"
#include "update_check.hpp"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "dwmapi.lib")
#include <filesystem>
#include <thread>
#include <cmath>
#include <cstring>
namespace fs = std::filesystem;

#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif

// GitHub リポジトリ URL
static constexpr LPCWSTR GITHUB_URL = L"https://github.com/aviscaerulea/sysmeters";
// GitHub リリース一覧 URL（新版が存在するときにバージョン項目から開く）
static constexpr LPCWSTR GITHUB_RELEASES_URL = L"https://github.com/aviscaerulea/sysmeters/releases";

static constexpr int TIMER_CPU        = 1;  // CPU/GPU タイマー ID（0.9 秒）
static constexpr int TIMER_FAST       = 2;  // 高速タイマー ID（Disk/Net）
static constexpr int TIMER_SLOW       = 3;  // 低速タイマー ID（RAM/VRAM、2 秒）
static constexpr int TIMER_CLAUDE     = 4;  // Claude 専用タイマー ID（5h/7d 更新）
static constexpr int TIMER_DISK_SPACE = 5;  // Disk 空き容量タイマー ID（5 秒更新）
static constexpr int TIMER_SMART      = 6;  // NVMe S.M.A.R.T. タイマー ID（1 時間更新）
static constexpr int TIMER_IP         = 7;  // グローバル IP タイマー ID（5 分更新）
static constexpr int TIMER_ANIM       = 8;  // アニメーションタイマー ID（コアバー補間）
static constexpr int TIMER_PRIORITY   = 9;  // プロセス優先度制御タイマー ID
static constexpr int TIMER_CPU_MS         = 900;        // 0.9 秒
static constexpr int TIMER_FAST_MS        = 1000;      // 1.0 秒
static constexpr int TIMER_SLOW_MS        = 2000;      // 2.0 秒
static constexpr int TIMER_CLAUDE_MS      = 60000;     // 60 秒
static constexpr int TIMER_DISK_SPACE_MS  = 5000;      // 5 秒
static constexpr int TIMER_SMART_MS       = 3600000;   // 1 時間
static constexpr int TIMER_IP_MS          = 300000;    // 5 分
static constexpr int TIMER_ANIM_MS        = 33;        // ≒ 30fps
static constexpr int MIN_CLIENT_H = 80;   // コンテンツ高さの最低値（px、OS 行 + ドラッグ余白のみ確保）

// ウィンドウスタイル定数
static constexpr DWORD WND_STYLE    = WS_CAPTION | WS_SYSMENU;
static constexpr DWORD WND_EX_STYLE = WS_EX_TOOLWINDOW;

// DWM 属性 ID（Windows 11 Build 22000 以降。古い SDK でも定義されるようガード）
static constexpr DWORD DWMWA_USE_IMMERSIVE_DARK_MODE_ = 20;
static constexpr DWORD DWMWA_BORDER_COLOR_            = 34;
static constexpr DWORD DWMWA_CAPTION_COLOR_           = 35;

// 0xRRGGBB → COLORREF（0x00BBGGRR）変換
static COLORREF rgb_to_colorref(uint32_t rgb) {
    return ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
}

static AppWindow* g_window = nullptr;

bool AppWindow::create(HINSTANCE hinstance, const AppConfig& cfg) {
    hinst_ = hinstance;
    g_window = this;

    // データ構造をヒープに確保
    cfg_      = new AppConfig(cfg);
    metrics_  = new AllMetrics{};
    renderer_ = new Renderer();
    col_cpu_  = new CpuCollector();
    col_gpu_  = new GpuCollector();
    col_mem_  = new MemCollector();
    col_disk_ = new DiskCollector();
    col_net_  = new NetCollector();
    col_topproc_ = new TopProcCollector();
    col_claude_main_ = new ClaudeCollector();
    if (cfg_->claude_sub.enable) col_claude_sub_ = new ClaudeCollector();
    col_ip_     = new IpCollector();

    // 固定ドライブの列挙（起動時 1 回のみ、ホットプラグ非対応）。
    // 以後 metrics_->disks の resize は禁止（DiskCollector が同数・同順を前提に添字で対応付けるため）
    std::vector<char> disk_drives = DiskCollector::enumerate_fixed_drives(kMaxDiskDrives);
    metrics_->disks.resize(disk_drives.size());
    for (size_t i = 0; i < disk_drives.size(); ++i) metrics_->disks[i].drive = disk_drives[i];

    // ウィンドウクラス登録
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hinstance;
    wc.lpszClassName = L"SystemMetersWnd";
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    if (!RegisterClassExW(&wc)) {
        destroy();
        return false;
    }

    // コンパクト表示設定をレジストリから復元し、初期ウィンドウ幅の算出前に renderer へ反映する
    compact_ = load_compact();
    renderer_->set_compact(compact_);
    // トッププロセス表示は初回一括取得より前に確定させる必要があるため、
    // 他のレジストリ設定より先行してここで読む（収集を行うか否かを決めるフラグのため）
    top_proc_ = load_top_proc();

    // 初期クライアントサイズ（スケール適用幅 × 880）からウィンドウ全体サイズを計算
    //（高さ 880 は論理値のままだが、ShowWindow 前の apply_window_height で物理値に補正される）
    RECT adj = {0, 0, client_width(), 880};
    AdjustWindowRectEx(&adj, WND_STYLE, FALSE, WND_EX_STYLE);

    // ウィンドウ作成（標準タイトルバー＋閉じるボタン、タスクバー非表示）
    // 最前面は生成時スタイルでは指定せず、create() 末尾の load_topmost() がレジストリ設定から適用する
    hwnd_ = CreateWindowExW(
        WND_EX_STYLE,
        L"SystemMetersWnd", L"sysmeters",
        WND_STYLE,
        cfg_->win_x, cfg_->win_y,
        adj.right - adj.left, adj.bottom - adj.top,
        nullptr, nullptr, hinstance, nullptr);

    if (!hwnd_) {
        destroy();
        return false;
    }

    // タイトルバーをダークモードに設定
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE_, &dark, sizeof(dark));

    // タイトルバー・ウィンドウ枠の色を固定（フォーカス/非フォーカスで色が変わらない）
    COLORREF cr = rgb_to_colorref(cfg_->col_border);
    DwmSetWindowAttribute(hwnd_, DWMWA_CAPTION_COLOR_, &cr, sizeof(cr));
    DwmSetWindowAttribute(hwnd_, DWMWA_BORDER_COLOR_,  &cr, sizeof(cr));

    // 描画エンジン初期化
    if (!renderer_->init(hwnd_, *cfg_)) {
        destroy();
        return false;
    }

    // コレクタ初期化
    col_cpu_->init();
    col_gpu_->init();
    col_mem_->init();
    col_disk_->init(disk_drives);
    col_net_->init();
    // Claude メイン：account_index=0、config_dir 空（~/.claude 既定）
    col_claude_main_->init(hwnd_, 0, L"", "",
                           cfg_->claude_usage_interval_sec,
                           cfg_->claude_main.nudge_enable, cfg_->claude_nudge_cmd);
    // メインの account_label を反映（[claude] name、キー省略時は "Claude"、TOML 不在時は構造体デフォルト "Main"）
    wcsncpy_s(metrics_->claude_main.account_label, cfg_->claude_main.name.c_str(), _TRUNCATE);
    metrics_->claude_main.account_enabled = true;

    // Claude サブ：enable=true 時のみ。
    // nudge_cmd は両アカウント共通で渡し、サブの config_dir はコレクタ側で
    // CLAUDE_CONFIG_DIR 環境変数として子プロセスにのみ設定する。
    // （Claude CLI に --config-dir オプションは存在せず、設定ディレクトリの上書きは環境変数経由のみ）
    if (col_claude_sub_) {
        col_claude_sub_->init(hwnd_, 1, cfg_->claude_sub.config_dir, "-sub",
                              cfg_->claude_usage_interval_sec,
                              cfg_->claude_sub.nudge_enable, cfg_->claude_nudge_cmd);
        wcsncpy_s(metrics_->claude_sub.account_label, cfg_->claude_sub.name.c_str(), _TRUNCATE);
        metrics_->claude_sub.account_enabled = true;
    }
    col_ip_->init(hwnd_);

    // 警告音マネージャ初期化
    alert_ = new AlertManager();
    alert_->init(*cfg_, disk_drives);

    // Explorer 再起動によるタスクバー再生成通知を登録
    WM_TASKBAR_CREATED_ = RegisterWindowMessageW(L"TaskbarCreated");
    // 管理者権限で起動すると、通常権限の Explorer が送るこの通知を OS（UIPI）が遮断するため許可する
    if (WM_TASKBAR_CREATED_)
        ChangeWindowMessageFilterEx(hwnd_, WM_TASKBAR_CREATED_, MSGFLT_ALLOW, nullptr);

    // タスクトレイアイコン追加
    add_tray_icon();

    // タイマー開始
    SetTimer(hwnd_, TIMER_CPU,        TIMER_CPU_MS,        nullptr);
    SetTimer(hwnd_, TIMER_FAST,       TIMER_FAST_MS,       nullptr);
    SetTimer(hwnd_, TIMER_SLOW,       TIMER_SLOW_MS,       nullptr);
    SetTimer(hwnd_, TIMER_CLAUDE,     TIMER_CLAUDE_MS,     nullptr);
    SetTimer(hwnd_, TIMER_DISK_SPACE, TIMER_DISK_SPACE_MS, nullptr);
    SetTimer(hwnd_, TIMER_SMART,      TIMER_SMART_MS,      nullptr);
    SetTimer(hwnd_, TIMER_IP,         TIMER_IP_MS,         nullptr);
    SetTimer(hwnd_, TIMER_ANIM,       TIMER_ANIM_MS,       nullptr);

    // プロセス優先度制御（設定が有効な場合のみタイマーを立てる）
    if (cfg_->priority_control_enable) {
        SetTimer(hwnd_, TIMER_PRIORITY,
                 static_cast<UINT>(cfg_->priority_check_interval_sec * 1000), nullptr);
    }

    // OS ラベル初期取得（以後 1 時間ごとに update_os_label で再取得）
    update_os_label();

    // 初回描画（全メトリクスを一括取得）
    metrics_->os.uptime_ms = GetTickCount64();
    col_cpu_->update(metrics_->cpu);
    col_gpu_->update_gpu(metrics_->gpu);
    col_gpu_->update_vram(metrics_->vram);
    // 初回は差分の基準を取るだけで値は出ない。CPU は最初の TIMER_CPU で確定し、
    // GPU は 3 tick に 1 回の収集と初回サンプルの破棄により 5 回目の TIMER_CPU で確定する
    col_topproc_->update(metrics_->cpu, metrics_->gpu, top_proc_);
    col_mem_->update(metrics_->mem);
    col_disk_->update(metrics_->disks);
    col_disk_->update_space(metrics_->disks);
    col_disk_->update_smart(metrics_->disks);
    col_net_->update(metrics_->net);
    // セッション数を 1 回でメイン/サブに分けて取得し、両 metrics に書く
    {
        const std::wstring& sub_dir = col_claude_sub_ ? cfg_->claude_sub.config_dir : std::wstring();
        ClaudeSessionCount sc = count_claude_sessions_split(sub_dir);
        metrics_->claude_main.session_count = sc.main_count;
        metrics_->claude_sub.session_count  = sc.sub_count;
    }
    // 取得の完了を待つ間も表示できるよう、init() が復元した前回値を先に反映する
    on_claude_done(0);
    on_claude_done(1);
    col_claude_main_->update(metrics_->claude_main);
    if (col_claude_sub_) col_claude_sub_->update(metrics_->claude_sub);
    col_ip_->update();

    topmost_        = load_topmost();
    apply_topmost();
    toast_alert_    = load_toast_alert();
    fullscreen_mute_ = load_fullscreen_mute();
    reset_notify_    = load_reset_notify();
    load_always_alert();
    load_visibility();

    // load_visibility() で vis_ を確定させてから縦幅を計算し直す。
    // preferred_height() の初期値 880 は「全セクション表示」相当のため、非表示設定で再起動すると
    // 初回 WM_TIMER までの約 0.9 秒間、下部空白付きの誤サイズウィンドウが表示される。
    // トグル経路（IDM_VIS_*）と同じく compute_preferred_height + apply_window_height で先行リサイズする
    apply_window_height(renderer_->compute_preferred_height(*metrics_, vis_));
    move_onto_monitor();
    InvalidateRect(hwnd_, nullptr, FALSE);

    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd_);

    // 優先度の初回判定。表示前のウィンドウは完全隠蔽と判定され優先度が下がるため、表示後に行う
    if (cfg_->priority_control_enable) {
        current_priority_class_ = GetPriorityClass(GetCurrentProcess());
        update_process_priority();
    }

    // GitHub の更新チェックを開始（設定有効時のみ、別スレッドで非同期実行）
    start_update_check();

    return true;
}

// OS バージョンラベルの再取得
// レジストリから ProductName / DisplayVersion / CurrentBuildNumber を読み取って os_label を更新する。
// Windows Update 後のバージョン変更を反映するため、TIMER_SMART（1 時間）で定期実行する。
void AppWindow::update_os_label() {
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
            0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t prod[128] = {}, disp[16] = {}, build[8] = {};
        DWORD siz;
        // 各値とも切り捨て時・NUL 終端なし格納時に備えて末尾 NUL を強制する
        siz = sizeof(prod);
        RegQueryValueExW(key, L"ProductName", nullptr, nullptr, reinterpret_cast<BYTE*>(prod), &siz);
        prod[_countof(prod) - 1] = L'\0';
        siz = sizeof(disp);
        RegQueryValueExW(key, L"DisplayVersion", nullptr, nullptr, reinterpret_cast<BYTE*>(disp), &siz);
        disp[_countof(disp) - 1] = L'\0';
        siz = sizeof(build);
        RegQueryValueExW(key, L"CurrentBuildNumber", nullptr, nullptr, reinterpret_cast<BYTE*>(build), &siz);
        build[_countof(build) - 1] = L'\0';

        // ProductName が Windows 11 でも "Windows 10" を返す MS 既知仕様の補正
        // ビルド番号 22000 以降は Windows 11
        if (_wtoi(build) >= 22000) {
            wchar_t* p = wcsstr(prod, L"Windows 10");
            if (p) p[9] = L'1';
        }

        // 入力合計は os_label（64 文字）を超え得るため、あふれ時は切り詰める（swprintf_s は abort する）
        _snwprintf_s(metrics_->os.os_label, _TRUNCATE, L"%s (%s %s)", prod, disp, build);
        RegCloseKey(key);
    }
}

// タイマー経路用の薄いラッパ
//
// renderer の preferred_height は paint() 末尾で確定するため、
// WM_TIMER 駆動でレイアウト変化を後追いする経路として使う。
void AppWindow::update_window_size() {
    apply_window_height(renderer_->preferred_height());
}

// 現在の描画スケールを反映した物理クライアント幅
//
// 通常時は cfg の win_width そのまま、コンパクト時は ceil(win_width × COMPACT_SCALE)。
// 切り上げは右端の描画クリップ防止のため
int AppWindow::client_width() const {
    return static_cast<int>(std::ceil(cfg_->win_width * renderer_->scale()));
}

// 矩形と交わる全モニタのうち、作業領域の高さの最大値を求める（交わるモニタがなければ 0）
static int max_work_height(const RECT& area) {
    int max_h = 0;
    EnumDisplayMonitors(nullptr, &area, [](HMONITOR hmon, HDC, LPRECT, LPARAM param) -> BOOL {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            int& highest = *reinterpret_cast<int*>(param);
            highest = max(highest, static_cast<int>(mi.rcWork.bottom - mi.rcWork.top));
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&max_h));
    return max_h;
}

// 指定の client 領域高さでウィンドウをリサイズする
//
// target_client_h は物理 px。（renderer 側で scale 適用済み）
// MIN_CLIENT_H とモニタ作業領域でクランプする（描画ターゲットのリサイズは WM_SIZE ハンドラが行う）。
// 要求値の前回値は覚えず、毎回ウィンドウの実サイズと比べる（OS がサイズを変えても次の周期で直るように）。
// MIN_CLIENT_H はドラッグ可能領域の確保が目的の物理値のためスケールしない。
void AppWindow::apply_window_height(int target_client_h) {
    // 最小化中の GetWindowRect は最小化位置の矩形を返し、比較できない。復元後の周期で適用する
    if (IsIconic(hwnd_)) return;
    int client_h = max(target_client_h, MIN_CLIENT_H);

    RECT adj = {0, 0, client_width(), client_h};
    AdjustWindowRectEx(&adj, WND_STYLE, FALSE, WND_EX_STYLE);
    int full_h = adj.bottom - adj.top;

    RECT rc;
    GetWindowRect(hwnd_, &rc);

    // ウィンドウが載るモニタの作業領域でクランプする（マルチモニタ対応）。
    // 高さの違うモニタを上下にまたぐときは、低い方に合わせると載っている高いモニタに余地があるのに
    // 下端が欠けるため、高い方に合わせる。
    // モニタは現在の実サイズでなく、クランプ前の要求サイズで選ぶ。実サイズで選ぶと、クランプの結果が
    // 次の選択を変え、周期ごとに高さが往復する。
    // 横は中心線だけで見る。全幅で見ると、隣の高いモニタへ端が数 px かかっただけで上限が変わる
    const int  full_w = adj.right - adj.left;
    const int  center_x = rc.left + full_w / 2;
    const RECT center_line = {center_x, rc.top, center_x + 1, rc.top + full_h};
    int max_h = max_work_height(center_line);
    if (max_h == 0) {
        // 中心線がどのモニタにも載らないとき（画面の左右の端へ半分以上はみ出した位置など）
        const RECT want = {rc.left, rc.top, rc.left + full_w, rc.top + full_h};
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(MonitorFromRect(&want, MONITOR_DEFAULTTONEAREST), &mi))
            max_h = mi.rcWork.bottom - mi.rcWork.top;
    }
    if (max_h > 0 && full_h > max_h) full_h = max_h;

    // コンパクト切替では高さが MIN_CLIENT_H クランプで一致し得るため、幅の差分も見る
    if ((rc.bottom - rc.top) != full_h || (rc.right - rc.left) != full_w) {
        // 描画ターゲットのリサイズは SetWindowPos が同期送出する WM_SIZE ハンドラに任せる。
        // ここで明示 resize すると、モニタ作業領域クランプで実クライアント高が要求値
        // （client_h）より縮んだとき、WM_SIZE の正しいサイズをクランプ前の値で上書きして
        // 実クライアントとずれ、下端が切れる
        SetWindowPos(hwnd_, nullptr, 0, 0, full_w, full_h,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

// どのモニタにも載っていないウィンドウを、最寄りモニタの作業領域へ寄せる
//
// モニタの構成変更や設定の誤りで [window] x / y が画面外を指すと、起動してもウィンドウが見えない。
// 一部でも載っていれば、利用者が選んだ位置として動かさない。
void AppWindow::move_onto_monitor() {
    RECT rc;
    GetWindowRect(hwnd_, &rc);
    if (MonitorFromRect(&rc, MONITOR_DEFAULTTONULL)) return;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST), &mi)) return;

    // 作業領域より大きいウィンドウは、タイトルバーをつかめるよう左上を優先して収める
    const int x = max(mi.rcWork.left, min(rc.left, mi.rcWork.right  - (rc.right  - rc.left)));
    const int y = max(mi.rcWork.top,  min(rc.top,  mi.rcWork.bottom - (rc.bottom - rc.top)));
    SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void AppWindow::on_claude_done(int account_index) {
    // WM_DESTROY 後に遅延到着した場合の二重防御
    if (account_index == 0) {
        if (!col_claude_main_) return;
        if (alert_) check_claude_reset_notify();  // 反映前に判定する理由は関数のコメントを参照
        col_claude_main_->apply_result(metrics_->claude_main, cfg_->claude_delta_window_min,
                                       cfg_->claude_delta_window_7d_min);
    }
    else if (account_index == 1) {
        if (!col_claude_sub_) return;
        if (alert_) check_claude_reset_notify();
        col_claude_sub_->apply_result(metrics_->claude_sub, cfg_->claude_delta_window_min,
                                      cfg_->claude_delta_window_7d_min);
    }
    else {
        return;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::add_tray_icon() {
    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = hwnd_;
    nid.uID              = IDI_TRAY_ICON;
    nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon            = LoadIcon(hinst_, MAKEINTRESOURCE(IDI_APP_ICON));
    wcscpy_s(nid.szTip, L"sysmeters");
    Shell_NotifyIconW(NIM_ADD, &nid);
}

void AppWindow::remove_tray_icon() {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = hwnd_;
    nid.uID    = IDI_TRAY_ICON;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

// 発火した項目のビットマスクからバルーン（Toast）通知を表示する
//
// fired_mask の各ビットが AlertManager::Id に対応する。
// 警告音（alert.wav）が有効なときは Toast の OS 標準通知音を消す（NIIF_NOSOUND）。
// 警告音は同じ判定周期で AlertManager::check が鳴らすため、標準音を残すと二重に鳴る。
// 警告音が無効（alert_sound = false）のときは、標準音を唯一の音として残す。
// 1 件発火：Toast の 3 行表示領域の真ん中（2 行目）に配置するため前後に改行を挿入する。
// 2〜3 件：上から順に詰めて表示する。
// 4 件以上：上 2 行を項目名、3 行目を「ほか N 件」に集約する。
void AppWindow::show_balloon(uint32_t fired_mask) {
    NOTIFYICONDATAW nid{};
    nid.cbSize      = sizeof(nid);
    nid.hWnd        = hwnd_;
    nid.uID         = IDI_TRAY_ICON;
    nid.uFlags      = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING | (cfg_->alert_sound ? NIIF_NOSOUND : 0);

    const wchar_t* labels[AlertManager::COUNT_] = {};
    int n = 0;
    for (int i = 0; i < AlertManager::COUNT_; i++) {
        if (!(fired_mask & (1u << i))) continue;
        labels[n++] = alert_->label(static_cast<AlertManager::Id>(i));
    }
    if (n == 0) return;

    // ラベル最大長は AlertManager::label の最長文字列（Claude Main 上位モデル 7d レートリミット）で 28 wchar、
    // 本文は最大 3 行のため全角スペースと改行込みで 90 wchar 程度と szInfo 容量（256 wchar）に十分収まる
    // ※ Win11 新通知 UI（XAML）では szInfo 先頭の改行がトリムされる OS バージョンがある
    const size_t cap  = std::size(nid.szInfo);
    // 表示行数の調整：4 件以上は先頭 2 件 + 「ほか N 件」にまとめる
    const int    show = (n <= 3) ? n : 2;
    size_t       off  = 0;
    // 1 件のみのときは Toast 3 行領域の中央（2 行目）に寄せるため先頭に空行を入れる
    if (n == 1) {
        int r = swprintf_s(nid.szInfo, cap, L"\n");
        if (r > 0) off += static_cast<size_t>(r);
    }
    // 項目テキスト書き込み（need_lf：次の行または「ほか」テキストへの改行が必要なとき true）
    for (int i = 0; i < show; i++) {
        if (off >= cap) break;
        const bool need_lf = (i + 1 < show) || (n > 3) || (n == 1);
        int r = swprintf_s(nid.szInfo + off, cap - off, L"　%s%s", labels[i], need_lf ? L"\n" : L"");
        if (r > 0) off += static_cast<size_t>(r);
    }
    // 件数ヘッダ：4 件以上のとき省略分を追記
    if (n > 3 && off < cap)
        swprintf_s(nid.szInfo + off, cap - off, L"　ほか %d 件", n - 2);

    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// 指定タイトル・本文で情報レベルの Toast 通知を表示する
//
// mute_default_sound が true のとき、Toast の OS 標準通知音を消す（NIIF_NOSOUND）。
// 呼び出し側が別途専用の通知音を再生し、二重再生を避けたい場合に使う
// （閾値警告 Toast の show_balloon と同じ方式。既定 false は更新確認 Toast 用）。
// 発行できたら true を返す
bool AppWindow::show_notify(const wchar_t* title, const wchar_t* body, bool mute_default_sound) {
    NOTIFYICONDATAW nid{};
    nid.cbSize      = sizeof(nid);
    nid.hWnd        = hwnd_;
    nid.uID         = IDI_TRAY_ICON;
    nid.uFlags      = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | (mute_default_sound ? NIIF_NOSOUND : 0);
    wcsncpy_s(nid.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(nid.szInfo,      body,  _TRUNCATE);
    return Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
}

// GitHub リリースチェックを別スレッドで開始する
//
// 設定無効時は何もしない。取得はバックグラウンドスレッドで行い、新版があれば WM_UPDATE_DONE を post する。
// スレッドは update_thread_ に保持し、destroy() で join する。
// 取得失敗・新版なしの場合は何も通知しない（UI は通常表示のまま）。
void AppWindow::start_update_check() {
    if (!cfg_->update_check_enabled) return;

    HWND hwnd = hwnd_;
    // APP_VERSION を 1 度だけ評価してから範囲を作る
    // 同一行に 2 回展開すると、文字列プーリング無効のデバッグビルドでは
    // 2 つのリテラルが別アドレスに置かれ、不正なポインタ範囲で異常終了する
    const char* ver = APP_VERSION;
    std::wstring current(ver, ver + std::strlen(ver));
    update_thread_ = std::thread([hwnd, current]() {
        UpdateResult r = check_for_updates(current);
        if (!r.available) return;
        // 最新 tag を heap に載せて UI スレッドへ引き渡す（受信側が delete する）
        // PostMessage 失敗時（キューフル等）はポインタをここで解放する
        auto* tag_ptr = new std::wstring(r.latest_tag);
        if (!PostMessage(hwnd, WM_UPDATE_DONE, 0, reinterpret_cast<LPARAM>(tag_ptr)))
            delete tag_ptr;
    });
}

void AppWindow::show_context_menu() {
    // メニュー最上部に「アプリ名 vX.Y.Z」を表示（新版があれば「→ v新版」を併記）
    wchar_t label[96];
    if (update_available_)
        // tag は GitHub 由来で長さ無制限のため、あふれ時は切り詰める（swprintf_s は abort する）
        _snwprintf_s(label, _TRUNCATE, L"sysmeters v%hs → %ls", APP_VERSION, update_latest_tag_.c_str());
    else
        swprintf_s(label, L"sysmeters v%hs", APP_VERSION);

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_GITHUB, label);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (topmost_ ? MF_CHECKED : MF_UNCHECKED),
                IDM_TOPMOST, L"常に最前面に表示");
    AppendMenuW(menu, MF_STRING | (compact_ ? MF_CHECKED : MF_UNCHECKED),
                IDM_COMPACT, L"コンパクト表示");
    AppendMenuW(menu, MF_STRING | (top_proc_ ? MF_CHECKED : MF_UNCHECKED),
                IDM_TOP_PROC, L"トッププロセス表示");
    AppendMenuW(menu, MF_STRING | (toast_alert_ ? MF_CHECKED : MF_UNCHECKED),
                IDM_ALERT_TOAST, L"Toast 通知");
    AppendMenuW(menu, MF_STRING | (reset_notify_ ? MF_CHECKED : MF_UNCHECKED),
                IDM_RESET_NOTIFY, L"5h リセット通知");
    AppendMenuW(menu, MF_STRING | (fullscreen_mute_ ? MF_CHECKED : MF_UNCHECKED),
                IDM_FULLSCREEN_MUTE, L"フルスクリーン時は通知しない");
    // 常に警告通知を有効にするサブメニュー（フルスクリーン抑制の例外項目）
    // 抑制機能自体が OFF の間は効果を持たないため、ドライブ別トグルと同様に MF_GRAYED で無効表示する
    {
        HMENU aa_menu = CreatePopupMenu();
        const UINT gray = fullscreen_mute_ ? 0 : MF_GRAYED;
        AppendMenuW(aa_menu, MF_STRING | gray | (always_alert_cpu_       ? MF_CHECKED : 0),
                    IDM_ALWAYS_ALERT_CPU,       L"CPU 使用率");
        AppendMenuW(aa_menu, MF_STRING | gray | (always_alert_temp_cpu_  ? MF_CHECKED : 0),
                    IDM_ALWAYS_ALERT_TEMP_CPU,  L"CPU 温度");
        AppendMenuW(aa_menu, MF_STRING | gray | (always_alert_gpu_       ? MF_CHECKED : 0),
                    IDM_ALWAYS_ALERT_GPU,       L"GPU 使用率");
        AppendMenuW(aa_menu, MF_STRING | gray | (always_alert_temp_gpu_  ? MF_CHECKED : 0),
                    IDM_ALWAYS_ALERT_TEMP_GPU,  L"GPU 温度");
        AppendMenuW(aa_menu, MF_STRING | gray | (always_alert_temp_disk_ ? MF_CHECKED : 0),
                    IDM_ALWAYS_ALERT_TEMP_DISK, L"ディスク温度");
        AppendMenuW(menu, MF_POPUP | MF_STRING, reinterpret_cast<UINT_PTR>(aa_menu),
                    L"常に警告通知を有効にする");
    }
    AppendMenuW(menu, MF_STRING | (is_startup_registered() ? MF_CHECKED : MF_UNCHECKED),
                IDM_STARTUP, L"スタートアップ登録");

    // 表示項目サブメニュー（カテゴリ単位の表示/非表示）
    HMENU view_menu = CreatePopupMenu();
    AppendMenuW(view_menu, MF_STRING | (vis_.cpu    ? MF_CHECKED : 0), IDM_VIS_CPU,    L"CPU");
    AppendMenuW(view_menu, MF_STRING | (vis_.gpu    ? MF_CHECKED : 0), IDM_VIS_GPU,    L"GPU / VRAM");
    AppendMenuW(view_menu, MF_STRING | (vis_.mem    ? MF_CHECKED : 0), IDM_VIS_MEM,    L"Memory");
    AppendMenuW(view_menu, MF_STRING | (vis_.disk   ? MF_CHECKED : 0), IDM_VIS_DISK,   L"Disk");
    // ドライブ別トグル（Disk 直後にフラット配置）。Disk 全体 OFF 時はグレーアウトする。
    // 表示のみを制御し、収集と警告（空き容量・NVMe 温度）は全検出ドライブで継続する
    for (const auto& dm : metrics_->disks) {
        wchar_t lbl[16];
        swprintf_s(lbl, L"    Disk %c:", static_cast<wchar_t>(dm.drive));
        UINT flags = MF_STRING | (vis_.disk_drive[dm.drive - 'A'] ? MF_CHECKED : 0);
        if (!vis_.disk) flags |= MF_GRAYED;
        AppendMenuW(view_menu, flags, IDM_VIS_DISK_DRIVE_BASE + (dm.drive - 'A'), lbl);
    }
    AppendMenuW(view_menu, MF_STRING | (vis_.net    ? MF_CHECKED : 0), IDM_VIS_NET,    L"Network");
    // Claude メイン/サブの表示トグル。サブはアカウント未構成時 MF_GRAYED で設定誘導する
    {
        wchar_t main_lbl[64], sub_lbl[64];
        _snwprintf_s(main_lbl, _TRUNCATE, L"Claude (%s)", cfg_->claude_main.name.c_str());
        _snwprintf_s(sub_lbl,  _TRUNCATE, L"Claude (%s)", cfg_->claude_sub.name.c_str());
        AppendMenuW(view_menu, MF_STRING | (vis_.claude_main ? MF_CHECKED : 0),
                    IDM_VIS_CLAUDE_MAIN, main_lbl);
        UINT sub_flags = MF_STRING | (vis_.claude_sub ? MF_CHECKED : 0);
        if (!cfg_->claude_sub.enable) sub_flags |= MF_GRAYED;
        AppendMenuW(view_menu, sub_flags, IDM_VIS_CLAUDE_SUB, sub_lbl);
    }
    AppendMenuW(menu, MF_POPUP | MF_STRING, reinterpret_cast<UINT_PTR>(view_menu), L"表示項目");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_CONFIG, L"設定ファイル");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_LOG, L"ログファイル");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"終了");

    POINT pt;
    GetCursorPos(&pt);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    // 通知領域メニューが閉じない既知の不具合の回避策（KB135788、SetForegroundWindow と対）
    PostMessage(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

// ファイル、ディレクトリ、URL を既定アプリで開く
//
// 起動したアプリは自プロセスの低い優先度を引き継ぐ（CreateProcess の仕様）ため、開く間だけ NORMAL へ戻す。
// SEE_MASK_NOASYNC がないと、起動が終わる前に制御が戻り、優先度を下げ直した後にアプリが起動し得る。
// ShellExecuteExW の中でも WM_TIMER が配送されるため、開く間は優先度の定期判定を止める
void AppWindow::open_external(const wchar_t* target) {
    const DWORD saved = current_priority_class_;
    const bool was_opening = opening_external_;
    opening_external_ = true;
    restore_process_priority();

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask  = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = target;
    info.nShow  = SW_SHOW;
    ShellExecuteExW(&info);
    opening_external_ = was_opening;

    if (saved != current_priority_class_ && SetPriorityClass(GetCurrentProcess(), saved))
        current_priority_class_ = saved;
}

void AppWindow::open_config_file() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(hinst_, exe, MAX_PATH);
    auto path = fs::path(exe).parent_path() / L"sysmeters.toml";
    open_external(path.c_str());
}

// 当日のログファイルをエディタで開く
//
// log_get_dir() で解決済みのログディレクトリを取得し、
// 当日の sysmeters_YYYYMMDD.log を既定アプリで開く。
// ファイルが存在しない場合（まだ何も記録されていない等）はディレクトリを開く。
// 連結後のパスが MAX_PATH を超える場合も同様にディレクトリを開く（logger.cpp と同じ防御）。
void AppWindow::open_log_file() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t path[MAX_PATH];
    // パスが上限長を超えると swprintf_s は invalid parameter handler を起動してプロセスを落とす。
    // log_get_dir() は [log] dir の指定次第で 259 文字まで伸びるため、切り捨て検知型で連結し、
    // 溢れた場合は切り捨てたパスを評価せずディレクトリを開く方へ倒す（logger.cpp の open_or_rotate と同じ方針）
    if (_snwprintf_s(path, _TRUNCATE, L"%s\\sysmeters_%04d%02d%02d.log",
                     log_get_dir(), st.wYear, st.wMonth, st.wDay) < 0) {
        open_external(log_get_dir());
        return;
    }

    // ファイルが存在しない場合はディレクトリを開く
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        open_external(log_get_dir());
        return;
    }

    open_external(path);
}

// レジストリキー定数
static constexpr LPCWSTR REG_KEY         = L"Software\\sysmeters";  // HKCU 以下のキーパス
static constexpr LPCWSTR REG_TOPMOST     = L"Topmost";              // 最前面設定の値名（REG_DWORD、0 or 1）
static constexpr LPCWSTR REG_ALERT_TOAST    = L"AlertToast";         // Toast 通知設定の値名（REG_DWORD、0 or 1）
static constexpr LPCWSTR REG_FULLSCREEN_MUTE = L"FullscreenMute";  // フルスクリーン抑制設定の値名（REG_DWORD、0 or 1）
static constexpr LPCWSTR REG_COMPACT         = L"Compact";          // コンパクト表示設定の値名（REG_DWORD、0 or 1）
static constexpr LPCWSTR REG_TOP_PROC        = L"TopProcess";       // トッププロセス表示設定の値名（REG_DWORD、0 or 1）
static constexpr LPCWSTR REG_RESET_NOTIFY    = L"ClaudeResetNotify"; // 5h リセット通知の有効/無効の値名（REG_DWORD、0 or 1）
// 「常に警告通知を有効にする」（フルスクリーン抑制の例外項目）の値名（REG_DWORD、0 or 1）
static constexpr LPCWSTR REG_ALWAYS_ALERT_CPU       = L"AlwaysAlert_CPU";
static constexpr LPCWSTR REG_ALWAYS_ALERT_TEMP_CPU  = L"AlwaysAlert_TempCPU";
static constexpr LPCWSTR REG_ALWAYS_ALERT_GPU       = L"AlwaysAlert_GPU";
static constexpr LPCWSTR REG_ALWAYS_ALERT_TEMP_GPU  = L"AlwaysAlert_TempGPU";
static constexpr LPCWSTR REG_ALWAYS_ALERT_TEMP_DISK = L"AlwaysAlert_TempDisk";
// セクション表示フラグの値名（REG_DWORD、0 or 1）
static constexpr LPCWSTR REG_VIS_CPU     = L"Visible_CPU";
static constexpr LPCWSTR REG_VIS_GPU     = L"Visible_GPU";
static constexpr LPCWSTR REG_VIS_MEM     = L"Visible_Memory";
static constexpr LPCWSTR REG_VIS_DISK    = L"Visible_Disk";
static constexpr LPCWSTR REG_VIS_NET     = L"Visible_Network";
// 旧仕様（1 アカウント時代）の値名。マイグレーションのみで参照する
static constexpr LPCWSTR REG_VIS_CLAUDE_LEGACY = L"Visible_Claude";
static constexpr LPCWSTR REG_VIS_CLAUDE_MAIN   = L"Visible_Claude_Main";
static constexpr LPCWSTR REG_VIS_CLAUDE_SUB    = L"Visible_Claude_Sub";
// 更新通知済みバージョンの値名（REG_SZ）。同一版の Toast 通知を 1 回に抑えるために保持する
static constexpr LPCWSTR REG_NOTIFIED_VERSION = L"NotifiedUpdateVersion";

// HKCU\Software\sysmeters の DWORD 値を読む
//
// キーや値が存在しないか型が不正な場合は default_val を返す。
static DWORD load_reg_dword(LPCWSTR name, DWORD default_val) {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return default_val;

    DWORD val = default_val, size = sizeof(val), type = 0;
    LONG result = RegQueryValueExW(key, name, nullptr, &type,
                                   reinterpret_cast<BYTE*>(&val), &size);
    RegCloseKey(key);

    if (result != ERROR_SUCCESS || type != REG_DWORD) return default_val;
    return val;
}

// HKCU\Software\sysmeters に DWORD 値を書く
static void save_reg_dword(LPCWSTR name, DWORD value) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, nullptr,
                        0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;

    RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
}

// HKCU\Software\sysmeters の DWORD 値を bool として読む（0 以外を true）
static bool load_reg_bool(LPCWSTR name, bool default_val) {
    return load_reg_dword(name, default_val ? 1 : 0) != 0;
}

// HKCU\Software\sysmeters に DWORD 値（bool）を書く
static void save_reg_bool(LPCWSTR name, bool value) {
    save_reg_dword(name, value ? 1 : 0);
}

// HKCU\Software\sysmeters の REG_SZ 値を読む
//
// キーや値が存在しないか型が不正な場合は空文字を返す。
static std::wstring load_reg_string(LPCWSTR name) {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return {};

    DWORD type = 0, bytes = 0;
    LONG r = RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes);
    if (r != ERROR_SUCCESS || type != REG_SZ || bytes < sizeof(wchar_t)) {
        RegCloseKey(key);
        return {};
    }

    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    r = RegQueryValueExW(key, name, nullptr, nullptr,
                         reinterpret_cast<BYTE*>(buf.data()), &bytes);
    RegCloseKey(key);
    if (r != ERROR_SUCCESS) return {};
    // 末尾の NUL 終端を取り除く
    if (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    return buf;
}

// HKCU\Software\sysmeters に REG_SZ 値を書く
static void save_reg_string(LPCWSTR name, const std::wstring& value) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, nullptr,
                        0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;

    DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    RegSetValueExW(key, name, 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(key);
}

// 新版状態を確定し、未通知版なら Toast 通知する（WM_UPDATE_DONE 受信時に UI スレッドで呼ぶ）
//
// 通知済みバージョンをレジストリに記録し、前回値と異なるときだけ通知する。
// フルスクリーン抑制が ON でフルスクリーン中のときと、Toast の発行に失敗したときは通知済みフラグを書かず保留し、次回起動で再試行される。
void AppWindow::on_update_available(const std::wstring& latest_tag) {
    update_available_  = true;
    update_latest_tag_ = latest_tag;

    std::wstring notified = load_reg_string(REG_NOTIFIED_VERSION);
    if (notified == latest_tag) return;  // この版は通知済み
    if (fullscreen_mute_ && is_fullscreen_app_running()) return;

    wchar_t body[128];
    // tag は GitHub 由来で長さ無制限のため、あふれ時は切り詰める（swprintf_s は abort する）
    _snwprintf_s(body, _TRUNCATE, L"sysmeters v%hs → %ls", APP_VERSION, latest_tag.c_str());
    if (!show_notify(L"新しいバージョンがあります", body)) {
        log_error("update available: notify failed");
        return;
    }
    save_reg_string(REG_NOTIFIED_VERSION, latest_tag);
    log_info("update available: notified");
}

bool AppWindow::load_topmost()      { return load_reg_bool(REG_TOPMOST,     DEF_TOPMOST);     }
void AppWindow::save_topmost()      { save_reg_bool(REG_TOPMOST,     topmost_);               }
bool AppWindow::load_toast_alert()  { return load_reg_bool(REG_ALERT_TOAST, DEF_TOAST_ALERT); }
void AppWindow::save_toast_alert()  { save_reg_bool(REG_ALERT_TOAST, toast_alert_);           }
bool AppWindow::load_fullscreen_mute()  { return load_reg_bool(REG_FULLSCREEN_MUTE, DEF_FULLSCREEN_MUTE); }
void AppWindow::save_fullscreen_mute()  { save_reg_bool(REG_FULLSCREEN_MUTE, fullscreen_mute_);           }
bool AppWindow::load_compact()          { return load_reg_bool(REG_COMPACT,     DEF_COMPACT);             }
void AppWindow::save_compact()          { save_reg_bool(REG_COMPACT,     compact_);                       }
bool AppWindow::load_top_proc()         { return load_reg_bool(REG_TOP_PROC,    DEF_TOP_PROC);            }
void AppWindow::save_top_proc()         { save_reg_bool(REG_TOP_PROC,    top_proc_);                      }

// 旧版（Toast/通知音/通知しないの 3 択、値 0/1/2）からの移行：
// 0（通知しない）→ false、1（Toast）と 2（通知音）→ true に自然に読み替わる
bool AppWindow::load_reset_notify() { return load_reg_bool(REG_RESET_NOTIFY, DEF_RESET_NOTIFY); }
void AppWindow::save_reset_notify() { save_reg_bool(REG_RESET_NOTIFY, reset_notify_);           }

void AppWindow::load_always_alert() {
    always_alert_cpu_       = load_reg_bool(REG_ALWAYS_ALERT_CPU,       DEF_ALWAYS_ALERT_CPU);
    always_alert_temp_cpu_  = load_reg_bool(REG_ALWAYS_ALERT_TEMP_CPU,  DEF_ALWAYS_ALERT_TEMP_CPU);
    always_alert_gpu_       = load_reg_bool(REG_ALWAYS_ALERT_GPU,       DEF_ALWAYS_ALERT_GPU);
    always_alert_temp_gpu_  = load_reg_bool(REG_ALWAYS_ALERT_TEMP_GPU,  DEF_ALWAYS_ALERT_TEMP_GPU);
    always_alert_temp_disk_ = load_reg_bool(REG_ALWAYS_ALERT_TEMP_DISK, DEF_ALWAYS_ALERT_TEMP_DISK);
}

void AppWindow::save_always_alert() {
    save_reg_bool(REG_ALWAYS_ALERT_CPU,       always_alert_cpu_);
    save_reg_bool(REG_ALWAYS_ALERT_TEMP_CPU,  always_alert_temp_cpu_);
    save_reg_bool(REG_ALWAYS_ALERT_GPU,       always_alert_gpu_);
    save_reg_bool(REG_ALWAYS_ALERT_TEMP_GPU,  always_alert_temp_gpu_);
    save_reg_bool(REG_ALWAYS_ALERT_TEMP_DISK, always_alert_temp_disk_);
}

// 「常に警告通知」フラグを AlertManager::Id のビットマスクに変換する
// ディスク温度は 1 トグルで全ドライブ扱いのため TEMP_NVME_0..7 の全添字に展開する
// （未検出の添字はビットが立っていても check() が発火させないため無害）
uint32_t AppWindow::always_alert_mask() const {
    uint32_t mask = 0;
    if (always_alert_cpu_)      mask |= 1u << AlertManager::CPU;
    if (always_alert_temp_cpu_) mask |= 1u << AlertManager::TEMP_CPU;
    if (always_alert_gpu_)      mask |= 1u << AlertManager::GPU;
    if (always_alert_temp_gpu_) mask |= 1u << AlertManager::TEMP_GPU;
    if (always_alert_temp_disk_)
        for (int i = 0; i < kMaxDiskDrives; ++i)
            mask |= 1u << (AlertManager::TEMP_NVME_0 + i);
    return mask;
}

// フルスクリーンアプリケーション実行中の判定
// SHQueryUserNotificationState で OS の通知状態を問い合わせ、
// D3D フルスクリーン・プレゼンテーションモード・ユーザ応答不可状態を検出する。
bool AppWindow::is_fullscreen_app_running() {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (FAILED(SHQueryUserNotificationState(&state))) return false;
    return state == QUNS_RUNNING_D3D_FULL_SCREEN
        || state == QUNS_PRESENTATION_MODE
        || state == QUNS_BUSY;
}

// 5h リセット時刻の通過をアカウント別に判定し、条件を満たせば通知する
//
// メトリクスを更新するのは 60 秒周期のフェッチ結果と statusline 連携の取り込みだけで、連携は終了済み
// ウィンドウの値を採らない。そのため 1 秒以内の間隔で走るこの判定が「時計が five_h_resets_ts を通過した」
// 瞬間に見る five_h_pct はリセット直前の使用率である（キャッシュ由来の過去値は下記の鮮度条件で除く）。
// 取得結果の反映（on_claude_done）の直前にも呼ぶ。通過の直後に新ウィンドウの値を反映すると、
// 周期判定の前に旧リセット時刻が消え、通知を取りこぼすためだ。
// リセット直前の five_h_pct が reset_notify_min_pct 以下なら通知しない。
// Usage API 取得失敗（Err）中も前回値が残るため時計比較だけで判定できる。
// ただし起動時に復元した前回値のままの間は、値が古く直前の使用率とみなせないため対象にしない。
// 判定済みの値と RESET_NOTIFY_SAME_TS_TOLERANCE_SEC 以内の差のリセット時刻は同一とみなし、
// 通知の有無に関わらず 1 回だけ判定する（claude_reset_notified_ts_）。
// 通過から RESET_NOTIFY_FRESH_SEC を超えたリセットは通知しない（起動直後にキャッシュから
// 復元した過去のリセット時刻での誤通知を防ぐ）。
// reset_notify_ が false でも判定と記録は行い、途中で ON に切り替えても過去分が遡って鳴らないようにする。
// 通知は Toast と agent_reset.wav を常に併用する（閾値警告 Toast と alert.wav の関係と同じ方式）。
// Toast の OS 標準通知音は show_notify の mute_default_sound で消し、agent_reset.wav だけを聞かせる。
// フルスクリーン抑制は警告と同じ条件で適用する（例外項目は設けない）。
// 抑制中に通過したリセットの通知は破棄する。抑制解除後にも再送しない（ユーザ判断で受容済み。
// 保留状態を持たずに単純さを優先する）。
void AppWindow::check_claude_reset_notify() {
    const ClaudeMetrics* accts[2] = { &metrics_->claude_main, &metrics_->claude_sub };
    const time_t now = time(nullptr);
    for (int i = 0; i < 2; ++i) {
        const ClaudeMetrics& m = *accts[i];
        if (!m.account_enabled || !m.avail || m.five_h_restored || m.five_h_resets_ts <= 0) continue;
        if (m.five_h_resets_ts > now) continue;
        const time_t notified_diff = m.five_h_resets_ts - claude_reset_notified_ts_[i];
        if (claude_reset_notified_ts_[i] > 0 &&
            notified_diff >= -RESET_NOTIFY_SAME_TS_TOLERANCE_SEC &&
            notified_diff <= RESET_NOTIFY_SAME_TS_TOLERANCE_SEC) continue;
        claude_reset_notified_ts_[i] = m.five_h_resets_ts;

        if (now - m.five_h_resets_ts > RESET_NOTIFY_FRESH_SEC) {
            log_info("claude 5h reset: skipped stale (account=%d, age=%llds)", i,
                     static_cast<long long>(now - m.five_h_resets_ts));
            continue;
        }
        if (m.five_h_pct <= cfg_->claude_reset_notify_min_pct) {
            log_info("claude 5h reset: skipped low usage (account=%d, pct=%.1f)", i, m.five_h_pct);
            continue;
        }
        if (!reset_notify_) continue;
        if (fullscreen_mute_ && is_fullscreen_app_running()) {
            log_info("claude 5h reset: suppressed by fullscreen (account=%d)", i);
            continue;
        }
        wchar_t body[128];
        _snwprintf_s(body, _TRUNCATE, L"%ls の 5h ウィンドウがリセットされました（直前 %.0f%%）",
                     m.account_label, m.five_h_pct);
        show_notify(L"Claude 5h リセット", body, /*mute_default_sound=*/true);
        alert_->play_reset_sound();
        log_info("claude 5h reset: notified (account=%d, pct=%.1f)", i, m.five_h_pct);
    }
}

void AppWindow::load_visibility() {
    vis_.cpu    = load_reg_bool(REG_VIS_CPU,    true);
    vis_.gpu    = load_reg_bool(REG_VIS_GPU,    true);
    vis_.mem    = load_reg_bool(REG_VIS_MEM,    true);
    vis_.disk   = load_reg_bool(REG_VIS_DISK,   true);
    vis_.net    = load_reg_bool(REG_VIS_NET,    true);

    // 旧 "Visible_Claude" 値（v1.x の単一アカウント時代）が残っていれば、
    // その値を新 Visible_Claude_Main に引き継いでから削除する。1 回限りのマイグレーション
    // Main への書き込みが失敗した状態で Legacy を削除すると設定が消失するため、
    // Set が成功したときに限り Legacy を削除する
    {
        HKEY key;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, KEY_READ | KEY_WRITE, &key) == ERROR_SUCCESS) {
            DWORD dv = 0, sz = sizeof(dv), tp = 0;
            if (RegQueryValueExW(key, REG_VIS_CLAUDE_LEGACY, nullptr, &tp,
                                 reinterpret_cast<BYTE*>(&dv), &sz) == ERROR_SUCCESS) {
                LONG set_ret = RegSetValueExW(key, REG_VIS_CLAUDE_MAIN, 0, REG_DWORD,
                                              reinterpret_cast<const BYTE*>(&dv), sizeof(dv));
                if (set_ret == ERROR_SUCCESS) {
                    RegDeleteValueW(key, REG_VIS_CLAUDE_LEGACY);
                }
            }
            RegCloseKey(key);
        }
    }
    vis_.claude_main = load_reg_bool(REG_VIS_CLAUDE_MAIN, true);
    vis_.claude_sub  = load_reg_bool(REG_VIS_CLAUDE_SUB,  true);

    // ドライブ別フラグ（検出レターのみ読み込み。値名：Visible_Disk_C 〜 Visible_Disk_Z、未設定は true）。
    // 構成変更で検出されなくなったレターの残存値は読まれないだけで無害なため掃除しない
    for (const auto& dm : metrics_->disks) {
        wchar_t name[20];
        swprintf_s(name, L"Visible_Disk_%c", static_cast<wchar_t>(dm.drive));
        vis_.disk_drive[dm.drive - 'A'] = load_reg_bool(name, true);
    }
}

void AppWindow::save_visibility() {
    save_reg_bool(REG_VIS_CPU,    vis_.cpu);
    save_reg_bool(REG_VIS_GPU,    vis_.gpu);
    save_reg_bool(REG_VIS_MEM,    vis_.mem);
    save_reg_bool(REG_VIS_DISK,   vis_.disk);
    save_reg_bool(REG_VIS_NET,    vis_.net);
    save_reg_bool(REG_VIS_CLAUDE_MAIN, vis_.claude_main);
    save_reg_bool(REG_VIS_CLAUDE_SUB,  vis_.claude_sub);

    // ドライブ別フラグ（検出レターのみ書き込み。値名：Visible_Disk_C 〜 Visible_Disk_Z）
    for (const auto& dm : metrics_->disks) {
        wchar_t name[20];
        swprintf_s(name, L"Visible_Disk_%c", static_cast<wchar_t>(dm.drive));
        save_reg_bool(name, vis_.disk_drive[dm.drive - 'A']);
    }
}

// 高さ事前計算 → 先行リサイズ → 同期再描画
// （二段表示防止のため SetWindowPos を paint() より先行させる。表示トグルとコンパクト切替が共用）
void AppWindow::relayout_window() {
    int new_pref_h = renderer_->compute_preferred_height(*metrics_, vis_);
    apply_window_height(new_pref_h);
    InvalidateRect(hwnd_, nullptr, FALSE);
    UpdateWindow(hwnd_);
}

// 表示トグル共通の後処理：永続化 → relayout_window()（IDM_VIS_* とドライブ別トグルが共用）
void AppWindow::on_visibility_toggled() {
    save_visibility();
    relayout_window();
}

// Windows スタートアップ用レジストリ（HKCU\Software\Microsoft\Windows\CurrentVersion\Run キー配下の sysmeters 値）
static constexpr LPCWSTR STARTUP_KEY   = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static constexpr LPCWSTR STARTUP_VALUE = L"sysmeters";

// スタートアップ登録の有無を返す
bool AppWindow::is_startup_registered() {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, STARTUP_KEY, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return false;

    LONG result = RegQueryValueExW(key, STARTUP_VALUE, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

// スタートアップへ現在の実行ファイルを登録 / 解除する
//
// 登録時はパスに空白が含まれる環境でも Explorer が正しく解釈できるようダブルクォートで括って書き込む。
void AppWindow::set_startup(bool enable) {
    if (enable) {
        wchar_t exe[MAX_PATH] = {};
        // 戻り値 == MAX_PATH は切り詰められた可能性あり（切り詰め時に NUL 終端されないのは XP のみ、Vista 以降は終端される）
        DWORD len = GetModuleFileNameW(hinst_, exe, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return;
        wchar_t command[MAX_PATH + 4];
        swprintf_s(command, L"\"%s\"", exe);

        HKEY key;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, STARTUP_KEY, 0, KEY_WRITE, &key) != ERROR_SUCCESS)
            return;
        DWORD size = static_cast<DWORD>((wcslen(command) + 1) * sizeof(wchar_t));
        RegSetValueExW(key, STARTUP_VALUE, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(command), size);
        RegCloseKey(key);
    }
    else {
        HKEY key;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, STARTUP_KEY, 0, KEY_WRITE, &key) != ERROR_SUCCESS)
            return;
        RegDeleteValueW(key, STARTUP_VALUE);
        RegCloseKey(key);
    }
}

void AppWindow::apply_topmost() {
    SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}


// ウィンドウの隠蔽率（0〜100%）を推定する
// ウィンドウ矩形（GetWindowRect、枠・タイトルバー含む）をグリッドサンプリングし、
// 他ウィンドウに覆われている点の割合を返す。
// 最小化・非可視・クローク・オフスクリーンは 100（完全隠蔽）を返す。
// プロセス優先度の自動制御（update_process_priority）の入力に使う
int AppWindow::compute_occlusion_percent() {
    RECT rc;
    if (!hwnd_ || IsIconic(hwnd_) || !IsWindowVisible(hwnd_) || !GetWindowRect(hwnd_, &rc))
        return 100;

    // 仮想デスクトップ非表示（クローク）時は完全隠蔽扱い
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(hwnd_, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked) return 100;
    const int w = rc.right  - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return 100;

    // グリッドセルの中心座標をサンプリングする（枠端の影響を避けるため中心を使う）
    //
    // 直前のヒット HWND をキャッシュし、同一 HWND なら GetAncestor 呼び出しを省く。
    // 重なり領域は空間相関が強いため有効打率は高い。
    // 制約：DPI スケーリング・マルチモニタ・WS_EX_LAYERED（透過）は考慮しない。
    // オフスクリーン配置時は全点が NULL → 完全隠蔽（100%）として扱われる。
    constexpr int GRID = 10;
    int  visible  = 0;
    HWND prev_top = nullptr;
    bool prev_own = false;
    for (int iy = 0; iy < GRID; ++iy) {
        for (int ix = 0; ix < GRID; ++ix) {
            POINT p = {
                rc.left + (w * (ix * 2 + 1)) / (GRID * 2),
                rc.top  + (h * (iy * 2 + 1)) / (GRID * 2),
            };
            // NULL は画面外（ユーザから不可視）なので隠蔽として扱う
            HWND top = WindowFromPoint(p);
            bool own;
            if (top == prev_top) own = prev_own;
            else                 own = (top == hwnd_) || (top && GetAncestor(top, GA_ROOT) == hwnd_);
            if (own) ++visible;
            prev_top = top;
            prev_own = own;
        }
    }
    // GRID * GRID で正規化する（GRID 変更時に数値が壊れないようにする）
    return (GRID * GRID - visible) * 100 / (GRID * GRID);
}

// 隠蔽率に応じて自プロセスの優先度クラスを段階制御する
// よく見えている間は ABOVE_NORMAL（描画の滑らかさ優先）、ほぼ隠れている間は
// BELOW_NORMAL（他アプリへ CPU を譲る）、中間は NORMAL とする。閾値は設定値。
// 変更が不要なら何もしない。設定失敗時はキャッシュを更新せず次周期で再試行する
void AppWindow::update_process_priority() {
    if (opening_external_) return;

    const int hidden = compute_occlusion_percent();
    DWORD target;
    if      (hidden <       cfg_->priority_visible_range_pct) target = ABOVE_NORMAL_PRIORITY_CLASS;
    else if (hidden < 100 - cfg_->priority_hidden_range_pct)  target = NORMAL_PRIORITY_CLASS;
    else                                                      target = BELOW_NORMAL_PRIORITY_CLASS;

    if (target == current_priority_class_) return;
    if (!SetPriorityClass(GetCurrentProcess(), target)) {
        log_error("priority: SetPriorityClass failed (err=%lu)", GetLastError());
        return;  // キャッシュ更新スキップ（次周期で再試行される）
    }
    current_priority_class_ = target;
}

// プロセス優先度を NORMAL へ戻す
void AppWindow::restore_process_priority() {
    if (current_priority_class_ == NORMAL_PRIORITY_CLASS) return;
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    current_priority_class_ = NORMAL_PRIORITY_CLASS;
}

void AppWindow::run() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void AppWindow::destroy() {
    // 更新チェックスレッドの終了待ち
    //
    // detach せず join することで、ウィンドウ破棄後・最悪 CRT 破棄後にスレッドが
    // 通知を投函する未定義動作を防ぐ。取得が進行中なら確認全体の時間の上限まで待つ。
    if (update_thread_.joinable()) update_thread_.join();

    // wnd_proc 経由の遅延メッセージが解放済みメンバを参照しないようにする
    g_window = nullptr;

    if (hwnd_) {
        KillTimer(hwnd_, TIMER_CPU);
        KillTimer(hwnd_, TIMER_FAST);
        KillTimer(hwnd_, TIMER_SLOW);
        KillTimer(hwnd_, TIMER_CLAUDE);
        KillTimer(hwnd_, TIMER_DISK_SPACE);
        KillTimer(hwnd_, TIMER_SMART);
        KillTimer(hwnd_, TIMER_IP);
        KillTimer(hwnd_, TIMER_ANIM);
        KillTimer(hwnd_, TIMER_PRIORITY);
    }
    restore_process_priority();
    remove_tray_icon();

    auto destroy_obj = [](auto*& p) {
        if (p) { p->shutdown(); delete p; p = nullptr; }
    };
    destroy_obj(alert_);
    destroy_obj(col_cpu_);
    destroy_obj(col_gpu_);
    destroy_obj(col_disk_);
    destroy_obj(col_net_);
    destroy_obj(col_topproc_);
    // Claude コレクタは 2 本を並行停止する。
    // 先に両方の request_shutdown を立ててから個別の停止待ちへ進み、中断を並行に進めて通常の待ちを短くする。
    // 中断フラグに応答しないハング時は待ちが直列化し、合計で最大 15 秒 × 2 かかる。
    // Claude / IP は停止待ちがタイムアウトした場合、残存取得スレッドが解放済みメンバへ
    // 触れる use-after-free を避けるため delete せず意図的にリークさせる。
    // （プロセス終了直前のため実害はない）
    if (col_claude_main_) col_claude_main_->request_shutdown();
    if (col_claude_sub_)  col_claude_sub_->request_shutdown();
    auto destroy_claude = [](ClaudeCollector*& p) {
        if (!p) return;
        if (p->wait_shutdown()) delete p;
        else log_error("claude collector leaked intentionally (fetch thread still running)");
        p = nullptr;
    };
    destroy_claude(col_claude_main_);
    destroy_claude(col_claude_sub_);
    if (col_ip_) {
        if (col_ip_->shutdown()) delete col_ip_;
        else log_error("ip collector leaked intentionally (fetch thread still running)");
        col_ip_ = nullptr;
    }
    destroy_obj(col_mem_);
    destroy_obj(renderer_);
    delete metrics_;  metrics_ = nullptr;
    delete cfg_;      cfg_     = nullptr;
}

// ウィンドウプロシージャ（静的トランポリン）
// グローバルのインスタンスポインタ経由で handle_message へ委譲する。
// インスタンス破棄後（destroy で nullptr 化）に届いた遅延メッセージは既定処理へ流す
LRESULT CALLBACK AppWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_window) return g_window->handle_message(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 全ウィンドウメッセージの処理本体
// タイマー駆動のメトリクス収集、トレイ・メニュー操作、描画、終了処理を振り分ける。
// 未処理のメッセージは DefWindowProcW へ委譲する
LRESULT AppWindow::handle_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    // Explorer 再起動後のトレイ復帰（動的メッセージはcase に書けないため先行チェック）
    if (WM_TASKBAR_CREATED_ && msg == WM_TASKBAR_CREATED_) {
        add_tray_icon();
        apply_topmost();
        return 0;
    }

    switch (msg) {
    case WM_TIMER:
        if (wp == TIMER_CPU) {
            // CPU/GPU/ハードフォールト更新（0.9 秒）：CPU グラフ描画タイミングを同期
            col_cpu_->update(metrics_->cpu);
            col_gpu_->update_gpu(metrics_->gpu);
            // トッププロセスは大パーセンテージと同一 tick で更新し、CPU の面グラフ内の 2 つの数字の時点をそろえる
            // （GPU のトップ値は 3 tick に 1 回、約 2.7 秒間隔で更新するためそろわない）
            col_topproc_->update(metrics_->cpu, metrics_->gpu, top_proc_);
            col_mem_->update_hard_faults(metrics_->mem);
        }
        else if (wp == TIMER_FAST) {
            // 高速更新（1.0 秒）：Disk/Net
            col_disk_->update(metrics_->disks);
            col_net_->update(metrics_->net);
            // statusline 連携ファイルの取り込み（5h/7d の即時反映）
            if (col_claude_main_->poll_statusline()) on_claude_done(0);
            if (col_claude_sub_ && col_claude_sub_->poll_statusline()) on_claude_done(1);
        }
        else if (wp == TIMER_SLOW) {
            // 低速更新（2.0 秒）：RAM/VRAM
            col_mem_->update(metrics_->mem);
            col_gpu_->update_vram(metrics_->vram);
        }
        else if (wp == TIMER_CLAUDE) {
            // Claude + OS 更新（60 秒）：5h/7d レートリミット + アップタイム
            {
                const std::wstring& sub_dir = col_claude_sub_ ? cfg_->claude_sub.config_dir : std::wstring();
                ClaudeSessionCount sc = count_claude_sessions_split(sub_dir);
                metrics_->claude_main.session_count = sc.main_count;
                metrics_->claude_sub.session_count  = sc.sub_count;
            }
            col_claude_main_->update(metrics_->claude_main);
            if (col_claude_sub_) col_claude_sub_->update(metrics_->claude_sub);
            metrics_->os.uptime_ms = GetTickCount64();
        }
        else if (wp == TIMER_DISK_SPACE) {
            // Disk 空き容量更新（5 秒）
            col_disk_->update_space(metrics_->disks);
        }
        else if (wp == TIMER_SMART) {
            // NVMe S.M.A.R.T. + OS バージョン更新（1 時間）
            col_disk_->update_smart(metrics_->disks);
            update_os_label();
        }
        else if (wp == TIMER_IP) {
            // グローバル IP 更新（5 分）
            col_ip_->update();
        }
        else if (wp == TIMER_PRIORITY) {
            // 優先度制御は再描画や警告チェック対象外（バックグラウンド処理のみ）
            update_process_priority();
            return 0;
        }
        else if (wp == TIMER_ANIM) {
            // コアバー補間アニメーション（30fps）：変化があれば再描画。警告チェック・ウィンドウリサイズは不要。
            if (renderer_->update_core_animation(metrics_->cpu))
                InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (alert_) {
            const bool muted = fullscreen_mute_ && is_fullscreen_app_running();
            // フルスクリーン抑制の開始/解除をタイトルバーに反映する（変化時のみ SetWindowText）
            if (muted != fullscreen_silent_) {
                fullscreen_silent_ = muted;
                SetWindowTextW(hwnd_, muted ? L"sysmeters (fullscreen:silent)" : L"sysmeters");
            }
            // 「常に警告通知」の例外項目は抑制中でも警告音（check 内）と Toast を通す
            const uint32_t always_mask = always_alert_mask();
            uint32_t fired = alert_->check(*metrics_, *cfg_, muted, always_mask);
            const uint32_t toast_mask = muted ? (fired & always_mask) : fired;
            if (toast_mask && toast_alert_) show_balloon(toast_mask);
            check_claude_reset_notify();
        }
        update_window_size();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        renderer_->paint(*metrics_, *cfg_, vis_);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;  // 背景消去を抑制（ちらつき防止）

    // タスクトレイイベント
    case WM_TRAY: {
        const UINT notif = LOWORD(lp);
        if (notif == WM_LBUTTONUP) {
            // 左クリック：最小化からの復元と、その場一度だけの前面化。
            // 全ウィンドウ最小化ツール等に SW_MINIMIZE された HUD を自力で戻す導線。
            // sysmeters は見るだけの HUD のため、作業中アプリのフォーカスは奪わない。
            // （SW_SHOWNOACTIVATE + SWP_NOACTIVATE）
            // HWND_TOP は非アクティブなウィンドウを他プロセスのフォアグラウンドウィンドウより
            // 上へ持ち上げられない（Windows はこの要求を無視する）。
            // TOPMOST 帯への移動はこの制約を受けないため、TOPMOST へ上げてから NOTOPMOST へ戻す。
            // 「常に最前面」設定（topmost_）中は TOPMOST 帯の先頭へ移すだけで、NOTOPMOST へは戻さない。
            if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            constexpr UINT kRaiseFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, kRaiseFlags);
            if (!topmost_) SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, kRaiseFlags);
        }
        if (notif == WM_RBUTTONUP) {
            // 前面化しないとメニュー外クリックで TrackPopupMenu が閉じない（KB135788）
            SetForegroundWindow(hwnd_);
            show_context_menu();
        }
        return 0;
    }

    case WM_COMMAND: {
        const UINT cmd_id = LOWORD(wp);
        // ドライブ別表示トグル（動的レンジ、resource.h の IDM_VIS_DISK_DRIVE_BASE 参照）
        if (cmd_id >= IDM_VIS_DISK_DRIVE_BASE && cmd_id < IDM_VIS_DISK_DRIVE_BASE + 26) {
            const int idx = cmd_id - IDM_VIS_DISK_DRIVE_BASE;
            vis_.disk_drive[idx] = !vis_.disk_drive[idx];
            on_visibility_toggled();
            return 0;
        }
        switch (cmd_id) {
        case IDM_TOPMOST:
            topmost_ = !topmost_;
            apply_topmost();
            save_topmost();
            break;
        case IDM_ALERT_TOAST:
            toast_alert_ = !toast_alert_;
            save_toast_alert();
            break;
        case IDM_FULLSCREEN_MUTE:
            fullscreen_mute_ = !fullscreen_mute_;
            save_fullscreen_mute();
            break;
        // 5h リセット通知トグル：フラグ反転 → 永続化（再描画・リサイズは不要）
        case IDM_RESET_NOTIFY:
            reset_notify_ = !reset_notify_;
            save_reset_notify();
            break;
        // コンパクト表示トグル：フラグ反転 → 永続化 → renderer 反映 → 先行リサイズ＋同期再描画
        case IDM_COMPACT:
            compact_ = !compact_;
            save_compact();
            renderer_->set_compact(compact_);
            relayout_window();
            break;
        // トッププロセス表示トグル：フラグ反転 → 永続化 → 収集状態を即時反映 → 再描画。
        // update() の enabled=false 側が表示クリアと内部状態解放を行うため OFF にした瞬間に文字が消える。
        // renderer 側の残像状態も消去する。（トグルはデータ由来でない消失のため残像を出さない）
        // ON にした場合はここで差分の基準を取り、CPU は次の TIMER_CPU、GPU は 5 回目の TIMER_CPU から値が出る。
        // セクション高さは変わらないため relayout_window() は不要
        case IDM_TOP_PROC:
            top_proc_ = !top_proc_;
            save_top_proc();
            col_topproc_->update(metrics_->cpu, metrics_->gpu, top_proc_);
            renderer_->reset_topproc();
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        // 常に警告通知トグル：フラグ反転 → 永続化（再描画・リサイズは不要）
        case IDM_ALWAYS_ALERT_CPU:       always_alert_cpu_       = !always_alert_cpu_;       save_always_alert(); break;
        case IDM_ALWAYS_ALERT_TEMP_CPU:  always_alert_temp_cpu_  = !always_alert_temp_cpu_;  save_always_alert(); break;
        case IDM_ALWAYS_ALERT_GPU:       always_alert_gpu_       = !always_alert_gpu_;       save_always_alert(); break;
        case IDM_ALWAYS_ALERT_TEMP_GPU:  always_alert_temp_gpu_  = !always_alert_temp_gpu_;  save_always_alert(); break;
        case IDM_ALWAYS_ALERT_TEMP_DISK: always_alert_temp_disk_ = !always_alert_temp_disk_; save_always_alert(); break;
        case IDM_STARTUP:
            set_startup(!is_startup_registered());
            break;
        // 表示項目トグル：フラグ反転 → 永続化 → 高さ事前計算 → 先行リサイズ → 同期再描画
        case IDM_VIS_CPU:
        case IDM_VIS_GPU:
        case IDM_VIS_MEM:
        case IDM_VIS_DISK:
        case IDM_VIS_NET:
        case IDM_VIS_CLAUDE_MAIN:
        case IDM_VIS_CLAUDE_SUB: {
            switch (cmd_id) {
            case IDM_VIS_CPU:         vis_.cpu         = !vis_.cpu;         break;
            case IDM_VIS_GPU:         vis_.gpu         = !vis_.gpu;         break;
            case IDM_VIS_MEM:         vis_.mem         = !vis_.mem;         break;
            case IDM_VIS_DISK:        vis_.disk        = !vis_.disk;        break;
            case IDM_VIS_NET:         vis_.net         = !vis_.net;         break;
            case IDM_VIS_CLAUDE_MAIN: vis_.claude_main = !vis_.claude_main; break;
            case IDM_VIS_CLAUDE_SUB:  vis_.claude_sub  = !vis_.claude_sub;  break;
            }
            on_visibility_toggled();
            break;
        }
        case IDM_GITHUB: {
            // 新版あり時はリリース一覧、なし時はリポジトリトップを開く
            LPCWSTR url = update_available_ ? GITHUB_RELEASES_URL : GITHUB_URL;
            open_external(url);
            break;
        }
        case IDM_OPEN_CONFIG: open_config_file(); break;
        case IDM_OPEN_LOG:    open_log_file(); break;
        case IDM_EXIT:        DestroyWindow(hwnd); break;
        }
        return 0;
    }

    case WM_CLAUDE_DONE:
        // wParam にアカウント識別子（0=Main, 1=Sub）が載っている
        on_claude_done(static_cast<int>(wp));
        return 0;

    case WM_IP_DONE:
        if (col_ip_) {
            col_ip_->apply_result(metrics_->net);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_UPDATE_DONE: {
        // lParam は new した最新 tag。所有権を受け取り、必ず delete する
        std::wstring* tag = reinterpret_cast<std::wstring*>(lp);
        if (tag) {
            if (cfg_) on_update_available(*tag);  // 破棄後の遅延到着に対する二重防御
            delete tag;
        }
        return 0;
    }

    // SC_CLOSE の明示処理。旧 WS_POPUP 設計時代の保険の名残で、標準タイトルバーの現構成では
    // DefWindowProc も WM_CLOSE 経由で終了するため冗長だが無害
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_CLOSE) { DestroyWindow(hwnd); return 0; }
        break;

    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) return 0;
        renderer_->resize(LOWORD(lp), HIWORD(lp));
        return 0;

    case WM_DESTROY:
        destroy();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}
