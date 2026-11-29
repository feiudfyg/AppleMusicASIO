#include "common.h"
#include "asio_iface.h"
#include "format.h"
#include "setup_common.h"

#include <functiondiscoverykeys_devpkey.h>
#include <shellapi.h>

#define IDC_STATUS 1001
#define IDC_DEVICES 1002
#define IDC_INSTALL 1003
#define IDC_UNINSTALL 1004
#define IDC_APPLY 1005
#define IDC_CLOSE 1006
#define IDC_REFRESH 1007

#define WM_APP_SCAN_DONE (WM_APP + 1)
#define MAX_DEVICES 64
#define MAX_LAYOUT 16

typedef struct OutputChoice {
    wchar_t label[320];
    wchar_t name[160];
    wchar_t id[512];
    wchar_t backend[32];
} OutputChoice;

typedef struct ScanResult {
    int count;
    OutputChoice choices[MAX_DEVICES];
} ScanResult;

typedef struct LayoutItem {
    HWND hwnd;
    int x;
    int y;
    int width;
    int height;
    BOOL use_font;
} LayoutItem;

static HWND g_status;
static HWND g_location;
static HWND g_devices;
static HWND g_install;
static HWND g_uninstall;
static HWND g_refresh;
static HWND g_apply;
static HWND g_close;
static HFONT g_font;
static BOOL g_installed;
static BOOL g_saved_device_missing;
static OutputChoice g_choices[MAX_DEVICES];
static int g_choice_count;
static ScanResult g_scan_result;
static volatile LONG g_scan_running;
static volatile LONG g_scan_shutdown;
static HANDLE g_scan_thread;
static UINT g_dpi = 96;
static LayoutItem g_layout[MAX_LAYOUT];
static int g_layout_count;

static void SetFont(HWND control);
static void ApplyLayout(void);
static void RefreshStatus(void);

typedef BOOL (WINAPI* PFN_SET_DPI_CONTEXT)(HANDLE);
typedef UINT (WINAPI* PFN_GET_DPI_FOR_SYSTEM)(void);
typedef UINT (WINAPI* PFN_GET_DPI_FOR_WINDOW)(HWND);

static int Dpi(int value)
{
    return MulDiv(value, (int)g_dpi, 96);
}

static void EnableDpiAwareness(void)
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    PFN_SET_DPI_CONTEXT set_context = user32
        ? (PFN_SET_DPI_CONTEXT)GetProcAddress(user32, "SetProcessDpiAwarenessContext")
        : NULL;
    if (set_context && set_context((HANDLE)(LONG_PTR)-4)) return;
    SetProcessDPIAware();
}

static UINT SystemDpi(void)
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    PFN_GET_DPI_FOR_SYSTEM get_dpi = user32
        ? (PFN_GET_DPI_FOR_SYSTEM)GetProcAddress(user32, "GetDpiForSystem")
        : NULL;
    UINT dpi = get_dpi ? get_dpi() : 96;
    return dpi ? dpi : 96;
}

static UINT WindowDpi(HWND hwnd)
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    PFN_GET_DPI_FOR_WINDOW get_dpi = user32
        ? (PFN_GET_DPI_FOR_WINDOW)GetProcAddress(user32, "GetDpiForWindow")
        : NULL;
    UINT dpi = get_dpi ? get_dpi(hwnd) : g_dpi;
    return dpi ? dpi : 96;
}

static void CreateUiFont(void)
{
    if (g_font) DeleteObject(g_font);
    g_font = CreateFontW(-Dpi(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

static void RememberLayout(HWND hwnd, int x, int y, int width, int height,
                           BOOL use_font)
{
    if (!hwnd || g_layout_count >= MAX_LAYOUT) return;
    LayoutItem* item = &g_layout[g_layout_count++];
    item->hwnd = hwnd;
    item->x = x;
    item->y = y;
    item->width = width;
    item->height = height;
    item->use_font = use_font;
}

static HWND CreateLayoutControl(HWND parent, const wchar_t* cls, const wchar_t* text,
                                DWORD style, int x, int y, int width, int height,
                                HMENU id, BOOL use_font)
{
    HWND hwnd = CreateWindowW(cls, text, style, Dpi(x), Dpi(y), Dpi(width),
                              Dpi(height), parent, id, NULL, NULL);
    if (!hwnd) return NULL;
    RememberLayout(hwnd, x, y, width, height, use_font);
    if (use_font) SetFont(hwnd);
    return hwnd;
}

static void ApplyLayout(void)
{
    for (int i = 0; i < g_layout_count; ++i) {
        LayoutItem* item = &g_layout[i];
        SetWindowPos(item->hwnd, NULL, Dpi(item->x), Dpi(item->y),
                     Dpi(item->width), Dpi(item->height),
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (item->use_font) SetFont(item->hwnd);
    }
}

static BOOL IsElevated(void)
{
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return FALSE;
    TOKEN_ELEVATION elevation;
    DWORD size = 0;
    BOOL elevated = FALSE;
    if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)) {
        elevated = elevation.TokenIsElevated != 0;
    }
    CloseHandle(token);
    return elevated;
}

static BOOL TokenUserSid(HANDLE process, PSID* sid, BYTE** storage)
{
    *sid = NULL;
    *storage = NULL;
    HANDLE token = NULL;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return FALSE;
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, NULL, 0, &needed);
    if (!needed) {
        CloseHandle(token);
        return FALSE;
    }
    BYTE* buffer = (BYTE*)malloc(needed);
    if (!buffer) {
        CloseHandle(token);
        return FALSE;
    }
    BOOL ok = GetTokenInformation(token, TokenUser, buffer, needed, &needed);
    CloseHandle(token);
    if (!ok) {
        free(buffer);
        return FALSE;
    }
    *sid = ((TOKEN_USER*)buffer)->User.Sid;
    *storage = buffer;
    return TRUE;
}

static BOOL SameUserAsShell(void)
{
    HWND shell = GetShellWindow();
    if (!shell) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(shell, &pid);
    if (!pid) return TRUE;

    HANDLE shell_process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!shell_process) return TRUE;

    PSID shell_sid = NULL;
    PSID current_sid = NULL;
    BYTE* shell_storage = NULL;
    BYTE* current_storage = NULL;
    BOOL same = TRUE;
    if (TokenUserSid(shell_process, &shell_sid, &shell_storage) &&
        TokenUserSid(GetCurrentProcess(), &current_sid, &current_storage)) {
        same = EqualSid(shell_sid, current_sid) != FALSE;
    }
    free(shell_storage);
    free(current_storage);
    CloseHandle(shell_process);
    return same;
}

static BOOL RelaunchElevated(void)
{
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return FALSE;

    SHELLEXECUTEINFOW info;
    ZeroMemory(&info, sizeof(info));
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = exe;
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) return FALSE;
    if (info.hProcess) CloseHandle(info.hProcess);
    return TRUE;
}

static void AddChoice(OutputChoice* list, int* count, const wchar_t* backend,
                      const wchar_t* name, const wchar_t* id)
{
    if (*count >= MAX_DEVICES || !name || !id || !*id) return;
    OutputChoice* c = &list[(*count)++];
    wcsncpy_s(c->name, 160, name, _TRUNCATE);
    wcsncpy_s(c->id, 512, id, _TRUNCATE);
    wcsncpy_s(c->backend, 32, backend, _TRUNCATE);
    _snwprintf_s(c->label, 320, _TRUNCATE, L"%ls  [%ls]",
                 c->name[0] ? c->name : id, backend);
}

static BOOL ContainsNoCase(const wchar_t* text, const wchar_t* part)
{
    if (!text || !part || !*part) return FALSE;
    size_t length = wcslen(part);
    for (; *text; ++text) {
        if (!_wcsnicmp(text, part, length)) return TRUE;
    }
    return FALSE;
}

static BOOL TestExclusive(IAudioClient* client, const WAVEFORMATEX* wf)
{
    if (!client || !wf) return FALSE;
    WAVEFORMATEX* closest = NULL;
    HRESULT hr = client->lpVtbl->IsFormatSupported(
        client, AUDCLNT_SHAREMODE_EXCLUSIVE, wf, &closest);
    if (closest) CoTaskMemFree(closest);
    return hr == S_OK;
}

static BOOL WasapiExclusiveSupported(IAudioClient* client)
{
    if (!client) return FALSE;

    WAVEFORMATEX* mix = NULL;
    if (SUCCEEDED(client->lpVtbl->GetMixFormat(client, &mix)) && mix) {
        if (TestExclusive(client, mix)) {
            CoTaskMemFree(mix);
            return TRUE;
        }
        CoTaskMemFree(mix);
    }

    static const UINT32 rates[] = {44100, 48000, 96000, 192000};
    for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); ++r) {
        AmbAudioFormat formats[4];
        Format_Make(&formats[0], rates[r], 2, AMB_SAMPLE_F32, 32);
        Format_Make(&formats[1], rates[r], 2, AMB_SAMPLE_S32, 32);
        Format_Make(&formats[2], rates[r], 2, AMB_SAMPLE_S32, 24);
        Format_Make(&formats[3], rates[r], 2, AMB_SAMPLE_S16, 16);
        for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
            if (TestExclusive(client, &formats[i].wfx.Format)) return TRUE;
        }
    }
    return FALSE;
}

static void EnumerateWasapi(OutputChoice* list, int* count)
{
    IMMDeviceEnumerator* enumr = NULL;
    if (FAILED(CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL,
                                CLSCTX_INPROC_SERVER, &IID_IMMDeviceEnumerator,
                                (void**)&enumr)) || !enumr) {
        return;
    }

    IMMDeviceCollection* collection = NULL;
    if (SUCCEEDED(enumr->lpVtbl->EnumAudioEndpoints(enumr, eRender,
                                                    DEVICE_STATE_ACTIVE,
                                                    &collection)) &&
        collection) {
        UINT total = 0;
        collection->lpVtbl->GetCount(collection, &total);
        for (UINT i = 0; i < total; ++i) {
            IMMDevice* device = NULL;
            if (FAILED(collection->lpVtbl->Item(collection, i, &device)) || !device) continue;

            LPWSTR id = NULL;
            if (SUCCEEDED(device->lpVtbl->GetId(device, &id)) && id) {
                IPropertyStore* store = NULL;
                wchar_t name[160] = L"";
                if (SUCCEEDED(device->lpVtbl->OpenPropertyStore(device, STGM_READ, &store)) &&
                    store) {
                    PROPVARIANT value;
                    PropVariantInit(&value);
                    if (SUCCEEDED(store->lpVtbl->GetValue(store, &PKEY_Device_FriendlyName,
                                                          &value)) &&
                        value.vt == VT_LPWSTR && value.pwszVal) {
                        wcsncpy_s(name, 160, value.pwszVal, _TRUNCATE);
                    }
                    PropVariantClear(&value);
                    store->lpVtbl->Release(store);
                }

                BOOL loopback = ContainsNoCase(name, L"loopback") ||
                                ContainsNoCase(id, L"loopback");
                IAudioClient* client = NULL;
                if (!loopback &&
                    SUCCEEDED(device->lpVtbl->Activate(device, &IID_IAudioClient,
                                                       CLSCTX_INPROC_SERVER, NULL,
                                                       (void**)&client)) &&
                    client) {
                    if (WasapiExclusiveSupported(client)) {
                        AddChoice(list, count, L"WASAPI exclusive",
                                  name[0] ? name : id, id);
                    }
                    client->lpVtbl->Release(client);
                }
                CoTaskMemFree(id);
            }
            device->lpVtbl->Release(device);
        }
        collection->lpVtbl->Release(collection);
    }
    enumr->lpVtbl->Release(enumr);
}

static BOOL TestAsioDriver(const wchar_t* clsid_text)
{
    if (!clsid_text || !clsid_text[0]) return FALSE;
    CLSID clsid;
    if (FAILED(CLSIDFromString(clsid_text, &clsid))) return FALSE;
    IASIO* asio = NULL;
    HRESULT hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &clsid,
                                  (void**)&asio);
    if (FAILED(hr) || !asio) {
        hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &IID_IUnknown,
                              (void**)&asio);
    }
    if (FAILED(hr) || !asio) return FALSE;
    IASIO_CALLO(asio, Release);
    return TRUE;
}

static void EnumerateAsio(OutputChoice* list, int* count)
{
    HKEY root = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0,
                      KEY_READ | KEY_WOW64_64KEY, &root) != ERROR_SUCCESS) {
        return;
    }

    for (DWORD i = 0;; ++i) {
        wchar_t key[128];
        DWORD key_len = (DWORD)(sizeof(key) / sizeof(key[0]));
        LONG rc = RegEnumKeyExW(root, i, key, &key_len, NULL, NULL, NULL, NULL);
        if (rc != ERROR_SUCCESS) break;

        HKEY sub = NULL;
        if (RegOpenKeyExW(root, key, 0, KEY_READ | KEY_WOW64_64KEY, &sub) != ERROR_SUCCESS) {
            continue;
        }
        wchar_t description[160] = L"";
        wchar_t clsid[128] = L"";
        DWORD type = 0;
        DWORD bytes = (DWORD)sizeof(description);
        if (RegQueryValueExW(sub, L"Description", NULL, &type,
                             (BYTE*)description, &bytes) != ERROR_SUCCESS) {
            description[0] = 0;
        } else {
            description[159] = 0;
        }
        bytes = (DWORD)sizeof(clsid);
        if (RegQueryValueExW(sub, L"CLSID", NULL, &type,
                             (BYTE*)clsid, &bytes) != ERROR_SUCCESS) {
            clsid[0] = 0;
        } else {
            clsid[127] = 0;
        }
        RegCloseKey(sub);

        if (clsid[0] && TestAsioDriver(clsid)) {
            AddChoice(list, count, L"ASIO", description[0] ? description : key, key);
        }
    }
    RegCloseKey(root);
}

static int EnumerateOutputs(OutputChoice* list)
{
    int count = 0;
    EnumerateAsio(list, &count);
    EnumerateWasapi(list, &count);
    return count;
}

static DWORD WINAPI ScanThreadProc(void* param)
{
    HWND hwnd = (HWND)param;
    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    BOOL com_ready = SUCCEEDED(co_hr) || co_hr == RPC_E_CHANGED_MODE;
    OutputChoice* list = com_ready
        ? (OutputChoice*)calloc(MAX_DEVICES, sizeof(*list)) : NULL;
    g_scan_result.count = 0;
    if (list) {
        g_scan_result.count = EnumerateOutputs(list);
        memcpy(g_scan_result.choices, list,
               (size_t)g_scan_result.count * sizeof(*list));
        free(list);
    }
    if (SUCCEEDED(co_hr)) CoUninitialize();
    if (!InterlockedCompareExchange(&g_scan_shutdown, 0, 0) && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_APP_SCAN_DONE, 0, 0);
    }
    return 0;
}

static void UpdateControlState(void)
{
    BOOL scanning = g_scan_running != 0;
    EnableWindow(g_devices, !scanning);
    EnableWindow(g_install, !scanning);
    EnableWindow(g_uninstall, !scanning && g_installed);
    EnableWindow(g_refresh, !scanning);
    EnableWindow(g_apply, !scanning && g_choice_count > 0);
}

static void StartDeviceScan(HWND hwnd)
{
    if (InterlockedCompareExchange(&g_scan_running, 1, 0) != 0) return;
    if (g_scan_thread) {
        CloseHandle(g_scan_thread);
        g_scan_thread = NULL;
    }
    SetWindowTextW(g_status, L"Status: Scanning output devices...");
    UpdateControlState();
    g_scan_thread = CreateThread(NULL, 0, ScanThreadProc, hwnd, 0, NULL);
    if (!g_scan_thread) {
        InterlockedExchange(&g_scan_running, 0);
        RefreshStatus();
    }
}

static void StopDeviceScan(void)
{
    InterlockedExchange(&g_scan_shutdown, 1);
    if (g_scan_thread) {
        WaitForSingleObject(g_scan_thread, 5000);
        CloseHandle(g_scan_thread);
        g_scan_thread = NULL;
    }
}

static void FinishDeviceScan(void)
{
    if (g_scan_thread) {
        CloseHandle(g_scan_thread);
        g_scan_thread = NULL;
    }
    g_choice_count = g_scan_result.count;
    if (g_choice_count > 0) {
        memcpy(g_choices, g_scan_result.choices,
               (size_t)g_choice_count * sizeof(g_choices[0]));
    }
    InterlockedExchange(&g_scan_running, 0);
    RefreshStatus();
}

static int SelectedChoice(void)
{
    if (!g_devices) return -1;
    LRESULT sel = SendMessageW(g_devices, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR) return -1;
    LRESULT data = SendMessageW(g_devices, LB_GETITEMDATA, (WPARAM)sel, 0);
    if (data == LB_ERR || data < 0 || data >= g_choice_count) return -1;
    return (int)data;
}

static const wchar_t* BackendMode(const OutputChoice* c)
{
    return !_wcsicmp(c->backend, L"ASIO") ? L"asio" : L"wasapi";
}

static void ChoiceDeviceValue(const OutputChoice* c, wchar_t* out, size_t count)
{
    _snwprintf_s(out, count, _TRUNCATE, L"%ls:%ls", BackendMode(c), c->id);
}

static void DefaultOutputValue(wchar_t* out, size_t count)
{
    out[0] = 0;
    IMMDeviceEnumerator* enumr = NULL;
    if (FAILED(CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL,
                                CLSCTX_INPROC_SERVER, &IID_IMMDeviceEnumerator,
                                (void**)&enumr)) || !enumr) {
        return;
    }
    IMMDevice* device = NULL;
    if (SUCCEEDED(enumr->lpVtbl->GetDefaultAudioEndpoint(enumr, eRender, eConsole,
                                                          &device)) && device) {
        LPWSTR id = NULL;
        if (SUCCEEDED(device->lpVtbl->GetId(device, &id)) && id) {
            _snwprintf_s(out, count, _TRUNCATE, L"wasapi:%ls", id);
            CoTaskMemFree(id);
        }
        device->lpVtbl->Release(device);
    }
    enumr->lpVtbl->Release(enumr);
}

static void RefreshDeviceList(const wchar_t* selected)
{
    SendMessageW(g_devices, LB_RESETCONTENT, 0, 0);
    int select = -1;
    for (int i = 0; i < g_choice_count; ++i) {
        LRESULT row = SendMessageW(g_devices, LB_ADDSTRING, 0,
                                   (LPARAM)g_choices[i].label);
        if (row != LB_ERR) {
            SendMessageW(g_devices, LB_SETITEMDATA, (WPARAM)row, (LPARAM)i);
        }
        if (selected && selected[0]) {
            wchar_t value[768];
            ChoiceDeviceValue(&g_choices[i], value, 768);
            if (!_wcsicmp(value, selected)) select = i;
        }
    }
    g_saved_device_missing = selected && selected[0] && select < 0;
    if (select < 0 && g_choice_count > 0 && !g_saved_device_missing) select = 0;
    if (select >= 0) SendMessageW(g_devices, LB_SETCURSEL, (WPARAM)select, 0);
}

static void SetFont(HWND control)
{
    if (g_font) SendMessageW(control, WM_SETFONT, (WPARAM)g_font, TRUE);
}

static void RefreshStatus(void)
{
    g_installed = Setup_IsInstalled();

    wchar_t device[768];
    if (!Setup_GetDevice(device, 768)) {
        wchar_t mode[32];
        BOOL have_mode = Setup_GetMode(mode, 32);

        if (have_mode && !_wcsicmp(mode, L"asio")) {
            for (int i = 0; i < g_choice_count; ++i) {
                if (!_wcsicmp(BackendMode(&g_choices[i]), L"asio")) {
                    ChoiceDeviceValue(&g_choices[i], device, 768);
                    break;
                }
            }
        }
        if (!device[0]) DefaultOutputValue(device, 768);
        if (!device[0] && have_mode) {
            for (int i = 0; i < g_choice_count; ++i) {
                const wchar_t* candidate = BackendMode(&g_choices[i]);
                if ((!_wcsicmp(mode, L"asio") && !_wcsicmp(candidate, L"asio")) ||
                    (_wcsicmp(mode, L"asio") && !_wcsicmp(candidate, L"wasapi"))) {
                    ChoiceDeviceValue(&g_choices[i], device, 768);
                    break;
                }
            }
        }
    }
    RefreshDeviceList(device);

    wchar_t text[512];
    _snwprintf_s(text, 512, _TRUNCATE,
                 L"Status: %ls%ls",
                 g_installed ? L"Installed" : L"Not installed",
                 g_saved_device_missing ? L"  Saved device unavailable" : L"");
    SetWindowTextW(g_status, text);
    _snwprintf_s(text, 512, _TRUNCATE,
                 L"Location: %ls", Setup_InstallDir());
    SetWindowTextW(g_location, text);
    SetWindowTextW(g_install, g_installed ? L"Reinstall" : L"Install");
    UpdateControlState();
}

static void InstallBridge(HWND hwnd)
{
    int index = SelectedChoice();
    if (index < 0) {
        MessageBoxW(hwnd, L"Select an output device first.",
                    L"Apple Music ASIO", MB_ICONERROR | MB_OK);
        return;
    }

    const OutputChoice* choice = &g_choices[index];
    wchar_t selected[768];
    ChoiceDeviceValue(choice, selected, 768);

    wchar_t message[1024];
    if (!Setup_Install(BackendMode(choice), message, 1024)) {
        MessageBoxW(hwnd, message, L"Apple Music ASIO", MB_ICONERROR | MB_OK);
        return;
    }
    if (!Setup_SetDevice(selected)) {
        MessageBoxW(hwnd, L"Installed, but the selected device could not be saved. Run setup from the same account that uses Apple Music.",
                    L"Apple Music ASIO", MB_ICONERROR | MB_OK);
        RefreshStatus();
        return;
    }
    MessageBoxW(hwnd, message, L"Apple Music ASIO", MB_ICONINFORMATION | MB_OK);
    RefreshStatus();
}

static void UninstallBridge(HWND hwnd)
{
    if (MessageBoxW(hwnd, L"Uninstall Apple Music ASIO?", L"Apple Music ASIO",
                    MB_ICONQUESTION | MB_YESNO) != IDYES) {
        return;
    }

    wchar_t message[1024];
    if (!Setup_Uninstall(message, 1024)) {
        MessageBoxW(hwnd, message, L"Apple Music ASIO", MB_ICONERROR | MB_OK);
        return;
    }
    MessageBoxW(hwnd, message, L"Apple Music ASIO", MB_ICONINFORMATION | MB_OK);
    RefreshStatus();
}

static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        g_dpi = WindowDpi(hwnd);
        g_layout_count = 0;
        CreateUiFont();

        CreateLayoutControl(hwnd, L"STATIC", L"Apple Music ASIO",
                            WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                            18, 14, 398, 24, NULL, TRUE);

        g_status = CreateLayoutControl(hwnd, L"STATIC", L"",
                                       WS_CHILD | WS_VISIBLE | SS_LEFT | SS_LEFTNOWORDWRAP | SS_NOPREFIX,
                                       18, 44, 398, 20, (HMENU)IDC_STATUS, TRUE);

        g_location = CreateLayoutControl(hwnd, L"STATIC", L"",
                                         WS_CHILD | WS_VISIBLE | SS_LEFT | SS_PATHELLIPSIS | SS_NOPREFIX,
                                         18, 66, 398, 20, NULL, TRUE);

        CreateLayoutControl(hwnd, L"BUTTON", L"Output device",
                            WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                            18, 98, 604, 184, NULL, TRUE);

        g_devices = CreateLayoutControl(hwnd, L"LISTBOX", L"",
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                                        LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                        30, 120, 580, 150, (HMENU)IDC_DEVICES, TRUE);

        g_install = CreateLayoutControl(hwnd, L"BUTTON", L"Install",
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                        18, 294, 140, 28, (HMENU)IDC_INSTALL, TRUE);
        g_uninstall = CreateLayoutControl(hwnd, L"BUTTON", L"Uninstall",
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                          168, 294, 140, 28, (HMENU)IDC_UNINSTALL, TRUE);
        g_refresh = CreateLayoutControl(hwnd, L"BUTTON", L"Refresh",
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                        318, 294, 100, 28, (HMENU)IDC_REFRESH, TRUE);
        g_apply = CreateLayoutControl(hwnd, L"BUTTON", L"Apply",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                      468, 294, 70, 28, (HMENU)IDC_APPLY, TRUE);
        g_close = CreateLayoutControl(hwnd, L"BUTTON", L"Close",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                      548, 294, 74, 28, (HMENU)IDC_CLOSE, TRUE);

        CreateLayoutControl(hwnd, L"STATIC", L"Restart Apple Music after a change.",
                            WS_CHILD | WS_VISIBLE | SS_LEFT | SS_LEFTNOWORDWRAP | SS_NOPREFIX,
                            18, 332, 604, 20, NULL, TRUE);

        RefreshStatus();
        StartDeviceScan(hwnd);
        return 0;
    }
    case WM_APP_SCAN_DONE:
        FinishDeviceScan();
        return 0;
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        RECT* suggested = (RECT*)lp;
        SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        CreateUiFont();
        ApplyLayout();
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_INSTALL:
            InstallBridge(hwnd);
            return 0;
        case IDC_UNINSTALL:
            UninstallBridge(hwnd);
            return 0;
        case IDC_REFRESH:
            StartDeviceScan(hwnd);
            return 0;
        case IDC_APPLY: {
            int index = SelectedChoice();
            if (index < 0) {
                MessageBoxW(hwnd, L"Select an output device first.",
                            L"Apple Music ASIO", MB_ICONERROR | MB_OK);
                return 0;
            }
            const OutputChoice* choice = &g_choices[index];
            wchar_t selected[768];
            ChoiceDeviceValue(choice, selected, 768);
            wchar_t current[768] = L"";
            Setup_GetDevice(current, 768);
            if (_wcsicmp(current, selected) != 0) {
                if (!Setup_SetMode(BackendMode(choice)) ||
                    !Setup_SetDevice(selected)) {
                    MessageBoxW(hwnd, L"Could not save the output device.",
                                L"Apple Music ASIO", MB_ICONERROR | MB_OK);
                    return 0;
                }
                MessageBoxW(hwnd, L"Settings saved. Restart Apple Music to apply.",
                            L"Apple Music ASIO", MB_ICONINFORMATION | MB_OK);
            }
            DestroyWindow(hwnd);
            return 0;
        }
        case IDC_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        StopDeviceScan();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        StopDeviceScan();
        if (g_font) DeleteObject(g_font);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE previous,
                    _In_ LPWSTR command_line, _In_ int show)
{
    (void)previous;
    (void)command_line;
    EnableDpiAwareness();
    g_dpi = SystemDpi();

    if (!IsElevated()) {
        if (!RelaunchElevated() && GetLastError() != ERROR_CANCELLED) {
            MessageBoxW(NULL, L"Administrator privileges are required.",
                        L"Apple Music ASIO", MB_ICONERROR | MB_OK);
        }
        return 0;
    }
    if (!SameUserAsShell()) {
        MessageBoxW(NULL, L"Run setup from the Windows account that uses Apple Music.",
                    L"Apple Music ASIO", MB_ICONERROR | MB_OK);
        return 0;
    }

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(co_hr) && co_hr != RPC_E_CHANGED_MODE) {
        MessageBoxW(NULL, L"COM initialization failed.", L"Apple Music ASIO",
                    MB_ICONERROR | MB_OK);
        return 1;
    }

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    wc.hIconSm = wc.hIcon;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"AppleMusicASIOSetup";
    if (!RegisterClassExW(&wc)) return 1;

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Apple Music ASIO",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                CW_USEDEFAULT, CW_USEDEFAULT, Dpi(650), Dpi(410),
                                NULL, NULL, instance, NULL);
    if (!hwnd) return 1;
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
