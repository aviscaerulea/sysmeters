// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "alert.hpp"
#include "logger.hpp"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
namespace fs = std::filesystem;

// BLE ヘッドフォン対策定数

// 不可聴トーンの周波数（Hz）。BLE デバイスの省電力移行を防止する
static constexpr int    TONE_FREQ_HZ         = 19000;
// 不可聴トーンの振幅（int16_t、フルスケール 32767 の約 3%）
static constexpr int    TONE_AMPLITUDE       = 1000;
static constexpr double PI                   = 3.14159265358979323846;

// Claude 5h/7d の同一ウィンドウ判定の許容差（秒）
// Usage API の resets_at は応答ごとに秒未満が揺れ、秒へ切り捨てた値が 1 秒前後する。
// この秒数以内の差は同じウィンドウとみなし、揺れによる二重警告を防ぐ。
// window 側の 5h リセット通知（RESET_NOTIFY_SAME_TS_TOLERANCE_SEC）と同値
static constexpr time_t CLAUDE_SAME_WINDOW_TOLERANCE_SEC = 60;

// 再生中断フラグ
// AlertManager の delete 後も残存スレッドが安全に参照できるよう、
// メンバではなくプロセス生存期間の static 記憶域に置く。
static std::atomic<bool> g_shutdown{false};

// 再生スレッドに渡すパラメータ
struct SoundParam {
    wchar_t                  wav_path[MAX_PATH];
    const std::atomic<bool>* shutdown;   // g_shutdown を指す
    int                      tone_ms;    // ガードトーン長（冒頭・末尾共通、ms）
};

// 19kHz 不可聴トーンをバッファに書き込む
//
// 19kHz がナイキスト周波数以上となる場合は無音にフォールバックする。
static void fill_tone_buffer(BYTE* buf, UINT32 frames,
                              const WAVEFORMATEX& fmt, double& phase) {
    if (TONE_FREQ_HZ >= static_cast<int>(fmt.nSamplesPerSec / 2)) {
        memset(buf, 0, frames * fmt.nBlockAlign);
        return;
    }
    int16_t* samples = reinterpret_cast<int16_t*>(buf);
    const double step = 2.0 * PI * TONE_FREQ_HZ / fmt.nSamplesPerSec;
    for (UINT32 i = 0; i < frames; i++) {
        int16_t v = static_cast<int16_t>(TONE_AMPLITUDE * std::sin(phase));
        for (int ch = 0; ch < fmt.nChannels; ch++)
            samples[i * fmt.nChannels + ch] = v;
        phase += step;
    }
    phase = std::fmod(phase, 2.0 * PI);
}

// IAudioClient に不可聴トーンを指定フレーム数再生する
//
// toneFrames: 再生するフレーム数。再生後は Stop()/Reset() で次のセグメントに備える。
static void play_tone_segment(IAudioClient* client, IAudioRenderClient* render,
                               HANDLE hEvent, UINT32 bufFrames,
                               const WAVEFORMATEX& fmt, UINT32 toneFrames,
                               const std::atomic<bool>* shutdown) {
    UINT32 written = 0;
    double phase   = 0.0;
    client->Start();
    while (written < toneFrames && !*shutdown) {
        WaitForSingleObject(hEvent, 200);
        UINT32 padding = 0;
        // デバイス消失（AUDCLNT_E_DEVICE_INVALIDATED 等）時は脱出してスレッドを終了させる
        if (FAILED(client->GetCurrentPadding(&padding))) break;
        UINT32 avail  = bufFrames - padding;
        UINT32 frames = std::min(avail, toneFrames - written);
        if (frames == 0) continue;
        BYTE* buf = nullptr;
        if (FAILED(render->GetBuffer(frames, &buf))) break;
        fill_tone_buffer(buf, frames, fmt, phase);
        if (FAILED(render->ReleaseBuffer(frames, 0))) break;
        written += frames;
    }
    client->Stop();
    client->Reset();
}

// WAV ファイルを WASAPI 共有モードで再生する
//
// path: 16bit PCM WAV ファイルのフルパス
// shutdown: true になると再生を中断して終了する
// tone_ms: 冒頭・末尾に挿入する 19kHz トーンの長さ（共通、ms）。0 以下なら挿入しない。
// BLE 対策として再生前後に不可聴トーンを挿入する。WAV ファイル自体は変更しない（オンメモリで構成する）。
static bool play_wav_wasapi(const wchar_t* path, const std::atomic<bool>* shutdown, int tone_ms) {
    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        log_error("alert: CreateFileW failed");
        return false;
    }

    bool             ok          = false;
    HANDLE           hEvent      = nullptr;
    WAVEFORMATEX     fmt         = {};
    DWORD            dataStart   = 0;
    DWORD            totalFrames = 0;
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice*           device     = nullptr;
    IAudioClient*        client     = nullptr;
    IAudioRenderClient*  render     = nullptr;

    // RIFF/WAVE ヘッダ検証
    {
        char  buf[12] = {};
        DWORD nRead   = 0;
        ReadFile(hFile, buf, 12, &nRead, nullptr);
        if (nRead != 12 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
            log_error("alert: invalid RIFF/WAVE header");
            goto cleanup;
        }
    }

    // チャンク走査：fmt と data を探す
    {
        bool hasFmt = false, hasData = false;
        while (!hasData) {
            char  id[4] = {};
            DWORD chunkSize = 0, nRead = 0;
            if (!ReadFile(hFile, id, 4, &nRead, nullptr) || nRead != 4) break;
            if (!ReadFile(hFile, &chunkSize, 4, &nRead, nullptr) || nRead != 4) break;

            if (memcmp(id, "fmt ", 4) == 0) {
                DWORD readSize = std::min(chunkSize, (DWORD)sizeof(WAVEFORMATEX));
                // 読み切れないと後続のシーク量が実位置とずれるため、途切れた fmt チャンクは不正として扱う
                if (!ReadFile(hFile, &fmt, readSize, &nRead, nullptr) || nRead != readSize) {
                    log_error("alert: truncated fmt chunk");
                    goto cleanup;
                }
                // チャンク末尾＋パディング（偶数バイト境界）までシーク
                LONG skip = (LONG)(((chunkSize + 1) & ~1u) - readSize);
                if (skip > 0)
                    SetFilePointer(hFile, skip, nullptr, FILE_CURRENT);
                if (fmt.wFormatTag != WAVE_FORMAT_PCM || fmt.wBitsPerSample != 16
                        || fmt.nSamplesPerSec == 0 || fmt.nBlockAlign == 0) {
                    log_error("alert: unsupported format (16bit PCM WAV only)");
                    goto cleanup;
                }
                hasFmt = true;
            }
            else if (memcmp(id, "data", 4) == 0) {
                if (!hasFmt) { log_error("alert: data chunk before fmt chunk"); goto cleanup; }
                totalFrames = chunkSize / fmt.nBlockAlign;
                dataStart   = SetFilePointer(hFile, 0, nullptr, FILE_CURRENT);
                hasData     = true;
            }
            else {
                // 不明チャンクをスキップ（偶数バイト境界）
                DWORD evenSize = (chunkSize + 1) & ~1u;
                if (evenSize > static_cast<DWORD>(LONG_MAX)) break;  // 異常なチャンクサイズ
                SetFilePointer(hFile, static_cast<LONG>(evenSize), nullptr, FILE_CURRENT);
            }
        }
        if (!hasFmt || !hasData) {
            log_error("alert: fmt or data chunk not found");
            goto cleanup;
        }
    }

    // WASAPI デバイス取得
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)))) {
        log_error("alert: CoCreateInstance IMMDeviceEnumerator failed");
        goto cleanup;
    }
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
        log_error("alert: GetDefaultAudioEndpoint failed");
        goto cleanup;
    }
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(&client)))) {
        log_error("alert: Activate IAudioClient failed");
        goto cleanup;
    }

    hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!hEvent) goto cleanup;

    {
        constexpr REFERENCE_TIME bufDuration = 500'000;  // 50ms = 500,000 * 100ns
        // AUTOCONVERTPCM + SRC_DEFAULT_QUALITY で BLE 等フォーマット差異のあるデバイスにも対応する
        constexpr DWORD initFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK
                                  | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                                  | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, initFlags,
                bufDuration, 0, &fmt, nullptr))) {
            log_error("alert: IAudioClient::Initialize failed");
            goto cleanup;
        }
    }
    if (FAILED(client->SetEventHandle(hEvent))) {
        log_error("alert: SetEventHandle failed");
        goto cleanup;
    }

    if (FAILED(client->GetService(__uuidof(IAudioRenderClient),
                reinterpret_cast<void**>(&render)))) {
        log_error("alert: GetService IAudioRenderClient failed");
        goto cleanup;
    }

    {
        UINT32 bufFrames = 0;
        if (FAILED(client->GetBufferSize(&bufFrames)) || bufFrames == 0) {
            log_error("alert: GetBufferSize failed");
            goto cleanup;
        }

        // 冒頭不可聴トーン挿入（BLE ヘッドフォン省電力移行防止）
        if (tone_ms > 0)
            play_tone_segment(client, render, hEvent, bufFrames, fmt,
                              fmt.nSamplesPerSec * tone_ms / 1000, shutdown);

        // data チャンク先頭にシーク
        SetFilePointer(hFile, (LONG)dataStart, nullptr, FILE_BEGIN);

        // WAV PCM 供給ループ
        bool eof = false;
        {
            DWORD sentFrames = 0;
            client->Start();
            while (!eof && !*shutdown) {
                WaitForSingleObject(hEvent, 200);
                UINT32 padding = 0;
                // デバイス消失（AUDCLNT_E_DEVICE_INVALIDATED 等）時は脱出してスレッドを終了させる。
                // 次回の play() が新しい既定デバイスで再生をやり直す
                if (FAILED(client->GetCurrentPadding(&padding))) break;
                UINT32 avail = bufFrames - padding;
                if (avail == 0) continue;
                UINT32 frames = std::min(avail, static_cast<UINT32>(totalFrames - sentFrames));
                if (frames == 0) {
                    // 全フレーム送信済み。残りバッファが再生されるまで待機（最大約 1 秒）
                    for (int i = 0; i < 100 && !*shutdown; i++) {
                        UINT32 rem = 0;
                        if (FAILED(client->GetCurrentPadding(&rem)) || rem == 0) break;
                        Sleep(10);
                    }
                    eof = true;
                    break;
                }
                BYTE* buf = nullptr;
                if (FAILED(render->GetBuffer(frames, &buf))) break;
                DWORD nActual = 0;
                DWORD bufBytes = frames * fmt.nBlockAlign;
                ReadFile(hFile, buf, bufBytes, &nActual, nullptr);
                if (nActual == 0) {
                    render->ReleaseBuffer(0, 0);
                    eof = true;
                    break;
                }
                // ノイズ防止のため残りバッファをゼロ埋め
                if (nActual < bufBytes)
                    memset(buf + nActual, 0, bufBytes - nActual);
                UINT32 framesRead = nActual / fmt.nBlockAlign;
                if (FAILED(render->ReleaseBuffer(framesRead, 0))) break;
                sentFrames += framesRead;
            }
            client->Stop();
        }

        // 末尾不可聴トーン挿入（BLE ヘッドフォン省電力移行防止）
        if (eof && tone_ms > 0)
            play_tone_segment(client, render, hEvent, bufFrames, fmt,
                              fmt.nSamplesPerSec * tone_ms / 1000, shutdown);

        ok = eof;
    }

cleanup:
    if (render)     render->Release();
    if (client)     client->Release();
    if (device)     device->Release();
    if (enumerator) enumerator->Release();
    if (hEvent)     CloseHandle(hEvent);
    CloseHandle(hFile);
    return ok;
}

// WASAPI 再生スレッド関数
//
// STA で COM 初期化し、play_wav_wasapi を実行して終了する。
DWORD WINAPI AlertManager::sound_thread_func(LPVOID param) {
    auto* p  = static_cast<SoundParam*>(param);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (hr == S_OK || hr == S_FALSE) {
        play_wav_wasapi(p->wav_path, p->shutdown, p->tone_ms);
        CoUninitialize();
    }
    else {
        log_error("alert: CoInitializeEx STA failed");
    }
    delete p;
    return 0;
}

void AlertManager::init(const AppConfig& cfg, const std::vector<char>& drives) {
    guard_tone_ms_ = cfg.guard_tone_ms;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path exe_dir = fs::path(exe).parent_path();
    // exe と同じディレクトリの wav を解決する。存在すれば avail を立てる。
    // 不在・パス長超過は該当音の無効化にとどめ、他の音や閾値判定には影響させない
    // name は ASCII 固定のファイル名で、ログにそのまま出すため narrow で受ける
    auto resolve_wav = [&exe_dir](const char* name, wchar_t (&out_path)[MAX_PATH], bool& out_avail) {
        auto wav_str = (exe_dir / name).wstring();
        if (wav_str.size() >= MAX_PATH) {
            log_error("alert: %s path exceeds MAX_PATH, sound disabled", name);
            return;
        }
        wcscpy_s(out_path, wav_str.c_str());
        out_avail = (GetFileAttributesW(out_path) != INVALID_FILE_ATTRIBUTES);
        if (!out_avail)
            log_info("alert: %s not found, sound disabled", name);
    };
    resolve_wav("alert.wav",           wav_path_,       wav_avail_);
    resolve_wav("agent_reset.wav",     reset_wav_path_, reset_wav_avail_);

    // ディスク系ラベルをドライブレター入りで事前構築する（kMaxDiskDrives 台を超える分は無視）
    disk_count_ = static_cast<int>(std::min(drives.size(), static_cast<size_t>(kMaxDiskDrives)));
    for (int i = 0; i < disk_count_; ++i) {
        swprintf_s(disk_label_[i], L"ディスク %c: 使用率", static_cast<wchar_t>(drives[i]));
        swprintf_s(nvme_label_[i], L"NVMe %c: 温度",       static_cast<wchar_t>(drives[i]));
    }
}

void AlertManager::shutdown() {
    g_shutdown = true;
    join_slot(sound_thread_);
    join_slot(reset_sound_thread_);
}

// 再生スレッドの終了を待ってハンドルを閉じる
//
// g_shutdown を true にすると play_tone_segment / WAV 供給ループが最大 200ms 以内に停止する。
// guard_tone_ms の設定値に関わらず 5 秒のタイムアウトで十分。
// スロットは 2 本を逐次待つため、両方がハングした最悪時の待ちは合計 10 秒になる（通常は即時終了）。
// タイムアウトしてスレッドが残存しても、参照先は static の g_shutdown と
// スレッド自身が所有する SoundParam のみのため、本体の delete は安全。
void AlertManager::join_slot(HANDLE& slot) {
    if (!slot) return;
    WaitForSingleObject(slot, 5000);
    CloseHandle(slot);
    slot = nullptr;
}

// 5h リセット通知の通知音を単発再生する
void AlertManager::play_reset_sound() {
    if (reset_wav_avail_) play(reset_wav_path_, reset_sound_thread_);
}

// 指定 wav を slot のバックグラウンドスレッドで再生する
//
// slot の前の再生スレッドがまだ動いている場合はスキップする（同一音の連続再生防止）。
// 警告音と通知音はスロットが別のため互いにスキップし合わない。
void AlertManager::play(const wchar_t* wav_path, HANDLE& slot) {
    if (slot) {
        if (WaitForSingleObject(slot, 0) != WAIT_OBJECT_0)
            return;  // 再生中のためスキップ
        CloseHandle(slot);
        slot = nullptr;
    }
    auto* p = new SoundParam{};
    wcscpy_s(p->wav_path, wav_path);
    p->shutdown = &g_shutdown;
    p->tone_ms  = guard_tone_ms_;
    HANDLE h = CreateThread(nullptr, 0, sound_thread_func, p, 0, nullptr);
    if (h) {
        slot = h;
    }
    else {
        log_error("alert: CreateThread failed");
        delete p;
    }
}

// 監視項目 ID に対応する表示ラベルを返す
// ディスク系（DISK_0.. / TEMP_NVME_0..）はドライブレターを含むため init() で構築済みの
// disk_label_/nvme_label_ を参照する。検出台数を超える添字（未使用の予約枠）は L"不明" を返す
const wchar_t* AlertManager::label(Id id) const {
    if (id >= DISK_0 && id <= DISK_7)
        return (id - DISK_0 < disk_count_) ? disk_label_[id - DISK_0] : L"不明";
    if (id >= TEMP_NVME_0 && id <= TEMP_NVME_7)
        return (id - TEMP_NVME_0 < disk_count_) ? nvme_label_[id - TEMP_NVME_0] : L"不明";

    switch (id) {
    case CPU:        return L"CPU 使用率";
    case GPU:        return L"GPU 使用率";
    case RAM:        return L"RAM 使用率";
    case VRAM:       return L"VRAM 使用率";
    case TEMP_CPU:   return L"CPU 温度";
    case TEMP_GPU:   return L"GPU 温度";
    case DISK_GBH:   return L"ディスク書き込み量";
    case UPTIME:     return L"OS 稼働時間";
    case CLAUDE_MAIN_5H:   return L"Claude Main 5h レートリミット";
    case CLAUDE_MAIN_7D:   return L"Claude Main 7d レートリミット";
    case CLAUDE_MAIN_OVER: return L"Claude Main 超過料金";
    case CLAUDE_SUB_5H:    return L"Claude Sub 5h レートリミット";
    case CLAUDE_SUB_7D:    return L"Claude Sub 7d レートリミット";
    case CLAUDE_SUB_OVER:  return L"Claude Sub 超過料金";
    case CLAUDE_MAIN_SCOPED: return L"Claude Main 上位モデル 7d レートリミット";
    case CLAUDE_SUB_SCOPED:  return L"Claude Sub 上位モデル 7d レートリミット";
    default:         return L"不明";
    }
}

uint32_t AlertManager::check(const AllMetrics& m, const AppConfig& cfg, bool mute,
                              uint32_t always_mask) {
    uint32_t fired_mask = 0;

    // 通常の閾値チェック：警告閾値以上で発火、リセット閾値を下回ったら解除
    auto check_item = [&](Id id, float value, float warn, float reset) {
        if (!fired_[id] && value >= warn) {
            fired_[id] = true;
            fired_mask |= (1u << id);
        }
        else if (fired_[id] && value < reset) {
            fired_[id] = false;
        }
    };

    // ヒステリシスなし：1 回のみ発火（再起動またはセッション終了までリセットしない）
    // check_item と異なり > を使用する。>= だと warn 値 0.0 のとき初期値 0.0 で即発火してしまうため。
    auto check_once = [&](Id id, float value, float warn) {
        if (!fired_[id] && value > warn) {
            fired_[id] = true;
            fired_mask |= (1u << id);
        }
    };

    // 平均判定のサンプル数は cfg から取得する（1〜60 にクランプ済み）
    // CPU/GPU（0.9 秒間隔）と RAM/VRAM（2.0 秒間隔）で更新頻度が異なるため系統を分ける
    const std::size_t avg_n     = static_cast<std::size_t>(cfg.alert_avg_samples);
    const std::size_t avg_n_mem = static_cast<std::size_t>(cfg.alert_avg_samples_mem);

    // 件数がそろうまで判定しない。起動直後の少ない件数では瞬間値に近い平均になり、誤警告になるため
    if (m.cpu.total_history.size() >= avg_n)
        check_item(CPU, m.cpu.total_history.average(avg_n), cfg.warn_cpu_pct, cfg.reset_cpu_pct);
    if (m.gpu.avail && m.gpu.usage_history.size() >= avg_n)
        check_item(GPU, m.gpu.usage_history.average(avg_n), cfg.warn_gpu_pct, cfg.reset_gpu_pct);
    if (m.mem.usage_history.size() >= avg_n_mem)
        check_item(RAM, m.mem.usage_history.average(avg_n_mem), cfg.warn_mem_pct, cfg.reset_mem_pct);
    if (m.vram.avail && m.vram.usage_history.size() >= avg_n_mem)
        check_item(VRAM, m.vram.usage_history.average(avg_n_mem), cfg.warn_mem_pct, cfg.reset_mem_pct);
    // ディスク系：検出ドライブ全台を添字対応の ID で判定する（表示 OFF でも警告は継続する）
    // m.disks は列挙上限 kMaxDiskDrives 以下が契約だが、ID 範囲逸脱を防ぐため防御的に切り詰める
    {
        const int n = std::min(static_cast<int>(m.disks.size()), kMaxDiskDrives);
        float gbh_max = 0.f;
        bool  any_smart = false;
        for (int i = 0; i < n; ++i) {
            const DiskMetrics& dm = m.disks[i];
            if (dm.total_gb > 0.f)
                check_item(static_cast<Id>(DISK_0 + i), dm.used_pct,
                           cfg.warn_disk_space_pct, cfg.reset_disk_space_pct);
            if (dm.smart_avail && dm.smart_temp_avail)
                check_item(static_cast<Id>(TEMP_NVME_0 + i), dm.smart_temp_celsius,
                           cfg.warn_temp_critical, cfg.reset_temp);
            if (dm.smart_avail) {
                any_smart = true;
                gbh_max = std::max(gbh_max, dm.smart_write_gbh);
            }
        }
        // DISK_GBH は全ドライブの最大値による単一 ID（従来の max(C, D) の自然拡張）
        if (any_smart)
            check_item(DISK_GBH, gbh_max, cfg.warn_disk_gbh, cfg.reset_disk_gbh);
    }
    if (m.cpu.temp_avail)
        check_item(TEMP_CPU, m.cpu.temp_celsius, cfg.warn_temp_critical, cfg.reset_temp);
    if (m.gpu.avail && m.gpu.temp_avail)
        check_item(TEMP_GPU, m.gpu.temp_celsius, cfg.warn_temp_critical, cfg.reset_temp);
    {
        float uptime_days = static_cast<float>(m.os.uptime_ms) / (1000.f * 86400.f);
        check_once(UPTIME, uptime_days, static_cast<float>(cfg.warn_uptime_days));
    }
    // Claude 5h/7d の判定値：理想ペース超過率を基本とし、使用率 100% 到達時は警告閾値まで引き上げる。
    // 描画側の赤判定（100% 到達、または超過率が閾値以上）と発火条件を一致させるため。
    // ウィンドウ終盤は理想ペースが高く超過率だけでは閾値に届かないが、使い切りは最も知りたい事象だ。
    // 100% の間は判定値が閾値以上に張り付くため、使用率が下がるか、別のウィンドウに替わるまで再発火しない。
    // 黄（ペース超過のみ）では発火しない。
    auto check_claude_window = [&](Id id, float pct, time_t resets_ts, double window_secs,
                                   float warn, float reset) {
        // 均等消費ペースは描画側と同じ claude_expected_pct で現在時刻基準に算出し、
        // 警告音と画面の警告色の判定を一致させる。
        // 0 のとき（リセット時刻が未取得、またはウィンドウ幅より先）は超過率を計算できないため判定しない。
        // 100 になるのはリセット時刻の通過後だけで、手元の使用率は終わったウィンドウの値のため判定しない
        const float expected = claude_expected_pct(resets_ts, window_secs);
        if (expected <= 0.f || expected >= 100.f) return;

        // 発火済みの状態は、通過した時点でなく別のウィンドウの値を見た時点で解除する。
        // 通過した時点で解除すると、通過を判定する前に値が置き換わったときに解除が漏れ、
        // 通過の直後にリセット時刻が 1 秒先へ揺れた旧値が届いたときに再発火する
        const time_t diff = resets_ts - judged_resets_ts_[id];
        if (diff < -CLAUDE_SAME_WINDOW_TOLERANCE_SEC || diff > CLAUDE_SAME_WINDOW_TOLERANCE_SEC) {
            judged_resets_ts_[id] = resets_ts;
            fired_[id] = false;
        }

        const float over = pct - expected;
        check_item(id, (pct >= 100.f) ? std::max(over, warn) : over, warn, reset);
    };

    // Claude Main：閾値は両アカウント共通（cfg.warn_claude_*）
    if (m.claude_main.account_enabled && m.claude_main.avail) {
        if (!m.claude_main.five_h_restored)
            check_claude_window(CLAUDE_MAIN_5H, m.claude_main.five_h_pct, m.claude_main.five_h_resets_ts,
                                CLAUDE_WIN_5H_SECS, cfg.warn_claude_5h_pct, cfg.reset_claude_5h_pct);
        if (!m.claude_main.seven_d_restored)
            check_claude_window(CLAUDE_MAIN_7D, m.claude_main.seven_d_pct, m.claude_main.seven_d_resets_ts,
                                CLAUDE_WIN_7D_SECS, cfg.warn_claude_7d_pct, cfg.reset_claude_7d_pct);
        // extra_enabled が無効になっても fired_[CLAUDE_MAIN_OVER] は保持される（check_once はリセットなし）
        if (m.claude_main.extra_enabled && !m.claude_main.extras_restored)
            check_once(CLAUDE_MAIN_OVER, m.claude_main.extra_used_dollars, cfg.warn_claude_over);
        // 上位モデル（Fable 等）専用 7d 枠の 100% 到達警告
        // 閾値は固定 100%（使い切り警告のため設定不要）。100% 未満へ戻ったらリセット
        if (m.claude_main.seven_d_scoped_pct >= 0.f && !m.claude_main.extras_restored)
            check_item(CLAUDE_MAIN_SCOPED, m.claude_main.seven_d_scoped_pct, 100.f, 100.f);
    }
    // Claude Sub：account_enabled で TOML サブ機能 ON 時のみ判定
    if (m.claude_sub.account_enabled && m.claude_sub.avail) {
        if (!m.claude_sub.five_h_restored)
            check_claude_window(CLAUDE_SUB_5H, m.claude_sub.five_h_pct, m.claude_sub.five_h_resets_ts,
                                CLAUDE_WIN_5H_SECS, cfg.warn_claude_5h_pct, cfg.reset_claude_5h_pct);
        if (!m.claude_sub.seven_d_restored)
            check_claude_window(CLAUDE_SUB_7D, m.claude_sub.seven_d_pct, m.claude_sub.seven_d_resets_ts,
                                CLAUDE_WIN_7D_SECS, cfg.warn_claude_7d_pct, cfg.reset_claude_7d_pct);
        if (m.claude_sub.extra_enabled && !m.claude_sub.extras_restored)
            check_once(CLAUDE_SUB_OVER, m.claude_sub.extra_used_dollars, cfg.warn_claude_over);
        // 上位モデル専用 7d 枠の 100% 到達警告（Main と同一条件）
        if (m.claude_sub.seven_d_scoped_pct >= 0.f && !m.claude_sub.extras_restored)
            check_item(CLAUDE_SUB_SCOPED, m.claude_sub.seven_d_scoped_pct, 100.f, 100.f);
    }

    // mute 中は always_mask の例外項目のみ警告音の対象とする
    const uint32_t sound_mask = mute ? (fired_mask & always_mask) : fired_mask;
    if (sound_mask && cfg.alert_sound && wav_avail_) play(wav_path_, sound_thread_);
    return fired_mask;
}

