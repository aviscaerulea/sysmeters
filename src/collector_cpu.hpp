// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#pragma once
#include "metrics.hpp"

// CPU 使用率（PDH）と温度（PawnIO ドライバ経由）の収集
//
// PDH カウンタで全体使用率と論理コア別使用率を取得する。
// PawnIO ドライバ（\\.\PawnIO）経由で Intel は MSR、AMD は SMN レジスタを読み取り CPU 温度を取得する。
// PawnIO ドライバが未インストールの場合と、管理者権限で起動していない場合は temp_avail = false になる。
class CpuCollector {
public:
    // PDH カウンタ、CPU 名、CPU 温度を項目ごとに初期化する。
    // 失敗した項目だけが取得不可になり、ほかの項目は動く（温度は temp_avail = false のまま）。
    // 戻り値は、PDH の全体使用率を取得できる状態なら true
    bool init();

    // メトリクスを更新する（TIMER_CPU から 0.9 秒ごとに呼び出す）
    void update(CpuMetrics& out);

    void shutdown();

    ~CpuCollector() { shutdown(); }

private:
    struct Impl;
    Impl* impl_ = nullptr;
};
