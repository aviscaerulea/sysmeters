// vim: set ft=cpp fenc=utf-8 ff=unix sw=4 ts=4 et :
#include "collector_gpu.hpp"
#include "logger.hpp"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstring>

// NVML の最小限の型定義（nvml.h 不要）
typedef int nvmlReturn_t;
typedef void* nvmlDevice_t;

struct nvmlUtilization_t {
    unsigned int gpu;    // GPU コア使用率（%）
    unsigned int memory; // メモリコントローラ稼働率（%、直近サンプル期間に VRAM を読み書きしていた時間の割合。容量使用率ではない）
};

struct nvmlMemory_t {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

// NVML 関数ポインタ型
typedef nvmlReturn_t (*PFN_nvmlInit)();
typedef nvmlReturn_t (*PFN_nvmlShutdown)();
typedef nvmlReturn_t (*PFN_nvmlDeviceGetHandleByIndex)(unsigned int, nvmlDevice_t*);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetUtilizationRates)(nvmlDevice_t, nvmlUtilization_t*);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetTemperature)(nvmlDevice_t, unsigned int, unsigned int*);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetMemoryInfo)(nvmlDevice_t, nvmlMemory_t*);
typedef nvmlReturn_t (*PFN_nvmlDeviceGetName)(nvmlDevice_t, char*, unsigned int);

// NVML_TEMPERATURE_GPU = 0
static constexpr unsigned int NVML_TEMPERATURE_GPU = 0;
// NVML_SUCCESS = 0
static constexpr nvmlReturn_t NVML_SUCCESS = 0;
// NVML_ERROR_UNINITIALIZED = 1
static constexpr nvmlReturn_t NVML_ERROR_UNINITIALIZED = 1;
// NVML_ERROR_GPU_IS_LOST = 15
static constexpr nvmlReturn_t NVML_ERROR_GPU_IS_LOST = 15;

// デバイスロスト系エラーの判定
// TDR 後の NVML はアクセス違反ではなくエラーコードを返すのが文書化された正常系。
static bool is_device_lost(nvmlReturn_t ret) {
    return ret == NVML_ERROR_GPU_IS_LOST || ret == NVML_ERROR_UNINITIALIZED;
}

struct GpuCollector::Impl {
    HMODULE dll = nullptr;
    nvmlDevice_t device = nullptr;
    bool nvml_initialized = false;  // nvmlInit() 成功済みフラグ

    PFN_nvmlInit                       fn_init           = nullptr;
    PFN_nvmlShutdown                   fn_shutdown        = nullptr;
    PFN_nvmlDeviceGetHandleByIndex     fn_get_handle      = nullptr;
    PFN_nvmlDeviceGetUtilizationRates  fn_get_util        = nullptr;
    PFN_nvmlDeviceGetTemperature       fn_get_temp        = nullptr;
    PFN_nvmlDeviceGetMemoryInfo        fn_get_mem         = nullptr;
    PFN_nvmlDeviceGetName              fn_get_name        = nullptr;

    char gpu_name[48] = {};  // NVML 取得 GPU 名
};

bool GpuCollector::init() {
    impl_ = new Impl();

    // nvml.dll を System32 に限定してロードする（カレントディレクトリへの DLL 植え付け対策）
    impl_->dll = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!impl_->dll) {
        // 別パスも試みる
        impl_->dll = LoadLibraryW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    }
    if (!impl_->dll) {
        log_error("nvml.dll not found");
        shutdown();
        return false;
    }

#define LOAD_FN(field, sym) \
    impl_->field = reinterpret_cast<decltype(impl_->field)>(GetProcAddress(impl_->dll, "nvml" #sym)); \
    if (!impl_->field) { log_error("NVML: failed to load nvml" #sym); shutdown(); return false; }

    LOAD_FN(fn_init,       Init)
    LOAD_FN(fn_shutdown,   Shutdown)
    LOAD_FN(fn_get_handle, DeviceGetHandleByIndex)
    LOAD_FN(fn_get_util,   DeviceGetUtilizationRates)
    LOAD_FN(fn_get_temp,   DeviceGetTemperature)
    LOAD_FN(fn_get_mem,    DeviceGetMemoryInfo)
    LOAD_FN(fn_get_name,   DeviceGetName)
#undef LOAD_FN

    if (impl_->fn_init() != NVML_SUCCESS) {
        log_error("NVML init failed");
        shutdown();
        return false;
    }
    impl_->nvml_initialized = true;

    if (impl_->fn_get_handle(0, &impl_->device) != NVML_SUCCESS) {
        log_error("NVML: device handle not found");
        shutdown();
        return false;
    }

    // GPU 名取得
    char name_buf[96] = {};
    if (impl_->fn_get_name(impl_->device, name_buf, sizeof(name_buf)) == NVML_SUCCESS) {
        strncpy_s(impl_->gpu_name, sizeof(impl_->gpu_name), name_buf, _TRUNCATE);
    }

    log_info("GPU collector initialized: %s", impl_->gpu_name);
    return true;
}

// GPU 使用率・温度を更新する
// usage_pct と usage_history を同一サンプルで更新し、描画時の乖離を防ぐ。
// TDR によるドライバリセット後は needs_reinit_ フラグを見て再初期化を試みる。
void GpuCollector::update_gpu(GpuMetrics& gpu) {
    // 途中で終わるどの経路でも前回の温度を有効なまま残さないよう、先に取得不可へ落とす
    gpu.temp_avail = false;

    // TDR 後の再初期化
    // init() 失敗時も needs_reinit_ は保持され、次タイマーで再試行を継続する。
    // アクセス違反経路では捕捉時に nvml_initialized を落としており、shutdown() 内の
    // fn_shutdown 呼び出しは抑制される。エラーコード経路では NVML は生きているため呼んでよい。
    if (needs_reinit_) {
        log_error("NVML: reinitializing after TDR");
        shutdown();
        if (!init()) {
            gpu.avail = false;
            return;
        }
        needs_reinit_ = false;
    }

    if (!impl_ || !impl_->device) {
        gpu.avail = false;
        return;
    }

    __try {
        nvmlUtilization_t util{};
        nvmlReturn_t ret = impl_->fn_get_util(impl_->device, &util);
        if (ret == NVML_SUCCESS) {
            gpu.usage_pct = static_cast<float>(util.gpu);
            gpu.usage_history.push(gpu.usage_pct);
            gpu.avail = true;
        }
        else {
            // 失敗時は古い値の表示凍結を防ぐため利用不可にする
            gpu.avail = false;
            if (is_device_lost(ret)) needs_reinit_ = true;
        }

        unsigned int temp = 0;
        ret = impl_->fn_get_temp(impl_->device, NVML_TEMPERATURE_GPU, &temp);
        // 失敗時は古い温度の表示凍結と、凍結値での警告判定を防ぐため温度だけを取得不可にする
        gpu.temp_avail = (ret == NVML_SUCCESS);
        if (gpu.temp_avail) {
            gpu.temp_celsius = static_cast<float>(temp);
        }
        else if (is_device_lost(ret)) {
            // 温度未対応 GPU（NOT_SUPPORTED）では表示を維持し、デバイスロスト時のみ落とす
            gpu.avail = false;
            needs_reinit_ = true;
        }

        memcpy(gpu.name, impl_->gpu_name, sizeof(gpu.name));
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
              ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        log_error("NVML: access violation in update_gpu — scheduling reinit");
        impl_->device = nullptr;
        impl_->nvml_initialized = false;  // 終了時に壊れた NVML へ fn_shutdown を呼ばせない
        needs_reinit_ = true;
        gpu.avail = false;
    }
}

// VRAM を更新する
// GPU 使用率・温度は update_gpu に一元化しているため、ここでは扱わない。
// TDR 後の再初期化は update_gpu 側で行う。
void GpuCollector::update_vram(VramMetrics& vram) {
    if (!impl_ || !impl_->device) {
        vram.avail = false;
        return;
    }

    __try {
        nvmlMemory_t mem{};
        nvmlReturn_t ret = impl_->fn_get_mem(impl_->device, &mem);
        if (ret == NVML_SUCCESS) {
            constexpr float GB = 1024.f * 1024.f * 1024.f;
            vram.total_gb  = static_cast<float>(mem.total) / GB;
            vram.used_gb   = static_cast<float>(mem.used)  / GB;
            vram.usage_pct = (vram.total_gb > 0.f) ? (vram.used_gb / vram.total_gb * 100.f) : 0.f;
            vram.usage_history.push(vram.usage_pct);
            vram.avail = true;
        }
        else {
            // 失敗時は古い値の表示凍結を防ぐため利用不可にする
            vram.avail = false;
            if (is_device_lost(ret)) needs_reinit_ = true;
        }
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
              ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        log_error("NVML: access violation in update_vram — scheduling reinit");
        impl_->device = nullptr;
        impl_->nvml_initialized = false;  // 終了時に壊れた NVML へ fn_shutdown を呼ばせない
        needs_reinit_ = true;
        vram.avail = false;
    }
}

void GpuCollector::shutdown() {
    if (!impl_) return;
    if (impl_->nvml_initialized && impl_->fn_shutdown) { impl_->fn_shutdown(); }
    if (impl_->dll) { FreeLibrary(impl_->dll); impl_->dll = nullptr; }
    impl_->device = nullptr;
    delete impl_;
    impl_ = nullptr;
}
