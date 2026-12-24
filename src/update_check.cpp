// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#include "update_check.hpp"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include <json.hpp>
#include "logger.hpp"
#include <cwchar>

using json = nlohmann::json;

// GitHub API の host とパス（最新正式版リリース。pre-release / draft を除外）
static constexpr wchar_t GH_HOST[] = L"api.github.com";
static constexpr wchar_t GH_PATH[] = L"/repos/aviscaerulea/sysmeters/releases/latest";

// バージョン文字列から MAJOR.MINOR.PATCH を抽出する
//
// 先頭の "v"/"V" を除去し、"-" 以降（"-dirty" 等のサフィックス）を切り捨ててからパースする。
// 3 要素が揃わなければ false を返す（"dev" 等のパース不能文字列を弾く）。
static bool parse_version(const std::wstring& ver, int& major, int& minor, int& patch) {
    std::wstring s = ver;
    if (!s.empty() && (s[0] == L'v' || s[0] == L'V')) s = s.substr(1);
    auto dash = s.find(L'-');
    if (dash != std::wstring::npos) s = s.substr(0, dash);

    int a = 0, b = 0, c = 0;
    if (swscanf_s(s.c_str(), L"%d.%d.%d", &a, &b, &c) != 3) return false;
    major = a; minor = b; patch = c;
    return true;
}

// latest が current より新しいバージョンなら true を返す
//
// major→minor→patch の順で比較する。どちらかパース失敗時は false（更新通知を出さない）。
static bool is_newer_version(const std::wstring& latest, const std::wstring& current) {
    int lMaj, lMin, lPat, cMaj, cMin, cPat;
    if (!parse_version(latest,  lMaj, lMin, lPat)) return false;
    if (!parse_version(current, cMaj, cMin, cPat)) return false;
    if (lMaj != cMaj) return lMaj > cMaj;
    if (lMin != cMin) return lMin > cMin;
    return lPat > cPat;
}

// 更新確認 1 回にかける時間の上限（ms）
//
// 終了処理がこのスレッドの完了を待つため、応答の遅い相手でも終了が長引かないよう全体に上限を設ける。
// 終了処理の合計待ち時間は多重起動排他の待ち幅（main.cpp）にも影響する。
static constexpr DWORD CHECK_TIMEOUT_MS = 10000;

// 非同期リクエスト 1 件の完了待ちに使う状態
//
// 時間切れでハンドルを閉じた後にも WinHTTP はコールバックを呼ぶため、呼び出し側のスタックには置けない。
// 最後の通知（HANDLE_CLOSING）を受けたコールバックが解放する。
struct RequestContext {
    HANDLE done   = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // 1 操作の完了（自動リセット）
    bool   ok     = false;
    DWORD  bytes  = 0;     // 直前の読み取りで受信したバイト数（0 で本文の終端）
    char   buf[8192];

    ~RequestContext() { if (done) CloseHandle(done); }
};

// WinHTTP の状態通知を RequestContext へ反映する
static void CALLBACK on_request_status(HINTERNET, DWORD_PTR context, DWORD status, LPVOID, DWORD info_len) {
    auto* ctx = reinterpret_cast<RequestContext*>(context);
    if (!ctx) return;

    switch (status) {
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        delete ctx;
        return;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        ctx->bytes = info_len;
        ctx->ok    = true;
        break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        ctx->ok = true;
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
        ctx->ok = false;
        break;
    default:
        return;
    }
    SetEvent(ctx->done);
}

// 発行した非同期操作の完了を期限まで待ち、成功したかを返す
static bool wait_done(const RequestContext& ctx, ULONGLONG deadline) {
    const ULONGLONG now  = GetTickCount64();
    const DWORD     left = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
    if (WaitForSingleObject(ctx.done, left) != WAIT_OBJECT_0) {
        log_error("update check: deadline exceeded");
        return false;
    }
    return ctx.ok;
}

// リクエストを送信し、レスポンスボディを受け取る（失敗時は空文字）
static std::string exchange(HINTERNET req, RequestContext& ctx) {
    static constexpr size_t MAX_RESP_BYTES = 1 * 1024 * 1024;
    const ULONGLONG deadline = GetTickCount64() + CHECK_TIMEOUT_MS;

    if (!WinHttpSendRequest(req, nullptr, 0, nullptr, 0, 0, reinterpret_cast<DWORD_PTR>(&ctx)) ||
        !wait_done(ctx, deadline) ||
        !WinHttpReceiveResponse(req, nullptr) ||
        !wait_done(ctx, deadline)) {
        log_error("update check: request failed (offline?)");
        return {};
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        nullptr, &status_code, &status_size, nullptr);
    if (status_code != 200) {
        log_error("update check: HTTP %lu", status_code);
        return {};
    }

    std::string body;
    for (;;) {
        if (!WinHttpReadData(req, ctx.buf, sizeof(ctx.buf), nullptr) || !wait_done(ctx, deadline)) {
            log_error("update check: response read failed");
            return {};
        }
        if (ctx.bytes == 0) return body;
        if (body.size() + ctx.bytes > MAX_RESP_BYTES) {
            log_error("update check: response too large");
            return {};
        }
        body.append(ctx.buf, ctx.bytes);
    }
}

// GitHub API へ HTTPS GET を発行し、レスポンスボディ（UTF-8）を返す
//
// GitHub は User-Agent ヘッダ必須。認証は不要（公開リポジトリ）。
// 失敗時は空文字を返す。
// 同期呼び出しのタイムアウトは部分受信 1 回ごとに適用され、ヘッダーや本文を少しずつ返す相手では
// 合計時間に上限がない。全体を CHECK_TIMEOUT_MS で打ち切れるよう非同期で呼ぶ。
static std::string github_get() {
    HINTERNET session = WinHttpOpen(L"sysmeters/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, WINHTTP_FLAG_ASYNC);
    if (!session) return {};

    HINTERNET conn = WinHttpConnect(session, GH_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) { WinHttpCloseHandle(session); return {}; }

    HINTERNET req = WinHttpOpenRequest(conn, L"GET", GH_PATH,
        nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); WinHttpCloseHandle(session); return {}; }

    // 相手に届かないときは全体の上限を待たずに失敗させる（collector_claude の http_get と同じ値）
    DWORD timeout_ms = 1500;
    WinHttpSetOption(req, WINHTTP_OPTION_RESOLVE_TIMEOUT, &timeout_ms, sizeof(timeout_ms));
    WinHttpSetOption(req, WINHTTP_OPTION_CONNECT_TIMEOUT, &timeout_ms, sizeof(timeout_ms));
    WinHttpSetOption(req, WINHTTP_OPTION_SEND_TIMEOUT,    &timeout_ms, sizeof(timeout_ms));
    WinHttpSetOption(req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &timeout_ms, sizeof(timeout_ms));

    WinHttpAddRequestHeaders(req, L"Accept: application/vnd.github+json",
                             -1L, WINHTTP_ADDREQ_FLAG_ADD);

    std::string body;
    auto* ctx = new RequestContext;
    DWORD_PTR ctx_value = reinterpret_cast<DWORD_PTR>(ctx);
    if (ctx->done &&
        WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &ctx_value, sizeof(ctx_value)) &&
        WinHttpSetStatusCallback(req, on_request_status,
            WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0)
            != WINHTTP_INVALID_STATUS_CALLBACK) {
        body = exchange(req, *ctx);
    }
    else {
        // コールバックを登録できていないため、解放する通知は届かない
        log_error("update check: callback setup failed");
        delete ctx;
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return body;
}

// UTF-8 文字列を wstring へ変換する（失敗時は空）
static std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

UpdateResult check_for_updates(const std::wstring& current_version) {
    UpdateResult result;

    std::string body = github_get();
    if (body.empty()) return result;

    std::wstring tag;
    try {
        json j = json::parse(body);
        tag = utf8_to_wide(j.value("tag_name", std::string{}));
    }
    catch (...) {
        log_error("update check: JSON parse failed");
        return result;
    }
    if (tag.empty()) return result;

    if (is_newer_version(tag, current_version)) {
        result.available  = true;
        result.latest_tag = tag;
    }
    return result;
}
