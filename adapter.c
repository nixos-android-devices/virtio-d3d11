#include <stdio.h>
#include <io.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifndef ERROR_GRAPHICS_DRIVER_MISMATCH
#define ERROR_GRAPHICS_DRIVER_MISMATCH _HRESULT_TYPEDEF_(0xC0262009L)
#endif

#include <winddk_compat.h>
#include <d3d10umddi.h>
#include <d3d11.h>
#include <d3dumddi.h>

#include <triton.h>
#include <virtio_wddm_uapi.h>

#undef ERROR
#include "adapter.h"
#include "device.h"

#define NO_DEBUG
#define MIN_LOG_LEVEL LOG_LEVEL_DEBUG

static void print_log_raw(const char *line) {
    OutputDebugStringA(line);

    static FILE *out = NULL;
    if (out == NULL) {
        /* DWM runs as DWM-1 and cannot create files in the drive root, so try
         * the shared temp directory first, then the root, then %TEMP%. */
        out = fopen("C:\\Windows\\Temp\\dx11um_log.txt", "a+");
        if (out == NULL) {
            out = fopen("C:\\dx11um_log.txt", "a+");
        }
        if (out == NULL) {
            char temp_path[MAX_PATH];
            DWORD len = GetTempPathA(ARRAY_SIZE(temp_path), temp_path);
            if (len != 0 && len < ARRAY_SIZE(temp_path)) {
                char temp_file[MAX_PATH];
                snprintf(temp_file, sizeof(temp_file), "%sdx11um_log.txt", temp_path);
                out = fopen(temp_file, "a+");
            }
        }
    }

    if (out != NULL) {
        fwrite(line, strlen(line), 1, out);
        fflush(out);
        /* A guest bugcheck (SEA) resets the VM before Windows flushes the OS
         * file cache, so the lines just before the crash are normally lost.
         * Force them to disk for lifecycle and failure markers, or for every
         * line when VIRTIO_WDDM_FSYNC is set. */
        if (getenv("VIRTIO_WDDM_FSYNC") != NULL ||
            strstr(line, "DLL loaded") != NULL ||
            strstr(line, "DLL unloading") != NULL ||
            strstr(line, "load_icd") != NULL ||
            strstr(line, "create_device") != NULL ||
            strstr(line, "failed") != NULL ||
            strstr(line, "ERROR") != NULL) {
            _commit(_fileno(out));
        }
    }
}

static void umd_dll_unloading(void) {
    virtio_wddm_log(__FILE__, __LINE__, LOG_LEVEL_INFO, "INFO", "DLL unloading pid=%lu", (unsigned long)GetCurrentProcessId());
}

__attribute__((constructor)) static void umd_dll_loaded(void) {
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&umd_dll_loaded, &self);
    char exe_path[MAX_PATH] = { 0 };
    GetModuleFileNameA(NULL, exe_path, sizeof(exe_path));
    virtio_wddm_log(__FILE__, __LINE__, LOG_LEVEL_INFO, "INFO", "DLL loaded base=%p pid=%lu exe=%s",
                    self, (unsigned long)GetCurrentProcessId(), exe_path);
    atexit(umd_dll_unloading);
}

void virtio_wddm_log(const char *file, int line, __Log_Level level, const char *label, const char *format, ...) {
    if (level > MIN_LOG_LEVEL) return;

    char buf[4096];

    char *cursor = buf;
    size_t len = sizeof(buf);

    {
        char full_path[PATH_MAX];
        GetModuleFileNameA(NULL, full_path, sizeof(full_path) - 1);
        char *proc = strrchr(full_path, '\\');
        if (proc != NULL) proc++;

        size_t used = snprintf(cursor, len, "[%llu-%s]: %s:%d: %s: ", (uintptr_t)GetCurrentProcessId(), proc, file, line, label);
        if (used < len) {
            cursor += used;
            len -= used;
        }
    }

    {
        va_list args;
        va_start(args, format);
        size_t used = vsnprintf(cursor, len, format, args);
        va_end(args);

        if (used < len) {
            cursor += used;
            len -= used;
        }
    }

    len = strlen(buf);
    if (len == sizeof(buf) - 1) {
        buf[sizeof(buf)-2] = '\n';
    } else {
        buf[len] = '\n';
        buf[len+1] = '\0';
    }
    print_log_raw(buf);
}

#ifdef NO_DEBUG
extern int __cdecl DXVK_umd_log_output(const char *line) {
    return 0;
}

extern void triton_log_raw(const char *line) {
    print_log_raw(line);
}
#else
extern int __cdecl DXVK_umd_log_output(const char *line) {
    print_log_raw(line);
    return 0;
}

extern void triton_log_raw(const char *line) {
    print_log_raw(line);
}
#endif

static HRESULT APIENTRY virtio_wddm_close_adapter(D3D10DDI_HADAPTER hAdapter) {
    TRACE();
    free(hAdapter.pDrvPrivate);
    return S_OK;
}

static void dump_capsets(char *buf, size_t len, VIRTIO_WDDM_CapsetMask mask) {
    static const struct {
        VIRTIO_WDDM_CapsetMask value;
        const char *name;
    } mask_table[] = {
        { VIRTIO_WDDM_CAPSET_MASK_VIRGL,        "virgl"        },
        { VIRTIO_WDDM_CAPSET_MASK_VIRGL2,       "virgl2"       },
        { VIRTIO_WDDM_CAPSET_MASK_GFXSTREAM,    "gfxstream"    },
        { VIRTIO_WDDM_CAPSET_MASK_VENUS,        "venus"        },
        { VIRTIO_WDDM_CAPSET_MASK_CROSS_DOMAIN, "cross_domain" },
        { VIRTIO_WDDM_CAPSET_MASK_DRM,          "drm"          },
    };

    buf[0] = 0;

    size_t pos = 0;
    bool first = true;

    for (size_t i = 0; i < ARRAY_SIZE(mask_table); i++) {
        if (!(mask & mask_table[i].value)) continue;
        if (!first) {
            int ret = snprintf(&buf[pos], len - pos, " | ");
            if (ret < 0 || (size_t)ret >= len - pos) {
                break;
            }
            pos += ret;
        }
        first = false;

        int ret = snprintf(&buf[pos], len - pos, "%s", mask_table[i].name);
        if (ret < 0 || (size_t)ret >= len - pos)
            break;
        pos += ret;
    }

    if (first) {
        snprintf(buf, len, "NONE");
    }
}

#define REQUIRED_CAPSETS (VIRTIO_WDDM_CAPSET_MASK_VENUS | VIRTIO_WDDM_CAPSET_MASK_DRM)

__attribute__((visibility("default"))) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER* pArgs) {
    TRACE();
    INFO("%s: enter", __FUNCTION__);
    VIRTIO_WDDM_AdapterInfo adapter_info_priv = { 0 };
    D3DDDICB_QUERYADAPTERINFO query_adapter_info = {
        .pPrivateDriverData = &adapter_info_priv,
        .PrivateDriverDataSize = sizeof(adapter_info_priv),
    };

    HRESULT hr = pArgs->pAdapterCallbacks->pfnQueryAdapterInfoCb(pArgs->hRTAdapter.handle, &query_adapter_info);
    INFO("%s: query hr=0x%08lx tag=0x%llx capsets=0x%llx drm_context=%u", __FUNCTION__, hr,
         (unsigned long long)adapter_info_priv.tag, (unsigned long long)adapter_info_priv.capset_mask,
         adapter_info_priv.drm_context);
    if (FAILED(hr)) {
        return hr;
    };

    if (adapter_info_priv.tag != VIRTIO_WDDM_ADAPTER_INFO_TAG || (adapter_info_priv.capset_mask & REQUIRED_CAPSETS) == 0) {
        ERROR("Invalid driver: tag %llu, capsets %x", adapter_info_priv.tag, adapter_info_priv.capset_mask);
        return ERROR_GRAPHICS_DRIVER_MISMATCH;
    }

    char capsets[4096];
    dump_capsets(capsets, sizeof(capsets), adapter_info_priv.capset_mask);
    INFO("%s: Supported capsets: %s", __FUNCTION__, capsets);

    if (!(adapter_info_priv.capset_mask & (VIRTIO_WDDM_CAPSET_MASK_VENUS | VIRTIO_WDDM_CAPSET_MASK_DRM))) {
        INFO("%s: Adapter does not support nor Venus nor vDRM", __FUNCTION__);
        return ERROR_GRAPHICS_DRIVER_MISMATCH;
    }

    VIRTIO_WDDM_Adapter *adapter = calloc(sizeof(*adapter), 1);
    if (!adapter) return E_OUTOFMEMORY;

    static_assert(sizeof(adapter->luid) == sizeof(adapter_info_priv.luid));
    memcpy(&adapter->luid, &adapter_info_priv.luid, sizeof(adapter->luid));
    adapter->supported_capsets = adapter_info_priv.capset_mask;
    adapter->drm_context = adapter_info_priv.drm_context;

    adapter->base.hRTAdapter = pArgs->hRTAdapter;
    adapter->base.uIfVersion = pArgs->Interface;
    adapter->base.uRtVersion = pArgs->Version;
    adapter->base.KTCallbacks = *pArgs->pAdapterCallbacks;

    pArgs->hAdapter.pDrvPrivate = adapter;
    pArgs->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = virtio_wddm_calc_device_size;
    pArgs->pAdapterFuncs_2->pfnCreateDevice          = virtio_wddm_create_device;
    pArgs->pAdapterFuncs_2->pfnCloseAdapter          = virtio_wddm_close_adapter;
    pArgs->pAdapterFuncs_2->pfnGetSupportedVersions  = tritonGetSupportedVersions;
    // TODO: we could create a temporary DXVK device from LUID and query caps from it.
    // NOTE: this device MUST NOT be used for anything else.
    pArgs->pAdapterFuncs_2->pfnGetCaps               = tritonGetCaps;

    return S_OK;
}
