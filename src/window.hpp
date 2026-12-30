// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>
#include <thread>

#include "renderer.hpp"

struct AppConfig;
struct AllMetrics;
class CpuCollector;
class GpuCollector;
class MemCollector;
class DiskCollector;
class NetCollector;
class TopProcCollector;
class ClaudeCollector;
class IpCollector;
class AlertManager;

// アプリケーションウィンドウの管理
//
// 標準タイトルバー＋閉じるボタンを持つオーバーレイウィンドウ。
// タスクトレイアイコンを表示し、右クリックメニューで操作する。
class AppWindow {
public:
    // ウィンドウ・トレイアイコン・全コレクタ・タイマーを初期化して表示する
    // cfg は内部へコピーして保持する。失敗時は false を返す。（呼び出し側はアプリを終了させる）
    bool create(HINSTANCE hinstance, const AppConfig& cfg);

    // メッセージループを実行する。（WM_QUIT 受信まで返らない）
    void run();

    // タイマー停止・コレクタ停止・全リソース解放を行う
    // WM_DESTROY から呼ばれる。取得スレッドの停止待ちを含むため数十秒かかることがある
    void destroy();

    // WM_CLAUDE_DONE 受信時に呼ぶ。
    // account_index は wParam に載せたアカウント識別子（0=Main, 1=Sub）
    void on_claude_done(int account_index);

private:
    // レジストリ未設定時のデフォルト値
    static constexpr bool DEF_TOPMOST        = false;
    static constexpr bool DEF_TOAST_ALERT    = true;
    static constexpr bool DEF_FULLSCREEN_MUTE = true;
    static constexpr bool DEF_COMPACT        = false;
    // トッププロセス表示のデフォルト。常時表示が本機能の主目的のため ON とする
    static constexpr bool DEF_TOP_PROC       = true;
    // 「常に警告通知を有効にする」のデフォルト。
    // PC にダメージを与え得る温度系のみ ON とし、使用率系は OFF とする
    static constexpr bool DEF_ALWAYS_ALERT_CPU       = false;
    static constexpr bool DEF_ALWAYS_ALERT_TEMP_CPU  = true;
    static constexpr bool DEF_ALWAYS_ALERT_GPU       = false;
    static constexpr bool DEF_ALWAYS_ALERT_TEMP_GPU  = true;
    static constexpr bool DEF_ALWAYS_ALERT_TEMP_DISK = true;
    // 5h リセット通知の有効/無効。ON なら Toast と agent_reset.wav を常に併用する（閾値警告と同じ方式）
    static constexpr bool DEF_RESET_NOTIFY = true;
    // 5h リセット通知の鮮度ゲート（秒）。リセット時刻の通過からこの秒数を超えたものは通知しない。
    // 起動直後にキャッシュから復元した過去のリセット時刻での誤通知を防ぐ。
    // 通常運転では 1 秒以内の間隔で走る判定が通過直後に捕まえるため、スリープ復帰等のタイマー停滞の余裕として 120 秒とする
    static constexpr time_t RESET_NOTIFY_FRESH_SEC = 120;
    // 5h リセット通知の同一リセット判定の許容差（秒）。
    // Usage API の resets_at は応答ごとに秒未満が揺れ、秒へ切り捨てた five_h_resets_ts が 1 秒前後する。
    // 判定済みの値との差がこの秒数以内なら同じリセットとみなし、揺れによる二重通知を防ぐ。
    // collector 側の nudge の同一間隙判定（NUDGE_SAME_GAP_TOLERANCE_SEC）と同値
    static constexpr time_t RESET_NOTIFY_SAME_TS_TOLERANCE_SEC = 60;

    HWND hwnd_         = nullptr;
    HINSTANCE hinst_   = nullptr;
    bool topmost_        = DEF_TOPMOST;
    bool toast_alert_    = DEF_TOAST_ALERT;
    bool fullscreen_mute_ = DEF_FULLSCREEN_MUTE;  // フルスクリーンアプリ実行中は通知・警告音を抑制
    bool compact_        = DEF_COMPACT;   // コンパクト表示（全体を COMPACT_SCALE 倍に縮小、レジストリ保存）
    // CPU/GPU 面グラフ内のトッププロセス名表示（レジストリ保存）。
    // OFF の間はコレクタ側で収集自体を停止する
    bool top_proc_       = DEF_TOP_PROC;
    // フルスクリーン抑制中でも Toast＋警告音を通す例外項目（レジストリ保存）
    bool always_alert_cpu_       = DEF_ALWAYS_ALERT_CPU;        // CPU 使用率
    bool always_alert_temp_cpu_  = DEF_ALWAYS_ALERT_TEMP_CPU;   // CPU 温度
    bool always_alert_gpu_       = DEF_ALWAYS_ALERT_GPU;        // GPU 使用率
    bool always_alert_temp_gpu_  = DEF_ALWAYS_ALERT_TEMP_GPU;   // GPU 温度
    bool always_alert_temp_disk_ = DEF_ALWAYS_ALERT_TEMP_DISK;  // ディスク温度（全ドライブ一括）
    // 5h リセット通知の有効/無効（レジストリ保存）
    bool reset_notify_ = DEF_RESET_NOTIFY;
    // 5h リセット通知の判定済みリセット時刻（添字 0=Main, 1=Sub）。
    // RESET_NOTIFY_SAME_TS_TOLERANCE_SEC 以内の差のリセット時刻は同一とみなし二度判定しない。
    // 通知をスキップした場合も記録し、閾値以下や鮮度切れのリセットを毎秒再判定しない
    time_t claude_reset_notified_ts_[2] = { -1, -1 };
    // 現在フルスクリーン抑制が働いているか（タイトルバー表示の差分検知用。WM_TIMER で更新）
    bool fullscreen_silent_ = false;
    Visibility vis_;                   // セクション表示フラグ（カテゴリ単位の表示/非表示）
    UINT WM_TASKBAR_CREATED_ = 0;      // Explorer 再起動によるタスクバー再生成通知

    // 更新チェック状態（UI スレッドのみが参照する。WM_UPDATE_DONE 受信時に確定）
    bool         update_available_ = false;  // GitHub に新版ありなら true
    std::wstring update_latest_tag_;         // 最新リリースの tag_name（新版あり時のみ）

    // 起動時の GitHub リリースチェックを実行するバックグラウンドスレッド
    //
    // start_update_check() で起動し、destroy() で join する。
    // 他のコレクタと同様に終了処理で待ち合わせ、ウィンドウ破棄後の通知投函を防ぐ。
    std::thread  update_thread_;

    AppConfig*       cfg_     = nullptr;
    AllMetrics*      metrics_ = nullptr;
    Renderer*        renderer_ = nullptr;
    CpuCollector*    col_cpu_  = nullptr;
    GpuCollector*    col_gpu_  = nullptr;
    MemCollector*    col_mem_  = nullptr;
    DiskCollector*   col_disk_   = nullptr;
    NetCollector*    col_net_    = nullptr;
    TopProcCollector* col_topproc_ = nullptr;
    // Claude コレクタはアカウント別に独立インスタンスを持つ。
    // サブは [claude_sub] enable=true かつ config_dir 検証が成功したときのみ生成される
    ClaudeCollector* col_claude_main_ = nullptr;
    ClaudeCollector* col_claude_sub_  = nullptr;
    IpCollector*     col_ip_     = nullptr;
    AlertManager*    alert_       = nullptr;

    void update_window_size();
    // 指定の client 領域高さでウィンドウをリサイズする
    void apply_window_height(int target_client_h);
    // どのモニタにも載っていないウィンドウを、最寄りモニタの作業領域へ寄せる
    void move_onto_monitor();
    void update_os_label();  // OS バージョンラベルをレジストリから再取得する
    void add_tray_icon();
    void remove_tray_icon();
    // バルーン（Toast）通知表示
    // fired_mask の各ビットが AlertManager::Id に対応する。
    void show_balloon(uint32_t fired_mask);
    // 指定タイトル・本文で Toast 通知（情報レベル）を表示する
    // mute_default_sound が true のとき、Toast の OS 標準通知音を消す（呼び出し側が別途専用音を鳴らす場合用）
    // 発行できたら true を返す
    bool show_notify(const wchar_t* title, const wchar_t* body, bool mute_default_sound = false);
    // 起動時に GitHub リリースチェックをバックグラウンドスレッドで開始する（create() から 1 度だけ呼ぶ）
    void start_update_check();
    // WM_UPDATE_DONE 受信時に新版状態を確定し、未通知版なら Toast 通知する
    void on_update_available(const std::wstring& latest_tag);
    void show_context_menu();
    void open_config_file();
    void open_log_file();
    void open_external(const wchar_t* target);  // ファイル、ディレクトリ、URL を既定アプリで開く
    bool load_topmost();        // レジストリから最前面設定を読む
    void save_topmost();        // レジストリに最前面設定を書く
    void apply_topmost();       // SetWindowPos で最前面状態を反映
    bool load_toast_alert();    // レジストリから Toast 通知設定を読む（未設定時は true）
    void save_toast_alert();    // レジストリに Toast 通知設定を書く
    bool load_fullscreen_mute();  // レジストリからフルスクリーン抑制設定を読む（未設定時は true）
    void save_fullscreen_mute();  // レジストリにフルスクリーン抑制設定を書く
    bool load_compact();          // レジストリからコンパクト表示設定を読む（未設定時は false）
    void save_compact();          // レジストリにコンパクト表示設定を書く
    bool load_top_proc();         // レジストリからトッププロセス表示設定を読む（未設定時は true）
    void save_top_proc();         // レジストリにトッププロセス表示設定を書く
    bool load_reset_notify();  // レジストリから 5h リセット通知の有効/無効を読む（未設定時は true）
    void save_reset_notify();  // レジストリに 5h リセット通知の有効/無効を書く
    // 5h リセット時刻の通過をアカウント別に判定し、条件を満たせば通知する（優先度制御とアニメーションを除く WM_TIMER のたびと、取得結果の反映前に呼ぶ）
    void check_claude_reset_notify();
    // 現在の描画スケールを反映した物理クライアント幅（ceil(win_width × scale)）
    int  client_width() const;
    void load_always_alert();  // レジストリから「常に警告通知」5 フラグを一括読み込み
    void save_always_alert();  // レジストリに「常に警告通知」5 フラグを一括保存
    // 「常に警告通知」フラグを AlertManager::Id のビットマスクに変換する
    // （ディスク温度は TEMP_NVME_0..7 の全添字に展開する）
    uint32_t always_alert_mask() const;
    // フルスクリーンアプリが実行中か判定する（SHQueryUserNotificationState 使用）
    bool is_fullscreen_app_running();
    void load_visibility();     // レジストリからセクション表示フラグ全項目を一括読み込み（未設定時は true）
    void save_visibility();     // レジストリにセクション表示フラグ全項目を一括保存
    // 高さ事前計算 → 先行リサイズ → 同期再描画
    // （二段表示防止のため SetWindowPos を paint() より先行させる。表示トグルとコンパクト切替が共用）
    void relayout_window();
    // 表示トグル共通の後処理：永続化 → relayout_window()（IDM_VIS_* とドライブ別トグルが共用）
    void on_visibility_toggled();
    bool is_startup_registered(); // Windows スタートアップ（HKCU\...\Run）の登録有無を返す
    void set_startup(bool enable);// Windows スタートアップに現在の実行ファイルを登録 / 解除する

    // プロセス優先度自動制御
    DWORD current_priority_class_  = NORMAL_PRIORITY_CLASS;      // 現在の優先度クラス（差分検知用。制御が有効なら起動時の実際の値で始め、適用のたびに更新する）
    bool  opening_external_ = false;  // 外部アプリを開いている最中か（この間は優先度を変えない）
    int   compute_occlusion_percent();
    void  update_process_priority();
    void  restore_process_priority();

    static LRESULT CALLBACK wnd_proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle_message(HWND, UINT, WPARAM, LPARAM);
};
