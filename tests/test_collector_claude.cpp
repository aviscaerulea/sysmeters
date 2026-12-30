// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#include "doctest.h"
#include "collector_claude.hpp"
#include <shlobj.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

namespace fs = std::filesystem;

// 現在のローカル時刻を指定した分の 0 秒に見せるタイムゾーンの設定
class LocalMinute {
public:
    explicit LocalMinute(int minute) {
        const time_t now = time(nullptr);
        const int offset = (static_cast<int>(now % 3600) - minute * 60 + 3600) % 3600;
        char tz[32];
        snprintf(tz, sizeof(tz), "TST00:%02d:%02d", offset / 60, offset % 60);
        _putenv_s("TZ", tz);
        _tzset();
        struct tm local{};
        localtime_s(&local, &now);
        REQUIRE(local.tm_min == minute);
    }
    ~LocalMinute() {
        _putenv_s("TZ", "");
        _tzset();
    }
};

// 認証情報のない設定ディレクトリと専用のキャッシュ名を使う ClaudeCollector
// トークンがないため通信は起きない。
class OfflineClaude {
public:
    OfflineClaude() {
        wchar_t appdata[MAX_PATH] = {};
        REQUIRE(SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, appdata)));
        const fs::path dir = fs::path(appdata) / L"sysmeters";
        fs::create_directories(dir);
        usage = dir / "claude-usage-cache-unittest.json";
        plan  = dir / "claude-plan-cache-unittest.json";
        hist_ = dir / "claude-history-cache-unittest.json";
        remove_files();

        const fs::path config_dir = fs::temp_directory_path() / "sysmeters-unit-tests" / "claude-no-credentials";
        fs::create_directories(config_dir);
        const std::string ts = std::to_string(time(nullptr));
        usage_json = R"({"_ts":)" + ts + R"(,"five_hour":{"utilization":42.0,"resets_at":null}})";
        plan_json  = R"({"_ts":)" + ts + R"(,"label":"Pro"})";
        write(usage, usage_json);
        write(plan, plan_json);
        collector_.init(nullptr, 1, config_dir.wstring(), "-unittest", 3600);
    }
    ~OfflineClaude() {
        collector_.shutdown();
        remove_files();
    }

    // 1 回分の取得を終わりまで実行し、結果を返す
    ClaudeMetrics fetch() {
        ClaudeMetrics out;
        collector_.update(out);
        REQUIRE(collector_.wait_shutdown());
        collector_.apply_result(out, 0, 0);
        return out;
    }

    static void write(const fs::path& path, const std::string& content) {
        std::ofstream(path, std::ios::binary) << content;
    }
    static std::string read(const fs::path& path) {
        std::ifstream ifs(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(ifs), {}};
    }

    fs::path usage, plan;
    std::string usage_json, plan_json;

private:
    void remove_files() {
        std::error_code ec;
        for (const auto& p : {usage, plan, hist_}) fs::remove(p, ec);
    }
    fs::path hist_;
    ClaudeCollector collector_;
};

}

TEST_CASE("ClaudeCollector: 有効期間内のキャッシュは毎時 0 分以外なら使う（CLD-2）") {
    LocalMinute minute(30);
    OfflineClaude claude;
    CHECK_FALSE(claude.fetch().fetch_error);
}

TEST_CASE("ClaudeCollector: 毎時 0 分の取得が完了しなくても正常キャッシュを残す（CLD-6）") {
    LocalMinute minute(0);
    OfflineClaude claude;
    claude.fetch();
    CHECK(OfflineClaude::read(claude.usage) == claude.usage_json);
    CHECK(OfflineClaude::read(claude.plan)  == claude.plan_json);
}

TEST_CASE("ClaudeCollector: 毎時 0 分の取得は成功するまで有効期間内のキャッシュを使わない（CLD-3）") {
    OfflineClaude claude;
    {
        LocalMinute minute(0);
        CHECK(claude.fetch().fetch_error);
    }
    LocalMinute minute(1);
    CHECK(claude.fetch().fetch_error);
}

TEST_CASE("ClaudeCollector: 毎時 0 分の取得は失敗の記録を無視する（CLD-3）") {
    OfflineClaude claude;
    {
        LocalMinute minute(30);
        claude.fetch();
    }
    const std::string error_json = R"({"_ts":)" + std::to_string(time(nullptr)) + R"(,"error":true})";
    OfflineClaude::write(claude.usage, error_json);
    OfflineClaude::write(claude.plan, error_json);
    LocalMinute minute(0);
    claude.fetch();
    CHECK_FALSE(fs::exists(claude.usage));
    CHECK_FALSE(fs::exists(claude.plan));
}
