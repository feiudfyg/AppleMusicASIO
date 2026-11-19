#include "common.h"
#include "log.h"
#include "config.h"
#include "hooks.h"
#include "app_hooks.h"
#include "asio_host.h"
#include "setup_common.h"

static HMODULE g_module = NULL;
static BOOL g_target_process = FALSE;

static BOOL ProcessNameIs(const wchar_t* wanted)
{
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return FALSE;
    wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return !_wcsicmp(name, wanted);
}

static BOOL IsBridgeTarget(void)
{
    return ProcessNameIs(L"AMPLibraryAgent.exe") || ProcessNameIs(L"AMAudioProbe.exe");
}

static DWORD WINAPI BridgeInitThread(void* param)
{
    AMB_UNUSED(param);
    Log_Init(g_module);
    Config_Load();

    wchar_t junction[512];
    if (Setup_EnsurePreferencesJunction(FALSE, junction, 512)) {
        LOGI("preferences: %ls", junction);
    } else {
        LOGW("preferences: %ls", junction);
    }

    if (g_cfg.mode == AMB_MODE_OFF) {
        LOGI("bridge disabled by configuration");
        return 0;
    }

    if (!Hooks_Install()) {
        LOGE("hook installation failed");
        return 0;
    }

    AppHooks_Start(g_module);

    AmbMode effective = g_cfg.mode;
    if (effective == AMB_MODE_AUTO) {
        effective = Asio_Available(g_cfg.asio_driver)
            ? AMB_MODE_ASIO : AMB_MODE_EXCLUSIVE;
    }
    LOGI("effective output backend: %s", Config_ModeName(effective));

    LOGI("bridge ready (%u.%u.%u)",
         AMB_VERSION_MAJOR, AMB_VERSION_MINOR, AMB_VERSION_PATCH);
    return 0;
}

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    AMB_UNUSED(reserved);
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
        g_target_process = IsBridgeTarget();
        if (g_target_process) {
            HANDLE thread = CreateThread(NULL, 0, BridgeInitThread, NULL, 0, NULL);
            if (thread) CloseHandle(thread);
        }
    }
    return TRUE;
}

__declspec(dllexport) DWORD AMAudioBridge_GetVersion(void)
{
    return ((DWORD)AMB_VERSION_MAJOR << 16) |
           ((DWORD)AMB_VERSION_MINOR << 8) |
           (DWORD)AMB_VERSION_PATCH;
}

__declspec(dllexport) BOOL AMAudioBridge_Ping(void)
{
    return TRUE;
}
