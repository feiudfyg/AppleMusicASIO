#include "config.h"
#include "log.h"

static const AmbConfig g_cfg_defaults = {
    .mode = AMB_MODE_AUTO,
    .log_level = 1,
    .volume_control = FALSE,
    .asio_driver = L"auto",
    .asio_buffer_frames = 0,
    .wasapi_buffer_ms = 20,
    .follow_source_rate = FALSE,
    .wasapi_device = L""
};

static AmbConfig g_cfg_snapshots[8];
static volatile LONG g_cfg_index = -1;
static SRWLOCK g_cfg_write_lock = SRWLOCK_INIT;

const AmbConfig* Config_Current(void)
{
    LONG index = InterlockedCompareExchange(&g_cfg_index, 0, 0);
    if (index < 0 || index >= (LONG)(sizeof(g_cfg_snapshots) / sizeof(g_cfg_snapshots[0]))) {
        return &g_cfg_defaults;
    }
    return &g_cfg_snapshots[index];
}

static wchar_t g_ini_path[MAX_PATH] = L"";
static FILETIME g_ini_write_time;
static ULONGLONG g_last_reload_check = 0;
static BOOL g_ini_has_time = FALSE;
static AmbMode g_ini_mode = AMB_MODE_AUTO;
static AmbMode g_registry_mode = AMB_MODE_AUTO;
static BOOL g_registry_mode_valid = FALSE;
static wchar_t g_registry_device[512];
static BOOL g_registry_device_valid = FALSE;

static AmbMode ParseMode(const wchar_t* mode)
{
    if (!_wcsicmp(mode, L"asio")) return AMB_MODE_ASIO;
    if (!_wcsicmp(mode, L"exclusive") || !_wcsicmp(mode, L"wasapi")) {
        return AMB_MODE_EXCLUSIVE;
    }
    if (!_wcsicmp(mode, L"monitor")) return AMB_MODE_MONITOR;
    if (!_wcsicmp(mode, L"off")) return AMB_MODE_OFF;
    return AMB_MODE_AUTO;
}

static BOOL ReadRegistryMode(AmbMode* out)
{
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\AppleMusicASIO", 0,
                      KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return FALSE;
    }
    wchar_t text[32];
    DWORD bytes = sizeof(text);
    DWORD type = 0;
    LONG rc = RegQueryValueExW(key, L"Mode", NULL, &type, (BYTE*)text, &bytes);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return FALSE;
    text[(sizeof(text) / sizeof(text[0])) - 1] = 0;
    *out = ParseMode(text);
    return TRUE;
}

static BOOL ReadRegistryDevice(wchar_t* out, DWORD count)
{
    if (!out || count == 0) return FALSE;
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\AppleMusicASIO", 0,
                      KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return FALSE;
    }
    DWORD bytes = count * sizeof(wchar_t);
    DWORD type = 0;
    LONG rc = RegQueryValueExW(key, L"Device", NULL, &type, (BYTE*)out, &bytes);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return FALSE;
    out[count - 1] = 0;
    return out[0] != 0;
}

static void IniGetString(const wchar_t* section, const wchar_t* key,
                         const wchar_t* def, wchar_t* out, DWORD count)
{
    if (!g_ini_path[0]) {
        wcsncpy_s(out, count, def, _TRUNCATE);
        return;
    }
    GetPrivateProfileStringW(section, key, def, out, count, g_ini_path);
}

static int IniGetInt(const wchar_t* section, const wchar_t* key, int def)
{
    wchar_t buf[64];
    wchar_t defbuf[64];
    _snwprintf_s(defbuf, 64, _TRUNCATE, L"%d", def);
    IniGetString(section, key, defbuf, buf, 64);
    return _wtoi(buf);
}

static BOOL IniGetBool(const wchar_t* section, const wchar_t* key, BOOL def)
{
    wchar_t buf[32];
    IniGetString(section, key, def ? L"1" : L"0", buf, 32);
    if (!_wcsicmp(buf, L"1") || !_wcsicmp(buf, L"true") || !_wcsicmp(buf, L"yes") ||
        !_wcsicmp(buf, L"on")) {
        return TRUE;
    }
    if (!_wcsicmp(buf, L"0") || !_wcsicmp(buf, L"false") || !_wcsicmp(buf, L"no") ||
        !_wcsicmp(buf, L"off")) {
        return FALSE;
    }
    return def;
}

void Config_ApplySelection(AmbConfig* cfg, AmbMode ini_mode, BOOL has_registry_mode,
                           AmbMode registry_mode, const wchar_t* registry_device)
{
    if (!cfg) return;
    cfg->mode = ini_mode;
    cfg->wasapi_device[0] = 0;
    if (cfg->mode == AMB_MODE_MONITOR || cfg->mode == AMB_MODE_OFF) return;

    if (has_registry_mode) cfg->mode = registry_mode;
    if (cfg->mode == AMB_MODE_MONITOR || cfg->mode == AMB_MODE_OFF) return;
    if (!registry_device || !registry_device[0]) return;

    BOOL wasapi_device = !_wcsnicmp(registry_device, L"wasapi:", 7);
    BOOL asio_device = !_wcsnicmp(registry_device, L"asio:", 5);
    if (cfg->mode == AMB_MODE_AUTO ||
        (cfg->mode == AMB_MODE_EXCLUSIVE && wasapi_device) ||
        (cfg->mode == AMB_MODE_ASIO && asio_device)) {
        if (wasapi_device) {
            cfg->mode = AMB_MODE_EXCLUSIVE;
            wcsncpy_s(cfg->wasapi_device, 512, registry_device + 7, _TRUNCATE);
        } else if (asio_device) {
            cfg->mode = AMB_MODE_ASIO;
            wcsncpy_s(cfg->asio_driver, 128, registry_device + 5, _TRUNCATE);
        }
    }
}

void Config_Load(void)
{
    AcquireSRWLockExclusive(&g_cfg_write_lock);
    _snwprintf_s(g_ini_path, MAX_PATH, _TRUNCATE, L"%s\\AMAudioBridge.ini", Log_Dir());

    LONG current = InterlockedCompareExchange(&g_cfg_index, 0, 0);
    LONG next = (current + 1) & 7;
    AmbConfig* cfg = &g_cfg_snapshots[next];
    *cfg = g_cfg_defaults;

    wchar_t mode[32];
    IniGetString(L"Bridge", L"Mode", L"auto", mode, 32);
    g_ini_mode = ParseMode(mode);
    g_registry_mode_valid = ReadRegistryMode(&g_registry_mode);

    cfg->log_level = IniGetInt(L"Bridge", L"LogLevel", 1);
    cfg->follow_source_rate = IniGetBool(L"Bridge", L"FollowSourceRate", FALSE);

    wchar_t volume[32];
    IniGetString(L"Bridge", L"VolumeControl", L"unity", volume, 32);
    cfg->volume_control = _wcsicmp(volume, L"app") == 0;

    IniGetString(L"ASIO", L"Driver", L"auto", cfg->asio_driver, 128);
    cfg->asio_buffer_frames = IniGetInt(L"ASIO", L"BufferSize", 0);

    cfg->wasapi_buffer_ms = IniGetInt(L"WASAPI", L"BufferMs", 20);
    if (cfg->wasapi_buffer_ms < 4) cfg->wasapi_buffer_ms = 4;

    g_registry_device_valid = ReadRegistryDevice(g_registry_device, 512);
    Config_ApplySelection(cfg, g_ini_mode, g_registry_mode_valid, g_registry_mode,
                          g_registry_device_valid ? g_registry_device : NULL);

    InterlockedExchange(&g_cfg_index, next);
    Log_SetLevel(cfg->log_level);
    LOGI("config: %ls", g_ini_path[0] ? g_ini_path : L"(defaults)");
    LOGI("config: mode=%s log=%d volume=%s driver=%ls buffer=%d wasapi_buf=%dms follow_source=%d",
         Config_ModeName(cfg->mode), cfg->log_level,
         cfg->volume_control ? "app" : "unity",
         cfg->asio_driver, cfg->asio_buffer_frames,
         cfg->wasapi_buffer_ms, cfg->follow_source_rate ? 1 : 0);
    LOGI("config: selected device=%ls",
         cfg->mode == AMB_MODE_ASIO ? cfg->asio_driver : cfg->wasapi_device);

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (g_ini_path[0] && GetFileAttributesExW(g_ini_path, GetFileExInfoStandard, &fad)) {
        g_ini_write_time = fad.ftLastWriteTime;
        g_ini_has_time = TRUE;
    } else {
        g_ini_has_time = FALSE;
    }
    ReleaseSRWLockExclusive(&g_cfg_write_lock);
}

BOOL Config_ReloadIfChanged(void)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_last_reload_check < 1000) return FALSE;
    g_last_reload_check = now;

    AmbMode registry_mode = AMB_MODE_AUTO;
    BOOL has_registry = ReadRegistryMode(&registry_mode);
    wchar_t registry_device[512] = L"";
    BOOL has_device = ReadRegistryDevice(registry_device, 512);
    BOOL mode_changed = has_registry != g_registry_mode_valid ||
                        (has_registry && registry_mode != g_registry_mode);
    BOOL device_changed = has_device != g_registry_device_valid ||
                          (has_device && _wcsicmp(registry_device,
                                                  g_registry_device) != 0);
    if (mode_changed || device_changed) {
        LOGI("config: registry selection changed, reloading");
        Config_Load();
        return TRUE;
    }

    if (!g_ini_path[0] || !g_ini_has_time) return FALSE;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(g_ini_path, GetFileExInfoStandard, &fad)) return FALSE;
    if (CompareFileTime(&fad.ftLastWriteTime, &g_ini_write_time) == 0) return FALSE;

    LOGI("config changed on disk, reloading");
    Config_Load();
    return TRUE;
}

const char* Config_ModeName(AmbMode mode)
{
    switch (mode) {
    case AMB_MODE_ASIO: return "asio";
    case AMB_MODE_EXCLUSIVE: return "exclusive";
    case AMB_MODE_MONITOR: return "monitor";
    case AMB_MODE_OFF: return "off";
    default: return "auto";
    }
}
