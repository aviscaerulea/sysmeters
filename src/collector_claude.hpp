// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#pragma once
#include "metrics.hpp"
#include <windows.h>
#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// statusline 連携で受けた 1 ウィンドウ分の使用率
struct ClaudePushWindow {
    double ts        = 0.0;
    float  pct       = 0.f;
    time_t resets_ts = -1;
};

// statusline 連携で受けた 5h/7d の使用率
struct ClaudePush {
    ClaudePushWindow five_h;
    ClaudePushWindow seven_d;
};

// Claude Code レートリミット情報とセッション数の収集
//
// - セッション数：CreateToolhelp32Snapshot でプロセス列挙（メインスレッド）
// - レートリミット：WinHTTP でバックグラウンドスレッドから非同期取得
//   - credentials.json から OAuth トークン取得
//   - Anthropic Usage API / Account API を呼び出し
//   - %LOCALAPPDATA%\sysmeters に JSON キャッシュを保存（Usage：usage_interval_sec 秒、Plan：3600 秒）
//   - %LOCALAPPDATA%\sysmeters に 5h/7d 使用率の時系列履歴を保存（TTL なし、apply_result が履歴を追加するたびに直接上書き）
//     アプリ再起動後も init() で読み込み、履歴を復元する。
//     （保持期間は各 delta ウィンドウ幅に従う。7d はデフォルト 12h、5h は数分）
// - statusline 連携：sysmeters.exe --statusline（write_claude_statusline）が書いた
//   %LOCALAPPDATA%\sysmeters\claude-statusline{suffix}.json を poll_statusline() が 1 秒周期で取り込み、
//   5h/7d を API 取得より早く反映する。同じセッションの前回値から変わった連携値だけを、
//   Usage API 値より時刻が新しいときに採る
//
// アカウントごとに 1 インスタンスを持つ。
// - account_index：WM_CLAUDE_DONE の wParam として送る識別子（0=Main, 1=Sub）
// - config_dir：空ならメイン（~/.claude）、非空ならサブの .claude ディレクトリ絶対パス
// - cache_suffix：キャッシュファイル名末尾に付くサフィックス（メイン=""、サブ="-sub"）
class ClaudeCollector {
public:
    // HWND はバックグラウンドスレッド完了時に WM_CLAUDE_DONE を投げる先
    void init(HWND notify_wnd, int account_index,
              const std::wstring& config_dir, const std::string& cache_suffix,
              int usage_interval_sec = 120,
              bool nudge_enable = false, const std::string& nudge_cmd = {});

    // 60 秒周期のタイマーから呼び出す。（非同期 API フェッチのトリガー）
    // セッション数の取得は行わず、呼び出し側が一括カウントして out に書き込む。
    void update(ClaudeMetrics& out);

    // 取得結果を out へ反映する（WM_CLAUDE_DONE 受信後、メインスレッドから呼ぶ）
    // delta_window_min / delta_window_7d_min は 5h / 7d 履歴の保持期間決定に使う。
    // 履歴は out.five_h_history / out.seven_d_history に push し、
    // (delta_window + 1) × 60 秒より古いサンプルを破棄する。statusline 連携の取り込みで
    // 最大 1 秒周期に呼ばれるため、直前サンプルから 30 秒未満なら push しない。
    // （0 で履歴保持が 1 分に縮退し、描画側のオーバーレイが事実上無効になる）
    // out 側の履歴が空（アプリ起動後まだ 1 度も push していない）かつ init() が復元した履歴
    // （restored_hist5_ / restored_hist7_）が非空の場合、それを種として一度だけ引き継ぐ。
    // （以後は通常の push_and_trim のみで運用する） push した回は cache_hist_path_ へ
    // 直接上書き保存し、次回起動時の復元に備える。（クラッシュ耐性優先。テンポラリ→リネームの
    // 原子的更新はしない。保存に失敗しても現状同様、次回起動時は履歴なしからの復帰に退化する）
    void apply_result(ClaudeMetrics& out, int delta_window_min, int delta_window_7d_min);

    // statusline 連携ファイルの更新の取り込み
    // 1 秒周期でメインスレッドから呼ぶ。前回読み取れた時点から更新がなければ何もしない。
    // 読み取りに失敗した更新は、次の呼び出しで読み直す。
    // 値を採るのは、同じ session_id の前回値から使用率かリセット時刻が変わったウィンドウだけとする。
    // 初めて見る session_id の値と、session_id のない値は採らない。
    // 表示値が変わり得るとき true を返し、呼び出し側は apply_result を呼ぶ
    bool poll_statusline();

    // 2 段階終了：複数コレクタを並行停止できるよう、フラグ立てと join 待ちを分離
    // 両方のコレクタに request_shutdown() を先に呼んでから wait_shutdown() を順に呼ぶことで、
    // 中断を並行に進め、通常の停止待ちを短くする。中断フラグに応答しないハング時は
    // 待ちが直列化し、合計で最大 15 秒 × 2 かかる。
    // wait_shutdown は全取得スレッド（watchdog で放棄した旧スレッド含む）の終了を確認できたら
    // true を返す。false のとき呼び出し側は delete してはならない。
    // （残存スレッドが解放済みメンバへ触れる use-after-free になるため、意図的にリークさせる）
    void request_shutdown();
    bool wait_shutdown();
    bool shutdown() { request_shutdown(); return wait_shutdown(); }
    ~ClaudeCollector() { shutdown(); }

private:
    std::atomic<HWND>  notify_wnd_ = nullptr;
    int                account_index_ = 0;     // 0=Main, 1=Sub。WM_CLAUDE_DONE の wParam として送る
    double             usage_ttl_  = 120.0;    // Usage API のキャッシュ TTL（秒）
    bool               nudge_enable_ = false;  // 5h リセット通過後の未消費間隙で claude.exe を起動するか
    std::string        nudge_cmd_;             // 起動コマンドライン
    // サブアカウント用の .claude ディレクトリ。
    // 非空のとき nudge 実行時に CLAUDE_CONFIG_DIR 環境変数を一時設定して claude.exe を起動する。
    // Claude CLI には --config-dir コマンドオプションが存在せず、設定ディレクトリの上書きは
    // CLAUDE_CONFIG_DIR 環境変数経由でのみ可能。設定は子プロセスに限定するためレジストリやプロセス
    // 親環境は変更しない。
    std::wstring       config_dir_;
    // 最後に観測したアクティブ 5h ウィンドウの resets_ts（-1 = 未観測）。
    // init 時のキャッシュ復元値でも種付けされ、リセット通過後の未消費間隙検知の基準になる。
    // fetch スレッドは nudge_mutex_ を取って触る。init（スレッド起動前）は排他不要
    time_t             watched_5h_resets_ts_ = -1;
    // nudge 発火済みウィンドウの resets_ts（重複抑制キー）。
    // 値 1 は「終了ウィンドウの識別子が不明な間隙で発火済み」を示す番兵
    time_t             last_nudge_resets_ts_ = -1;
    // 同一間隙での nudge 発火回数。間隙が解消（アクティブウィンドウを観測）した時点で 0 に戻す。
    // 起動した claude.exe が消費に至らなかったときの再試行上限に使う。
    // claim_nudge の再武装（一定時間経過で新しい間隙とみなす）でも 1 から数え直す
    int                nudge_attempts_ = 0;
    // 直近 nudge 発火時刻（GetTickCount64 の ms、単調時計）。0 = 未発火。
    // system_clock を避けるのは NTP 補正等のシステム時刻の飛びで再試行間隔が壊れるため
    uint64_t           last_nudge_tick_ = 0;
    // 直近 nudge で起動した claude.exe のプロセスハンドル（nullptr = 監視対象なし）。
    // 終了コードを次回フェッチ時にポーリング回収するため保持する。
    // fetch スレッドは nudge_mutex_ を取って触る。
    // 解放は fetch スレッドの終了確認後に wait_shutdown も行う
    HANDLE             nudge_proc_ = nullptr;
    // nudge 状態（監視対象、発火記録、nudge_proc_）の排他。
    // 世代の確認だけでは、処理の途中で放棄された旧スレッドと新世代の競合を防げないため必要
    std::mutex         nudge_mutex_;
    std::atomic<bool>  fetching_   = false;
    // fetch スレッドの世代番号。update() が新スレッド起動または watchdog リセットを行うたびに
    // インクリメントする。do_fetch は起動時に自世代を捕獲し、「自世代のときのみキャッシュ保存と
    // pending_ / fetching_ / WM_CLAUDE_DONE 通知を実行する」ことで、遅延復帰した旧スレッドが
    // 新世代の状態を破壊するのを防ぐ
    std::atomic<uint32_t> fetch_gen_ = 0;
    // 直近 fetch スレッド起動時刻（GetTickCount64 の ms、単調時計）。update() のハング検知に使う。
    // system_clock を避けるのは NTP 補正等のシステム時刻の飛びで誤発火や見逃しが起きるため
    std::atomic<uint64_t> fetch_start_tick_ = 0;
    std::atomic<bool>  shutdown_   = false;    // shutdown 要求フラグ（fetch スレッドの早期中断用）
    HANDLE             fetch_thread_ = nullptr;
    // watchdog（update のハング検知）が放棄した旧スレッドのハンドル。
    // 生存中の可能性があるため閉じずに退避し、wait_shutdown() でまとめて終了を待つ。
    // update() と wait_shutdown() はともにメインスレッドから呼ばれるため排他は不要
    std::vector<HANDLE> abandoned_threads_;
    std::mutex         result_mutex_;
    // 初回フェッチフラグ（ネガティブキャッシュ無視に使用）。取得スレッドと update() の両方が書くため atomic
    std::atomic<bool>  first_fetch_ = true;
    // 毎時 0 分の強制取得が未完了か（API ごと）。立っている間は有効期間内の正常キャッシュを使わず、
    // 新しいキャッシュを保存できたときに下ろす。取得の中断や停滞をまたいで保つためメンバに置く
    std::atomic<bool>  force_usage_fetch_ = false;
    std::atomic<bool>  force_plan_fetch_  = false;

    // インスタンスごとに固定されるパス。init() で構築する
    // 取得失敗時は空 path のままにし、関連 I/O は静かに失敗させる（既存挙動互換）
    std::filesystem::path creds_path_;
    std::filesystem::path cache_usage_path_;
    std::filesystem::path cache_plan_path_;
    // 5h/7d 履歴の永続化キャッシュ（claude-history-cache{cache_suffix}.json）。
    // apply_result が履歴を追加した回に上書き保存し、init() が起動時に読み込んで
    // restored_hist5_ / restored_hist7_ の種にする
    std::filesystem::path cache_hist_path_;
    // statusline 連携ファイル（claude-statusline{cache_suffix}.json）。poll_statusline が読む
    std::filesystem::path cache_push_path_;
    // 連携ファイルの前回取り込み時の更新時刻（変化したときだけ読み直す。メインスレッド専用）
    std::filesystem::file_time_type push_mtime_{};

    ClaudePush push_{};
    std::map<std::string, ClaudePush> push_seen_;

    // バックグラウンドで取得した結果（仮置き）
    ClaudeMetrics pending_{};

    // init() でキャッシュファイルから復元した 5h/7d 履歴（起動直後の一度きりの種）。
    // apply_result 初回呼び出しで out 側の履歴（空）へ移し替えたら空にする。
    // pending_ 経由にしない理由：apply_result は out 側の履歴を退避し、pending_ の代入後に
    // 書き戻すため、pending_ に入れた履歴は採用されない
    std::vector<ClaudeHistorySample> restored_hist5_;
    std::vector<ClaudeHistorySample> restored_hist7_;

    static DWORD WINAPI fetch_thread(LPVOID param);
    void do_fetch();
    // 間隙 key に対する nudge 発火権を要求する。発火してよいなら true を返し、発火状態を更新する。
    // key は間隙を識別する resets_ts（不明時は番兵 1）。詳細は実装側コメント参照
    bool claim_nudge(time_t key);
    // presumed = true は ERR 経路（フェッチ失敗中の時計ベース推定発火）を示し、ログ文言を区別する
    void run_nudge(bool presumed);
    // 直近 nudge プロセスの終了をノンブロッキングで確認し、終了していれば終了コードをログへ残す
    void reap_nudge();
    // 表示中のデータより新しい連携値をウィンドウ単位で m へ反映（result_mutex_ の保持中に呼ぶ）
    bool overlay_push(ClaudeMetrics& m) const;
    std::string get_token();
};

// statusline の stdin JSON から 5h/7d を連携ファイルへ書き出す（sysmeters.exe --statusline 用）
// CLAUDE_CONFIG_DIR が未設定または ~/.claude と一致すればメイン、sub_config_dir と一致すればサブへ書く。
// どちらでもない、session_id が無い、rate_limits の 5h/7d が両方無い、JSON 不正のときは何も書かない。
// sub_config_dir はサブ無効時に空を渡す
void write_claude_statusline(const std::string& stdin_json, const std::wstring& sub_config_dir);

// claude.exe のセッション数をメイン/サブで分けて数える
// `sub_config_dir` が空またはディレクトリ正規化に失敗した場合は全件をメインとして数える。
// 各 claude.exe プロセスの PEB から環境変数ブロックを読み、CLAUDE_CONFIG_DIR の値を
// GetFullPathNameW で正規化して sub_config_dir と一致するものをサブとしてカウントする。
// OpenProcess 拒否や PEB 読み取り失敗、WoW64（32bit）プロセスは main 扱いにフォールバックする。
struct ClaudeSessionCount {
    int main_count = 0;
    int sub_count  = 0;
};
ClaudeSessionCount count_claude_sessions_split(const std::wstring& sub_config_dir);
