// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#include "collector_claude.hpp"
#include "resource.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <tlhelp32.h>
#include <shlobj.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")

#include <json.hpp>
#include "logger.hpp"
#include <string>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <ctime>
#include <cstring>
#include <cwchar>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

// credentials.json から OAuth トークンを取得する
// creds_path_ はインスタンス固有（アカウント別）。空のときはトークン取得を諦める
std::string ClaudeCollector::get_token() {
    if (creds_path_.empty()) return {};
    std::ifstream ifs(creds_path_);
    if (!ifs.is_open()) return {};
    try {
        auto j = json::parse(ifs);
        return j["claudeAiOauth"]["accessToken"].get<std::string>();
    }
    catch (...) { return {}; }
}

// UNIX タイムスタンプ（秒、小数部はミリ秒精度）を取得する
// 同じ秒に届いた API 値と statusline 連携値の新旧を比べるため、小数部を残す
static double now_ts() {
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()) / 1000.0;
}

// API 失敗時のネガティブキャッシュ有効期間（秒）
static constexpr double NEGATIVE_TTL = 60.0;

// TTL 判定の許容幅（秒）。TTL は 60 秒周期のタイマーで判定するため、タイマーが数十 ms 早く
// 届くと経過が TTL に届かず、取得が 1 周期遅れる。設定は 1 秒単位なので、0.5 秒なら
// 設定値の解釈（60 秒単位への切り上げ）を変えずに揺れだけを吸収できる
static constexpr double TTL_TIMER_JITTER_SEC = 0.5;

// fetch スレッドのハング判定閾値（ms）。TIMER_CLAUDE の 60 秒周期を 1.5 周期分としてマージンを取る。
// 通常時の do_fetch 所要は数秒以内で終わる。
// Usage API / Account API の各 HTTP は WinHttpSetTimeouts の 1500ms + 読み取り 30 秒デッドラインで
// 有界のため、90 秒を超える継続は WinHTTP 内部ハング等の異常とみなす
static constexpr uint64_t FETCH_STALL_TIMEOUT_MS = 90000;

// 同一間隙における nudge の最大発火回数（初回を含む）
// 起動した claude.exe が消費に至らず間隙が続くときの救済に使う。上限を設ける理由は、
// claude.exe 側の恒久的な失敗（認証切れ、CLI 未インストール等）で間隙が解消しないとき、
// プロセス起動を無制限に繰り返さないため
static constexpr int NUDGE_MAX_ATTEMPTS = 3;

// nudge を再発火するまでの最小間隔（ms）。間隙キーの異同に依らない大域下限。
// この値を縮めるときは、取得間隔の設定上限（config.cpp）も見直す。
// claude.exe の起動から消費が Usage API へ反映されるまでの遅延（数分）を十分に超える値とする。
// 短すぎると成功した nudge を空振りと誤認して重複起動する。
// キーが変わった場合にも適用する理由：API 応答形式の揺れ（resets_at の null 形式と過去値形式）で
// キーが交互に変化すると、キー一致のみの抑止ではフェッチ周期（60 秒）ごとの連続起動になり得るため
static constexpr uint64_t NUDGE_RETRY_INTERVAL_MS = 30 * 60 * 1000;

// 発火回数の再武装間隔（ms）。前回発火からこの時間が経過したら新しい間隙とみなし、
// 発火回数を数え直す。5h ウィンドウ長に合わせた値。
// 再武装が無いと、一時要因（ネットワーク断、スリープ、認証切れ）で NUDGE_MAX_ATTEMPTS 回を
// 使い切った間隙は要因解消後も発火せず、アプリ再起動まで nudge が止まる構造が残るため
static constexpr uint64_t NUDGE_REARM_INTERVAL_MS = 5ULL * 60 * 60 * 1000;

static constexpr time_t NUDGE_SAME_GAP_TOLERANCE_SEC = 60;

// 5h/7d 履歴サンプルの最小間隔（秒）。apply_result はこれより短い間隔では履歴へ追加しない。
// statusline 連携の取り込み（最大 1 秒周期）で履歴が膨らみ、保存が毎秒走るのを防ぐ。
// API 取得周期（60 秒）より短くし、連携が無いときは API 取得ごとに従来どおり追加する
static constexpr time_t HIST_MIN_INTERVAL_SEC = 30;

// キャッシュ JSON を読む。TTL 内なら内容を返す。期限切れなら null。
// エラーキャッシュ（"error" フィールドあり）は NEGATIVE_TTL で判定する。
static json read_cache(const fs::path& path, double ttl) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return nullptr;
    try {
        auto j = json::parse(ifs);
        double ts = j.value("_ts", 0.0);
        double effective_ttl = j.contains("error") ? NEGATIVE_TTL : ttl;
        // 経過が負なのは時計の巻き戻りで、いつまで有効か判断できないため期限切れとして扱う
        const double age = now_ts() - ts;
        if (age >= 0.0 && age < effective_ttl - TTL_TIMER_JITTER_SEC) return j;
    }
    catch (...) {}
    return nullptr;
}

// WinHTTP でシンプルな GET リクエストを発行し、レスポンスボディを返す
//
// 失敗時は空文字を返す。out_status が非 null なら HTTP ステータスコードを書き込む。
// cancel が非 null の場合、読み取りループの各周回でフラグを確認し、立っていれば即中断する。
// 各 WinHTTP 呼び出しはタイムアウトで有界のため、関数全体の所要時間も有界になる。
static std::string http_get(const std::wstring& host, const std::wstring& path,
                            const std::string& token, const std::string& beta_header,
                            int* out_status = nullptr,
                            const std::atomic<bool>* cancel = nullptr) {
    HINTERNET session = WinHttpOpen(L"sysmeters/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!session) return {};

    HINTERNET conn = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) { WinHttpCloseHandle(session); return {}; }

    HINTERNET req = WinHttpOpenRequest(conn, L"GET", path.c_str(),
        nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); WinHttpCloseHandle(session); return {}; }

    // 全フェーズのタイムアウトを設定（各 API 呼び出しのブロック時間を 1500ms に有界化する）
    constexpr int timeout_ms = 1500;
    if (!WinHttpSetTimeouts(req, timeout_ms, timeout_ms, timeout_ms, timeout_ms))
        log_error("WinHttpSetTimeouts failed (err=%lu)", GetLastError());

    std::wstring auth = L"Authorization: Bearer " + std::wstring(token.begin(), token.end());
    WinHttpAddRequestHeaders(req, auth.c_str(), -1L, WINHTTP_ADDREQ_FLAG_ADD);

    std::wstring beta = L"anthropic-beta: " + std::wstring(beta_header.begin(), beta_header.end());
    WinHttpAddRequestHeaders(req, beta.c_str(), -1L, WINHTTP_ADDREQ_FLAG_ADD);

    WinHttpAddRequestHeaders(req, L"Accept: application/json", -1L, WINHTTP_ADDREQ_FLAG_ADD);

    std::string body;
    if (WinHttpSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD status_code = 0;
        DWORD status_size = sizeof(status_code);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            nullptr, &status_code, &status_size, nullptr);
        if (out_status) *out_status = static_cast<int>(status_code);
        if (status_code != 200) {
            if (status_code == 401)      log_error("HTTP 401 unauthorized");
            else if (status_code == 429) log_error("HTTP 429 too many requests");
            else {
                char msg[32];
                snprintf(msg, sizeof(msg), "HTTP %lu", status_code);
                log_error(msg);
            }
        }
        else {
            // レスポンスボディ取得（1MB 上限）
            // 各周回で cancel フラグと総時間デッドラインを確認し、
            // サーバが小刻みに送り続けるケースでもループ全体を有界にする
            static constexpr size_t MAX_RESP_BYTES = 1 * 1024 * 1024;
            static constexpr ULONGLONG READ_DEADLINE_MS = 30000;
            const ULONGLONG read_start = GetTickCount64();
            DWORD size = 0;
            do {
                if (cancel && cancel->load()) { body.clear(); break; }
                if (GetTickCount64() - read_start > READ_DEADLINE_MS) {
                    log_error("claude response read deadline exceeded");
                    body.clear();
                    break;
                }
                if (!WinHttpQueryDataAvailable(req, &size)) {
                    log_error("claude response read failed (err=%lu)", GetLastError());
                    body.clear();
                    break;
                }
                if (size == 0) break;
                if (body.size() + size > MAX_RESP_BYTES) {
                    log_error("claude response too large");
                    body.clear();
                    break;
                }
                std::string chunk(size, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(req, chunk.data(), size, &read)) {
                    log_error("claude response read failed (err=%lu)", GetLastError());
                    body.clear();
                    break;
                }
                body.append(chunk, 0, read);
            } while (size > 0);
        }
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return body;
}

// ISO 8601 UTC 日時文字列（例: "2025-03-08T14:30:00Z"）を UTC time_t に変換する
//
// "YYYY-MM-DDTHH:MM:SS" までをパースし _mkgmtime で UTC time_t を返す。
// パース失敗または変換エラーの場合は -1 を返す。
static time_t parse_iso8601_utc(const std::string& iso) {
    if (iso.empty()) return -1;
    int year, mon, day, hour, min, sec;
    if (sscanf_s(iso.c_str(), "%d-%d-%dT%d:%d:%d", &year, &mon, &day, &hour, &min, &sec) < 6)
        return -1;
    // パース値の妥当性チェック（_mkgmtime の暗黙補正と年フィールドのオーバーフローを防ぐ）
    if (year < 1970 || year > 2200 ||
        mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 60)
        return -1;
    struct tm utc_t{};
    utc_t.tm_year = year - 1900; utc_t.tm_mon = mon - 1; utc_t.tm_mday = day;
    utc_t.tm_hour = hour; utc_t.tm_min = min; utc_t.tm_sec = sec;
    return _mkgmtime(&utc_t);
}

// UTC time_t を JST の表示文字列に変換する（負値＝未取得・パース失敗は "-"）
//
// +9h してから gmtime_s で JST broken-down time を得る。
// mktime（ローカル時刻解釈）を避けることで月またぎ・年またぎを正確に処理する。
// 曜日は wchar_t 出力で日本語を正しく扱う（char + %hs 変換による文字化けを防ぐ）。
// Usage API（ISO 8601 文字列）と statusline 連携（epoch 秒）の両経路で共用する。
static void format_reset_ts(time_t utc_ts, bool include_date, wchar_t* out, int out_len) {
    if (utc_ts < 0) { swprintf_s(out, out_len, L"-"); return; }

    // UTC → JST (+9h)、月またぎ・年またぎも正確に処理
    time_t jst_ts = utc_ts + 9 * 3600;
    struct tm jst_t{};
    gmtime_s(&jst_t, &jst_ts);

    const wchar_t* wd[] = {L"日", L"月", L"火", L"水", L"木", L"金", L"土"};

    if (include_date) {
        swprintf_s(out, out_len, L"%d/%d %s %02d:%02d",
                   jst_t.tm_mon + 1, jst_t.tm_mday, wd[jst_t.tm_wday],
                   jst_t.tm_hour, jst_t.tm_min);
    }
    else {
        swprintf_s(out, out_len, L"%02d:%02d", jst_t.tm_hour, jst_t.tm_min);
    }
}

// ISO 8601 UTC 日時文字列を JST の表示文字列に変換する（パース失敗時は "-"）
static void format_reset_time(const std::string& iso, bool include_date, wchar_t* out, int out_len) {
    format_reset_ts(parse_iso8601_utc(iso), include_date, out, out_len);
}

// 5h/7d データの取得時刻をローカル時刻 "HH:MM" に整形する
// 時はゼロ埋めなしの 2 桁右寄せ（1 桁時は先頭に空白）で、等幅フォントで桁が時刻に依らず揃う。
// ts <= 0（未取得）のときは out を変更しない
static void format_fetched_at(time_t ts, wchar_t (&out)[8]) {
    if (ts <= 0) return;
    struct tm lt{};
    localtime_s(&lt, &ts);
    swprintf_s(out, L"%2d:%02d", lt.tm_hour, lt.tm_min);
}

// TTL 無視で前回キャッシュの内容を返す
//
// 起動直後の API 取得完了までの空白を埋めるため、期限切れキャッシュからでも
// 前回値を暫定表示用に取り出す。エラーキャッシュ（"error" フィールドあり）は無効として null を返す。
static json read_cache_raw(const fs::path& path) {
    if (path.empty()) return nullptr;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return nullptr;
    try {
        auto j = json::parse(ifs);
        if (j.contains("error")) return nullptr;
        return j;
    }
    catch (...) {}
    return nullptr;
}

// [ts, pct] 形式の 1 要素をサンプルへ変換する。数値でない要素は false を返す（呼び出し側でスキップする）
static bool parse_hist_sample(const json& elem, ClaudeHistorySample& out) {
    if (!elem.is_array() || elem.size() < 2 || !elem[0].is_number() || !elem[1].is_number())
        return false;
    out.ts  = static_cast<time_t>(elem[0].get<double>());
    out.pct = static_cast<float>(elem[1].get<double>());
    return true;
}

// JSON 配列（[[ts, pct], ...] 形式）を履歴ベクタへ変換する。
// 数値でない要素はスキップする。ここでは鮮度チェックをしない。古いサンプルは呼び出し側の
// push_and_trim が落とすためだ。未来時刻のサンプルは、描画側の濃色オーバーレイが
// 「N 分以上前」を条件に起点を探すため起点に選ばれず、無害だ。
static std::vector<ClaudeHistorySample> parse_hist_array(const json& arr) {
    std::vector<ClaudeHistorySample> hist;
    if (!arr.is_array()) return hist;
    for (const auto& elem : arr) {
        ClaudeHistorySample s;
        if (parse_hist_sample(elem, s)) hist.push_back(s);
    }
    return hist;
}

// 履歴ベクタを JSON 配列（[[ts, pct], ...] 形式）へ変換する
static json hist_to_json_array(const std::vector<ClaudeHistorySample>& hist) {
    json arr = json::array();
    for (const auto& s : hist)
        arr.push_back(json::array({static_cast<double>(s.ts), static_cast<double>(s.pct)}));
    return arr;
}

// 5h/7d 履歴キャッシュ（{"five_h":[[ts,pct],...], "seven_d":[[ts,pct],...]}）を読み込む
//
// init() から一度だけ呼ばれ、起動直後の履歴（restored_hist5_ / restored_hist7_）の種にする。
// read_cache_raw を再利用するため TTL 判定はなく、ファイル未存在・parse 失敗時は
// out_five / out_seven を空のまま返す（現状互換：履歴なしからスタートする挙動に退化する）。
static void load_history_cache(const fs::path& path,
                               std::vector<ClaudeHistorySample>& out_five,
                               std::vector<ClaudeHistorySample>& out_seven) {
    out_five.clear();
    out_seven.clear();
    json j = read_cache_raw(path);
    if (j.is_null()) return;
    try {
        out_five  = parse_hist_array(j.value("five_h",  json::array()));
        out_seven = parse_hist_array(j.value("seven_d", json::array()));
    }
    catch (...) {}
}

// 5h/7d 履歴キャッシュを直接上書き保存する
//
// apply_result が履歴を追加した回に呼ぶ。既存の usage/plan キャッシュと同じ流儀で
// テンポラリ→リネームは行わず ofstream で直接上書きする。（クラッシュ時は次回 parse 失敗となり
// 復元なしに退化するだけで許容する）
static void save_history_cache(const fs::path& path,
                               const std::vector<ClaudeHistorySample>& five,
                               const std::vector<ClaudeHistorySample>& seven) {
    if (path.empty()) return;
    try {
        json j;
        j["five_h"]  = hist_to_json_array(five);
        j["seven_d"] = hist_to_json_array(seven);
        std::ofstream ofs(path);
        ofs << j.dump();
    }
    catch (...) {}
}

// null 値を欠落と同一視して JSON から数値を読む
//
// Usage API はウィンドウ非アクティブ時や未使用項目に「キーは存在するが値は null」を返す。
// json::value() はこのケースでデフォルト値を返さず type_error.302 を投げるため使わない。
static double json_num(const nlohmann::json& j, const char* key, double def) {
    auto it = j.find(key);
    return (it != j.end() && it->is_number()) ? it->get<double>() : def;
}

// null 値を欠落と同一視して JSON から文字列を読む（欠落・null は空文字）
static std::string json_str(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

// null 値を欠落と同一視して JSON から bool を読む
static bool json_bool(const nlohmann::json& j, const char* key, bool def) {
    auto it = j.find(key);
    return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
}

// Usage API レスポンス JSON を ClaudeMetrics に反映する
//
// do_fetch（API/キャッシュ経由）と init（前回キャッシュ復元）で共有する。
// usage_j が null の場合は何もしない。成功時のみ result.avail を true にし、
// キャッシュ JSON に付与された "_ts"（do_fetch がキャッシュ保存時に付与、新規取得・
// キャッシュヒット・起動時復元のいずれでも保持）を result.usage_ts に入れ、
// result.fetched_at（画面表示用の取得時刻鮮度インジケータ）へ整形する。
// usage_ts は statusline 連携値との新旧比較（overlay_push）にも使う
static void apply_usage_json(const json& usage_j, ClaudeMetrics& result) {
    if (usage_j == nullptr) return;
    try {
        // ウィンドウ失効中（次の使用が始まっていない状態）は five_hour / seven_day の
        // フィールド値、またはオブジェクトごと null になる。null は「値なし」として扱い、
        // 使用率 0% / リセット時刻「-」/ resets_ts = -1（アクティブウィンドウ無し）へ落とす。
        const json empty_obj = json::object();
        auto section = [&](const char* key) -> const json& {
            auto it = usage_j.find(key);
            return (it != usage_j.end() && it->is_object()) ? *it : empty_obj;
        };
        const json& fh = section("five_hour");
        const json& sd = section("seven_day");
        // utilization は API から 0〜100 の % 値で返る
        result.five_h_pct  = static_cast<float>(json_num(fh, "utilization", 0.0));
        result.seven_d_pct = static_cast<float>(json_num(sd, "utilization", 0.0));

        std::string fh_resets_at = json_str(fh, "resets_at");
        std::string sd_resets_at = json_str(sd, "resets_at");
        format_reset_time(fh_resets_at, false, result.five_h_reset, _countof(result.five_h_reset));
        format_reset_time(sd_resets_at, true,  result.seven_d_reset, _countof(result.seven_d_reset));
        result.five_h_resets_ts  = parse_iso8601_utc(fh_resets_at);
        result.seven_d_resets_ts = parse_iso8601_utc(sd_resets_at);
        result.avail = true;
        result.five_h_avail  = true;
        result.seven_d_avail = true;

        const double fetched_ts = json_num(usage_j, "_ts", 0.0);
        result.usage_ts = fetched_ts;
        format_fetched_at(static_cast<time_t>(fetched_ts), result.fetched_at);

        // 超過料金情報（extra_usage）
        // 呼び出し元は前回値を引き継いだ result を渡すため、判定前に必ず未提供既定値へ
        // リセットする。レスポンスから extra_usage が消えた（欠落・null）場合に
        // 古い超過額と over 表示が残り続けるのを防ぐ（seven_d_scoped_pct と同じ契約）
        result.extra_enabled      = false;
        result.extra_used_dollars = 0.f;
        if (usage_j.contains("extra_usage") && usage_j.at("extra_usage").is_object()) {
            const json& eu = usage_j.at("extra_usage");
            result.extra_enabled      = json_bool(eu, "is_enabled", false);
            result.extra_used_dollars = static_cast<float>(json_num(eu, "used_credits", 0.0)) / 100.f;
        }

        // モデルスコープ 7d 使用率（limits 配列の kind=="weekly_scoped"）
        // Fable 等の上位モデル専用 7d 枠の消費率。特定モデル名では絞らず weekly_scoped の
        // 最初のエントリを採用する（現状 1 件のみ観測。モデル世代交代への耐性を優先）。
        // 呼び出し元は前回値を引き継いだ result を渡すため、走査前に必ず -1（未提供）へ
        // リセットする。エントリが消えた場合に古い値が残り続けるのを防ぐ
        result.seven_d_scoped_pct = -1.f;
        if (usage_j.contains("limits") && usage_j.at("limits").is_array()) {
            for (const auto& lim : usage_j.at("limits")) {
                if (lim.is_object() && json_str(lim, "kind") == "weekly_scoped") {
                    result.seven_d_scoped_pct = static_cast<float>(json_num(lim, "percent", -1.0));
                    break;
                }
            }
        }
    }
    catch (const nlohmann::json::exception& e) { log_error("%s", e.what()); }
}

// Plan API キャッシュ JSON（label 化済み）を ClaudeMetrics に反映する
//
// do_fetch（label 変換後）と init（キャッシュ復元）で共有する。
// plan_j は {label, _ts} 形式を前提（生の memberships 形式ではない）。
static void apply_plan_json(const json& plan_j, ClaudeMetrics& result) {
    if (plan_j == nullptr) return;
    try {
        std::string label = plan_j.value("label", "");
        strncpy_s(result.plan_label, sizeof(result.plan_label), label.c_str(), _TRUNCATE);
    }
    catch (const nlohmann::json::exception& e) { log_error("%s", e.what()); }
}

// Anthropic API beta ヘッダの値（OAuth エンドポイント有効化用）。API バージョン更新時は要変更。
static const char* BETA_HEADER = "oauth-2025-04-20";

// 失敗を記録し、失敗の有効期間が過ぎるまで再取得を抑止する
static void write_negative_cache(const fs::path& cache_path, double req_ts) {
    try {
        std::ofstream ofs(cache_path);
        ofs << json{{"error", true}, {"_ts", req_ts}}.dump();
    }
    catch (...) {}
}

// キャッシュヒット or API 取得を行うヘルパー
//
// キャッシュ有効期間内ならキャッシュを返す。ネガティブキャッシュ（"error" フィールドあり）は nullptr。
// キャッシュなし・期限切れなら HTTP GET を実行し、失敗時はエラーキャッシュを保存して nullptr を返す。
// cancel による中断は失敗に含めず、キャッシュを変えずに nullptr を返す。
// 戻り値に "_ts" が含まれていればキャッシュヒット、含まれなければ新規取得を示す。
static json fetch_or_cache(const fs::path& cache_path, double ttl,
                            const std::wstring& api_path, const std::string& token,
                            const std::atomic<uint32_t>& gen, uint32_t my_gen,
                            int* out_status = nullptr,
                            const std::atomic<bool>* cancel = nullptr) {
    json j = read_cache(cache_path, ttl);
    if (j != nullptr) {
        if (j.contains("error")) return nullptr;  // ネガティブキャッシュ
        return j;
    }
    if (token.empty()) return nullptr;

    // 応答後の時刻だと通信の所要時間だけ経過が短くなり、TTL と同じ周期の取得が 1 周期遅れるため、
    // 送信前の時刻を記録する
    const double req_ts = now_ts();
    std::string body = http_get(L"api.anthropic.com", api_path, token, BETA_HEADER, out_status, cancel);
    // 通信中に放棄されたスレッドは、新世代が書いたキャッシュをエラーで上書きしない
    if (my_gen != gen.load()) return nullptr;
    if (body.empty()) {
        if (cancel && cancel->load()) return nullptr;
        write_negative_cache(cache_path, req_ts);
        return nullptr;
    }
    try {
        return json::parse(body);
    }
    catch (const nlohmann::json::exception& e) {
        log_error("%s", e.what());
        write_negative_cache(cache_path, req_ts);
        return nullptr;
    }
}

// ネガティブキャッシュファイルを削除する（"error" フィールドが含まれている場合のみ）
static void clear_negative_cache(const fs::path& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return;
    try {
        auto j = json::parse(ifs);
        ifs.close();
        if (j.contains("error")) fs::remove(path);
    }
    catch (...) {}
}

// 間隙 key に対する nudge 発火権の要求
//
// 発火してよいなら true を返し、発火状態（キー・回数・時刻）を更新する。
// key はその間隙を識別する 5h resets_ts（終了ウィンドウが不明な間隙では番兵 1）。
//
// 判定は次の順で行う。
// - 大域下限：前回発火から NUDGE_RETRY_INTERVAL_MS 未満は、キーの異同に依らず拒否する
// - 再武装：前回発火から NUDGE_REARM_INTERVAL_MS 以上経過していたら新しい間隙とみなす
// - 新しい間隙（キー変化または再武装）：許可し、発火回数を 1 から数え直す
// - 同じ間隙の継続：NUDGE_MAX_ATTEMPTS 回まで再発火を許可する
// キーの異同は NUDGE_SAME_GAP_TOLERANCE_SEC 以内の差を同一とみなす許容差つきで比較する。
// 過去の resets_at を返し続ける間隙形式では、応答ごとの秒未満の揺れでキーが ±1 秒ずれ、
// 完全一致の比較では毎回「新しい間隙」になって発火回数の上限が効かないため。
// 番兵 1 と実時刻の差は常に許容差を超えるため、番兵と実時刻は同一にならない
//
// 再試行を設けた背景：nudge が成功すれば新しい 5h ウィンドウが始まり、呼び出し元が
// 監視対象を更新して間隙が解消する。しかし claude.exe の起動が空振りすると呼び出し元は
// 監視対象を更新せず key が変化しないため、キー一致のみで抑止すると以後アプリ再起動まで
// 二度と発火しない状態に陥る。実際にサブアカウントで 2 日以上発火が止まる事象が起きた。
// 再武装を設けた背景：resets_at が常に null のアカウントではキーが番兵 1 に固定され、
// キー変化による数え直しが起きない。回数上限だけでは使い切り後に恒久停止するため、
// 時間経過でも数え直す。
bool ClaudeCollector::claim_nudge(time_t key) {
    uint64_t tick = GetTickCount64();

    // 大域下限（初回発火は last_nudge_tick_ == 0 なので通す）
    if (last_nudge_tick_ != 0 && tick - last_nudge_tick_ < NUDGE_RETRY_INTERVAL_MS) return false;

    bool rearm = (last_nudge_tick_ != 0 && tick - last_nudge_tick_ >= NUDGE_REARM_INTERVAL_MS);
    const time_t key_diff = key - last_nudge_resets_ts_;
    const bool same_gap = last_nudge_resets_ts_ > 0 &&
                          key_diff >= -NUDGE_SAME_GAP_TOLERANCE_SEC &&
                          key_diff <= NUDGE_SAME_GAP_TOLERANCE_SEC;
    if (!same_gap || rearm) {
        last_nudge_resets_ts_ = key;
        nudge_attempts_       = 1;
        last_nudge_tick_      = tick;
        return true;
    }

    if (nudge_attempts_ >= NUDGE_MAX_ATTEMPTS) return false;

    ++nudge_attempts_;
    last_nudge_tick_ = tick;
    return true;
}

// 直近 nudge プロセスの終了確認と終了コードの記録
//
// ノンブロッキングでポーリングする。終了していれば終了コードをログへ残し、ハンドルを解放する。
// 未終了なら何もせず次回の呼び出しへ持ち越す。ノンブロッキングなのはフェッチスレッドを
// 待たせないため。claude.exe の所要（数秒〜数十秒）はフェッチ周期（60 秒）内に収まるため、
// 実用上 1 周期で回収できる。
//
// 終了コードは空振りの診断材料として記録する。非 0 は起動失敗が確定するが、0 でも消費に
// 至ったとは限らない（Usage API への反映は別途 5h 使用率で確認する）。
// 終了コードの取得に失敗したときは、根拠のない値を残さないよう取得不能である旨をログする。
void ClaudeCollector::reap_nudge() {
    if (!nudge_proc_) return;
    if (WaitForSingleObject(nudge_proc_, 0) != WAIT_OBJECT_0) return;

    DWORD code = 0;
    if (!GetExitCodeProcess(nudge_proc_, &code)) {
        log_error("claude nudge: exited but GetExitCodeProcess failed (err=%lu, account=%d)",
                  GetLastError(), account_index_);
    }
    else if (code != 0) {
        log_error("claude nudge: exited with code %lu (account=%d)", code, account_index_);
    }
    else {
        log_info("claude nudge: exited with code %lu (account=%d)", code, account_index_);
    }
    CloseHandle(nudge_proc_);
    nudge_proc_ = nullptr;
}

// 5h リセット通過後の未消費間隙 nudge：claude.exe を環境変数で構成して起動する
//
// presumed = false は取得済みの使用率データ（キャッシュを含む）で間隙を検知した通常発火、true は
// フェッチ失敗（ERR）中に監視対象の時計通過だけを根拠とする推定発火を示す。動作は同一でログ文言のみ区別する。
//
// メイン（config_dir_ 空）は親プロセス環境から CLAUDE_CONFIG_DIR を除いた環境で起動する。
// サブ（config_dir_ 非空）は親プロセス環境 + CLAUDE_CONFIG_DIR=<config_dir_> を加えた一時環境で
// 起動する。Claude CLI には --config-dir コマンドオプションが存在せず、設定ディレクトリの上書きは
// CLAUDE_CONFIG_DIR 環境変数経由でのみ可能なため。sysmeters 自身のプロセス親環境は変更せず、
// CreateProcess の lpEnvironment で子プロセスにだけ設定する。
//
// 起動したプロセスのハンドルは終了コード回収のため nudge_proc_ に保持する。
// 前回起動分が未終了のまま残っていれば監視を諦め、ハンドルだけ手放してプロセス自体は放置する。
// claim_nudge の大域下限により発火間隔はフェッチ周期の数十倍が保証されるため、
// ここに来る時点で前回は異常な長時間実行だと判断できる。
void ClaudeCollector::run_nudge(bool presumed) {
    log_info("claude nudge: 5h window gap %s, running (account=%d, attempt=%d/%d): %s",
             presumed ? "presumed (usage fetch failing)" : "detected",
             account_index_, nudge_attempts_, NUDGE_MAX_ATTEMPTS, nudge_cmd_.c_str());

    reap_nudge();
    if (nudge_proc_) {
        log_error("claude nudge: previous process still running, stop tracking it (account=%d)",
                  account_index_);
        CloseHandle(nudge_proc_);
        nudge_proc_ = nullptr;
    }

    // nudge_cmd_（UTF-8）を Wide へ変換する。CreateProcessW の第 2 引数は書き換え可能バッファ
    int wlen = MultiByteToWideChar(CP_UTF8, 0, nudge_cmd_.c_str(), -1, nullptr, 0);
    if (wlen <= 0) {
        log_error("claude nudge: MultiByteToWideChar failed (err=%lu)", GetLastError());
        return;
    }
    std::vector<wchar_t> wcmd(static_cast<size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, 0, nudge_cmd_.c_str(), -1, wcmd.data(), wlen);

    // 親環境変数から CLAUDE_CONFIG_DIR を除いた環境ブロックを構築する。サブの場合だけ自前の値を加える。
    // メインでも除くのは、sysmeters の起動元が別アカウントの値を持つと、そのアカウントで起動するため
    std::vector<wchar_t> env_block;
    LPWCH parent = GetEnvironmentStringsW();
    if (!parent) {
        log_error("claude nudge: GetEnvironmentStringsW failed (err=%lu)", GetLastError());
        return;
    }
    const std::wstring key_eq = L"CLAUDE_CONFIG_DIR=";
    for (const wchar_t* p = parent; *p; p += wcslen(p) + 1) {
        size_t entry_len = wcslen(p);
        // 既存の CLAUDE_CONFIG_DIR は除外する
        if (entry_len >= key_eq.size() &&
            _wcsnicmp(p, key_eq.c_str(), key_eq.size()) == 0) {
            continue;
        }
        env_block.insert(env_block.end(), p, p + entry_len);
        env_block.push_back(L'\0');
    }
    FreeEnvironmentStringsW(parent);

    if (!config_dir_.empty()) {
        env_block.insert(env_block.end(), key_eq.begin(), key_eq.end());
        env_block.insert(env_block.end(), config_dir_.begin(), config_dir_.end());
        env_block.push_back(L'\0');
    }
    env_block.push_back(L'\0');  // 環境ブロックは二重 NUL 終端

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    if (CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | NORMAL_PRIORITY_CLASS,
                       env_block.data(), nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        nudge_proc_ = pi.hProcess;
    }
    else {
        log_error("claude nudge: CreateProcess failed (err=%lu)", GetLastError());
    }
}

// バックグラウンドで Usage API + Account API を叩く
void ClaudeCollector::do_fetch() {
    // 自世代を捕獲する。update() の watchdog 発火や新スレッド起動で fetch_gen_ が進んでいれば、
    // キャッシュ保存・pending_ 更新・WM_CLAUDE_DONE 通知・fetching_ 復帰をスキップし、遅延復帰した
    // 旧スレッドが新世代の状態を破壊しないようにする
    uint32_t my_gen = fetch_gen_.load();

    // 前回 nudge プロセスの終了コードをフェッチ周期のポーリングとして回収する。
    // 放棄された旧スレッドが nudge 状態に触れると二重 CloseHandle になり得るため、排他を取れた
    // 自世代だけが回収する。待たずに try_to_lock とするのは、旧スレッドが排他を持ったまま
    // 固まっても、新世代の取得（ハングからの自動復旧）を止めないため。次の周期で再試行する
    {
        std::unique_lock<std::mutex> lock(nudge_mutex_, std::try_to_lock);
        if (lock.owns_lock() && my_gen == fetch_gen_.load()) reap_nudge();
    }

    // 初回フェッチ時はネガティブキャッシュを削除し、前回の失敗による取得抑止を解除する
    // （TTL 内の正常キャッシュはそのまま使う）
    if (first_fetch_.load()) {
        clear_negative_cache(cache_usage_path_);
        clear_negative_cache(cache_plan_path_);
        first_fetch_.store(false);
    }

    // API エラーやキャッシュ無効期間中も前回の有効データを保持する
    ClaudeMetrics result;
    { std::lock_guard<std::mutex> lock(result_mutex_); result = pending_; }

    // 毎時 0 分はキャッシュの有効期間にかかわらず最新データを取得する。
    // 正常キャッシュを先に削除すると、取得の中断時に次回起動時の復元値を失うため、ファイルは残す
    time_t now_t = static_cast<time_t>(now_ts());
    struct tm local_t{};
    localtime_s(&local_t, &now_t);
    if (local_t.tm_min == 0) {
        clear_negative_cache(cache_usage_path_);
        clear_negative_cache(cache_plan_path_);
        force_usage_fetch_.store(true);
        force_plan_fetch_.store(true);
    }

    std::string token = get_token();
    // トークン未取得＝ログアウト状態の判定。有効なキャッシュがなくトークンも空のとき、
    // fetch_or_cache は HTTP を試みず nullptr を返すため、失敗ログもネガティブキャッシュも残らない。
    // 表示側が通信障害の Err と区別して Logout を点灯できるよう、フラグとして毎フェッチで更新する
    result.token_missing = token.empty();

    // --- Usage API ---
    int usage_status = 0;
    const double usage_req_ts = now_ts();  // 送信前の時刻を記録する理由は fetch_or_cache を参照
    const double usage_ttl = force_usage_fetch_.load() ? 0.0 : usage_ttl_;
    json usage_j = fetch_or_cache(cache_usage_path_, usage_ttl, L"/api/oauth/usage", token, fetch_gen_, my_gen, &usage_status, &shutdown_);
    // 放棄された旧スレッドはキャッシュの保存にも状態の更新にも進まない。
    // fetching_ は新世代のものなので触れない
    if (my_gen != fetch_gen_.load()) return;
    if (usage_j == nullptr && !token.empty()) {
        log_error("Claude Usage API failed");
        // 401 は認証切れ → 次回フェッチ時にネガティブキャッシュを削除して即再取得させる
        if (usage_status == 401) first_fetch_.store(true);
    }
    if (usage_j != nullptr && !usage_j.contains("_ts")) {
        // 新規 API 取得 → タイムスタンプを付与してキャッシュ保存
        try {
            usage_j["_ts"] = usage_req_ts;
            std::ofstream ofs(cache_usage_path_);
            ofs << usage_j.dump();
            ofs.close();
            if (ofs) force_usage_fetch_.store(false);
        }
        catch (const nlohmann::json::exception& e) { log_error("%s", e.what()); }
    }

    apply_usage_json(usage_j, result);
    result.fetch_error = (usage_j == nullptr);
    // 取得に失敗した間は下ろさない。下ろすと、古い前回値を現在の値として履歴と警告に使ってしまう
    if (usage_j != nullptr)
        result.five_h_restored = result.seven_d_restored = result.extras_restored = false;
    // キャッシュヒットした古い API 値で、より新しい statusline 連携値を巻き戻さないよう重ね直す。
    // 後続の nudge 判定も新しい方の 5h resets_ts を見る
    {
        std::lock_guard<std::mutex> lock(result_mutex_);
        overlay_push(result);
    }

    // --- 5h リセット通過の nudge（claude.exe 起動による次ウィンドウの消費促進）---
    // アクティブな 5h ウィンドウ（未来の resets_ts）を監視対象として記憶し、
    // 「監視対象が過去 かつ 現在アクティブウィンドウが無い」＝リセット通過後に消費が
    // 始まっていない間隙を検知したら nudge_cmd を起動する。発火は間隙につき初回を含め
    // NUDGE_MAX_ATTEMPTS 回までで、空振りして間隙が続くときのみ claim_nudge が再発火を許可する。
    // 間隙は API の応答形式 2 通りで現れる：resets_at が null になる形式（rts = -1）と、
    // 過去の resets_at を返し続ける形式（rts が過去値）。
    // 監視対象は init 時のキャッシュ復元値でも種付けされるため、起動直後の間隙でも発火する。
    // nudge が機能して新ウィンドウが始まれば監視対象の更新側へ入るため、重複発火しない。
    // 監視対象の更新は usage_j の成否に依らず result の 5h resets_ts が未来なら行う。
    // ERR 中でも statusline 連携（上の overlay_push）で新ウィンドウを確認できた場合があり、
    // そのときは消費が始まっているため発火しない。
    // フェッチ失敗（ERR）中で新ウィンドウも確認できないときは、把握済み監視対象のリセット時刻通過を
    // 時計だけで確定できるため推定発火する（下の else if）。新ウィンドウが既に始まっているかは
    // 確認できないが、誤発火コストは極小（デフォルト cmd は haiku への極小プロンプト 1 回）で、
    // 重複は claim_nudge が抑止する。401 認証切れ由来の ERR では claude.exe 起動がトークンを更新し
    // ERR 自体を治癒する副次効果もある。監視対象が未観測（-1）の間は根拠が無いため発火しない。
    // nudge 状態に触れるのは、排他を取れた自世代のスレッドだけとする。取れなければこの回の判定を
    // 飛ばす（理由は先頭の reap_nudge と同じ）。
    // 終了要求が出ていれば判定しない。終了処理中に claude.exe を起動せず、発火の権利も次回の起動に残す
    {
        std::unique_lock<std::mutex> lock(nudge_mutex_, std::try_to_lock);
        if (!shutdown_.load() && lock.owns_lock() && my_gen == fetch_gen_.load()) {
            time_t now = static_cast<time_t>(now_ts());
            time_t rts = result.five_h_resets_ts;   // -1 = アクティブウィンドウ無し（API null 応答）
            if (rts > now) {
                watched_5h_resets_ts_ = rts;
                nudge_attempts_ = 0;   // 間隙が解消した＝再試行の必要が無くなった
            }
            else if (usage_j != nullptr && result.avail) {
                if (nudge_enable_) {
                    // usage_j はキャッシュヒットの値でもよい。リセット前に取得した値で判定するため、
                    // リセット直後に消費が始まっていても発火し得るが、ERR 経路と同じく低コストの誤発火として
                    // 許容する。新規取得を待つと、発火が最大で取得間隔分（設定上限 1200 秒）遅れる。
                    // 終了したウィンドウの識別子が不明なケース（null 形式の間隙中に起動し、キャッシュにも
                    // resets_at が残っていない）は固定キー 1 で発火させる。重複は claim_nudge が抑止できる
                    time_t ended = (rts > 0) ? rts
                                 : (watched_5h_resets_ts_ > 0) ? watched_5h_resets_ts_ : 1;
                    if (ended <= now && claim_nudge(ended)) {
                        run_nudge(false);
                    }
                }
            }
            else if (usage_j == nullptr && nudge_enable_ && watched_5h_resets_ts_ > 0) {
                // ERR 経路：監視対象の時計通過のみを根拠に推定発火する。キーに watched 値を記録する
                // ため、ERR 復旧後の成功フェッチが同じ間隙を検知しても即座には再発火しない
                if (watched_5h_resets_ts_ <= now && claim_nudge(watched_5h_resets_ts_)) {
                    run_nudge(true);
                }
            }
        }
    }

    // --- Account API（プランラベル）---
    // shutdown 要求時は次のリクエストへ進まず早期終了する
    if (shutdown_.load()) { fetching_.store(false); return; }

    const double plan_ttl = force_plan_fetch_.load() ? 0.0 : 3600.0;
    json plan_j = fetch_or_cache(cache_plan_path_, plan_ttl, L"/api/oauth/account", token, fetch_gen_, my_gen, nullptr, &shutdown_);
    // 放棄された旧スレッドはキャッシュの保存にも状態の更新にも進まない。
    // fetching_ は新世代のものなので触れない
    if (my_gen != fetch_gen_.load()) return;
    if (plan_j != nullptr && !plan_j.contains("_ts")) {
        // 新規 API 取得 → tier→label 変換してキャッシュ保存
        try {
            auto& ms = plan_j["memberships"];
            if (!ms.is_array() || ms.empty()) {
                log_error("Claude Plan API: no memberships");
                plan_j = nullptr;
            }
            else {
                // memberships を全走査して最も高位の Claude Code 対応プランを選ぶ。
                // 背景：Team 契約者は memberships[0] が個人 Organization（tier=default_claude_ai）で、
                //       Team 組織は memberships[1] 以降に入る（実調査の結果。例： [1] name="Example Inc." tier="default_raven"
                //       capabilities=["chat","raven"]）。Anthropic Console API 用組織が紛れる場合もあり、
                //       capabilities が "chat" を含まない組織は Claude Code では使えないため評価対象から外す。
                // 優先順位：Max20 > Max5 > Max > Team > Pro > Free。（Anthropic の usage 枠の値付けに準拠）
                auto eval_org = [](const json& org) -> std::pair<int, std::string> {
                    if (!org.is_object()) return {-1, ""};
                    bool has_chat = false, has_raven = false, has_claude_max = false;
                    if (org.contains("capabilities") && org["capabilities"].is_array()) {
                        for (const auto& c : org["capabilities"]) {
                            if (!c.is_string()) continue;
                            const std::string s = c.get<std::string>();
                            if (s == "chat")        has_chat = true;
                            else if (s == "raven")  has_raven = true;
                            else if (s == "claude_max") has_claude_max = true;
                        }
                    }
                    if (!has_chat) return {-1, ""};
                    std::string tier;
                    if (org.contains("rate_limit_tier") && org["rate_limit_tier"].is_string())
                        tier = org["rate_limit_tier"].get<std::string>();
                    if (has_claude_max || tier.find("max") != std::string::npos) {
                        if (tier.find("20x") != std::string::npos) return {5, "Max20"};
                        if (tier.find("5x")  != std::string::npos) return {4, "Max5"};
                        return {3, "Max"};
                    }
                    if (has_raven || tier == "default_raven") return {2, "Team"};
                    if (tier.find("pro") != std::string::npos) return {1, "Pro"};
                    if (tier == "default_claude_ai")          return {0, "Free"};
                    // 既知 tier 判定をすべて通過した想定外の値を吸収する。将来追加プラン、Enterprise 等の
                    // 特殊枠、API レスポンス形式の変化が来た時の保険。生 tier 名を露出させても利用者に意味が
                    // 伝わらないため "unknown" に統一する。既知プラン（Free 含む）が同時に存在すれば、
                    // 並び順によらずそちらを優先するよう、rank は Free より低くする。
                    return {-1, "unknown"};
                };
                int best_rank = -1;
                std::string label = "unknown";
                for (const auto& m : ms) {
                    auto [rank, l] = eval_org(m.value("organization", json::object()));
                    if (rank > best_rank) { best_rank = rank; label = l; }
                }

                plan_j = json{{"label", label}, {"_ts", now_ts()}};
                std::ofstream ofs(cache_plan_path_);
                ofs << plan_j.dump();
                ofs.close();
                if (ofs) force_plan_fetch_.store(false);
            }
        }
        catch (const nlohmann::json::exception& e) {
            log_error("%s", e.what());
            plan_j = nullptr;
        }
    }

    apply_plan_json(plan_j, result);

    // 世代不一致（自スレッドは watchdog で既に捨てられている）なら pending_ / 通知 / fetching_ を
    // 触らずに終了する。新世代のスレッドがすでに動いているため、pending_ を古い値で汚す・
    // fetching_ を誤って false にして watchdog を無効化するのを防ぐ。
    // 確認から fetching_ の復帰までを 1 つのロックで囲むのは、途中で update() に世代を
    // 進められると確認の意味がなくなるため（update() 側も同じロックの中で世代を進める）
    {
        std::lock_guard<std::mutex> lock(result_mutex_);
        if (my_gen != fetch_gen_.load()) return;
        // Account API 取得の間に poll_statusline が取り込んだ連携値を、書き戻しで消さないよう重ね直す
        overlay_push(result);
        pending_ = result;
        // wParam にアカウント識別子を載せる（0=Main, 1=Sub）。受信側は wParam で apply_result の振り分けを行う
        if (HWND wnd = notify_wnd_.load()) PostMessage(wnd, WM_CLAUDE_DONE, static_cast<WPARAM>(account_index_), 0);
        fetching_.store(false);
    }
}

DWORD WINAPI ClaudeCollector::fetch_thread(LPVOID param) {
    reinterpret_cast<ClaudeCollector*>(param)->do_fetch();
    return 0;
}

// Claude 関連キャッシュのディレクトリ（%LOCALAPPDATA%\sysmeters）を返す。無ければ作成する
//
// テンポラリ（旧保存先）は OS やユーザの掃除で消え、再起動時の履歴復元ができなくなるため
// 移した。exe ディレクトリ配下にしないのは、Scoop が更新時にバージョンディレクトリを作り直し、
// manifest の persist 指定なしではキャッシュが消えるため。
// 旧テンポラリのファイルは移行しない（履歴は delta_window_min / delta_window_7d_min 分の再蓄積で
// 復帰する。デフォルトは 5h が 5 分、7d が 12 時間）。
// 常駐側（init）と statusline 連携の書き出し側（write_claude_statusline）が同じ場所を共有する。
// 取得・作成に失敗したときは空 path を返す
static fs::path claude_cache_dir() {
    wchar_t appdata[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, appdata))) return {};
    fs::path cache_dir = fs::path(appdata) / L"sysmeters";
    int dir_err = SHCreateDirectoryExW(nullptr, cache_dir.c_str(), nullptr);
    if (dir_err != ERROR_SUCCESS && dir_err != ERROR_ALREADY_EXISTS && dir_err != ERROR_FILE_EXISTS)
        return {};
    return cache_dir;
}

// statusline 連携ファイルのパス（claude-statusline{suffix}.json。suffix はメイン ""、サブ "-sub"）
static fs::path statusline_push_path(const fs::path& cache_dir, const std::string& suffix) {
    return cache_dir / ("claude-statusline" + suffix + ".json");
}

// statusline 連携で受理する resets_at（epoch 秒）の上限（排他）。
// parse_iso8601_utc の年上限 2200 に揃えた 2201-01-01T00:00:00Z。
// gmtime_s の上限（3000 年頃）を超える値は format_reset_ts の変換を失敗させ、曜日配列の範囲外読み出しに至る。
// 連携ファイルは同一ユーザの任意プロセスが書けるため、入力値は信用せずここで弾く
static constexpr double PUSH_RESETS_TS_MAX = 7289654400.0;

// statusline 形式のウィンドウオブジェクト（{"used_percentage": n, "resets_at": epoch}）を読む
// 両フィールドが数値で resets_at が (0, PUSH_RESETS_TS_MAX) の範囲内のときだけ true。
// 欠落・null・型違い・範囲外は「そのウィンドウの情報なし」として false
static bool parse_push_window(const json& parent, const char* key, double& pct, double& rts) {
    auto it = parent.find(key);
    if (it == parent.end() || !it->is_object()) return false;
    pct = json_num(*it, "used_percentage", -1.0);
    rts = json_num(*it, "resets_at", -1.0);
    return pct >= 0.0 && rts > 0.0 && rts < PUSH_RESETS_TS_MAX;
}

// 連携ファイルの 1 ウィンドウ分を記録し、同じセッションの前回値から変わったときだけ latest へ採用
static bool take_changed_window(const json& push, const char* key, double ts, bool first_seen,
                                ClaudePushWindow& seen, ClaudePushWindow& latest) {
    double pct = 0.0, rts = 0.0;
    if (!parse_push_window(push, key, pct, rts)) return false;
    const ClaudePushWindow cur{ts, static_cast<float>(pct), static_cast<time_t>(rts)};
    const bool changed = !first_seen && (cur.pct != seen.pct || cur.resets_ts != seen.resets_ts);
    seen = cur;
    if (!changed) return false;
    latest = cur;
    return true;
}

// 表示中のデータより新しい連携値をウィンドウ単位で m へ反映
bool ClaudeCollector::overlay_push(ClaudeMetrics& m) const {
    const double base_ts = m.usage_ts;
    const time_t now = static_cast<time_t>(now_ts());
    auto usable = [&](const ClaudePushWindow& w) { return w.ts > base_ts && w.resets_ts > now; };
    const bool use_five  = usable(push_.five_h);
    const bool use_seven = usable(push_.seven_d);
    if (!use_five && !use_seven) return false;

    double applied_ts = base_ts;
    if (use_five) {
        m.five_h_pct       = push_.five_h.pct;
        m.five_h_resets_ts = push_.five_h.resets_ts;
        format_reset_ts(push_.five_h.resets_ts, false, m.five_h_reset, _countof(m.five_h_reset));
        applied_ts = max(applied_ts, push_.five_h.ts);
        m.five_h_avail     = true;
        m.five_h_restored  = false;
    }
    if (use_seven) {
        m.seven_d_pct       = push_.seven_d.pct;
        m.seven_d_resets_ts = push_.seven_d.resets_ts;
        format_reset_ts(push_.seven_d.resets_ts, true, m.seven_d_reset, _countof(m.seven_d_reset));
        applied_ts = max(applied_ts, push_.seven_d.ts);
        m.seven_d_avail     = true;
        m.seven_d_restored  = false;
    }
    m.usage_ts = applied_ts;
    format_fetched_at(static_cast<time_t>(m.usage_ts), m.fetched_at);
    m.avail = true;
    return true;
}

// statusline 連携ファイルの更新の取り込み
bool ClaudeCollector::poll_statusline() {
    if (cache_push_path_.empty()) return false;
    std::error_code ec;
    fs::file_time_type mtime = fs::last_write_time(cache_push_path_, ec);
    if (ec || mtime == push_mtime_) return false;
    const json j = read_cache_raw(cache_push_path_);
    if (!j.is_object()) return false;
    // 読めたときだけ記録する。先に記録すると、読み取りに失敗した更新を二度と取り込まない
    push_mtime_ = mtime;
    const std::string session = json_str(j, "session_id");
    const double ts = json_num(j, "_ts", 0.0);
    if (session.empty() || ts <= 0.0) return false;

    std::lock_guard<std::mutex> lock(result_mutex_);
    const auto [it, first_seen] = push_seen_.try_emplace(session);
    ClaudePush& seen = it->second;
    const bool five_changed  = take_changed_window(j, "five_hour", ts, first_seen, seen.five_h, push_.five_h);
    const bool seven_changed = take_changed_window(j, "seven_day", ts, first_seen, seen.seven_d, push_.seven_d);
    return (five_changed || seven_changed) && overlay_push(pending_);
}

void ClaudeCollector::init(HWND notify_wnd, int account_index,
                           const std::wstring& config_dir, const std::string& cache_suffix,
                           int usage_interval_sec,
                           bool nudge_enable, const std::string& nudge_cmd) {
    notify_wnd_.store(notify_wnd);
    account_index_ = account_index;
    usage_ttl_ = static_cast<double>(usage_interval_sec);
    nudge_enable_ = nudge_enable;
    nudge_cmd_    = nudge_cmd;
    config_dir_   = config_dir;

    // インスタンス固有の credentials/キャッシュパスを構築する
    // ホームディレクトリやキャッシュディレクトリの取得に失敗した場合は空 path のままにし、
    // 後段の I/O は静かに失敗させる（既存挙動互換）
    // config_dir が空のときはメイン（~/.claude）、非空のときはサブ（指定ディレクトリ直下）から credentials を読む
    if (!config_dir.empty()) {
        creds_path_ = fs::path(config_dir) / L".credentials.json";
    }
    else {
        wchar_t home[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, 0, home))) {
            creds_path_ = fs::path(home) / L".claude" / L".credentials.json";
        }
    }
    // 取得・作成に失敗したときはパスを空のままにし、後段の I/O は静かに失敗させる（既存契約）
    fs::path cache_dir = claude_cache_dir();
    if (!cache_dir.empty()) {
        // メインは既存ファイル名と互換になるよう suffix 空を維持する
        cache_usage_path_ = cache_dir / ("claude-usage-cache"   + cache_suffix + ".json");
        cache_plan_path_  = cache_dir / ("claude-plan-cache"    + cache_suffix + ".json");
        cache_hist_path_  = cache_dir / ("claude-history-cache" + cache_suffix + ".json");
        cache_push_path_  = statusline_push_path(cache_dir, cache_suffix);
    }

    // API 取得完了までの空白を埋めるため、TTL 無視で前回キャッシュを表示専用の暫定値として読み込む
    ClaudeMetrics result;
    result.five_h_restored = result.seven_d_restored = result.extras_restored = true;
    apply_usage_json(read_cache_raw(cache_usage_path_), result);
    apply_plan_json (read_cache_raw(cache_plan_path_),  result);

    // 5h/7d 履歴キャッシュを読み込み、起動直後の apply_result 初回呼び出しで
    // out 側の履歴（空）へ一度だけ種付けする。（詳細は apply_result 宣言部のコメント参照）
    load_history_cache(cache_hist_path_, restored_hist5_, restored_hist7_);

    // 起動直後の間隙検知を可能にするため、復元したキャッシュの 5h resets_ts を監視対象として
    // 種付けする。過去値でも可：フェッチ成功時にアクティブウィンドウが無ければ即 nudge となる
    if (result.five_h_resets_ts > 0) watched_5h_resets_ts_ = result.five_h_resets_ts;

    std::lock_guard<std::mutex> lock(result_mutex_);
    pending_ = result;
}

// PEB の必要分のみ独自定義する
// 64bit プロセスの PEB レイアウトは Windows 10 / 11 で安定しているが、Microsoft 文書上は不安定領域。
// 失敗時はフォールバックで main 扱いとし、サブの誤分類は許容する設計
using NtQueryInformationProcessFn = LONG (NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
struct ProcessBasicInformationLite {
    LONG      ExitStatus;
    PVOID     PebBaseAddress;
    ULONG_PTR AffinityMask;
    LONG      BasePriority;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR InheritedFromUniqueProcessId;
};
// 64bit PEB の ProcessParameters は offset 0x20
// RTL_USER_PROCESS_PARAMETERS の Environment は offset 0x80（環境変数ブロックへの PVOID）
static constexpr SIZE_T PEB_OFFSET_PROCESS_PARAMS_X64       = 0x20;
static constexpr SIZE_T UPP_OFFSET_ENVIRONMENT_X64          = 0x80;

// ntdll!NtQueryInformationProcess を 1 度だけ取得する
// magic static は C++11 でスレッドセーフな単一回初期化が言語規格上保証されているため、
// 関数内 static 変数の遅延初期化に潜む二重チェックロック問題を回避できる
static NtQueryInformationProcessFn get_nt_query_info() {
    static const NtQueryInformationProcessFn fn = []() -> NtQueryInformationProcessFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return nullptr;
        return reinterpret_cast<NtQueryInformationProcessFn>(
            GetProcAddress(ntdll, "NtQueryInformationProcess"));
    }();
    return fn;
}

// 指定 PID のプロセス環境変数から指定キーの値を返す
//
// CLAUDE_CONFIG_DIR のような特定キーの値を取り出すために PEB の Environment ブロックを読む。
// 失敗時は空文字を返す（呼び出し側で main 扱いにフォールバックされる）。
// 32bit プロセス（WoW64）は x64 PEB オフセットで読めないため空を返す。現行 claude.exe は
// 64bit のため実害なし、将来 32bit ビルドが配布されてもサブの誤分類は許容する設計
static std::wstring read_process_env_var(DWORD pid, const std::wstring& name) {
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!proc) return {};

    // WoW64（32bit プロセス）は x64 PEB レイアウトと不一致のため早期 return
    BOOL is_wow64 = FALSE;
    if (IsWow64Process(proc, &is_wow64) && is_wow64) {
        CloseHandle(proc);
        return {};
    }

    std::wstring result;
    const NtQueryInformationProcessFn nt = get_nt_query_info();
    if (nt) {
        ProcessBasicInformationLite pbi{};
        ULONG ret_len = 0;
        // ProcessBasicInformation = 0
        if (nt(proc, 0, &pbi, sizeof(pbi), &ret_len) == 0 && pbi.PebBaseAddress) {
            PVOID upp = nullptr;
            SIZE_T n = 0;
            // PEB から ProcessParameters のアドレスを読む
            if (ReadProcessMemory(proc,
                    reinterpret_cast<BYTE*>(pbi.PebBaseAddress) + PEB_OFFSET_PROCESS_PARAMS_X64,
                    &upp, sizeof(upp), &n) && n == sizeof(upp) && upp) {
                // ProcessParameters から環境変数ブロックの先頭アドレスを読む
                PVOID env_block = nullptr;
                if (ReadProcessMemory(proc,
                        reinterpret_cast<BYTE*>(upp) + UPP_OFFSET_ENVIRONMENT_X64,
                        &env_block, sizeof(env_block), &n) && n == sizeof(env_block) && env_block) {
                    // 環境変数ブロック（"KEY=VAL\0KEY=VAL\0...\0\0" の UTF-16）を最大 64KB まで、
                    // ページ境界に整列したチャンク単位で読み進める。
                    // ブロックのコミット済みサイズは通常数 KB で、先頭から 64KB を一括要求すると
                    // ReadProcessMemory が未コミット領域を跨いで全体失敗する。（この失敗により
                    // v1.23.1 まで環境変数が常に読めず、サブ判定が一度も機能していなかった）
                    // 各読み取りを 1 ページ内に収めれば、コミット済み範囲だけを確実に取得できる。
                    // EnvironmentSize フィールドのオフセットは OS バージョン間で不安定なため使わない
                    constexpr SIZE_T MAX_ENV_BYTES = 64 * 1024;
                    constexpr SIZE_T PAGE_BYTES    = 4096;
                    std::vector<wchar_t> buf;
                    buf.reserve(MAX_ENV_BYTES / sizeof(wchar_t));
                    SIZE_T total = 0;
                    while (total < MAX_ENV_BYTES) {
                        const ULONG_PTR addr = reinterpret_cast<ULONG_PTR>(env_block) + total;
                        SIZE_T chunk = PAGE_BYTES - (addr & (PAGE_BYTES - 1));  // 次のページ境界までに制限
                        if (total + chunk > MAX_ENV_BYTES) chunk = MAX_ENV_BYTES - total;
                        wchar_t page[PAGE_BYTES / sizeof(wchar_t)];
                        SIZE_T read = 0;
                        if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(addr), page, chunk, &read)
                            || read == 0) {
                            break;  // 未コミット領域に到達＝環境ブロックの終端より後ろ
                        }
                        buf.insert(buf.end(), page, page + read / sizeof(wchar_t));
                        total += read;
                        if (read < chunk) break;  // 部分読みはこれ以上進めない
                    }
                    if (!buf.empty()) {
                        const SIZE_T chars = buf.size();
                        const std::wstring prefix = name + L"=";
                        const wchar_t* p = buf.data();
                        const wchar_t* end = p + chars;
                        while (p < end && *p) {
                            // 各エントリは NUL 終端の wstring（読み取り範囲外にはみ出さないよう wcsnlen でクランプ）
                            size_t entry_len = wcsnlen(p, static_cast<size_t>(end - p));
                            if (entry_len >= prefix.size() &&
                                _wcsnicmp(p, prefix.c_str(), prefix.size()) == 0) {
                                result.assign(p + prefix.size(), p + entry_len);
                                break;
                            }
                            if (entry_len == static_cast<size_t>(end - p)) break;  // 終端未検出で範囲尽きた
                            p += entry_len + 1;
                        }
                    }
                }
            }
        }
    }
    CloseHandle(proc);
    return result;
}

// パス末尾のセパレータを 1 文字除去する
// GetFullPathNameW は入力の末尾セパレータ有無をそのまま結果に伝搬させるため、
// TOML の config_dir と各プロセスの CLAUDE_CONFIG_DIR で末尾 "\" の有無が食い違うと
// _wcsicmp が一致しなくなり、サブアカウント判定が失敗する。
// ドライブルート（"X:\"）はセパレータ除去でパス意味論が変わるため、長さ 3 以下は温存する
static void strip_trailing_sep(wchar_t* path) {
    size_t len = wcslen(path);
    if (len > 3 && (path[len - 1] == L'\\' || path[len - 1] == L'/')) {
        path[len - 1] = L'\0';
    }
}

// .claude ディレクトリのパスを比較用に正規化する（絶対パス化と末尾セパレータ除去）
// 比較は呼び出し側で _wcsicmp を使う。正規化に失敗したときは空文字を返す
static std::wstring normalize_dir(const std::wstring& dir) {
    if (dir.empty()) return {};
    wchar_t norm[MAX_PATH];
    DWORD len = GetFullPathNameW(dir.c_str(), MAX_PATH, norm, nullptr);
    if (len == 0 || len >= MAX_PATH) return {};
    strip_trailing_sep(norm);
    return norm;
}

void write_claude_statusline(const std::string& stdin_json, const std::wstring& sub_config_dir) {
    // 書き出し先アカウントの判定。statusline の JSON にはアカウントを示すフィールドが無く、
    // statusline プロセスが Claude Code から引き継ぐ CLAUDE_CONFIG_DIR だけが手掛かりになる。
    // 未設定はメイン（~/.claude）。どちらにも一致しない設定ディレクトリは sysmeters が表示しない
    // アカウントのため書かない（誤ったアカウントの表示を上書きしないため）
    std::string suffix;
    wchar_t env[MAX_PATH] = {};
    DWORD env_len = GetEnvironmentVariableW(L"CLAUDE_CONFIG_DIR", env, MAX_PATH);
    if (env_len >= MAX_PATH) return;
    if (env_len > 0) {
        std::wstring env_norm = normalize_dir(env);
        if (env_norm.empty()) return;
        std::wstring sub_norm = normalize_dir(sub_config_dir);
        wchar_t home[MAX_PATH] = {};
        std::wstring main_norm;
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, 0, home)))
            main_norm = normalize_dir((fs::path(home) / L".claude").wstring());
        if (!sub_norm.empty() && _wcsicmp(env_norm.c_str(), sub_norm.c_str()) == 0) suffix = "-sub";
        else if (!main_norm.empty() && _wcsicmp(env_norm.c_str(), main_norm.c_str()) == 0) suffix = "";
        else return;
    }

    // rate_limits の 5h/7d だけを抜き出す。両方欠ける（Pro/Max 以外、セッション初回応答前）なら書かない
    json out;
    try {
        json in = json::parse(stdin_json);
        if (!in.is_object()) return;
        const std::string session = json_str(in, "session_id");
        if (session.empty()) return;
        auto rl = in.find("rate_limits");
        if (rl == in.end() || !rl->is_object()) return;
        double pct = 0.0, rts = 0.0;
        if (parse_push_window(*rl, "five_hour", pct, rts))
            out["five_hour"] = {{"used_percentage", pct}, {"resets_at", rts}};
        if (parse_push_window(*rl, "seven_day", pct, rts))
            out["seven_day"] = {{"used_percentage", pct}, {"resets_at", rts}};
        if (out.is_null()) return;
        out["session_id"] = session;
        out["_ts"] = now_ts();
    }
    catch (...) { return; }

    fs::path cache_dir = claude_cache_dir();
    if (cache_dir.empty()) return;
    fs::path path = statusline_push_path(cache_dir, suffix);
    // 一時ファイルへ書いてから置換する。常駐側が 1 秒周期で読むため途中状態を見せないのと、
    // 同一アカウントの複数セッションが同時に書いても一時ファイルが衝突しないよう pid で分ける
    fs::path tmp = path;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs << out.dump();
        if (!ofs) { ofs.close(); std::error_code ec; fs::remove(tmp, ec); return; }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        fs::remove(tmp, ec);
    }
}

ClaudeSessionCount count_claude_sessions_split(const std::wstring& sub_config_dir) {
    ClaudeSessionCount result{};

    // サブ用パスを事前に正規化しておく
    // 構成済みでも正規化に失敗した場合は sub_norm 空のままになる。検知できない誤分類を避けるため
    // 区別してログに残す
    std::wstring sub_norm = normalize_dir(sub_config_dir);
    if (!sub_config_dir.empty() && sub_norm.empty()) {
        log_error("count_claude_sessions_split: GetFullPathNameW failed for sub_config_dir — all sessions counted as main");
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return result;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"claude.exe") == 0) {
                bool is_sub = false;
                if (!sub_norm.empty()) {
                    std::wstring env_norm = normalize_dir(
                        read_process_env_var(pe.th32ProcessID, L"CLAUDE_CONFIG_DIR"));
                    is_sub = !env_norm.empty() && _wcsicmp(env_norm.c_str(), sub_norm.c_str()) == 0;
                }
                if (is_sub) ++result.sub_count;
                else        ++result.main_count;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return result;
}

void ClaudeCollector::update(ClaudeMetrics& out) {
    // session_count は呼び出し側 (window.cpp) が count_claude_sessions_split で
    // メイン/サブ一括計算したものを書き込むため、ここでは触らない

    // ハング検知：fetching_ が true のまま FETCH_STALL_TIMEOUT_MS 以上経過している場合、
    // do_fetch スレッドが fetching_.store(false) に到達せず滞留したとみなす。
    // （WinHTTP 内部の無限待機など、http_get 側タイムアウトが効かないケースへの保険）
    // 経過時間は GetTickCount64 の単調時計で計測し、NTP 補正等の時計飛びに強くする。
    // スレッド自体は生きている可能性があるが、fetch_gen_ を進めるため、
    // 遅延復帰した旧スレッドは終端で pending_ / fetching_ を触らない。
    // TerminateThread はロック未解放・リソースリークの危険があるため使わない
    if (fetching_.load()) {
        uint64_t elapsed_ms = GetTickCount64() - fetch_start_tick_.load();
        if (elapsed_ms > FETCH_STALL_TIMEOUT_MS) {
            log_error("claude fetch stalled %llums (account=%d), resetting",
                      static_cast<unsigned long long>(elapsed_ms), account_index_);
            if (fetch_thread_) {
                // 終了済みの放棄ハンドルを先に刈り取る。放置すると WaitForMultipleObjects の
                // 上限（64 本）へ到達し、wait_shutdown() が常に失敗するため
                for (auto it = abandoned_threads_.begin(); it != abandoned_threads_.end();) {
                    if (WaitForSingleObject(*it, 0) == WAIT_OBJECT_0) {
                        CloseHandle(*it);
                        it = abandoned_threads_.erase(it);
                    }
                    else {
                        ++it;
                    }
                }
                // ハンドルは閉じずに放棄リストへ退避する。閉じてしまうと wait_shutdown() が
                // このスレッドの終了を待てず、本体解放後に生き残ったスレッドが解放済み
                // メンバへ触れる use-after-free 経路になるため
                abandoned_threads_.push_back(fetch_thread_);
                fetch_thread_ = nullptr;
            }
            {
                // 旧スレッドの「世代確認から fetching_ の復帰まで」に割り込まないよう同じロックを取る
                std::lock_guard<std::mutex> lock(result_mutex_);
                fetch_gen_.fetch_add(1);  // 旧スレッドを非現世代に格下げ
                fetching_.store(false);
            }
            // 停滞中に書かれた可能性のあるネガティブキャッシュを次回強制無視し、即再取得させる
            first_fetch_.store(true);
        }
    }

    if (!fetching_.load()) {
        // fetching_ は do_fetch 終端でスレッド終了より一足先に false になるため、
        // この時点でスレッドが未終了のことがある。その場合はクローズと再起動を見送り、
        // 次回タイマーで回収する。（実行中スレッドのハンドルを閉じないための意図的な遅延）
        if (fetch_thread_ && WaitForSingleObject(fetch_thread_, 0) == WAIT_OBJECT_0) {
            CloseHandle(fetch_thread_);
            fetch_thread_ = nullptr;
        }
        if (!fetch_thread_) {
            fetch_gen_.fetch_add(1);
            fetch_start_tick_.store(GetTickCount64());
            fetching_.store(true);
            fetch_thread_ = CreateThread(nullptr, 0, fetch_thread, this, 0, nullptr);
            if (!fetch_thread_) fetching_.store(false);  // 起動失敗時は次回タイマーで再試行できるようリセット
        }
    }
}

void ClaudeCollector::apply_result(ClaudeMetrics& out, int delta_window_min, int delta_window_7d_min) {
    std::lock_guard<std::mutex> lock(result_mutex_);
    // セッション数・アカウントラベル・有効化フラグは window.cpp 側で管理しているため
    // pending_（fetch 結果）で上書きされないよう退避する。
    // 5h/7d 履歴も pending_ には無いため退避してから戻す
    int sessions = out.session_count;
    wchar_t label_keep[24];
    wcsncpy_s(label_keep, out.account_label, _TRUNCATE);
    bool enabled_keep = out.account_enabled;
    std::vector<ClaudeHistorySample> hist5_keep = std::move(out.five_h_history);
    std::vector<ClaudeHistorySample> hist7_keep = std::move(out.seven_d_history);
    // 起動直後の一度きりの種付け：out 側の履歴が空（アプリ起動後まだ 1 度も push していない）
    // かつ init() が復元した履歴が非空なら、それを種として採用する。
    // 採用後は復元メンバを明示的に空にし、以後の呼び出しで再利用されないようにする
    if (hist5_keep.empty() && !restored_hist5_.empty()) {
        hist5_keep = std::move(restored_hist5_);
        restored_hist5_.clear();
    }
    if (hist7_keep.empty() && !restored_hist7_.empty()) {
        hist7_keep = std::move(restored_hist7_);
        restored_hist7_.clear();
    }
    out = pending_;
    out.session_count = sessions;
    wcsncpy_s(out.account_label, label_keep, _TRUNCATE);
    out.account_enabled = enabled_keep;
    out.five_h_history  = std::move(hist5_keep);
    out.seven_d_history = std::move(hist7_keep);

    // 5h/7d 履歴に現在値を追加し、保持期間外を破棄する
    // データ未取得のウィンドウは履歴の信頼性が無いため push しない（5h と 7d で別々に判定する）。
    // 起動時に復元した前回値も、現在時刻のサンプルとして残すと直近の増加分を誤るため push しない。
    // 保持期間は (delta_window + 1) × 60 秒（N 分前のサンプル参照に必要な分 + バッファ 1 分）。
    // 7d ウィンドウのリセットで履歴はクリアしない。旧ウィンドウの高 pct サンプルが残っても、
    // 描画側の「増加分のみ描画」条件が影響を打ち消す。
    // push した回は cache_hist_path_ へ上書き保存し、アプリ再起動後も
    // init() 経由で直近の履歴（7d はデフォルト 12h 分）を復元できるようにする。（クラッシュ耐性優先の設計）
    // 直前サンプルから HIST_MIN_INTERVAL_SEC 未満なら push も保存も省く。statusline 連携の取り込みで
    // 本関数が最大 1 秒周期に呼ばれても、サンプル密度と保存頻度を API 取得周期と同程度に保つため。
    // 直前サンプルが未来時刻（時計の巻き戻り、復元値）のときは間隔判定せず push する（push が止まらないように）
    if (out.avail) {
        time_t now = time(nullptr);
        auto push_and_trim = [now](std::vector<ClaudeHistorySample>& hist, float pct, int win_min) {
            if (!hist.empty()) {
                time_t since = now - hist.back().ts;
                if (since >= 0 && since < HIST_MIN_INTERVAL_SEC) return false;
            }
            hist.push_back({now, pct});
            time_t cutoff = now - static_cast<time_t>(win_min + 1) * 60;
            // 時計の巻き戻りで時刻順が崩れることがあるため、並び順に頼らず全件を調べる
            std::erase_if(hist, [cutoff](const ClaudeHistorySample& s) { return s.ts < cutoff; });
            return true;
        };
        bool pushed5 = out.five_h_avail  && !out.five_h_restored
                    && push_and_trim(out.five_h_history,  out.five_h_pct,  delta_window_min);
        bool pushed7 = out.seven_d_avail && !out.seven_d_restored
                    && push_and_trim(out.seven_d_history, out.seven_d_pct, delta_window_7d_min);
        // 7d の保持時間は (delta_window_7d_min + 1) 分、サンプル間隔の下限は 30 秒なので、
        // デフォルト（720 分）で約 12h・約 1,500 サンプル・百 KB 未満、設定上限（2880 分）でも
        // 約 5,800 サンプル・百 KB 強に収まる。push のたびに書いても実害がない
        if (pushed5 || pushed7)
            save_history_cache(cache_hist_path_, out.five_h_history, out.seven_d_history);
    }
}

// 中断要求のみ。スレッドの完了は待たない
// 複数コレクタ（main/sub）を並行停止するため、フラグ立てと join 待ちを分離してある。
// 呼び出し側は両方の request_shutdown() を先に呼んでから wait_shutdown() を順に呼ぶことで、
// 中断を並行に進め、通常の停止待ちを短くする。中断フラグに応答しないハング時は
// 待ちが直列化し、合計で最大 15 秒 × 2 かかる
void ClaudeCollector::request_shutdown() {
    notify_wnd_.store(nullptr);

    // fetch スレッドへ中断を要求する。
    // 同期呼び出し進行中のリクエストハンドルを別スレッドから閉じるのは WinHTTP の禁止事項のため、
    // フラグ確認とタイムアウトによる自発終了に任せる
    shutdown_.store(true);
}

// スレッドの完了を待つ
// 各 WinHTTP 呼び出しは 1500ms タイムアウトで有界、読み取りループは周回ごとに shutdown
// フラグを確認するため、残存時間は「ブロック中の 1 操作のタイムアウト＋α」に収まる。
// 15 秒はその十分な余裕。現行スレッドと watchdog で放棄した旧スレッドをまとめて待ち、
// 全て終了を確認できたら true を返す。タイムアウト時は false を返し、呼び出し側に
// 「delete せず意図的にリークさせる」判断を委ねる。（残存スレッドの use-after-free 防止）
// false のときハンドルは閉じずに保持し直す。（生存中の可能性があるため。本体ごとリークする）
bool ClaudeCollector::wait_shutdown() {
    std::vector<HANDLE> hs = std::move(abandoned_threads_);
    abandoned_threads_.clear();
    if (fetch_thread_) {
        hs.push_back(fetch_thread_);
        fetch_thread_ = nullptr;
    }
    DWORD wr = hs.empty() ? WAIT_OBJECT_0
             : WaitForMultipleObjects(static_cast<DWORD>(hs.size()), hs.data(), TRUE, 15000);
    bool ok = (wr != WAIT_TIMEOUT && wr != WAIT_FAILED);
    if (ok) {
        for (HANDLE h : hs) CloseHandle(h);
        // nudge プロセスハンドルは fetch スレッド専用のため、その終了確認後にのみ解放できる。
        // 待機対象スレッドが 1 本も無いときも安全に解放できるため、この成功経路に含める。
        // 起動した claude.exe 自体は終了させず放置する（プロンプト実行を完遂させる）
        if (nudge_proc_) {
            CloseHandle(nudge_proc_);
            nudge_proc_ = nullptr;
        }
    }
    else {
        log_error("ClaudeCollector::shutdown fetch thread(s) did not exit (wait=%lu)", wr);
        abandoned_threads_ = std::move(hs);
    }
    return ok;
}
