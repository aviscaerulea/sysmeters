// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#include "doctest.h"
#include "alert.hpp"
#include "metrics.hpp"
#include "config.hpp"

namespace {

// alert_avg_samples のデフォルト（15）と同数のサンプルを埋め、平均を v に確定させる
// サンプル数がデフォルト未満だと直近平均に前段の値が混ざり、ヒステリシスの想定が崩れる
void fill_cpu_history(AllMetrics& m, float v) {
    for (int i = 0; i < 15; ++i) m.cpu.total_history.push(v);
}

// AlertManager::Id ビット位置からマスクを構成する
constexpr uint32_t bit(int id) { return 1u << id; }

}

TEST_CASE("AlertManager::check: 閾値未満では発火しない") {
    AlertManager mgr;
    AppConfig cfg;          // warn_cpu_pct = 95, reset_cpu_pct = 70
    AllMetrics m;
    fill_cpu_history(m, 50.f);
    uint32_t r = mgr.check(m, cfg, /*mute=*/true);
    CHECK((r & bit(AlertManager::CPU)) == 0);
}

TEST_CASE("AlertManager::check: 閾値超過で 1 回だけ発火（ヒステリシス）") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 97.f);
    uint32_t r1 = mgr.check(m, cfg, true);
    CHECK((r1 & bit(AlertManager::CPU)) != 0);

    uint32_t r2 = mgr.check(m, cfg, true);
    CHECK((r2 & bit(AlertManager::CPU)) == 0);  // 同一値の連続呼出では再発火しない
}

TEST_CASE("AlertManager::check: 平均サンプル数がそろうまで発火しない") {
    AlertManager mgr;
    AppConfig cfg;          // alert_avg_samples = 15
    AllMetrics m;
    for (int i = 0; i < 14; ++i) m.cpu.total_history.push(97.f);
    uint32_t r1 = mgr.check(m, cfg, true);
    CHECK((r1 & bit(AlertManager::CPU)) == 0);

    m.cpu.total_history.push(97.f);
    uint32_t r2 = mgr.check(m, cfg, true);
    CHECK((r2 & bit(AlertManager::CPU)) != 0);
}

TEST_CASE("AlertManager::check: リセット閾値を下回ると次回発火可能") {
    AlertManager mgr;
    AppConfig cfg;          // reset_cpu_pct = 70
    AllMetrics m;
    fill_cpu_history(m, 97.f);
    mgr.check(m, cfg, true);   // 1 回目発火

    fill_cpu_history(m, 60.f); // reset 70 を下回らせて解除
    mgr.check(m, cfg, true);

    fill_cpu_history(m, 97.f); // 再上昇
    uint32_t r = mgr.check(m, cfg, true);
    CHECK((r & bit(AlertManager::CPU)) != 0);
}

TEST_CASE("AlertManager::check: UPTIME は一度発火すると値が戻っても再発火しない（one-shot）") {
    AlertManager mgr;
    AppConfig cfg;          // warn_uptime_days = 7
    AllMetrics m;
    fill_cpu_history(m, 0.f);

    m.os.uptime_ms = 8ULL * 86400ULL * 1000ULL;
    uint32_t r1 = mgr.check(m, cfg, true);
    CHECK((r1 & bit(AlertManager::UPTIME)) != 0);

    m.os.uptime_ms = 1ULL * 86400ULL * 1000ULL;
    uint32_t r2 = mgr.check(m, cfg, true);
    CHECK((r2 & bit(AlertManager::UPTIME)) == 0);

    m.os.uptime_ms = 9ULL * 86400ULL * 1000ULL;
    uint32_t r3 = mgr.check(m, cfg, true);
    CHECK((r3 & bit(AlertManager::UPTIME)) == 0);
}

TEST_CASE("AlertManager::check: GPU 不可なら GPU 系項目は発火しない") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    m.gpu.avail = false;
    // 件数不足による判定の省略と区別するため、alert_avg_samples のデフォルト（15）と同数を積む
    for (int i = 0; i < 15; ++i) m.gpu.usage_history.push(99.f);
    m.gpu.temp_celsius = 200.f;
    m.gpu.temp_avail   = true;
    uint32_t r = mgr.check(m, cfg, true);
    CHECK((r & bit(AlertManager::GPU))      == 0);
    CHECK((r & bit(AlertManager::TEMP_GPU)) == 0);
}

TEST_CASE("AlertManager::check: GPU 温度を取得できない間は温度警告を発火しない") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    m.gpu.avail        = true;
    m.gpu.temp_celsius = 200.f;
    m.gpu.temp_avail   = false;
    uint32_t r1 = mgr.check(m, cfg, true);
    CHECK((r1 & bit(AlertManager::TEMP_GPU)) == 0);

    m.gpu.temp_avail = true;
    uint32_t r2 = mgr.check(m, cfg, true);
    CHECK((r2 & bit(AlertManager::TEMP_GPU)) != 0);
}

TEST_CASE("AlertManager::check: ディスク容量の取得に失敗しても発火状態を保つ（ALR-5）") {
    AlertManager mgr;
    AppConfig cfg;
    cfg.warn_disk_space_pct  = 90.f;
    cfg.reset_disk_space_pct = 80.f;
    AllMetrics m;
    m.disks.resize(1);
    auto set_disk = [&](float total_gb, float used_pct) {
        m.disks[0].total_gb = total_gb;
        m.disks[0].used_gb  = total_gb * used_pct / 100.f;
        m.disks[0].used_pct = used_pct;
    };

    set_disk(100.f, 95.f);
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::DISK_0)) != 0);

    set_disk(0.f, 0.f);  // 取得失敗
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::DISK_0)) == 0);
    set_disk(100.f, 95.f);
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::DISK_0)) == 0);

    set_disk(100.f, 70.f);  // 取得に成功し、リセット閾値を下回る
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::DISK_0)) == 0);
    set_disk(100.f, 95.f);
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::DISK_0)) != 0);
}

TEST_CASE("AlertManager::check: Claude Main リセット時刻未取得のとき判定をスキップ") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    m.claude_main.account_enabled    = true;
    m.claude_main.avail              = true;
    m.claude_main.five_h_pct         = 99.f;
    m.claude_main.five_h_resets_ts   = -1;  // タイミング不明（リセット時刻未取得）→ ペース 0 扱い
    uint32_t r = mgr.check(m, cfg, true);
    CHECK((r & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);
}

TEST_CASE("AlertManager::check: リセット通過後の 5h/7d 使用率 100% では発火しない") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    for (ClaudeMetrics* c : {&m.claude_main, &m.claude_sub}) {
        c->account_enabled   = true;
        c->avail             = true;
        c->five_h_pct        = 100.f;
        c->seven_d_pct       = 100.f;
        c->five_h_resets_ts  = time(nullptr) - 1;
        c->seven_d_resets_ts = time(nullptr) - 1;
    }
    uint32_t r = mgr.check(m, cfg, true);
    CHECK((r & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);
    CHECK((r & bit(AlertManager::CLAUDE_MAIN_7D)) == 0);
    CHECK((r & bit(AlertManager::CLAUDE_SUB_5H))  == 0);
    CHECK((r & bit(AlertManager::CLAUDE_SUB_7D))  == 0);
}

TEST_CASE("AlertManager::check: リセット通過後に新ウィンドウの値が届くと発火状態を解除し再発火する") {
    AlertManager mgr;
    AppConfig cfg;          // warn_claude_5h_pct = 20（既定）
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    m.claude_main.account_enabled  = true;
    m.claude_main.avail            = true;
    m.claude_main.five_h_pct       = 100.f;
    m.claude_main.five_h_resets_ts = time(nullptr) + 9000;
    uint32_t r1 = mgr.check(m, cfg, true);
    CHECK((r1 & bit(AlertManager::CLAUDE_MAIN_5H)) != 0);

    m.claude_main.five_h_resets_ts = time(nullptr) - 1;  // リセット通過（値は旧ウィンドウのまま）
    uint32_t r2 = mgr.check(m, cfg, true);
    CHECK((r2 & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);

    m.claude_main.five_h_pct       = 50.f;
    m.claude_main.five_h_resets_ts = time(nullptr) + 17800;  // 新ウィンドウの開始直後（ペース約 1%）
    uint32_t r3 = mgr.check(m, cfg, true);
    CHECK((r3 & bit(AlertManager::CLAUDE_MAIN_5H)) != 0);
}

TEST_CASE("AlertManager::check: リセット通過を判定する前に新ウィンドウへ替わっても 5h/7d は再発火する") {
    const uint32_t mask = bit(AlertManager::CLAUDE_MAIN_5H) | bit(AlertManager::CLAUDE_MAIN_7D)
                        | bit(AlertManager::CLAUDE_SUB_5H)  | bit(AlertManager::CLAUDE_SUB_7D);
    for (bool via_null : {false, true}) {
        CAPTURE(via_null);
        AlertManager mgr;
        AppConfig cfg;
        AllMetrics m;
        fill_cpu_history(m, 0.f);
        const time_t now = time(nullptr);
        auto set_all = [&](float pct, time_t ts5, time_t ts7) {
            for (ClaudeMetrics* c : {&m.claude_main, &m.claude_sub}) {
                c->account_enabled   = true;
                c->avail             = true;
                c->five_h_pct        = pct;
                c->seven_d_pct       = pct;
                c->five_h_resets_ts  = ts5;
                c->seven_d_resets_ts = ts7;
            }
        };
        set_all(100.f, now + 9000, now + 300000);
        CHECK((mgr.check(m, cfg, true) & mask) == mask);

        if (via_null) {
            set_all(0.f, -1, -1);  // resets_at が null の応答
            CHECK((mgr.check(m, cfg, true) & mask) == 0);
        }

        set_all(50.f, now + 17800, now + 604600);  // 新ウィンドウの開始直後（ペース約 1% 以下）
        CHECK((mgr.check(m, cfg, true) & mask) == mask);
        CHECK((mgr.check(m, cfg, true) & mask) == 0);
    }
}

TEST_CASE("AlertManager::check: リセット通過の直後にリセット時刻が揺れた旧値が届いても再発火しない") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    const time_t now = time(nullptr);
    m.claude_main.account_enabled  = true;
    m.claude_main.avail            = true;
    m.claude_main.five_h_pct       = 100.f;
    m.claude_main.five_h_resets_ts = now + 30;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) != 0);

    m.claude_main.five_h_resets_ts = now - 1;  // リセット通過
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);

    // 許容差以内で未来へ戻った旧ウィンドウの値。実際の揺れは 1 秒だが、実行中に時刻が進んでも通過済みにならない幅を取る
    m.claude_main.five_h_resets_ts = now + 20;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);
}

TEST_CASE("AlertManager::check: 値が一時的に欠けても同じウィンドウでは再発火しない") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    const time_t resets = time(nullptr) + 9000;
    m.claude_main.account_enabled  = true;
    m.claude_main.avail            = true;
    m.claude_main.five_h_pct       = 100.f;
    m.claude_main.five_h_resets_ts = resets;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) != 0);

    m.claude_main.avail = false;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);
    m.claude_main.avail = true;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);

    m.claude_main.five_h_pct       = 0.f;
    m.claude_main.five_h_resets_ts = -1;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);
    m.claude_main.five_h_pct       = 100.f;
    m.claude_main.five_h_resets_ts = resets + 1;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);
}

TEST_CASE("AlertManager::check: リセット時刻が同じまま使用率が下がれば解除し再上昇で再発火する") {
    // リセット権を使うと、リセット時刻が変わらないまま使用率が下がる
    AlertManager mgr;
    AppConfig cfg;          // reset_claude_5h_pct = 0（既定）
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    m.claude_main.account_enabled  = true;
    m.claude_main.avail            = true;
    m.claude_main.five_h_pct       = 100.f;
    m.claude_main.five_h_resets_ts = time(nullptr) + 9000;  // ペース約 50%
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) != 0);

    m.claude_main.five_h_pct = 0.f;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);

    m.claude_main.five_h_pct = 100.f;
    CHECK((mgr.check(m, cfg, true) & bit(AlertManager::CLAUDE_MAIN_5H)) != 0);
}

TEST_CASE("AlertManager::check: Claude Sub の発火は Main と独立") {
    // Sub だけ閾値超過、Main は閾値未満。Sub のビットだけ立ち Main は立たないことを確認する。
    AlertManager mgr;
    AppConfig cfg;          // warn_claude_5h_pct = 20（既定）
    AllMetrics m;
    fill_cpu_history(m, 0.f);

    m.claude_main.account_enabled    = true;
    m.claude_main.avail              = true;
    // 均等消費ペースは resets_ts から claude_expected_pct が現在時刻基準で算出する。
    // 経過 25%（5h 窓の残り 75% = 13500 秒）となるリセット時刻を与える
    const time_t resets_25pct = time(nullptr) + 13500;
    m.claude_main.five_h_pct       = 30.f;
    m.claude_main.five_h_resets_ts = resets_25pct;  // ペース約 25% → 差約 5 → 閾値未満

    m.claude_sub.account_enabled  = true;
    m.claude_sub.avail            = true;
    m.claude_sub.five_h_pct       = 90.f;
    m.claude_sub.five_h_resets_ts = resets_25pct;   // ペース約 25% → 差約 65 → 閾値超過

    uint32_t r = mgr.check(m, cfg, true);
    CHECK((r & bit(AlertManager::CLAUDE_MAIN_5H)) == 0);
    CHECK((r & bit(AlertManager::CLAUDE_SUB_5H))  != 0);
}

TEST_CASE("AlertManager::check: Claude Sub 無効時はサブ系項目を発火しない") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);

    m.claude_sub.account_enabled    = false;   // TOML サブ機能 OFF を再現
    m.claude_sub.avail              = true;
    m.claude_sub.five_h_pct       = 99.f;
    m.claude_sub.five_h_resets_ts = time(nullptr) + 17800;  // 開始直後相当（ペース約 1%）

    uint32_t r = mgr.check(m, cfg, true);
    CHECK((r & bit(AlertManager::CLAUDE_SUB_5H))  == 0);
    CHECK((r & bit(AlertManager::CLAUDE_SUB_7D))  == 0);
    CHECK((r & bit(AlertManager::CLAUDE_SUB_OVER)) == 0);
}

TEST_CASE("AlertManager::check: 起動時に復元した前回値では Claude 系項目を発火しない") {
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 0.f);
    for (ClaudeMetrics* c : {&m.claude_main, &m.claude_sub}) {
        c->account_enabled    = true;
        c->avail              = true;
        c->five_h_restored = c->seven_d_restored = c->extras_restored = true;
        c->five_h_pct         = 100.f;
        c->five_h_resets_ts   = time(nullptr) + 3600;
        c->seven_d_pct        = 100.f;
        c->seven_d_resets_ts  = time(nullptr) + 24 * 3600;
        c->seven_d_scoped_pct = 100.f;
        c->extra_enabled      = true;
        c->extra_used_dollars = 1.f;
    }
    const uint32_t claude_mask =
        bit(AlertManager::CLAUDE_MAIN_5H) | bit(AlertManager::CLAUDE_MAIN_7D) |
        bit(AlertManager::CLAUDE_MAIN_OVER) | bit(AlertManager::CLAUDE_MAIN_SCOPED) |
        bit(AlertManager::CLAUDE_SUB_5H) | bit(AlertManager::CLAUDE_SUB_7D) |
        bit(AlertManager::CLAUDE_SUB_OVER) | bit(AlertManager::CLAUDE_SUB_SCOPED);
    CHECK((mgr.check(m, cfg, true) & claude_mask) == 0);

    // statusline 連携で 5h だけが届いたときは、残りの前回値を判定しない
    m.claude_main.five_h_restored = m.claude_sub.five_h_restored = false;
    CHECK((mgr.check(m, cfg, true) & claude_mask) ==
          (bit(AlertManager::CLAUDE_MAIN_5H) | bit(AlertManager::CLAUDE_SUB_5H)));

    for (ClaudeMetrics* c : {&m.claude_main, &m.claude_sub}) c->seven_d_restored = c->extras_restored = false;
    CHECK((mgr.check(m, cfg, true) & claude_mask) ==
          (claude_mask & ~(bit(AlertManager::CLAUDE_MAIN_5H) | bit(AlertManager::CLAUDE_SUB_5H))));
}

TEST_CASE("AlertManager::check: mute=true でも内部の発火状態は更新される") {
    // mute は音の再生だけを抑制し、戻り値のビットマスクとヒステリシス遷移は通常どおり進む。
    AlertManager mgr;
    AppConfig cfg;
    AllMetrics m;
    fill_cpu_history(m, 97.f);
    uint32_t r1 = mgr.check(m, cfg, /*mute=*/true);
    CHECK((r1 & bit(AlertManager::CPU)) != 0);  // mute でも fired_mask は返る

    uint32_t r2 = mgr.check(m, cfg, /*mute=*/true);
    CHECK((r2 & bit(AlertManager::CPU)) == 0);  // 内部 fired_ も立っているため再発火しない
}
