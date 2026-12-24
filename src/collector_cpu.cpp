// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#include "collector_cpu.hpp"
#include "logger.hpp"
#include "pawnio_hashes.hpp"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <pdh.h>
#include <pdhmsg.h>
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "bcrypt.lib")
#include <intrin.h>

#include <algorithm>
#include <vector>
#include <utility>
#include <cstdio>
#include <cstring>

// PawnIO IOCTL 定義（pawnio_um.h より）
//
// PawnIO ドライバ（\\.\PawnIO）経由で MSR（Intel）と SMN レジスタ（AMD）を読み取るための IOCTL コードと定数。
// デバイスタイプ 41394 は PawnIO が使用する固有の値（k_pawnio_device_type）。
static constexpr ULONG k_pawnio_device_type = 41394;
static constexpr ULONG IOCTL_PIO_LOAD_BINARY =
    CTL_CODE(k_pawnio_device_type, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS);
static constexpr ULONG IOCTL_PIO_EXECUTE_FN =
    CTL_CODE(k_pawnio_device_type, 0x841, METHOD_BUFFERED, FILE_ANY_ACCESS);

// Intel MSR アドレス（MSR_IA32_PACKAGE_THERM_STATUS, MSR_IA32_TEMPERATURE_TARGET）
static constexpr ULONG64 MSR_IA32_TEMPERATURE_TARGET   = 0x1A2;
static constexpr ULONG64 MSR_IA32_PACKAGE_THERM_STATUS = 0x1B1;

// AMD SMN アドレス（F17H_M01H_THM_TCON_CUR_TMP - Zen 1〜5 共通）
static constexpr ULONG64 SMN_THM_TCON_CUR_TMP = 0x00059800;

// システム統計 PDH カウンタパス
static constexpr wchar_t PDH_SYSTEM_PROCESSES[] = L"\\System\\Processes";
static constexpr wchar_t PDH_SYSTEM_THREADS[]   = L"\\System\\Threads";
static constexpr wchar_t PDH_PROCESS_HANDLES[]  = L"\\Process(_Total)\\Handle Count";

// IOCTL_PIO_EXECUTE_FN 入力バッファ（PawnIOLib.cpp の pawnio_execute_nt に準拠）
//
// 先頭 32 バイトが関数名（ゼロ埋め）、以降が ULONG64 の入力パラメータ配列。
static constexpr size_t FN_NAME_LENGTH = 32;
struct PawnIOExecuteInput {
    char    fn_name[FN_NAME_LENGTH];  // 関数名（最大 31 文字 + ヌル終端）
    ULONG64 param;                    // 入力パラメータ（MSR/SMN アドレス）
};

enum class CpuVendor { Unknown, Intel, Amd };

// CPU コレクタの内部状態（PDH カウンタ、PawnIO による温度取得、CPU 名）
struct CpuCollector::Impl {
    PDH_HQUERY   query          = nullptr;
    PDH_HCOUNTER counter_total  = nullptr;
    std::vector<PDH_HCOUNTER> counter_cores;
    int core_count = 0;  // 登録済みコアカウンタ数（論理コア数）

    PDH_HCOUNTER counter_processes = nullptr;
    PDH_HCOUNTER counter_threads   = nullptr;
    PDH_HCOUNTER counter_handles   = nullptr;

    // PawnIO デバイスハンドルと状態
    HANDLE    hdev_pawnio  = INVALID_HANDLE_VALUE;
    bool      pawnio_avail = false;        // init() 成功フラグ
    CpuVendor vendor       = CpuVendor::Unknown;
    UINT32    tjmax        = 100;          // TjMax キャッシュ（Intel のみ、MSR 0x1A2 から取得）
    HANDLE    hmutex_pci   = nullptr;      // AMD SMN 読み取り時の PCI アクセス排他ミューテックス

    char cpu_name[48] = {};  // CPUID ブランド文字列

    // PDH カウンタと温度取得の初期化を分けるためのメンバ関数（Impl は private なので自由関数にできない）
    bool init_pdh();
};

// ファイルの SHA-256 を計算し、期待値と一致するか検証する
//
// BCrypt SHA-256 でハッシュを計算し expected と比較する。
// 一致すれば true、不一致またはハッシュ計算失敗なら false。
static bool verify_pawnio_hash(const BYTE* data, DWORD size, const uint8_t expected[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
        return false;

    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        BYTE digest[32] = {};
        if (BCRYPT_SUCCESS(BCryptHashData(hash, const_cast<PUCHAR>(data), size, 0)) &&
            BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0))) {
            ok = (memcmp(digest, expected, 32) == 0);
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// PawnIO モジュール関数を呼び出すヘルパー
//
// DeviceIoControl で IOCTL_PIO_EXECUTE_FN を呼び出し、指定した fn 関数を実行する。
// 成功時は true を返し out_value に結果を格納する。
static bool pawnio_call(HANDLE hdev, const char* fn, ULONG64 param, ULONG64& out_value) {
    PawnIOExecuteInput in_buf{};
    lstrcpynA(in_buf.fn_name, fn, static_cast<int>(FN_NAME_LENGTH));
    in_buf.param = param;

    ULONG64 out_val = 0;
    DWORD bytes_ret = 0;
    BOOL ok = DeviceIoControl(
        hdev,
        IOCTL_PIO_EXECUTE_FN,
        &in_buf, static_cast<DWORD>(sizeof(in_buf)),
        &out_val, static_cast<DWORD>(sizeof(out_val)),
        &bytes_ret,
        nullptr);

    if (!ok || bytes_ret < sizeof(ULONG64)) return false;
    out_value = out_val;
    return true;
}

// 論理コア別カウンタのインスタンス名（"NUMA ノード,ノード内インデックス"）を番号順に列挙する
//
// Processor Information の番号はプロセッサグループでなく NUMA ノードで振られ、ノード数や
// ノードごとのコア数から組み立てた名前は実在しないことがある。そのため PDH が返す実在の名前を使う。
// 登録前の一時クエリを使うのは、ワイルドカードのカウンタを常用のクエリに残さないため。
// 生データの取得は 1 回のサンプリングで足りる。失敗時は空を返す
static std::vector<std::pair<UINT, UINT>> enum_core_instances() {
    std::vector<std::pair<UINT, UINT>> out;
    PDH_HQUERY query = nullptr;
    if (PdhOpenQuery(nullptr, 0, &query) != ERROR_SUCCESS) return out;

    PDH_HCOUNTER counter = nullptr;
    if (PdhAddEnglishCounterW(query, L"\\Processor Information(*)\\% Processor Time", 0, &counter) == ERROR_SUCCESS
            && PdhCollectQueryData(query) == ERROR_SUCCESS) {
        DWORD size = 0, count = 0;
        if (PdhGetRawCounterArrayW(counter, &size, &count, nullptr) == PDH_MORE_DATA) {
            std::vector<BYTE> buf(size);
            auto* items = reinterpret_cast<PDH_RAW_COUNTER_ITEM_W*>(buf.data());
            if (PdhGetRawCounterArrayW(counter, &size, &count, items) == ERROR_SUCCESS) {
                for (DWORD i = 0; i < count; ++i) {
                    // "_Total" と "0,_Total" は数値 2 つにならないため除かれる
                    UINT node = 0, index = 0;
                    if (swscanf_s(items[i].szName, L"%u,%u", &node, &index) == 2)
                        out.emplace_back(node, index);
                }
            }
        }
    }
    PdhCloseQuery(query);
    std::sort(out.begin(), out.end());
    return out;
}

// 使用率とシステム統計の PDH カウンタを登録し、初回サンプリングを行う
//
// 全体使用率を取得できる状態なら true。全体カウンタだけが失敗しても、残りは登録して使う
bool CpuCollector::Impl::init_pdh() {
    if (PdhOpenQuery(nullptr, 0, &query) != ERROR_SUCCESS) {
        query = nullptr;
        log_error("CPU PDH init failed");
        return false;
    }

    // 全体使用率カウンタ
    const bool total_ok = PdhAddEnglishCounterW(query, L"\\Processor Information(_Total)\\% Processor Time",
                                                0, &counter_total) == ERROR_SUCCESS;
    if (!total_ok) {
        counter_total = nullptr;
        log_error("CPU PDH: Failed to add total counter");
    }

    // 論理コア別カウンタ（全プロセッサグループ分を登録）
    //
    // レガシー \Processor オブジェクトは現在のプロセッサグループ（最大 64 論理プロセッサ）しか
    // 扱えないため、マルチグループ対応の Processor Information オブジェクトを使う。
    // 番号順に登録するため、表示の並びも「ノード、ノード内インデックス」の順になる。
    for (const auto& [node, index] : enum_core_instances()) {
        wchar_t buf[64];
        swprintf_s(buf, L"\\Processor Information(%u,%u)\\%% Processor Time", node, index);
        PDH_HCOUNTER hc = nullptr;
        if (PdhAddEnglishCounterW(query, buf, 0, &hc) == ERROR_SUCCESS)
            counter_cores.push_back(hc);
    }
    core_count = static_cast<int>(counter_cores.size());
    if (core_count == 0) log_error("CPU PDH: no per-core counters registered");

    PdhAddEnglishCounterW(query, PDH_SYSTEM_PROCESSES, 0, &counter_processes);
    PdhAddEnglishCounterW(query, PDH_SYSTEM_THREADS,   0, &counter_threads);
    PdhAddEnglishCounterW(query, PDH_PROCESS_HANDLES,  0, &counter_handles);

    // 最初のサンプリング（PDH は 2 回目以降が有効）
    PdhCollectQueryData(query);

    return total_ok;
}

bool CpuCollector::init() {
    impl_ = new Impl();

    // PDH に失敗しても、CPU 名と温度は PDH に依存しないため初期化を続ける
    const bool pdh_ok = impl_->init_pdh();

    // --- CPUID ブランド文字列取得（管理者権限・COM 不要）---
    {
        int regs[4] = {};
        char brand[49] = {};
        for (int leaf = 0; leaf < 3; ++leaf) {
            __cpuid(regs, 0x80000002 + leaf);
            memcpy(brand + leaf * 16, regs, 16);
        }
        brand[48] = '\0';

        const char* p = brand;
        while (*p == ' ') ++p;

        // 末尾の冗長サフィックス除去（" Processor" → " N-Core" の順に除去）
        char trimmed[49] = {};
        strncpy_s(trimmed, sizeof(trimmed), p, _TRUNCATE);

        // CPUID ブランド文字列は末尾にスペースが入る場合があるため除去する
        {
            size_t tlen = strlen(trimmed);
            while (tlen > 0 && trimmed[tlen - 1] == ' ') trimmed[--tlen] = '\0';
        }

        for (const char* suf : {" Processor", " processor"}) {
            size_t tlen = strlen(trimmed);
            size_t slen = strlen(suf);
            if (tlen > slen && strcmp(trimmed + tlen - slen, suf) == 0) {
                trimmed[tlen - slen] = '\0';
            }
        }

        // " 8-Core" や " 12-Core" など末尾の N-Core パターン除去
        {
            const char* last_sp = strrchr(trimmed, ' ');
            if (last_sp) {
                // スペースの後が数字から始まり "-Core" で終わるか判定
                const char* tok = last_sp + 1;
                while (*tok >= '0' && *tok <= '9') ++tok;
                if (tok > last_sp + 1 && strcmp(tok, "-Core") == 0) {
                    trimmed[last_sp - trimmed] = '\0';
                }
            }
        }

        strncpy_s(impl_->cpu_name, sizeof(impl_->cpu_name), trimmed, _TRUNCATE);
    }

    log_info("CPU collector initialized: %s", impl_->cpu_name);

    // CPU ベンダ検出（CPUID leaf 0）
    {
        int v[4] = {};
        __cpuid(v, 0);
        char vendor_id[13] = {};
        memcpy(vendor_id + 0, &v[1], 4);  // EBX
        memcpy(vendor_id + 4, &v[3], 4);  // EDX
        memcpy(vendor_id + 8, &v[2], 4);  // ECX
        if      (strcmp(vendor_id, "GenuineIntel") == 0) impl_->vendor = CpuVendor::Intel;
        else if (strcmp(vendor_id, "AuthenticAMD") == 0) impl_->vendor = CpuVendor::Amd;
    }
    if (impl_->vendor == CpuVendor::Unknown) {
        log_error("PawnIO: unsupported CPU vendor, temperature unavailable");
        return pdh_ok;
    }

    // --- PawnIO ドライバ経由の CPU 温度取得初期化 ---
    //
    // PawnIO のデバイスは SYSTEM と管理者しか開けないため、通常権限ではドライバがあっても失敗する。

    // デバイスオープン（\\.\PawnIO は PawnIO ドライバが作成する DosDevices シンボリックリンク）
    impl_->hdev_pawnio = CreateFileW(
        L"\\\\.\\PawnIO",
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (impl_->hdev_pawnio == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            log_error("PawnIO: access denied (run sysmeters as administrator for CPU temp)");
        }
        else {
            log_error("PawnIO: device not found (install PawnIO driver for CPU temp, err=%lu)", err);
        }
        return pdh_ok;  // 温度なしで継続
    }

    // exe と同ディレクトリにある、ベンダー別の PawnIO モジュール（Intel：IntelMSR.bin、AMD：AMDFamily17.bin）を読み込む
    wchar_t exe_path[MAX_PATH] = {};
    const DWORD path_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (path_len == 0 || path_len >= MAX_PATH) {
        // 取得失敗または MAX_PATH 到達（切り詰め）は温度なしで継続
        log_error("PawnIO: failed to resolve exe path");
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }
    // exe パスの末尾ファイル名をベンダー別のバイナリ名に置換
    wchar_t* last_sep = wcsrchr(exe_path, L'\\');
    if (!last_sep) {
        log_error("PawnIO: failed to resolve exe path");
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }
    const wchar_t* bin_name = (impl_->vendor == CpuVendor::Amd) ? L"AMDFamily17.bin" : L"IntelMSR.bin";
    // コピー先の残り幅がバイナリ名＋終端に足りない場合は wcscpy_s が abort するため事前に検査する
    const size_t remain = MAX_PATH - (last_sep + 1 - exe_path);
    if (remain < wcslen(bin_name) + 1) {
        log_error("PawnIO: exe directory path too long for %ls", bin_name);
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }
    wcscpy_s(last_sep + 1, remain, bin_name);

    HANDLE hfile = CreateFileW(exe_path, GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hfile == INVALID_HANDLE_VALUE) {
        log_error("PawnIO: %ls not found", bin_name);
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }

    DWORD bin_size = GetFileSize(hfile, nullptr);
    if (bin_size == INVALID_FILE_SIZE) {
        log_error("PawnIO: failed to get %ls size", bin_name);
        CloseHandle(hfile);
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }
    std::vector<BYTE> bin_data(bin_size);
    DWORD read_bytes = 0;
    BOOL read_ok = ReadFile(hfile, bin_data.data(), bin_size, &read_bytes, nullptr);
    CloseHandle(hfile);

    if (!read_ok || read_bytes != bin_size) {
        log_error("PawnIO: failed to read %ls", bin_name);
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }

    // SHA-256 ハッシュ検証（改ざん防止）
    const uint8_t* expected_hash = (impl_->vendor == CpuVendor::Amd) ? PAWNIO_HASH_AMD : PAWNIO_HASH_INTEL;
    if (!verify_pawnio_hash(bin_data.data(), bin_size, expected_hash)) {
        log_error("PawnIO: binary hash mismatch: %ls", bin_name);
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }

    // モジュールをロード
    DWORD bytes_ret = 0;
    BOOL load_ok = DeviceIoControl(
        impl_->hdev_pawnio,
        IOCTL_PIO_LOAD_BINARY,
        bin_data.data(), bin_size,
        nullptr, 0,
        &bytes_ret, nullptr);

    if (!load_ok) {
        log_error("PawnIO: IOCTL_PIO_LOAD_BINARY failed (err=%lu)", GetLastError());
        CloseHandle(impl_->hdev_pawnio);
        impl_->hdev_pawnio = INVALID_HANDLE_VALUE;
        return pdh_ok;
    }

    if (impl_->vendor == CpuVendor::Intel) {
        // TjMax を取得してキャッシュ（MSR_IA32_TEMPERATURE_TARGET ビット [23:16]）
        ULONG64 tgt_val = 0;
        if (pawnio_call(impl_->hdev_pawnio, "ioctl_read_msr", MSR_IA32_TEMPERATURE_TARGET, tgt_val)) {
            impl_->tjmax = static_cast<UINT32>((tgt_val >> 16) & 0xFF);
            if (impl_->tjmax == 0) impl_->tjmax = 100;  // 不正値はデフォルトにフォールバック
        }
        impl_->pawnio_avail = true;
        log_info("PawnIO: CPU temp init OK (Intel TjMax=%u)", impl_->tjmax);
    }
    else {
        // AMD: SMN 読み取りの PCI アクセス排他ミューテックスを作成/取得（LibreHardwareMonitor 互換）
        // 作成失敗（管理者権限の他監視ツールが先に作成済みでアクセス拒否になる等）でも
        // 温度取得は排他なしで継続する。他ツールと PCI アクセスが競合する理論リスクより
        // 温度表示の維持を優先する意図的な縮退で、警告ログのみ残す
        impl_->hmutex_pci  = CreateMutexW(nullptr, FALSE, L"Global\\Access_PCI");
        if (!impl_->hmutex_pci) {
            log_error("PawnIO: Access_PCI mutex creation failed (err=%lu), continuing without lock",
                      GetLastError());
        }
        impl_->pawnio_avail = true;
        log_info("PawnIO: CPU temp init OK (AMD SMN)");
    }
    return pdh_ok;
}

void CpuCollector::update(CpuMetrics& out) {
    if (!impl_) return;

    // CPU 名はキャッシュから毎回コピー
    memcpy(out.name, impl_->cpu_name, sizeof(out.name));

    // PDH サンプル収集
    PdhCollectQueryData(impl_->query);

    // 全体使用率
    PDH_FMT_COUNTERVALUE val{};
    if (PdhGetFormattedCounterValue(impl_->counter_total, PDH_FMT_DOUBLE, nullptr, &val) == ERROR_SUCCESS) {
        out.total_pct = static_cast<float>(val.doubleValue);
        out.total_history.push(out.total_pct);
    }

    // コア別使用率（初回のみサイズ確保）
    if (out.core_count == 0) {
        out.core_count = impl_->core_count;
        out.core_pct.resize(impl_->core_count, 0.f);
    }
    for (int i = 0; i < static_cast<int>(impl_->counter_cores.size()); ++i) {
        PDH_FMT_COUNTERVALUE cv{};
        if (PdhGetFormattedCounterValue(impl_->counter_cores[i], PDH_FMT_DOUBLE, nullptr, &cv) == ERROR_SUCCESS) {
            out.core_pct[i] = static_cast<float>(cv.doubleValue);
        }
    }

    {
        PDH_FMT_COUNTERVALUE sv{};
        if (impl_->counter_processes
                && PdhGetFormattedCounterValue(impl_->counter_processes, PDH_FMT_LARGE, nullptr, &sv) == ERROR_SUCCESS) {
            out.processes = static_cast<int>(sv.largeValue);
        }
        if (impl_->counter_threads
                && PdhGetFormattedCounterValue(impl_->counter_threads, PDH_FMT_LARGE, nullptr, &sv) == ERROR_SUCCESS) {
            out.threads = static_cast<int>(sv.largeValue);
        }
        if (impl_->counter_handles
                && PdhGetFormattedCounterValue(impl_->counter_handles, PDH_FMT_LARGE, nullptr, &sv) == ERROR_SUCCESS) {
            out.handles = static_cast<int>(sv.largeValue);
        }
    }

    // PawnIO ドライバ経由で CPU パッケージ温度を取得する（Intel: MSR, AMD: SMN）
    if (!impl_->pawnio_avail) {
        out.temp_avail = false;
        return;
    }

    if (impl_->vendor == CpuVendor::Intel) {
        // MSR_IA32_PACKAGE_THERM_STATUS（0x1B1）ビット [22:16] = Digital Readout、ビット 31 = Reading Valid
        // 温度 = TjMax - Digital Readout
        ULONG64 therm_val = 0;
        if (!pawnio_call(impl_->hdev_pawnio, "ioctl_read_msr", MSR_IA32_PACKAGE_THERM_STATUS, therm_val)
                || ((therm_val >> 31) & 1) == 0) {
            out.temp_avail = false;
            return;
        }
        const UINT32 readout = static_cast<UINT32>((therm_val >> 16) & 0x7F);
        out.temp_celsius = static_cast<float>(impl_->tjmax) - static_cast<float>(readout);
        out.temp_avail   = true;
    }
    else {
        // AMD: SMN レジスタ THM_TCON_CUR_TMP（0x59800）から Tctl 温度を取得
        // 温度 = (raw >> 21) * 125 / 1000。ビット 19 が 1 か、ビット 17:16 が 3 のとき -49℃ 補正する
        if (impl_->hmutex_pci) {
            DWORD wr = WaitForSingleObject(impl_->hmutex_pci, 100);
            // WAIT_ABANDONED（前所有者の異常終了）でも所有権を得ているため通常と同様に続行する
            if (wr != WAIT_OBJECT_0 && wr != WAIT_ABANDONED) {
                out.temp_avail = false;
                return;
            }
        }
        ULONG64 raw = 0;
        const bool ok = pawnio_call(impl_->hdev_pawnio, "ioctl_read_smn", SMN_THM_TCON_CUR_TMP, raw);
        if (impl_->hmutex_pci) ReleaseMutex(impl_->hmutex_pci);
        if (!ok) {
            out.temp_avail = false;
            return;
        }
        float temp = static_cast<float>(raw >> 21) * 125.0f / 1000.0f;
        if ((raw & 0x80000) || (raw & 0x30000) == 0x30000) temp -= 49.0f;
        out.temp_celsius = temp;
        out.temp_avail   = true;
    }
}

void CpuCollector::shutdown() {
    if (!impl_) return;
    if (impl_->query)                               { PdhCloseQuery(impl_->query); impl_->query = nullptr; }
    if (impl_->hdev_pawnio != INVALID_HANDLE_VALUE) { CloseHandle(impl_->hdev_pawnio); impl_->hdev_pawnio = INVALID_HANDLE_VALUE; }
    if (impl_->hmutex_pci)                          { CloseHandle(impl_->hmutex_pci); impl_->hmutex_pci = nullptr; }
    delete impl_;
    impl_ = nullptr;
}
