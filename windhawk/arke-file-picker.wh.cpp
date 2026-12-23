// ==WindhawkMod==
// @id              arke-file-picker
// @name            Arke File Picker
// @description     Globally replaces Open, Save As, and Pick Folder dialogs with Arke's native built-in GPUI file picker window.
// @version         4.1.0
// @author          Arke File Picker
// @include         *
// @architecture    x86-64
// @architecture    x86
// @compilerOptions -lole32 -lshell32 -lshlwapi -luuid -lcomdlg32 -luser32 -ladvapi32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Arke File Picker 4.0 (Native In-Process Arke GPUI Picker)

Globally replaces Windows standard **Open File**, **Save As**, and **Pick Folder** dialogs
(`IFileOpenDialog`, `IFileSaveDialog`, `GetOpenFileNameW/A`, `GetSaveFileNameW/A`)
by forwarding requests over a local Named Pipe directly to the resident **Arke** process's
native built-in GPUI Picker window.

* **Zero external helper processes**, **zero Win32 overlay bars**, **zero WM_COPYDATA polling**.
* 100% native Arke GPUI rendering (120fps GPU-accelerated, Mica/themes, thumbnails, search, sidebar).
* Closing the picker window returns to the calling app while `arke.exe` stays resident in the background.

## Requirements
Requires the custom-built `arke.exe` with native picker support installed at `arkePath`.
If `Explorer Picker` is also installed, please disable it to avoid conflicting hooks.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- arkePath: "%LOCALAPPDATA%\\Programs\\Arke\\arke.exe"
  $name: Arke Executable Path
  $description: Path to the custom-built arke.exe with native picker support (supports environment variables).
- interceptOpenFile: true
  $name: Replace Open File dialogs
  $description: Intercept standard Open File dialogs (single and multi-select).
- interceptSaveFile: true
  $name: Replace Save As dialogs
  $description: Intercept standard Save / Save As dialogs.
- interceptPickFolder: true
  $name: Replace Pick Folder dialogs
  $description: Intercept modern folder picker dialogs (FOS_PICKFOLDERS).
- explorerDialogs: false
  $name: Replace dialogs opened by Explorer itself
  $description: Also intercept file dialogs opened inside explorer.exe.
- elevatedApps: false
  $name: Replace dialogs in Administrator programs
  $description: Disabled by default for security. Enable to also replace dialogs in elevated processes.
- fallbackOnError: true
  $name: Fallback to native dialog on error
  $description: If Arke is unavailable, automatically fall back to the native Windows file dialog.
- debugLog: false
  $name: Enable debug logging
  $description: Log intercepted calls to Windhawk's mod log.
*/
// ==/WindhawkModSettings==

#ifndef UNICODE
#define UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commdlg.h>
#include <cderr.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <windhawk_api.h>
#include <windhawk_utils.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

// ============================================================================
// Settings & Lifecycle
// ============================================================================

struct Settings {
    std::wstring arkePath;
    bool interceptOpenFile = true;
    bool interceptSaveFile = true;
    bool interceptPickFolder = true;
    bool explorerDialogs = false;
    bool elevatedApps = false;
    bool fallbackOnError = true;
    bool debugLog = false;
};

std::mutex g_settingsLock;
Settings g_settings;

std::atomic<bool> g_unloading{false};
std::mutex g_sessionLock;
std::condition_variable g_sessionsChanged;
unsigned g_activeSessions = 0;
HANDLE g_cancelEvent = nullptr;

std::mutex g_hookLock;
std::atomic<bool> g_comdlgHooked{false};
thread_local bool g_installingComdlg = false;
thread_local bool g_bypassHooks = false;
thread_local bool g_hasCustomCommDlgError = false;
thread_local DWORD g_customCommDlgError = 0;

class ActiveSession {
    bool active_ = false;
public:
    ActiveSession() {
        std::lock_guard<std::mutex> lock(g_sessionLock);
        if (!g_unloading) {
            ++g_activeSessions;
            active_ = true;
        }
    }
    ActiveSession(const ActiveSession&) = delete;
    ActiveSession& operator=(const ActiveSession&) = delete;
    explicit operator bool() const { return active_; }
    ~ActiveSession() {
        if (active_) {
            std::lock_guard<std::mutex> lock(g_sessionLock);
            if (--g_activeSessions == 0) g_sessionsChanged.notify_all();
        }
    }
};

struct BypassGuard {
    bool prev_;
    BypassGuard() : prev_(g_bypassHooks) { g_bypassHooks = true; }
    ~BypassGuard() { g_bypassHooks = prev_; }
};

struct TokenHandle {
    HANDLE h = nullptr;
    ~TokenHandle() { if (h) CloseHandle(h); }
};

std::wstring ExpandEnvPath(const wchar_t* input) {
    if (!input || !*input) return L"";
    DWORD needed = ExpandEnvironmentStringsW(input, nullptr, 0);
    if (needed == 0 || needed > 32768) return input;
    std::wstring out(needed, L'\0');
    DWORD written = ExpandEnvironmentStringsW(input, out.data(), needed);
    if (written == 0) return input;
    if (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

void LoadSettings() {
    Settings s;
    PCWSTR rawArke = Wh_GetStringSetting(L"arkePath");
    s.arkePath = ExpandEnvPath(rawArke && *rawArke ? rawArke : L"%LOCALAPPDATA%\\Programs\\Arke\\arke.exe");
    Wh_FreeStringSetting(rawArke);

    s.interceptOpenFile = Wh_GetIntSetting(L"interceptOpenFile") != 0;
    s.interceptSaveFile = Wh_GetIntSetting(L"interceptSaveFile") != 0;
    s.interceptPickFolder = Wh_GetIntSetting(L"interceptPickFolder") != 0;
    s.explorerDialogs = Wh_GetIntSetting(L"explorerDialogs") != 0;
    s.elevatedApps = Wh_GetIntSetting(L"elevatedApps") != 0;
    s.fallbackOnError = Wh_GetIntSetting(L"fallbackOnError") != 0;
    s.debugLog = Wh_GetIntSetting(L"debugLog") != 0;

    std::lock_guard<std::mutex> lock(g_settingsLock);
    g_settings = std::move(s);
}

Settings GetSettingsCopy() {
    std::lock_guard<std::mutex> lock(g_settingsLock);
    return g_settings;
}

void DebugLog(const wchar_t* msg) {
    if (GetSettingsCopy().debugLog) {
        Wh_Log(L"[ArkePicker] %ls", msg);
    }
}

std::wstring PipeNameForCurrentSession() {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    wchar_t buf[96];
    swprintf_s(buf, L"\\\\.\\pipe\\ArkeFilePickerHost_S%lu", session);
    return buf;
}

std::wstring AnsiToWide(const char* s) {
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    return w;
}

std::string WideToAnsi(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string a(n, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()), a.data(), n, nullptr, nullptr);
    return a;
}

// ============================================================================
// IPC Protocol (Matches crates/app/src/picker_host.rs)
// ============================================================================

enum class PickMode : uint32_t { Open = 0, Save = 1, Folder = 2 };
enum class PickStatus : uint32_t { Selected = 0, Cancelled = 1, Failed = 2 };

struct FilterPair {
    std::wstring label;
    std::wstring spec;
};

struct PickRequest {
    uint64_t ownerHwnd = 0;
    PickMode mode = PickMode::Open;
    bool multi = false;
    bool overwritePrompt = false;
    std::wstring title;
    std::wstring initialDir;
    std::wstring initialFileName;
    std::wstring defaultExt;
    std::wstring okLabel;
    std::vector<FilterPair> filters;
    uint32_t filterIndex = 1;
};

struct PickResponse {
    PickStatus status = PickStatus::Failed;
    uint32_t filterIndex = 1;
    std::vector<std::wstring> paths;
};

void WriteU32(std::vector<uint8_t>& buf, uint32_t v) {
    size_t pos = buf.size();
    buf.resize(pos + 4);
    memcpy(buf.data() + pos, &v, 4);
}
void WriteU64(std::vector<uint8_t>& buf, uint64_t v) {
    size_t pos = buf.size();
    buf.resize(pos + 8);
    memcpy(buf.data() + pos, &v, 8);
}
void WriteWStr(std::vector<uint8_t>& buf, const std::wstring& s) {
    uint32_t len = static_cast<uint32_t>(s.size());
    WriteU32(buf, len);
    if (len > 0) {
        size_t pos = buf.size();
        buf.resize(pos + len * sizeof(wchar_t));
        memcpy(buf.data() + pos, s.data(), len * sizeof(wchar_t));
    }
}

bool ReadU32(const uint8_t* data, size_t size, size_t& off, uint32_t& out) {
    if (off + 4 > size) return false;
    memcpy(&out, data + off, 4);
    off += 4;
    return true;
}
bool ReadWStr(const uint8_t* data, size_t size, size_t& off, std::wstring& out) {
    uint32_t len = 0;
    if (!ReadU32(data, size, off, len)) return false;
    if (len > 65536 || off + static_cast<size_t>(len) * sizeof(wchar_t) > size) return false;
    out.resize(len);
    if (len > 0) memcpy(out.data(), data + off, len * sizeof(wchar_t));
    off += static_cast<size_t>(len) * sizeof(wchar_t);
    return true;
}

std::vector<uint8_t> SerializeRequest(const PickRequest& r) {
    std::vector<uint8_t> b;
    WriteU64(b, r.ownerHwnd);
    WriteU32(b, static_cast<uint32_t>(r.mode));
    WriteU32(b, (r.multi ? 1u : 0u) | (r.overwritePrompt ? 2u : 0u));
    WriteWStr(b, r.title);
    WriteWStr(b, r.initialDir);
    WriteWStr(b, r.initialFileName);
    WriteWStr(b, r.defaultExt);
    WriteWStr(b, r.okLabel);
    WriteU32(b, r.filterIndex);
    WriteU32(b, static_cast<uint32_t>(r.filters.size()));
    for (const auto& f : r.filters) {
        WriteWStr(b, f.label);
        WriteWStr(b, f.spec);
    }
    return b;
}

bool DeserializeResponse(const std::vector<uint8_t>& b, PickResponse& r) {
    size_t off = 0;
    uint32_t status = 2, count = 0;
    if (!ReadU32(b.data(), b.size(), off, status) ||
        !ReadU32(b.data(), b.size(), off, r.filterIndex) ||
        !ReadU32(b.data(), b.size(), off, count) || count > 4096) {
        return false;
    }
    r.status = static_cast<PickStatus>(status);
    r.paths.clear();
    for (uint32_t i = 0; i < count; ++i) {
        std::wstring p;
        if (!ReadWStr(b.data(), b.size(), off, p)) return false;
        r.paths.push_back(std::move(p));
    }
    return true;
}

// ============================================================================
// Named Pipe Client -> Resident arke.exe Native Picker
// ============================================================================

void PumpMessages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

HANDLE ConnectToArkeHostPipe(const std::wstring& pipeName) {
    auto tryOpen = [&]() -> HANDLE {
        return CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    };
    HANDLE h = tryOpen();
    if (h != INVALID_HANDLE_VALUE) return h;

    // Start arke.exe in resident background mode if not running yet
    std::wstring arkeExe = GetSettingsCopy().arkePath;
    if (!arkeExe.empty() && GetFileAttributesW(arkeExe.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring cmd = L"\"" + arkeExe + L"\" --background";
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(arkeExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            AllowSetForegroundWindow(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            for (int i = 0; i < 40 && !g_unloading; ++i) {
                PumpMessages();
                Sleep(100);
                h = tryOpen();
                if (h != INVALID_HANDLE_VALUE) return h;
            }
        }
    }
    return INVALID_HANDLE_VALUE;
}

bool ReadExactOverlapped(HANDLE pipe, void* dst, DWORD total) {
    DWORD gotTotal = 0;
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (gotTotal < total) {
        ResetEvent(ov.hEvent);
        DWORD chunk = 0;
        BOOL ok = ReadFile(pipe, static_cast<uint8_t*>(dst) + gotTotal, total - gotTotal, &chunk, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) { CloseHandle(ov.hEvent); return false; }
            HANDLE waitHandles[2] = {ov.hEvent, g_cancelEvent};
            for (;;) {
                PumpMessages();
                if (g_unloading) { CancelIo(pipe); CloseHandle(ov.hEvent); return false; }
                DWORD w = MsgWaitForMultipleObjects(g_cancelEvent ? 2 : 1, waitHandles, FALSE, 25, QS_ALLINPUT);
                if (w == WAIT_OBJECT_0) {
                    if (!GetOverlappedResult(pipe, &ov, &chunk, FALSE) || chunk == 0) { CloseHandle(ov.hEvent); return false; }
                    break;
                }
                if (w == WAIT_OBJECT_0 + 1 && g_cancelEvent) { CancelIo(pipe); CloseHandle(ov.hEvent); return false; }
            }
        } else if (chunk == 0) { CloseHandle(ov.hEvent); return false; }
        gotTotal += chunk;
    }
    CloseHandle(ov.hEvent);
    return true;
}

bool WriteExactOverlapped(HANDLE pipe, const void* src, DWORD total) {
    DWORD sentTotal = 0;
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (sentTotal < total) {
        ResetEvent(ov.hEvent);
        DWORD chunk = 0;
        BOOL ok = WriteFile(pipe, static_cast<const uint8_t*>(src) + sentTotal, total - sentTotal, &chunk, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) { CloseHandle(ov.hEvent); return false; }
            if (WaitForSingleObject(ov.hEvent, 3000) != WAIT_OBJECT_0 || !GetOverlappedResult(pipe, &ov, &chunk, FALSE)) {
                CancelIo(pipe); CloseHandle(ov.hEvent); return false;
            }
        }
        sentTotal += chunk;
    }
    CloseHandle(ov.hEvent);
    return true;
}

PickResponse CallArkePicker(const PickRequest& req) {
    PickResponse resp;
    HANDLE pipe = ConnectToArkeHostPipe(PipeNameForCurrentSession());
    if (pipe == INVALID_HANDLE_VALUE) {
        DebugLog(L"Native Arke picker pipe unavailable");
        return resp;
    }
    ULONG arkePid = 0;
    if (GetNamedPipeServerProcessId(pipe, &arkePid) && arkePid) {
        AllowSetForegroundWindow(arkePid);
    }

    std::vector<uint8_t> reqBytes = SerializeRequest(req);
    uint32_t reqLen = static_cast<uint32_t>(reqBytes.size());
    if (!WriteExactOverlapped(pipe, &reqLen, 4) ||
        (reqLen > 0 && !WriteExactOverlapped(pipe, reqBytes.data(), reqLen))) {
        CloseHandle(pipe);
        return resp;
    }

    uint32_t respLen = 0;
    if (!ReadExactOverlapped(pipe, &respLen, 4) || respLen > 8 * 1024 * 1024) {
        CloseHandle(pipe);
        return resp;
    }
    std::vector<uint8_t> respBytes(respLen);
    if (respLen > 0 && !ReadExactOverlapped(pipe, respBytes.data(), respLen)) {
        CloseHandle(pipe);
        return resp;
    }
    CloseHandle(pipe);
    DeserializeResponse(respBytes, resp);
    return resp;
}

// ============================================================================
// Process Safety Filter & Shell Helpers
// ============================================================================

bool IsSafeInteractiveProcess(bool allowElevated) {
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0) return false;
    using CriticalFn = BOOL(WINAPI*)(HANDLE, PBOOL);
    auto isCritical = reinterpret_cast<CriticalFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsProcessCritical"));
    BOOL critical = FALSE;
    if (!isCritical || !isCritical(GetCurrentProcess(), &critical) || critical) return false;
    TokenHandle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h)) return false;
    DWORD bytes = 0, appContainer = 0;
    if (!GetTokenInformation(token.h, TokenIsAppContainer, &appContainer, sizeof(appContainer), &bytes) || appContainer) return false;
    if (!allowElevated) {
        TOKEN_ELEVATION elev = {};
        if (!GetTokenInformation(token.h, TokenElevation, &elev, sizeof(elev), &bytes) || elev.TokenIsElevated) return false;
    }
    bytes = 0;
    if (GetTokenInformation(token.h, TokenUser, nullptr, 0, &bytes) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes < sizeof(TOKEN_USER) || bytes > 65536) return false;
    std::vector<BYTE> buf(bytes);
    if (!GetTokenInformation(token.h, TokenUser, buf.data(), bytes, &bytes)) return false;
    auto* user = reinterpret_cast<TOKEN_USER*>(buf.data());
    return !IsWellKnownSid(user->User.Sid, WinLocalSystemSid) &&
           !IsWellKnownSid(user->User.Sid, WinLocalServiceSid) &&
           !IsWellKnownSid(user->User.Sid, WinNetworkServiceSid);
}

std::wstring ShellItemPath(IShellItem* item) {
    if (!item) return L"";
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) return L"";
    std::wstring path(raw);
    CoTaskMemFree(raw);
    return path;
}

HRESULT CreateShellItemForPath(const std::wstring& path, bool mayNotExist, IShellItem** outItem) {
    if (!outItem) return E_POINTER;
    *outItem = nullptr;
    HRESULT hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(outItem));
    if (SUCCEEDED(hr) || !mayNotExist) return hr;
    IBindCtx* ctx = nullptr;
    if (SUCCEEDED(CreateBindCtx(0, &ctx)) && ctx) {
        BIND_OPTS bo = {};
        bo.cbStruct = sizeof(bo);
        bo.grfMode = STGM_CREATE;
        ctx->SetBindOptions(&bo);
        hr = SHCreateItemFromParsingName(path.c_str(), ctx, IID_PPV_ARGS(outItem));
        ctx->Release();
    }
    return hr;
}

// ============================================================================
// COM Dialog Proxies
// ============================================================================

template <typename Owner>
class FileDialog2Bridge final : public IFileDialog2 {
    Owner* owner_;
public:
    explicit FileDialog2Bridge(Owner* owner) : owner_(owner) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override { return owner_->QueryInterface(riid, ppv); }
    ULONG STDMETHODCALLTYPE AddRef() override { return owner_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return owner_->Release(); }
    HRESULT STDMETHODCALLTYPE Show(HWND hwndOwner) override { return owner_->Show(hwndOwner); }
    HRESULT STDMETHODCALLTYPE SetFileTypes(UINT n, const COMDLG_FILTERSPEC* f) override { return owner_->SetFileTypes(n, f); }
    HRESULT STDMETHODCALLTYPE SetFileTypeIndex(UINT i) override { return owner_->SetFileTypeIndex(i); }
    HRESULT STDMETHODCALLTYPE GetFileTypeIndex(UINT* p) override { return owner_->GetFileTypeIndex(p); }
    HRESULT STDMETHODCALLTYPE Advise(IFileDialogEvents* ev, DWORD* c) override { return owner_->Advise(ev, c); }
    HRESULT STDMETHODCALLTYPE Unadvise(DWORD c) override { return owner_->Unadvise(c); }
    HRESULT STDMETHODCALLTYPE SetOptions(FILEOPENDIALOGOPTIONS f) override { return owner_->SetOptions(f); }
    HRESULT STDMETHODCALLTYPE GetOptions(FILEOPENDIALOGOPTIONS* p) override { return owner_->GetOptions(p); }
    HRESULT STDMETHODCALLTYPE SetDefaultFolder(IShellItem* i) override { return owner_->SetDefaultFolder(i); }
    HRESULT STDMETHODCALLTYPE SetFolder(IShellItem* i) override { return owner_->SetFolder(i); }
    HRESULT STDMETHODCALLTYPE GetFolder(IShellItem** p) override { return owner_->GetFolder(p); }
    HRESULT STDMETHODCALLTYPE GetCurrentSelection(IShellItem** p) override { return owner_->GetCurrentSelection(p); }
    HRESULT STDMETHODCALLTYPE SetFileName(LPCWSTR n) override { return owner_->SetFileName(n); }
    HRESULT STDMETHODCALLTYPE GetFileName(LPWSTR* n) override { return owner_->GetFileName(n); }
    HRESULT STDMETHODCALLTYPE SetTitle(LPCWSTR t) override { return owner_->SetTitle(t); }
    HRESULT STDMETHODCALLTYPE SetOkButtonLabel(LPCWSTR t) override { return owner_->SetOkButtonLabel(t); }
    HRESULT STDMETHODCALLTYPE SetFileNameLabel(LPCWSTR t) override { return owner_->SetFileNameLabel(t); }
    HRESULT STDMETHODCALLTYPE GetResult(IShellItem** p) override { return owner_->GetResult(p); }
    HRESULT STDMETHODCALLTYPE AddPlace(IShellItem* i, FDAP f) override { return owner_->AddPlace(i, f); }
    HRESULT STDMETHODCALLTYPE SetDefaultExtension(LPCWSTR e) override { return owner_->SetDefaultExtension(e); }
    HRESULT STDMETHODCALLTYPE Close(HRESULT hr) override { return owner_->Close(hr); }
    HRESULT STDMETHODCALLTYPE SetClientGuid(REFGUID g) override { return owner_->SetClientGuid(g); }
    HRESULT STDMETHODCALLTYPE ClearClientData() override { return owner_->ClearClientData(); }
    HRESULT STDMETHODCALLTYPE SetFilter(IShellItemFilter* f) override { return owner_->SetFilter(f); }
    HRESULT STDMETHODCALLTYPE SetCancelButtonLabel(LPCWSTR pszLabel) override { return owner_->ForwardSetCancelButtonLabel(pszLabel); }
    HRESULT STDMETHODCALLTYPE SetNavigationRoot(IShellItem* psi) override { return owner_->ForwardSetNavigationRoot(psi); }
};

std::wstring ModuleNameFromAddr(void* addr) {
    HMODULE mod = nullptr;
    if (!addr || !GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr), &mod) || !mod) {
        return L"<unknown>";
    }
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
    if (n == 0) return L"<unknown>";
    return PathFindFileNameW(path);
}

void LogUnknownQi(const wchar_t* tag, REFIID riid) {
    if (!GetSettingsCopy().debugLog) return;
    wchar_t buf[64] = {};
    StringFromGUID2(riid, buf, 64);
    Wh_Log(L"[ArkePicker] %ls QueryInterface passthrough IID=%ls", tag, buf);
}

void LogQi(const wchar_t* tag, REFIID riid, const wchar_t* kind, void* retAddr) {
    if (!GetSettingsCopy().debugLog) return;
    wchar_t buf[64] = {};
    StringFromGUID2(riid, buf, 64);
    Wh_Log(L"[ArkePicker] %ls QI(%ls) IID=%ls from=%ls", tag, kind, buf, ModuleNameFromAddr(retAddr).c_str());
}

void LogGuidPair(const wchar_t* tag, REFGUID g1, REFIID g2, void* retAddr) {
    if (!GetSettingsCopy().debugLog) return;
    wchar_t b1[64] = {}, b2[64] = {};
    StringFromGUID2(g1, b1, 64);
    StringFromGUID2(g2, b2, 64);
    Wh_Log(L"[ArkePicker] %ls svc=%ls riid=%ls from=%ls", tag, b1, b2, ModuleNameFromAddr(retAddr).c_str());
}

template <typename Owner>
class ServiceProviderBridge final : public IServiceProvider {
    Owner* owner_;
public:
    explicit ServiceProviderBridge(Owner* owner) : owner_(owner) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override { return owner_->QueryInterface(riid, ppv); }
    ULONG STDMETHODCALLTYPE AddRef() override { return owner_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return owner_->Release(); }
    HRESULT STDMETHODCALLTYPE QueryService(REFGUID guidService, REFIID riid, void** ppv) override {
        LogGuidPair(L"IServiceProvider::QueryService", guidService, riid, __builtin_return_address(0));
        return owner_->ForwardQueryService(guidService, riid, ppv);
    }
};

template <typename Owner>
class OleWindowBridge final : public IOleWindow {
    Owner* owner_;
public:
    explicit OleWindowBridge(Owner* owner) : owner_(owner) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override { return owner_->QueryInterface(riid, ppv); }
    ULONG STDMETHODCALLTYPE AddRef() override { return owner_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return owner_->Release(); }
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* phwnd) override {
        HRESULT hr = owner_->ForwardGetWindow(phwnd);
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] IOleWindow::GetWindow hr=0x%08lX hwnd=0x%p from=%ls",
                   static_cast<unsigned long>(hr), phwnd ? *phwnd : nullptr,
                   ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL fEnterMode) override {
        return owner_->ForwardContextSensitiveHelp(fEnterMode);
    }
};

HRESULT CreateShellItemArrayFromPaths(const std::vector<std::wstring>& paths, IShellItemArray** ppenum) {
    if (!ppenum) return E_POINTER;
    *ppenum = nullptr;
    if (paths.empty()) return E_FAIL;
    std::vector<PCIDLIST_ABSOLUTE> pidls;
    HRESULT hr = S_OK;
    for (const auto& path : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        hr = SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr);
        if (FAILED(hr) || !pidl) { hr = FAILED(hr) ? hr : E_FAIL; break; }
        pidls.push_back(pidl);
    }
    if (SUCCEEDED(hr)) hr = SHCreateShellItemArrayFromIDLists(static_cast<UINT>(pidls.size()), pidls.data(), ppenum);
    for (PCIDLIST_ABSOLUTE p : pidls) CoTaskMemFree(const_cast<PIDLIST_ABSOLUTE>(p));
    return hr;
}

std::wstring ParentFolderOf(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return path;
    size_t s = path.find_last_of(L"\\/");
    if (s == std::wstring::npos) return path;
    return path.substr(0, s == 2 ? 3 : s);
}

class ArkeEnumIDList final : public IEnumIDList {
    std::atomic<ULONG> refs_{1};
    std::vector<PITEMID_CHILD> items_;
    size_t index_ = 0;
    ~ArkeEnumIDList() { for (auto* p : items_) ILFree(p); }
public:
    explicit ArkeEnumIDList(const std::vector<std::wstring>& paths) {
        for (const auto& path : paths) {
            PIDLIST_ABSOLUTE full = nullptr;
            if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &full, 0, nullptr)) && full) {
                PITEMID_CHILD child = ILCloneChild(ILFindLastID(full));
                if (child) items_.push_back(child);
                CoTaskMemFree(full);
            }
        }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IEnumIDList)) {
            *ppv = static_cast<IEnumIDList*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs_; if (n == 0) delete this; return n; }
    HRESULT STDMETHODCALLTYPE Next(ULONG celt, PITEMID_CHILD* rgelt, ULONG* pceltFetched) override {
        if (!rgelt) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < celt && index_ < items_.size()) {
            rgelt[fetched] = ILCloneChild(items_[index_++]);
            ++fetched;
        }
        if (pceltFetched) *pceltFetched = fetched;
        return fetched == celt ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override {
        index_ = std::min(items_.size(), index_ + static_cast<size_t>(celt));
        return index_ < items_.size() ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Reset() override { index_ = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumIDList** ppenum) override {
        if (!ppenum) return E_POINTER;
        *ppenum = nullptr;
        return E_NOTIMPL;
    }
};

class ArkeShellView final : public IShellView, public IFolderView2 {
    std::atomic<ULONG> refs_{1};
    std::vector<std::wstring> paths_;
    HWND hwnd_ = nullptr;
    ~ArkeShellView() = default;

    HRESULT BindSelection(REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IEnumIDList)) {
            *ppv = new ArkeEnumIDList(paths_);
            return S_OK;
        }
        IShellItemArray* arr = nullptr;
        HRESULT hr = CreateShellItemArrayFromPaths(paths_, &arr);
        if (FAILED(hr) || !arr) return FAILED(hr) ? hr : E_FAIL;
        if (IsEqualIID(riid, IID_IShellItemArray) || IsEqualIID(riid, IID_IUnknown)) {
            *ppv = arr;
            return S_OK;
        }
        hr = arr->BindToHandler(nullptr, BHID_DataObject, riid, ppv);
        arr->Release();
        return hr;
    }

public:
    ArkeShellView(std::vector<std::wstring> paths, HWND hwnd) : paths_(std::move(paths)), hwnd_(hwnd) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        void* caller = __builtin_return_address(0);
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IOleWindow) || IsEqualIID(riid, IID_IShellView)) {
            LogQi(L"ArkeShellView", riid, L"IShellView", caller);
            *ppv = static_cast<IShellView*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IFolderView) || IsEqualIID(riid, IID_IFolderView2)) {
            LogQi(L"ArkeShellView", riid, L"IFolderView2", caller);
            *ppv = static_cast<IFolderView2*>(this);
            AddRef();
            return S_OK;
        }
        LogQi(L"ArkeShellView", riid, L"unknown", caller);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs_; if (n == 0) delete this; return n; }

    // IOleWindow
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* phwnd) override {
        if (!phwnd) return E_POINTER;
        *phwnd = hwnd_;
        return hwnd_ ? S_OK : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }

    // IShellView
    HRESULT STDMETHODCALLTYPE TranslateAccelerator(MSG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnableModeless(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UIActivate(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Refresh() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateViewWindow(IShellView*, LPCFOLDERSETTINGS, IShellBrowser*, RECT*, HWND*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DestroyViewWindow() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentInfo(LPFOLDERSETTINGS) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE, LPARAM) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SaveViewState() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SelectItem(PCUITEMID_CHILD, SVSIF) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetItemObject(UINT uItem, REFIID riid, void** ppv) override {
        if (GetSettingsCopy().debugLog) {
            wchar_t b[64] = {}; StringFromGUID2(riid, b, 64);
            Wh_Log(L"[ArkePicker] ArkeShellView::GetItemObject uItem=0x%X riid=%ls", uItem, b);
        }
        UINT type = uItem & SVGIO_TYPE_MASK;
        if (type == SVGIO_SELECTION || type == SVGIO_ALLVIEW) return BindSelection(riid, ppv);
        return E_NOTIMPL;
    }

    // IFolderView
    HRESULT STDMETHODCALLTYPE GetCurrentViewMode(UINT* p) override { if (!p) return E_POINTER; *p = FVM_DETAILS; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetCurrentViewMode(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFolder(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (paths_.empty()) return E_FAIL;
        std::wstring dir = ParentFolderOf(paths_.front());
        IShellItem* psi = nullptr;
        HRESULT hr = SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&psi));
        if (FAILED(hr) || !psi) return FAILED(hr) ? hr : E_FAIL;
        if (IsEqualIID(riid, IID_IShellItem) || IsEqualIID(riid, IID_IUnknown)) {
            *ppv = psi;
            return S_OK;
        }
        hr = psi->BindToHandler(nullptr, BHID_SFObject, riid, ppv);
        psi->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Item(int iItemIndex, PITEMID_CHILD* ppidl) override {
        if (!ppidl) return E_POINTER;
        *ppidl = nullptr;
        if (iItemIndex < 0 || static_cast<size_t>(iItemIndex) >= paths_.size()) return E_INVALIDARG;
        PIDLIST_ABSOLUTE full = nullptr;
        HRESULT hr = SHParseDisplayName(paths_[iItemIndex].c_str(), nullptr, &full, 0, nullptr);
        if (FAILED(hr) || !full) return FAILED(hr) ? hr : E_FAIL;
        *ppidl = ILCloneChild(ILFindLastID(full));
        CoTaskMemFree(full);
        return *ppidl ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE ItemCount(UINT uFlags, int* pcItems) override {
        if (!pcItems) return E_POINTER;
        *pcItems = static_cast<int>(paths_.size());
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] ArkeShellView::ItemCount flags=0x%X -> %d", uFlags, *pcItems);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Items(UINT uFlags, REFIID riid, void** ppv) override {
        if (GetSettingsCopy().debugLog) {
            wchar_t b[64] = {}; StringFromGUID2(riid, b, 64);
            Wh_Log(L"[ArkePicker] ArkeShellView::Items flags=0x%X riid=%ls", uFlags, b);
        }
        return BindSelection(riid, ppv);
    }
    HRESULT STDMETHODCALLTYPE GetSelectionMarkedItem(int* piItem) override {
        if (!piItem) return E_POINTER;
        if (paths_.empty()) return E_FAIL;
        *piItem = 0; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFocusedItem(int* piItem) override {
        if (!piItem) return E_POINTER;
        if (paths_.empty()) return E_FAIL;
        *piItem = 0; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetItemPosition(PCUITEMID_CHILD, POINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSpacing(POINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDefaultSpacing(POINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAutoArrange() override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE SelectItem(int, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SelectAndPositionItems(UINT, PCUITEMID_CHILD_ARRAY, POINT*, DWORD) override { return S_OK; }

    // IFolderView2
    HRESULT STDMETHODCALLTYPE SetGroupBy(REFPROPERTYKEY, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetGroupBy(PROPERTYKEY*, BOOL*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetViewProperty(PCUITEMID_CHILD, REFPROPERTYKEY, REFPROPVARIANT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetViewProperty(PCUITEMID_CHILD, REFPROPERTYKEY, PROPVARIANT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetTileViewProperties(PCUITEMID_CHILD, LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetExtendedTileViewProperties(PCUITEMID_CHILD, LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetText(FVTEXTTYPE, LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetCurrentFolderFlags(DWORD, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCurrentFolderFlags(DWORD* p) override { if (!p) return E_POINTER; *p = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetSortColumnCount(int* p) override { if (!p) return E_POINTER; *p = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetSortColumns(const SORTCOLUMN*, int) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSortColumns(SORTCOLUMN*, int) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetItem(int iItem, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (iItem < 0 || static_cast<size_t>(iItem) >= paths_.size()) return E_INVALIDARG;
        return SHCreateItemFromParsingName(paths_[iItem].c_str(), nullptr, riid, ppv);
    }
    HRESULT STDMETHODCALLTYPE GetVisibleItem(int iStart, BOOL, int* piItem) override {
        return GetSelectedItem(iStart, piItem);
    }
    HRESULT STDMETHODCALLTYPE GetSelectedItem(int iStart, int* piItem) override {
        if (!piItem) return E_POINTER;
        int next = (iStart < 0) ? 0 : (iStart + 1);
        if (static_cast<size_t>(next) < paths_.size()) { *piItem = next; return S_OK; }
        *piItem = -1; return E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetSelection(BOOL, IShellItemArray** ppsia) override {
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] ArkeShellView::GetSelection count=%zu", paths_.size());
        return CreateShellItemArrayFromPaths(paths_, ppsia);
    }
    HRESULT STDMETHODCALLTYPE GetSelectionState(PCUITEMID_CHILD, DWORD* pdwFlags) override {
        if (!pdwFlags) return E_POINTER;
        *pdwFlags = SVSI_SELECT; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE InvokeVerbOnSelection(LPCSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetViewModeAndIconSize(FOLDERVIEWMODE, int) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetViewModeAndIconSize(FOLDERVIEWMODE* m, int* s) override {
        if (m) *m = FVM_DETAILS;
        if (s) *s = 16;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetGroupSubsetCount(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetGroupSubsetCount(UINT* p) override { if (!p) return E_POINTER; *p = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetRedraw(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE IsMoveInSameFolder() override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE DoRename() override { return E_NOTIMPL; }
};

class ArkeShellBrowser final : public IShellBrowser {
    std::atomic<ULONG> refs_{1};
    std::vector<std::wstring> paths_;
    HWND hwnd_ = nullptr;
    ~ArkeShellBrowser() = default;
public:
    ArkeShellBrowser(std::vector<std::wstring> paths, HWND hwnd) : paths_(std::move(paths)), hwnd_(hwnd) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        void* caller = __builtin_return_address(0);
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IOleWindow) || IsEqualIID(riid, IID_IShellBrowser)) {
            LogQi(L"ArkeShellBrowser", riid, L"IShellBrowser", caller);
            *ppv = static_cast<IShellBrowser*>(this);
            AddRef();
            return S_OK;
        }
        LogQi(L"ArkeShellBrowser", riid, L"unknown", caller);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs_; if (n == 0) delete this; return n; }
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* phwnd) override {
        if (!phwnd) return E_POINTER;
        *phwnd = hwnd_;
        return hwnd_ ? S_OK : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMenuSB(HMENU, HOLEMENU, HWND) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RemoveMenusSB(HMENU) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetStatusTextSB(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnableModelessSB(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE TranslateAcceleratorSB(MSG*, WORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE BrowseObject(PCUIDLIST_RELATIVE, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetViewStateStream(DWORD, IStream**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetControlWindow(UINT, HWND* p) override { if (p) *p = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryActiveShellView(IShellView** ppshv) override {
        if (!ppshv) return E_POINTER;
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] ArkeShellBrowser::QueryActiveShellView count=%zu", paths_.size());
        *ppshv = new ArkeShellView(paths_, hwnd_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnViewWindowActive(IShellView*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetToolbarItems(LPTBBUTTONSB, UINT, UINT) override { return E_NOTIMPL; }
};

class OpenDialogProxy final : public IFileOpenDialog {
    std::atomic<ULONG> refs_{1};
    IFileOpenDialog* inner_ = nullptr;
    IFileDialog2* inner2_ = nullptr;
    IServiceProvider* innerSp_ = nullptr;
    IOleWindow* innerOw_ = nullptr;
    FileDialog2Bridge<OpenDialogProxy> dialog2_{this};
    ServiceProviderBridge<OpenDialogProxy> spBridge_{this};
    OleWindowBridge<OpenDialogProxy> owBridge_{this};
    DWORD options_ = 0;
    std::wstring title_, folder_, fileName_, defaultExt_, okLabel_;
    std::vector<FilterPair> filters_;
    UINT fileTypeIndex_ = 1;
    std::vector<std::pair<DWORD, IFileDialogEvents*>> listeners_;
    bool usedArke_ = false;
    std::vector<std::wstring> chosenPaths_;

    ~OpenDialogProxy() {
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] ~OpenDialogProxy usedArke=%d paths=%zu", usedArke_ ? 1 : 0, chosenPaths_.size());
        }
        for (auto& kv : listeners_) if (kv.second) kv.second->Release();
        if (innerOw_) innerOw_->Release();
        if (innerSp_) innerSp_->Release();
        if (inner2_) inner2_->Release();
        if (inner_) inner_->Release();
    }

public:
    explicit OpenDialogProxy(IFileOpenDialog* inner) : inner_(inner) {
        if (inner_) {
            inner_->AddRef();
            inner_->GetOptions(&options_);
            inner_->QueryInterface(IID_PPV_ARGS(&inner2_));
            inner_->QueryInterface(IID_PPV_ARGS(&innerSp_));
            inner_->QueryInterface(IID_PPV_ARGS(&innerOw_));
        }
    }

    HRESULT ForwardSetCancelButtonLabel(LPCWSTR s) { return inner2_ ? inner2_->SetCancelButtonLabel(s) : S_OK; }
    HRESULT ForwardSetNavigationRoot(IShellItem* i) { return inner2_ ? inner2_->SetNavigationRoot(i) : S_OK; }
    HRESULT ForwardQueryService(REFGUID guidService, REFIID riid, void** ppv) {
        if (usedArke_ && IsEqualGUID(guidService, SID_STopLevelBrowser)) {
            ArkeShellBrowser* sb = new ArkeShellBrowser(chosenPaths_, nullptr);
            HRESULT hr = sb->QueryInterface(riid, ppv);
            sb->Release();
            return hr;
        }
        return innerSp_ ? innerSp_->QueryService(guidService, riid, ppv) : E_NOINTERFACE;
    }
    HRESULT ForwardGetWindow(HWND* phwnd) {
        if (usedArke_) {
            if (!phwnd) return E_POINTER;
            *phwnd = nullptr;
            return E_FAIL;
        }
        return innerOw_ ? innerOw_->GetWindow(phwnd) : E_FAIL;
    }
    HRESULT ForwardContextSensitiveHelp(BOOL f) {
        return innerOw_ ? innerOw_->ContextSensitiveHelp(f) : E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        void* caller = __builtin_return_address(0);
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IModalWindow) ||
            IsEqualIID(riid, IID_IFileDialog) || IsEqualIID(riid, IID_IFileOpenDialog)) {
            LogQi(L"OpenDialogProxy", riid, L"self", caller);
            *ppv = static_cast<IFileOpenDialog*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IFileDialog2)) {
            LogQi(L"OpenDialogProxy", riid, L"dialog2", caller);
            *ppv = static_cast<IFileDialog2*>(&dialog2_);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IServiceProvider) && innerSp_) {
            LogQi(L"OpenDialogProxy", riid, L"sp", caller);
            *ppv = static_cast<IServiceProvider*>(&spBridge_);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IOleWindow) && innerOw_) {
            LogQi(L"OpenDialogProxy", riid, L"ow", caller);
            *ppv = static_cast<IOleWindow*>(&owBridge_);
            AddRef();
            return S_OK;
        }
        LogQi(L"OpenDialogProxy", riid, L"passthrough", caller);
        return inner_ ? inner_->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs_; if (n == 0) delete this; return n; }

    HRESULT STDMETHODCALLTYPE Show(HWND hwndOwner) override {
        usedArke_ = false;
        chosenPaths_.clear();
        ActiveSession session;
        if (!session || g_unloading) return inner_ ? inner_->Show(hwndOwner) : E_FAIL;
        if (inner_) { DWORD cur = 0; if (SUCCEEDED(inner_->GetOptions(&cur))) options_ = cur; }

        Settings cfg = GetSettingsCopy();
        bool pickFolder = (options_ & FOS_PICKFOLDERS) != 0;
        if ((pickFolder && !cfg.interceptPickFolder) || (!pickFolder && !cfg.interceptOpenFile)) {
            return inner_ ? inner_->Show(hwndOwner) : E_FAIL;
        }
        DebugLog(pickFolder ? L"IFileOpenDialog::Show (Folder) -> Arke Native Picker"
                            : L"IFileOpenDialog::Show -> Arke Native Picker");
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] IFileOpenDialog::Show options=0x%08lX multi=%d listeners=%zu from=%ls",
                   options_, (options_ & FOS_ALLOWMULTISELECT) ? 1 : 0, listeners_.size(),
                   ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }

        PickRequest req;
        req.ownerHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwndOwner));
        req.mode = pickFolder ? PickMode::Folder : PickMode::Open;
        req.multi = !pickFolder && ((options_ & FOS_ALLOWMULTISELECT) != 0);
        req.title = title_;
        req.initialDir = folder_;
        req.initialFileName = fileName_;
        req.defaultExt = defaultExt_;
        req.okLabel = okLabel_;
        req.filters = filters_;
        req.filterIndex = fileTypeIndex_ ? fileTypeIndex_ : 1;

        BOOL dis = hwndOwner && IsWindow(hwndOwner) && IsWindowEnabled(hwndOwner);
        if (dis) EnableWindow(hwndOwner, FALSE);
        PickResponse res = CallArkePicker(req);
        if (dis) { EnableWindow(hwndOwner, TRUE); SetForegroundWindow(hwndOwner); }

        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] CallArkePicker returned status=%u count=%zu first=%ls",
                   static_cast<unsigned>(res.status), res.paths.size(),
                   res.paths.empty() ? L"<none>" : res.paths[0].c_str());
        }
        if (res.status == PickStatus::Selected && !res.paths.empty()) {
            chosenPaths_ = std::move(res.paths);
            fileTypeIndex_ = res.filterIndex;
            usedArke_ = true;
            bool rejected = false;
            auto snap = listeners_;
            for (auto& kv : snap) if (kv.second) kv.second->AddRef();
            for (auto& kv : snap) {
                if (kv.second) {
                    if (!rejected) {
                        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] Show -> calling OnFolderChange");
                        HRESULT fcHr = kv.second->OnFolderChange(this);
                        if (GetSettingsCopy().debugLog) {
                            Wh_Log(L"[ArkePicker] Show -> OnFolderChange=0x%08lX, calling OnSelectionChange",
                                   static_cast<unsigned long>(fcHr));
                        }
                        HRESULT selHr = kv.second->OnSelectionChange(this);
                        if (GetSettingsCopy().debugLog) {
                            Wh_Log(L"[ArkePicker] Show -> OnSelectionChange=0x%08lX, calling OnFileOk",
                                   static_cast<unsigned long>(selHr));
                        }
                        // Per MSDN IFileDialogEvents::OnFileOk: only S_FALSE rejects;
                        // S_OK and E_NOTIMPL (used by Chromium/Electron apps like QQ) accept.
                        HRESULT evHr = kv.second->OnFileOk(this);
                        if (GetSettingsCopy().debugLog) {
                            Wh_Log(L"[ArkePicker] Show -> OnFileOk=0x%08lX", static_cast<unsigned long>(evHr));
                        }
                        if (evHr == S_FALSE) rejected = true;
                    }
                    kv.second->Release();
                }
            }
            if (rejected) {
                chosenPaths_.clear();
                usedArke_ = false;
                return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            }
            if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] OpenDialogProxy::Show returning S_OK");
            return S_OK;
        }
        if (res.status == PickStatus::Cancelled) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        return (cfg.fallbackOnError && inner_) ? inner_->Show(hwndOwner) : E_FAIL;
    }

    HRESULT STDMETHODCALLTYPE SetFileTypes(UINT n, const COMDLG_FILTERSPEC* f) override {
        filters_.clear();
        if (f && n > 0) for (UINT i = 0; i < n; ++i) filters_.push_back({f[i].pszName ? f[i].pszName : L"", f[i].pszSpec ? f[i].pszSpec : L"*.*"});
        return inner_ ? inner_->SetFileTypes(n, f) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFileTypeIndex(UINT i) override { fileTypeIndex_ = i; return inner_ ? inner_->SetFileTypeIndex(i) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetFileTypeIndex(UINT* p) override {
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] GetFileTypeIndex called usedArke=%d", usedArke_ ? 1 : 0);
        if (usedArke_) { if (!p) return E_POINTER; *p = fileTypeIndex_ ? fileTypeIndex_ : 1; return S_OK; }
        return inner_ ? inner_->GetFileTypeIndex(p) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE Advise(IFileDialogEvents* ev, DWORD* c) override {
        if (!inner_) return E_FAIL;
        DWORD cookie = 0;
        HRESULT hr = inner_->Advise(ev, &cookie);
        if (SUCCEEDED(hr)) { if (ev) { ev->AddRef(); listeners_.emplace_back(cookie, ev); } if (c) *c = cookie; }
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] Advise hr=0x%08lX cookie=%lu from=%ls",
                   static_cast<unsigned long>(hr), cookie, ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Unadvise(DWORD c) override {
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] Unadvise called cookie=%lu from=%ls",
                   c, ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        auto it = std::find_if(listeners_.begin(), listeners_.end(), [c](const auto& kv) { return kv.first == c; });
        if (it != listeners_.end()) { if (it->second) it->second->Release(); listeners_.erase(it); }
        return inner_ ? inner_->Unadvise(c) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOptions(FILEOPENDIALOGOPTIONS f) override { options_ = f; return inner_ ? inner_->SetOptions(f) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetOptions(FILEOPENDIALOGOPTIONS* p) override {
        HRESULT hr = inner_ ? inner_->GetOptions(p) : E_FAIL;
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] GetOptions hr=0x%08lX val=0x%08lX from=%ls",
                   static_cast<unsigned long>(hr), p ? static_cast<unsigned long>(*p) : 0UL,
                   ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetDefaultFolder(IShellItem* i) override { auto p = ShellItemPath(i); if (!p.empty() && folder_.empty()) folder_ = p; return inner_ ? inner_->SetDefaultFolder(i) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetFolder(IShellItem* i) override { auto p = ShellItemPath(i); if (!p.empty()) folder_ = p; return inner_ ? inner_->SetFolder(i) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetFolder(IShellItem** ppsi) override {
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] GetFolder called usedArke=%d", usedArke_ ? 1 : 0);
        if (usedArke_ && !chosenPaths_.empty()) {
            std::wstring p = chosenPaths_.front();
            DWORD a = GetFileAttributesW(p.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return SHCreateItemFromParsingName(p.c_str(), nullptr, IID_PPV_ARGS(ppsi));
            size_t s = p.find_last_of(L"\\/");
            if (s != std::wstring::npos) { p.resize(s == 2 ? 3 : s); return SHCreateItemFromParsingName(p.c_str(), nullptr, IID_PPV_ARGS(ppsi)); }
        }
        return inner_ ? inner_->GetFolder(ppsi) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentSelection(IShellItem** ppsi) override {
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] GetCurrentSelection called usedArke=%d", usedArke_ ? 1 : 0);
        if (usedArke_ && !chosenPaths_.empty()) return CreateShellItemForPath(chosenPaths_.front(), false, ppsi);
        return inner_ ? inner_->GetCurrentSelection(ppsi) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetFileName(LPCWSTR n) override { fileName_ = n ? n : L""; return inner_ ? inner_->SetFileName(n) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetFileName(LPWSTR* n) override {
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] GetFileName called usedArke=%d", usedArke_ ? 1 : 0);
        if (usedArke_ && !chosenPaths_.empty()) { if (!n) return E_POINTER; return SHStrDupW(PathFindFileNameW(chosenPaths_.front().c_str()), n); }
        return inner_ ? inner_->GetFileName(n) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetTitle(LPCWSTR t) override { title_ = t ? t : L""; return inner_ ? inner_->SetTitle(t) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetOkButtonLabel(LPCWSTR t) override { okLabel_ = t ? t : L""; return inner_ ? inner_->SetOkButtonLabel(t) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetFileNameLabel(LPCWSTR t) override { return inner_ ? inner_->SetFileNameLabel(t) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetResult(IShellItem** ppsi) override {
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] GetResult ENTER usedArke=%d from=%ls",
                   usedArke_ ? 1 : 0, ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        if (!usedArke_) return inner_ ? inner_->GetResult(ppsi) : E_FAIL;
        if (chosenPaths_.empty()) return E_FAIL;
        HRESULT hr = CreateShellItemForPath(chosenPaths_.front(), false, ppsi);
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] GetResult -> hr=0x%08lX path=%ls", static_cast<unsigned long>(hr), chosenPaths_.front().c_str());
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE AddPlace(IShellItem* i, FDAP f) override { return inner_ ? inner_->AddPlace(i, f) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetDefaultExtension(LPCWSTR e) override { defaultExt_ = e ? e : L""; return inner_ ? inner_->SetDefaultExtension(e) : S_OK; }
    HRESULT STDMETHODCALLTYPE Close(HRESULT hr) override {
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] Close(0x%08lX) from=%ls", static_cast<unsigned long>(hr),
                   ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        return inner_ ? inner_->Close(hr) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetClientGuid(REFGUID g) override { return inner_ ? inner_->SetClientGuid(g) : S_OK; }
    HRESULT STDMETHODCALLTYPE ClearClientData() override { return inner_ ? inner_->ClearClientData() : S_OK; }
    HRESULT STDMETHODCALLTYPE SetFilter(IShellItemFilter* f) override { return inner_ ? inner_->SetFilter(f) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetResults(IShellItemArray** ppenum) override {
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] GetResults ENTER usedArke=%d from=%ls",
                   usedArke_ ? 1 : 0, ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        if (!usedArke_) return inner_ ? inner_->GetResults(ppenum) : E_FAIL;
        HRESULT hr = CreateShellItemArrayFromPaths(chosenPaths_, ppenum);
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] GetResults(count=%zu) -> hr=0x%08lX", chosenPaths_.size(), static_cast<unsigned long>(hr));
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetSelectedItems(IShellItemArray** ppsai) override {
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] GetSelectedItems called usedArke=%d", usedArke_ ? 1 : 0);
        return usedArke_ ? GetResults(ppsai) : (inner_ ? inner_->GetSelectedItems(ppsai) : E_FAIL);
    }
};

class SaveDialogProxy final : public IFileSaveDialog {
    std::atomic<ULONG> refs_{1};
    IFileSaveDialog* inner_ = nullptr;
    IFileDialog2* inner2_ = nullptr;
    FileDialog2Bridge<SaveDialogProxy> dialog2_{this};
    DWORD options_ = 0;
    std::wstring title_, folder_, fileName_, defaultExt_, okLabel_;
    std::vector<FilterPair> filters_;
    UINT fileTypeIndex_ = 1;
    std::vector<std::pair<DWORD, IFileDialogEvents*>> listeners_;
    bool usedArke_ = false;
    std::wstring chosenPath_;

    ~SaveDialogProxy() {
        for (auto& kv : listeners_) if (kv.second) kv.second->Release();
        if (inner2_) inner2_->Release();
        if (inner_) inner_->Release();
    }

public:
    explicit SaveDialogProxy(IFileSaveDialog* inner) : inner_(inner) {
        if (inner_) {
            inner_->AddRef();
            inner_->GetOptions(&options_);
            inner_->QueryInterface(IID_PPV_ARGS(&inner2_));
        }
    }

    HRESULT ForwardSetCancelButtonLabel(LPCWSTR s) { return inner2_ ? inner2_->SetCancelButtonLabel(s) : S_OK; }
    HRESULT ForwardSetNavigationRoot(IShellItem* i) { return inner2_ ? inner2_->SetNavigationRoot(i) : S_OK; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IModalWindow) ||
            IsEqualIID(riid, IID_IFileDialog) || IsEqualIID(riid, IID_IFileSaveDialog)) {
            *ppv = static_cast<IFileSaveDialog*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IFileDialog2)) {
            *ppv = static_cast<IFileDialog2*>(&dialog2_);
            AddRef();
            return S_OK;
        }
        LogUnknownQi(L"SaveDialogProxy", riid);
        return inner_ ? inner_->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs_; if (n == 0) delete this; return n; }

    HRESULT STDMETHODCALLTYPE Show(HWND hwndOwner) override {
        usedArke_ = false;
        chosenPath_.clear();
        ActiveSession session;
        if (!session || g_unloading) return inner_ ? inner_->Show(hwndOwner) : E_FAIL;
        if (inner_) { DWORD cur = 0; if (SUCCEEDED(inner_->GetOptions(&cur))) options_ = cur; }

        Settings cfg = GetSettingsCopy();
        if (!cfg.interceptSaveFile) return inner_ ? inner_->Show(hwndOwner) : E_FAIL;
        DebugLog(L"IFileSaveDialog::Show -> Arke Native Picker");

        PickRequest req;
        req.ownerHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwndOwner));
        req.mode = PickMode::Save;
        req.overwritePrompt = (options_ & FOS_OVERWRITEPROMPT) != 0;
        req.title = title_;
        req.initialDir = folder_;
        req.initialFileName = fileName_;
        req.defaultExt = defaultExt_;
        req.okLabel = okLabel_;
        req.filters = filters_;
        req.filterIndex = fileTypeIndex_ ? fileTypeIndex_ : 1;

        BOOL dis = hwndOwner && IsWindow(hwndOwner) && IsWindowEnabled(hwndOwner);
        if (dis) EnableWindow(hwndOwner, FALSE);
        PickResponse res = CallArkePicker(req);
        if (dis) { EnableWindow(hwndOwner, TRUE); SetForegroundWindow(hwndOwner); }

        if (res.status == PickStatus::Selected && !res.paths.empty()) {
            chosenPath_ = res.paths.front();
            fileTypeIndex_ = res.filterIndex;
            usedArke_ = true;
            bool rejected = false;
            auto snap = listeners_;
            for (auto& kv : snap) if (kv.second) kv.second->AddRef();
            for (auto& kv : snap) {
                if (kv.second) {
                    if (!rejected) {
                        kv.second->OnSelectionChange(this);
                        HRESULT evHr = kv.second->OnFileOk(this);
                        if (evHr == S_FALSE) rejected = true;
                    }
                    kv.second->Release();
                }
            }
            if (rejected) {
                chosenPath_.clear();
                usedArke_ = false;
                return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            }
            return S_OK;
        }
        if (res.status == PickStatus::Cancelled) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        return (cfg.fallbackOnError && inner_) ? inner_->Show(hwndOwner) : E_FAIL;
    }

    HRESULT STDMETHODCALLTYPE SetFileTypes(UINT n, const COMDLG_FILTERSPEC* f) override {
        filters_.clear();
        if (f && n > 0) for (UINT i = 0; i < n; ++i) filters_.push_back({f[i].pszName ? f[i].pszName : L"", f[i].pszSpec ? f[i].pszSpec : L"*.*"});
        return inner_ ? inner_->SetFileTypes(n, f) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFileTypeIndex(UINT i) override { fileTypeIndex_ = i; return inner_ ? inner_->SetFileTypeIndex(i) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetFileTypeIndex(UINT* p) override {
        if (GetSettingsCopy().debugLog) Wh_Log(L"[ArkePicker] GetFileTypeIndex called usedArke=%d", usedArke_ ? 1 : 0);
        if (usedArke_) { if (!p) return E_POINTER; *p = fileTypeIndex_ ? fileTypeIndex_ : 1; return S_OK; }
        return inner_ ? inner_->GetFileTypeIndex(p) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE Advise(IFileDialogEvents* ev, DWORD* c) override {
        if (!inner_) return E_FAIL;
        DWORD cookie = 0;
        HRESULT hr = inner_->Advise(ev, &cookie);
        if (SUCCEEDED(hr)) { if (ev) { ev->AddRef(); listeners_.emplace_back(cookie, ev); } if (c) *c = cookie; }
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] Advise hr=0x%08lX cookie=%lu from=%ls",
                   static_cast<unsigned long>(hr), cookie, ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Unadvise(DWORD c) override {
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] Unadvise called cookie=%lu from=%ls",
                   c, ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        auto it = std::find_if(listeners_.begin(), listeners_.end(), [c](const auto& kv) { return kv.first == c; });
        if (it != listeners_.end()) { if (it->second) it->second->Release(); listeners_.erase(it); }
        return inner_ ? inner_->Unadvise(c) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOptions(FILEOPENDIALOGOPTIONS f) override { options_ = f; return inner_ ? inner_->SetOptions(f) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetOptions(FILEOPENDIALOGOPTIONS* p) override {
        HRESULT hr = inner_ ? inner_->GetOptions(p) : E_FAIL;
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] GetOptions hr=0x%08lX val=0x%08lX from=%ls",
                   static_cast<unsigned long>(hr), p ? static_cast<unsigned long>(*p) : 0UL,
                   ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetDefaultFolder(IShellItem* i) override { auto p = ShellItemPath(i); if (!p.empty() && folder_.empty()) folder_ = p; return inner_ ? inner_->SetDefaultFolder(i) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetFolder(IShellItem* i) override { auto p = ShellItemPath(i); if (!p.empty()) folder_ = p; return inner_ ? inner_->SetFolder(i) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetFolder(IShellItem** ppsi) override {
        if (usedArke_ && !chosenPath_.empty()) {
            std::wstring p = chosenPath_;
            size_t s = p.find_last_of(L"\\/");
            if (s != std::wstring::npos) { p.resize(s == 2 ? 3 : s); return SHCreateItemFromParsingName(p.c_str(), nullptr, IID_PPV_ARGS(ppsi)); }
        }
        return inner_ ? inner_->GetFolder(ppsi) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentSelection(IShellItem** ppsi) override {
        if (usedArke_ && !chosenPath_.empty()) return CreateShellItemForPath(chosenPath_, true, ppsi);
        return inner_ ? inner_->GetCurrentSelection(ppsi) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetFileName(LPCWSTR n) override { fileName_ = n ? n : L""; return inner_ ? inner_->SetFileName(n) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetFileName(LPWSTR* n) override {
        if (usedArke_ && !chosenPath_.empty()) { if (!n) return E_POINTER; return SHStrDupW(PathFindFileNameW(chosenPath_.c_str()), n); }
        return inner_ ? inner_->GetFileName(n) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetTitle(LPCWSTR t) override { title_ = t ? t : L""; return inner_ ? inner_->SetTitle(t) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetOkButtonLabel(LPCWSTR t) override { okLabel_ = t ? t : L""; return inner_ ? inner_->SetOkButtonLabel(t) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetFileNameLabel(LPCWSTR t) override { return inner_ ? inner_->SetFileNameLabel(t) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetResult(IShellItem** ppsi) override {
        if (!usedArke_) return inner_ ? inner_->GetResult(ppsi) : E_FAIL;
        if (chosenPath_.empty()) return E_FAIL;
        return CreateShellItemForPath(chosenPath_, true, ppsi);
    }
    HRESULT STDMETHODCALLTYPE AddPlace(IShellItem* i, FDAP f) override { return inner_ ? inner_->AddPlace(i, f) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetDefaultExtension(LPCWSTR e) override { defaultExt_ = e ? e : L""; return inner_ ? inner_->SetDefaultExtension(e) : S_OK; }
    HRESULT STDMETHODCALLTYPE Close(HRESULT hr) override {
        if (GetSettingsCopy().debugLog) {
            Wh_Log(L"[ArkePicker] Close(0x%08lX) from=%ls", static_cast<unsigned long>(hr),
                   ModuleNameFromAddr(__builtin_return_address(0)).c_str());
        }
        return inner_ ? inner_->Close(hr) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetClientGuid(REFGUID g) override { return inner_ ? inner_->SetClientGuid(g) : S_OK; }
    HRESULT STDMETHODCALLTYPE ClearClientData() override { return inner_ ? inner_->ClearClientData() : S_OK; }
    HRESULT STDMETHODCALLTYPE SetFilter(IShellItemFilter* f) override { return inner_ ? inner_->SetFilter(f) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetSaveAsItem(IShellItem* psi) override {
        std::wstring p = ShellItemPath(psi);
        if (!p.empty()) {
            fileName_ = PathFindFileNameW(p.c_str());
            size_t s = p.find_last_of(L"\\/");
            if (s != std::wstring::npos) folder_ = p.substr(0, s == 2 ? 3 : s);
        }
        return inner_ ? inner_->SetSaveAsItem(psi) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetProperties(IPropertyStore* s) override { return inner_ ? inner_->SetProperties(s) : S_OK; }
    HRESULT STDMETHODCALLTYPE SetCollectedProperties(IPropertyDescriptionList* l, BOOL a) override { return inner_ ? inner_->SetCollectedProperties(l, a) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetProperties(IPropertyStore** s) override { return inner_ ? inner_->GetProperties(s) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE ApplyProperties(IShellItem* i, IPropertyStore* s, HWND h, IFileOperationProgressSink* k) override {
        return inner_ ? inner_->ApplyProperties(i, s, h, k) : S_OK;
    }
};

// ============================================================================
// COM & Win32 Common Dialog Hooks
// ============================================================================

using CoCreateInstanceFn = decltype(&CoCreateInstance);
using CoCreateInstanceExFn = decltype(&CoCreateInstanceEx);
CoCreateInstanceFn g_origCoCreateInstance = nullptr;
CoCreateInstanceExFn g_origCoCreateInstanceEx = nullptr;

bool IsSupportedDialogIid(REFIID riid, bool isSave) {
    return IsEqualIID(riid, IID_IFileDialog) || IsEqualIID(riid, IID_IFileDialog2) ||
           IsEqualIID(riid, IID_IModalWindow) || IsEqualIID(riid, IID_IUnknown) ||
           (isSave ? IsEqualIID(riid, IID_IFileSaveDialog) : IsEqualIID(riid, IID_IFileOpenDialog));
}

HRESULT WrapComDialog(REFCLSID rclsid, DWORD dwClsContext, bool isSave, IUnknown** outProxy) {
    *outProxy = nullptr;
    if (isSave) {
        IFileSaveDialog* realDlg = nullptr;
        HRESULT hr = S_OK;
        { BypassGuard g; hr = g_origCoCreateInstance(rclsid, nullptr, dwClsContext, IID_IFileSaveDialog, reinterpret_cast<void**>(&realDlg)); }
        if (FAILED(hr) || !realDlg) return FAILED(hr) ? hr : E_FAIL;
        *outProxy = new SaveDialogProxy(realDlg);
        realDlg->Release();
        return S_OK;
    }
    IFileOpenDialog* realDlg = nullptr;
    HRESULT hr = S_OK;
    { BypassGuard g; hr = g_origCoCreateInstance(rclsid, nullptr, dwClsContext, IID_IFileOpenDialog, reinterpret_cast<void**>(&realDlg)); }
    if (FAILED(hr) || !realDlg) return FAILED(hr) ? hr : E_FAIL;
    *outProxy = new OpenDialogProxy(realDlg);
    realDlg->Release();
    return S_OK;
}

HRESULT WINAPI CoCreateInstanceHook(REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, REFIID riid, LPVOID* ppv) {
    bool isOpen = IsEqualCLSID(rclsid, CLSID_FileOpenDialog);
    bool isSave = IsEqualCLSID(rclsid, CLSID_FileSaveDialog);
    if ((isOpen || isSave) && GetSettingsCopy().debugLog) {
        wchar_t buf[64] = {};
        StringFromGUID2(riid, buf, 64);
        Wh_Log(L"[ArkePicker] CoCreateInstance %ls riid=%ls bypass=%d from=%ls",
               isOpen ? L"Open" : L"Save", buf, g_bypassHooks ? 1 : 0,
               ModuleNameFromAddr(__builtin_return_address(0)).c_str());
    }
    if (!g_unloading && !g_bypassHooks && !pUnkOuter && ppv && (isOpen || isSave) && IsSupportedDialogIid(riid, isSave)) {
        ActiveSession session;
        if (session) {
            IUnknown* proxy = nullptr;
            if (SUCCEEDED(WrapComDialog(rclsid, dwClsContext, isSave, &proxy)) && proxy) {
                HRESULT qiHr = proxy->QueryInterface(riid, ppv);
                proxy->Release();
                if (SUCCEEDED(qiHr)) return S_OK;
            }
        }
    }
    return g_origCoCreateInstance(rclsid, pUnkOuter, dwClsContext, riid, ppv);
}

HRESULT WINAPI CoCreateInstanceExHook(REFCLSID rclsid, IUnknown* pUnkOuter, DWORD dwClsContext, COSERVERINFO* pServerInfo, DWORD dwCount, MULTI_QI* pResults) {
    bool isOpen = IsEqualCLSID(rclsid, CLSID_FileOpenDialog);
    bool isSave = IsEqualCLSID(rclsid, CLSID_FileSaveDialog);
    if (!g_unloading && !g_bypassHooks && !pUnkOuter && !pServerInfo && dwCount > 0 && pResults && (isOpen || isSave)) {
        bool allOk = true;
        for (DWORD i = 0; i < dwCount; ++i) {
            if (!pResults[i].pIID || !IsSupportedDialogIid(*pResults[i].pIID, isSave)) { allOk = false; break; }
        }
        if (allOk) {
            ActiveSession session;
            if (session) {
                IUnknown* proxy = nullptr;
                if (SUCCEEDED(WrapComDialog(rclsid, dwClsContext, isSave, &proxy)) && proxy) {
                    for (DWORD i = 0; i < dwCount; ++i) {
                        pResults[i].pItf = nullptr;
                        pResults[i].hr = proxy->QueryInterface(*pResults[i].pIID, reinterpret_cast<void**>(&pResults[i].pItf));
                    }
                    proxy->Release();
                    return S_OK;
                }
            }
        }
    }
    return g_origCoCreateInstanceEx(rclsid, pUnkOuter, dwClsContext, pServerInfo, dwCount, pResults);
}

using GetOpenFileNameWFn = decltype(&GetOpenFileNameW);
using GetSaveFileNameWFn = decltype(&GetSaveFileNameW);
using GetOpenFileNameAFn = decltype(&GetOpenFileNameA);
using GetSaveFileNameAFn = decltype(&GetSaveFileNameA);
using CommDlgExtendedErrorFn = decltype(&CommDlgExtendedError);

GetOpenFileNameWFn g_origGetOpenFileNameW = nullptr;
GetSaveFileNameWFn g_origGetSaveFileNameW = nullptr;
GetOpenFileNameAFn g_origGetOpenFileNameA = nullptr;
GetSaveFileNameAFn g_origGetSaveFileNameA = nullptr;
CommDlgExtendedErrorFn g_origCommDlgExtendedError = nullptr;

std::vector<FilterPair> ParseOfnFiltersW(LPCWSTR filter) {
    std::vector<FilterPair> list;
    if (!filter || !*filter) return list;
    const wchar_t* p = filter;
    while (*p) {
        std::wstring label(p); p += label.size() + 1;
        if (!*p) break;
        std::wstring spec(p); p += spec.size() + 1;
        list.push_back({std::move(label), std::move(spec)});
    }
    return list;
}

std::vector<FilterPair> ParseOfnFiltersA(LPCSTR filter) {
    std::vector<FilterPair> list;
    if (!filter || !*filter) return list;
    const char* p = filter;
    while (*p) {
        std::string label(p); p += label.size() + 1;
        if (!*p) break;
        std::string spec(p); p += spec.size() + 1;
        list.push_back({AnsiToWide(label.c_str()), AnsiToWide(spec.c_str())});
    }
    return list;
}

DWORD WINAPI CommDlgExtendedErrorHook() {
    return g_hasCustomCommDlgError ? g_customCommDlgError : g_origCommDlgExtendedError();
}

BOOL HandleOfnW(LPOPENFILENAMEW lpofn, bool isSave) {
    g_hasCustomCommDlgError = false;
    g_customCommDlgError = 0;
    auto callNative = [&]() -> BOOL { BypassGuard g; return isSave ? g_origGetSaveFileNameW(lpofn) : g_origGetOpenFileNameW(lpofn); };
    Settings cfg = GetSettingsCopy();
    if (cfg.debugLog) {
        Wh_Log(L"[ArkePicker] HandleOfnW ENTER isSave=%d Flags=0x%08lX nMaxFile=%lu bypass=%d from=%ls",
               isSave ? 1 : 0, lpofn ? lpofn->Flags : 0UL, lpofn ? lpofn->nMaxFile : 0UL,
               g_bypassHooks ? 1 : 0, ModuleNameFromAddr(__builtin_return_address(0)).c_str());
    }
    if (g_unloading || g_bypassHooks || !lpofn || !lpofn->lpstrFile || lpofn->nMaxFile < 4 ||
        (isSave ? !cfg.interceptSaveFile : !cfg.interceptOpenFile) ||
        (lpofn->Flags & (OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE))) {
        return callNative();
    }
    ActiveSession session;
    if (!session) return callNative();
    DebugLog(isSave ? L"GetSaveFileNameW -> Arke Native Picker" : L"GetOpenFileNameW -> Arke Native Picker");
    if (GetSettingsCopy().debugLog) {
        Wh_Log(L"[ArkePicker] HandleOfnW isSave=%d Flags=0x%08lX nMaxFile=%lu",
               isSave ? 1 : 0, lpofn->Flags, lpofn->nMaxFile);
    }

    PickRequest req;
    req.ownerHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lpofn->hwndOwner));
    req.mode = isSave ? PickMode::Save : PickMode::Open;
    req.multi = !isSave && ((lpofn->Flags & OFN_ALLOWMULTISELECT) != 0);
    req.overwritePrompt = isSave && ((lpofn->Flags & OFN_OVERWRITEPROMPT) != 0);
    if (lpofn->lpstrTitle) req.title = lpofn->lpstrTitle;
    if (lpofn->lpstrInitialDir) req.initialDir = lpofn->lpstrInitialDir;
    if (lpofn->lpstrDefExt) req.defaultExt = lpofn->lpstrDefExt;
    if (lpofn->lpstrFile[0]) req.initialFileName = PathFindFileNameW(lpofn->lpstrFile);
    req.filters = ParseOfnFiltersW(lpofn->lpstrFilter);
    req.filterIndex = lpofn->nFilterIndex ? lpofn->nFilterIndex : 1;

    BOOL dis = lpofn->hwndOwner && IsWindow(lpofn->hwndOwner) && IsWindowEnabled(lpofn->hwndOwner);
    if (dis) EnableWindow(lpofn->hwndOwner, FALSE);
    PickResponse res = CallArkePicker(req);
    if (dis) { EnableWindow(lpofn->hwndOwner, TRUE); SetForegroundWindow(lpofn->hwndOwner); }
    if (GetSettingsCopy().debugLog) {
        Wh_Log(L"[ArkePicker] HandleOfnW CallArkePicker status=%u count=%zu first=%ls",
               static_cast<unsigned>(res.status), res.paths.size(),
               res.paths.empty() ? L"<none>" : res.paths[0].c_str());
    }

    if (res.status == PickStatus::Cancelled) { g_hasCustomCommDlgError = true; g_customCommDlgError = 0; return FALSE; }
    if (res.status != PickStatus::Selected || res.paths.empty()) {
        if (cfg.fallbackOnError) return callNative();
        g_hasCustomCommDlgError = true; g_customCommDlgError = 0; return FALSE;
    }

    lpofn->nFilterIndex = res.filterIndex;
    if (res.paths.size() == 1) {
        const std::wstring& path = res.paths[0];
        if (path.size() + 2 > lpofn->nMaxFile) { g_hasCustomCommDlgError = true; g_customCommDlgError = FNERR_BUFFERTOOSMALL; return FALSE; }
        wmemcpy(lpofn->lpstrFile, path.c_str(), path.size());
        lpofn->lpstrFile[path.size()] = L'\0';
        lpofn->lpstrFile[path.size() + 1] = L'\0';
        const wchar_t* name = PathFindFileNameW(lpofn->lpstrFile);
        const wchar_t* ext = PathFindExtensionW(lpofn->lpstrFile);
        lpofn->nFileOffset = static_cast<WORD>(name - lpofn->lpstrFile);
        lpofn->nFileExtension = (ext && *ext == L'.') ? static_cast<WORD>((ext + 1) - lpofn->lpstrFile) : 0;
        if (lpofn->lpstrFileTitle && lpofn->nMaxFileTitle > 0) wcsncpy_s(lpofn->lpstrFileTitle, lpofn->nMaxFileTitle, name, _TRUNCATE);
        return TRUE;
    }

    std::wstring firstDir = res.paths[0];
    size_t slash = firstDir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return FALSE;
    firstDir.resize(slash == 2 ? 3 : slash);
    std::wstring buf = firstDir;
    buf.push_back(L'\0');
    for (const auto& f : res.paths) {
        size_t s = f.find_last_of(L"\\/");
        std::wstring d = (s != std::wstring::npos) ? f.substr(0, s == 2 ? 3 : s) : L"";
        if (_wcsicmp(d.c_str(), firstDir.c_str()) != 0) continue;
        buf += f.substr(s + 1);
        buf.push_back(L'\0');
    }
    buf.push_back(L'\0');
    if (buf.size() > lpofn->nMaxFile) { g_hasCustomCommDlgError = true; g_customCommDlgError = FNERR_BUFFERTOOSMALL; return FALSE; }
    wmemcpy(lpofn->lpstrFile, buf.data(), buf.size());
    lpofn->nFileOffset = static_cast<WORD>(firstDir.size() + 1);
    lpofn->nFileExtension = 0;
    return TRUE;
}

BOOL HandleOfnA(LPOPENFILENAMEA lpofn, bool isSave) {
    g_hasCustomCommDlgError = false;
    g_customCommDlgError = 0;
    auto callNative = [&]() -> BOOL { BypassGuard g; return isSave ? g_origGetSaveFileNameA(lpofn) : g_origGetOpenFileNameA(lpofn); };
    Settings cfg = GetSettingsCopy();
    if (g_unloading || g_bypassHooks || !lpofn || !lpofn->lpstrFile || lpofn->nMaxFile < 4 ||
        (isSave ? !cfg.interceptSaveFile : !cfg.interceptOpenFile) ||
        (lpofn->Flags & (OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE))) {
        return callNative();
    }
    ActiveSession session;
    if (!session) return callNative();

    PickRequest req;
    req.ownerHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lpofn->hwndOwner));
    req.mode = isSave ? PickMode::Save : PickMode::Open;
    req.multi = !isSave && ((lpofn->Flags & OFN_ALLOWMULTISELECT) != 0);
    req.overwritePrompt = isSave && ((lpofn->Flags & OFN_OVERWRITEPROMPT) != 0);
    if (lpofn->lpstrTitle) req.title = AnsiToWide(lpofn->lpstrTitle);
    if (lpofn->lpstrInitialDir) req.initialDir = AnsiToWide(lpofn->lpstrInitialDir);
    if (lpofn->lpstrDefExt) req.defaultExt = AnsiToWide(lpofn->lpstrDefExt);
    if (lpofn->lpstrFile[0]) { std::wstring w = AnsiToWide(lpofn->lpstrFile); req.initialFileName = PathFindFileNameW(w.c_str()); }
    req.filters = ParseOfnFiltersA(lpofn->lpstrFilter);
    req.filterIndex = lpofn->nFilterIndex ? lpofn->nFilterIndex : 1;

    BOOL dis = lpofn->hwndOwner && IsWindow(lpofn->hwndOwner) && IsWindowEnabled(lpofn->hwndOwner);
    if (dis) EnableWindow(lpofn->hwndOwner, FALSE);
    PickResponse res = CallArkePicker(req);
    if (dis) { EnableWindow(lpofn->hwndOwner, TRUE); SetForegroundWindow(lpofn->hwndOwner); }
    if (GetSettingsCopy().debugLog) {
        Wh_Log(L"[ArkePicker] HandleOfnW CallArkePicker status=%u count=%zu first=%ls",
               static_cast<unsigned>(res.status), res.paths.size(),
               res.paths.empty() ? L"<none>" : res.paths[0].c_str());
    }

    if (res.status == PickStatus::Cancelled) { g_hasCustomCommDlgError = true; g_customCommDlgError = 0; return FALSE; }
    if (res.status != PickStatus::Selected || res.paths.empty()) {
        if (cfg.fallbackOnError) return callNative();
        g_hasCustomCommDlgError = true; g_customCommDlgError = 0; return FALSE;
    }

    lpofn->nFilterIndex = res.filterIndex;
    if (res.paths.size() == 1) {
        std::string a = WideToAnsi(res.paths[0]);
        if (a.size() + 2 > lpofn->nMaxFile) { g_hasCustomCommDlgError = true; g_customCommDlgError = FNERR_BUFFERTOOSMALL; return FALSE; }
        memcpy(lpofn->lpstrFile, a.c_str(), a.size());
        lpofn->lpstrFile[a.size()] = '\0';
        lpofn->lpstrFile[a.size() + 1] = '\0';
        const char* slash = strrchr(lpofn->lpstrFile, '\\');
        const char* name = slash ? (slash + 1) : lpofn->lpstrFile;
        const char* dot = strrchr(name, '.');
        lpofn->nFileOffset = static_cast<WORD>(name - lpofn->lpstrFile);
        lpofn->nFileExtension = dot ? static_cast<WORD>((dot + 1) - lpofn->lpstrFile) : 0;
        return TRUE;
    }

    std::wstring firstDir = res.paths[0];
    size_t slash = firstDir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return FALSE;
    firstDir.resize(slash == 2 ? 3 : slash);
    std::string dirA = WideToAnsi(firstDir);
    std::string buf = dirA;
    buf.push_back('\0');
    for (const auto& f : res.paths) {
        size_t s = f.find_last_of(L"\\/");
        std::wstring d = (s != std::wstring::npos) ? f.substr(0, s == 2 ? 3 : s) : L"";
        if (_wcsicmp(d.c_str(), firstDir.c_str()) != 0) continue;
        buf += WideToAnsi(f.substr(s + 1));
        buf.push_back('\0');
    }
    buf.push_back('\0');
    if (buf.size() > lpofn->nMaxFile) { g_hasCustomCommDlgError = true; g_customCommDlgError = FNERR_BUFFERTOOSMALL; return FALSE; }
    memcpy(lpofn->lpstrFile, buf.data(), buf.size());
    lpofn->nFileOffset = static_cast<WORD>(dirA.size() + 1);
    lpofn->nFileExtension = 0;
    return TRUE;
}

BOOL WINAPI GetOpenFileNameWHook(LPOPENFILENAMEW lpofn) { return HandleOfnW(lpofn, false); }
BOOL WINAPI GetSaveFileNameWHook(LPOPENFILENAMEW lpofn) { return HandleOfnW(lpofn, true); }
BOOL WINAPI GetOpenFileNameAHook(LPOPENFILENAMEA lpofn) { return HandleOfnA(lpofn, false); }
BOOL WINAPI GetSaveFileNameAHook(LPOPENFILENAMEA lpofn) { return HandleOfnA(lpofn, true); }

using LoadLibraryExWFn = decltype(&LoadLibraryExW);
LoadLibraryExWFn g_origLoadLibraryExW = nullptr;

template <typename T>
void TryHookExport(HMODULE mod, const char* name, T hook, T* orig) {
    auto fn = reinterpret_cast<T>(GetProcAddress(mod, name));
    if (fn) WindhawkUtils::SetFunctionHook(fn, hook, orig);
}

bool InstallComdlgHooks(bool apply) {
    if (g_unloading || g_comdlgHooked || g_installingComdlg) return true;
    HMODULE comdlg = GetModuleHandleW(L"comdlg32.dll");
    if (!comdlg) return true;
    g_installingComdlg = true;
    struct Reset { ~Reset() { g_installingComdlg = false; } } reset;
    std::lock_guard<std::mutex> lock(g_hookLock);
    if (g_unloading || g_comdlgHooked) return true;
    TryHookExport(comdlg, "GetOpenFileNameW", GetOpenFileNameWHook, &g_origGetOpenFileNameW);
    TryHookExport(comdlg, "GetSaveFileNameW", GetSaveFileNameWHook, &g_origGetSaveFileNameW);
    TryHookExport(comdlg, "GetOpenFileNameA", GetOpenFileNameAHook, &g_origGetOpenFileNameA);
    TryHookExport(comdlg, "GetSaveFileNameA", GetSaveFileNameAHook, &g_origGetSaveFileNameA);
    TryHookExport(comdlg, "CommDlgExtendedError", CommDlgExtendedErrorHook, &g_origCommDlgExtendedError);
    g_comdlgHooked = true;
    return apply ? Wh_ApplyHookOperations() : true;
}

HMODULE WINAPI LoadLibraryExWHook(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (!g_comdlgHooked && !g_unloading) {
        ActiveSession session;
        if (session) {
            HMODULE mod = g_origLoadLibraryExW(lpLibFileName, hFile, dwFlags);
            if (mod && !g_comdlgHooked && !g_unloading &&
                !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE |
                             LOAD_LIBRARY_AS_IMAGE_RESOURCE | DONT_RESOLVE_DLL_REFERENCES))) {
                InstallComdlgHooks(true);
            }
            return mod;
        }
    }
    return g_origLoadLibraryExW(lpLibFileName, hFile, dwFlags);
}

} // namespace

// ============================================================================
// Windhawk Entry Points
// ============================================================================

BOOL Wh_ModInit() {
    LoadSettings();
    Settings cfg = GetSettingsCopy();

    std::wstring exe(32768, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (len == 0 || len >= exe.size()) return FALSE;
    exe.resize(len);
    const wchar_t* name = PathFindFileNameW(exe.c_str());

    if (!_wcsicmp(name, L"windhawk.exe") || !_wcsicmp(name, L"arke.exe") ||
        !_wcsicmp(name, L"conhost.exe") || !_wcsicmp(name, L"docker.exe")) return FALSE;
    if (!cfg.explorerDialogs && !_wcsicmp(name, L"explorer.exe")) return FALSE;

    const wchar_t* cmd = GetCommandLineW();
    if (cmd && wcsstr(cmd, L" --type=") && !wcsstr(cmd, L"--utility-sub-type=chrome.mojom.UtilWin")) return FALSE;
    if (!IsSafeInteractiveProcess(cfg.elevatedApps)) return FALSE;

    g_cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    if (kernelBase) {
        auto pLoadLib = reinterpret_cast<LoadLibraryExWFn>(GetProcAddress(kernelBase, "LoadLibraryExW"));
        if (pLoadLib) WindhawkUtils::SetFunctionHook(pLoadLib, LoadLibraryExWHook, &g_origLoadLibraryExW);
    }

    if (!WindhawkUtils::SetFunctionHook(CoCreateInstance, CoCreateInstanceHook, &g_origCoCreateInstance)) {
        Wh_Log(L"[ArkePicker] Failed to hook CoCreateInstance");
        return FALSE;
    }
    WindhawkUtils::SetFunctionHook(CoCreateInstanceEx, CoCreateInstanceExHook, &g_origCoCreateInstanceEx);
    InstallComdlgHooks(false);

    Wh_Log(L"[ArkePicker] v4.0 bridge initialized in %ls (%ls)", name, sizeof(void*) == 8 ? L"x64" : L"x86");
    return TRUE;
}

void Wh_ModBeforeUninit() {
    g_unloading = true;
    if (g_cancelEvent) SetEvent(g_cancelEvent);
    std::lock_guard<std::mutex> lock(g_hookLock);
}

void Wh_ModUninit() {
    std::unique_lock<std::mutex> lock(g_sessionLock);
    g_sessionsChanged.wait(lock, [] { return g_activeSessions == 0; });
    lock.unlock();
    if (g_cancelEvent) {
        CloseHandle(g_cancelEvent);
        g_cancelEvent = nullptr;
    }
}

void Wh_ModSettingsChanged() {
    LoadSettings();
}
