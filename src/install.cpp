#include "install.h"

#include <algorithm>
#include <cstdint>
#include <objbase.h>
#include <oleauto.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <taskschd.h>
#include <tlhelp32.h>
#include <vector>
#include <winhttp.h>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

#include "version.h"

namespace Inst {
namespace {

const wchar_t* kWndClass = L"ClickGuardWnd";
const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kRunOnceKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce";
const wchar_t* kRunOnceName = L"ClickGuardUpdate";
const wchar_t* kArpKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ClickGuard";
const wchar_t* kSettingsKey = L"Software\\ClickGuard";
const wchar_t* kPendingVerVal = L"PendingUpdateVer";
const wchar_t* kPendingSrcVal = L"PendingUpdateSrc";
const wchar_t* kValueName = L"ClickGuard";

struct BStr {
    BSTR p = nullptr;
    explicit BStr(const wchar_t* s) : p(SysAllocString(s)) {}
    explicit BStr(const std::wstring& s) : p(SysAllocStringLen(s.c_str(), (UINT)s.size())) {}
    ~BStr() { if (p) SysFreeString(p); }
    BStr(const BStr&) = delete;
    BStr& operator=(const BStr&) = delete;
    BSTR get() const { return p; }
};

std::wstring XmlEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 16);
    for (wchar_t c : s) {
        switch (c) {
            case L'&': out += L"&amp;"; break;
            case L'<': out += L"&lt;"; break;
            case L'>': out += L"&gt;"; break;
            case L'"': out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::wstring CurrentUserSid() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return L"";
    DWORD sz = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &sz);
    std::wstring out;
    if (sz > 0) {
        std::vector<BYTE> buf(sz);
        if (GetTokenInformation(tok, TokenUser, buf.data(), sz, &sz)) {
            TOKEN_USER* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
            LPWSTR s = nullptr;
            if (ConvertSidToStringSidW(tu->User.Sid, &s) && s) {
                out = s;
                LocalFree(s);
            }
        }
    }
    CloseHandle(tok);
    return out;
}

std::wstring TaskName() {
    wchar_t user[256] = {};
    DWORD len = ARRAYSIZE(user);
    std::wstring clean;
    if (GetUserNameW(user, &len)) {
        for (wchar_t ch : std::wstring(user)) {
            if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-') {
                clean.push_back(ch);
            }
        }
    }
    if (clean.empty()) clean = CurrentUserSid();
    return clean.empty() ? L"ClickGuard" : (L"ClickGuard-" + clean);
}

bool OpenRootTaskFolder(ITaskService** outSvc, ITaskFolder** outRoot) {
    *outSvc = nullptr;
    *outRoot = nullptr;
    ITaskService* svc = nullptr;
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                IID_ITaskService, (void**)&svc)) ||
        !svc) {
        return false;
    }
    VARIANT empty;
    VariantInit(&empty);
    HRESULT hr = svc->Connect(empty, empty, empty, empty);
    if (FAILED(hr)) {
        svc->Release();
        return false;
    }
    BStr rootPath(L"\\");
    ITaskFolder* root = nullptr;
    hr = svc->GetFolder(rootPath.get(), &root);
    if (FAILED(hr) || !root) {
        svc->Release();
        return false;
    }
    *outSvc = svc;
    *outRoot = root;
    return true;
}

bool TaskEnabledByName(ITaskFolder* root, const std::wstring& name) {
    IRegisteredTask* task = nullptr;
    BStr bname(name);
    if (FAILED(root->GetTask(bname.get(), &task)) || !task) return false;
    VARIANT_BOOL en = VARIANT_FALSE;
    HRESULT hr = task->get_Enabled(&en);
    task->Release();
    return SUCCEEDED(hr) && en != VARIANT_FALSE;
}

bool HasScheduledStartup() {
    ITaskService* svc = nullptr;
    ITaskFolder* root = nullptr;
    if (!OpenRootTaskFolder(&svc, &root)) return false;
    std::wstring name = TaskName();
    bool on = TaskEnabledByName(root, name);
    if (!on && name != L"ClickGuard") on = TaskEnabledByName(root, L"ClickGuard");
    root->Release();
    svc->Release();
    return on;
}

bool ScheduledStartupUpToDate(const std::wstring& exe) {
    if (exe.empty()) return false;
    ITaskService* svc = nullptr;
    ITaskFolder* root = nullptr;
    if (!OpenRootTaskFolder(&svc, &root)) return false;
    IRegisteredTask* task = nullptr;
    BStr bname(TaskName());
    bool upToDate = false;
    if (SUCCEEDED(root->GetTask(bname.get(), &task)) && task) {
        VARIANT_BOOL en = VARIANT_FALSE;
        if (SUCCEEDED(task->get_Enabled(&en)) && en != VARIANT_FALSE) {
            BSTR bxml = nullptr;
            if (SUCCEEDED(task->get_Xml(&bxml)) && bxml) {
                std::wstring xml(bxml);
                SysFreeString(bxml);
                std::wstring escExe = XmlEscape(exe);
                if (xml.find(L"<Delay>PT0S</Delay>") != std::wstring::npos &&
                    xml.find(L"<IdleSettings>") != std::wstring::npos &&
                    xml.find(escExe) != std::wstring::npos) {
                    upToDate = true;
                }
            }
        }
        task->Release();
    }
    root->Release();
    svc->Release();
    return upToDate;
}

bool CreateScheduledStartup(const std::wstring& exe) {
    if (exe.empty()) return false;
    std::wstring sid = CurrentUserSid();
    if (sid.empty()) return false;
    ITaskService* svc = nullptr;
    ITaskFolder* root = nullptr;
    if (!OpenRootTaskFolder(&svc, &root)) return false;

    size_t slash = exe.find_last_of(L'\\');
    std::wstring dir = (slash == std::wstring::npos) ? L"" : exe.substr(0, slash);
    std::wstring escSid = XmlEscape(sid);
    std::wstring escExe = XmlEscape(exe);
    std::wstring escDir = XmlEscape(dir);

    std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <RegistrationInfo>\r\n"
        L"    <Author>ClickGuard</Author>\r\n"
        L"    <Description>Start ClickGuard mouse chatter filter instantly at sign-in</Description>\r\n"
        L"  </RegistrationInfo>\r\n"
        L"  <Triggers>\r\n"
        L"    <LogonTrigger>\r\n"
        L"      <Enabled>true</Enabled>\r\n"
        L"      <UserId>" + escSid + L"</UserId>\r\n"
        L"      <Delay>PT0S</Delay>\r\n"
        L"    </LogonTrigger>\r\n"
        L"  </Triggers>\r\n"
        L"  <Principals>\r\n"
        L"    <Principal id=\"Author\">\r\n"
        L"      <UserId>" + escSid + L"</UserId>\r\n"
        L"      <LogonType>InteractiveToken</LogonType>\r\n"
        L"      <RunLevel>LeastPrivilege</RunLevel>\r\n"
        L"    </Principal>\r\n"
        L"  </Principals>\r\n"
        L"  <Settings>\r\n"
        L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
        L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
        L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
        L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
        L"    <StartWhenAvailable>false</StartWhenAvailable>\r\n"
        L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
        L"    <IdleSettings>\r\n"
        L"      <StopOnIdleEnd>false</StopOnIdleEnd>\r\n"
        L"      <RestartOnIdle>false</RestartOnIdle>\r\n"
        L"    </IdleSettings>\r\n"
        L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
        L"    <Enabled>true</Enabled>\r\n"
        L"    <Hidden>false</Hidden>\r\n"
        L"    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n"
        L"    <WakeToRun>false</WakeToRun>\r\n"
        L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
        L"    <Priority>4</Priority>\r\n"
        L"  </Settings>\r\n"
        L"  <Actions Context=\"Author\">\r\n"
        L"    <Exec>\r\n"
        L"      <Command>&quot;" + escExe + L"&quot;</Command>\r\n"
        L"      <Arguments>--tray</Arguments>\r\n"
        L"      <WorkingDirectory>" + escDir + L"</WorkingDirectory>\r\n"
        L"    </Exec>\r\n"
        L"  </Actions>\r\n"
        L"</Task>\r\n";

    VARIANT empty;
    VariantInit(&empty);
    BStr bname(TaskName());
    BStr bxml(xml);
    IRegisteredTask* reg = nullptr;
    HRESULT hr = root->RegisterTask(bname.get(), bxml.get(), TASK_CREATE_OR_UPDATE, empty, empty,
                                    TASK_LOGON_INTERACTIVE_TOKEN, empty, &reg);
    if (reg) reg->Release();
    root->Release();
    svc->Release();
    return SUCCEEDED(hr);
}

void DeleteScheduledStartup() {
    ITaskService* svc = nullptr;
    ITaskFolder* root = nullptr;
    if (!OpenRootTaskFolder(&svc, &root)) return;
    std::wstring name = TaskName();
    BStr bname(name);
    root->DeleteTask(bname.get(), 0);
    if (name != L"ClickGuard") {
        BStr blegacy(L"ClickGuard");
        root->DeleteTask(blegacy.get(), 0);
    }
    root->Release();
    svc->Release();
}

bool HasRunKeyStartup() {
    DWORD sz = 0;
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kValueName, RRF_RT_REG_SZ, nullptr, nullptr,
                        &sz) == ERROR_SUCCESS;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) r = p;
    CoTaskMemFree(p);
    return r;
}

std::wstring ShortcutPath() { return KnownFolder(FOLDERID_Programs) + L"\\ClickGuard.lnk"; }

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

void SetStr(HKEY root, const wchar_t* key, const wchar_t* name, const std::wstring& v) {
    RegSetKeyValueW(root, key, name, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
void SetDw(HKEY root, const wchar_t* key, const wchar_t* name, DWORD v) {
    RegSetKeyValueW(root, key, name, REG_DWORD, &v, sizeof(v));
}

std::wstring GetStr(HKEY root, const wchar_t* key, const wchar_t* name) {
    DWORD sz = 0;
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, nullptr, nullptr, &sz) != ERROR_SUCCESS ||
        sz == 0) {
        return L"";
    }
    std::wstring out(sz / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, nullptr, &out[0], &sz) != ERROR_SUCCESS)
        return L"";
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

Ver ParseVer(const std::wstring& s) {
    Ver v;
    if (s.empty()) return v;
    DWORD parts[4] = {};
    int idx = 0;
    bool haveDigit = false;
    for (size_t i = 0; i <= s.size(); ++i) {
        wchar_t c = (i < s.size()) ? s[i] : L'.';
        if (c >= L'0' && c <= L'9') {
            parts[idx] = parts[idx] * 10 + (DWORD)(c - L'0');
            haveDigit = true;
        } else if (c == L'.') {
            if (++idx >= 4) break;
        } else {
            break;
        }
    }
    if (!haveDigit) return v;
    v.major = parts[0];
    v.minor = parts[1];
    v.patch = parts[2];
    v.build = parts[3];
    v.valid = true;
    return v;
}

bool CreateShortcut(const std::wstring& target, const std::wstring& lnk) {
    IShellLinkW* sl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                (void**)&sl)))
        return false;
    sl->SetPath(target.c_str());
    sl->SetDescription(L"Fix mouse double-click chatter");
    sl->SetIconLocation(target.c_str(), 0);
    std::wstring dir = target.substr(0, target.find_last_of(L'\\'));
    sl->SetWorkingDirectory(dir.c_str());
    IPersistFile* pf = nullptr;
    bool ok = false;
    if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void**)&pf))) {
        ok = SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
        pf->Release();
    }
    sl->Release();
    return ok;
}

std::wstring LastErrorText(DWORD e) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, (LPWSTR)&buf, 0, nullptr);
    std::wstring s = buf ? buf : L"Unknown error";
    LocalFree(buf);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' '))
        s.pop_back();
    return s;
}

std::wstring ProcessImagePath(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[MAX_PATH * 4];
    DWORD sz = ARRAYSIZE(buf);
    std::wstring out;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz) && sz > 0) out.assign(buf, sz);
    CloseHandle(h);
    return out;
}

struct EnumCtx {
    DWORD selfPid = 0;
    DWORD skipPid = 0;
    std::wstring onlyPath;
    std::vector<DWORD> pids;
};

void AddUniquePid(std::vector<DWORD>& pids, DWORD pid) {
    if (!pid) return;
    for (DWORD p : pids)
        if (p == pid) return;
    pids.push_back(pid);
}

BOOL CALLBACK EnumClickGuardWnds(HWND hwnd, LPARAM lp) {
    wchar_t cls[64] = {};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return TRUE;
    if (lstrcmpiW(cls, kWndClass) != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    if (!pid || pid == ctx->selfPid || pid == ctx->skipPid) return TRUE;
    if (!ctx->onlyPath.empty()) {
        std::wstring img = ProcessImagePath(pid);
        if (!img.empty() && lstrcmpiW(img.c_str(), ctx->onlyPath.c_str()) != 0) return TRUE;
    }
    AddUniquePid(ctx->pids, pid);
    PostMessageW(hwnd, kMsgAppExit, 0, 0);
    return TRUE;
}

Ver g_verCache;
bool g_verCacheValid = false;
DWORD g_verCacheWriteLow = 0;
DWORD g_verCacheWriteHigh = 0;
DWORD g_verCacheSizeHigh = 0;
DWORD g_verCacheSizeLow = 0;

void InvalidateInstalledVersionCache() {
    g_verCacheValid = false;
    g_verCache = Ver{};
}

std::wstring BaseName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
}

std::vector<DWORD> FindMatchingPids(DWORD selfPid, DWORD skipPid, const std::wstring& onlyPath) {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    const std::wstring onlyName = onlyPath.empty() ? L"" : BaseName(onlyPath);
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            DWORD pid = pe.th32ProcessID;
            if (!pid || pid == selfPid || pid == skipPid) continue;
            if (!onlyPath.empty()) {
                if (lstrcmpiW(pe.szExeFile, onlyName.c_str()) == 0) {
                    std::wstring img = ProcessImagePath(pid);
                    if (!img.empty() && lstrcmpiW(img.c_str(), onlyPath.c_str()) == 0)
                        AddUniquePid(pids, pid);
                }
            } else if (_wcsnicmp(pe.szExeFile, L"ClickGuard", 10) == 0) {
                AddUniquePid(pids, pid);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

void ClearAttributes(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    if (a != INVALID_FILE_ATTRIBUTES &&
        (a & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
}

bool TryReplaceFile(const std::wstring& src, const std::wstring& dst, DWORD& lastErr) {
    lastErr = 0;
    size_t slash = dst.find_last_of(L'\\');
    if (slash != std::wstring::npos) {
        std::wstring dir = dst.substr(0, slash);
        int rc = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        if (rc != ERROR_SUCCESS && rc != ERROR_ALREADY_EXISTS && rc != ERROR_FILE_EXISTS) {
            lastErr = (DWORD)rc;
            return false;
        }
    }

    const std::wstring oldDefault = dst + L".old";
    ClearAttributes(dst);
    ClearAttributes(oldDefault);
    DeleteFileW(oldDefault.c_str());

    for (int attempt = 0; attempt < 3; ++attempt) {
        if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            InvalidateInstalledVersionCache();
            lastErr = 0;
            return true;
        }
        DeleteFileW(dst.c_str());
        if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            InvalidateInstalledVersionCache();
            lastErr = 0;
            return true;
        }

        // NTFS allows renaming a running/mapped executable aside even when overwrite fails.
        std::wstring aside = oldDefault;
        if (Exists(aside) && !DeleteFileW(aside.c_str()))
            aside = dst + L"." + std::to_wstring(GetTickCount64()) + L".old";
        if (MoveFileExW(dst.c_str(), aside.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
                if (!DeleteFileW(aside.c_str()))
                    MoveFileExW(aside.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                InvalidateInstalledVersionCache();
                lastErr = 0;
                return true;
            }
            lastErr = GetLastError();
            MoveFileExW(aside.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
        } else {
            lastErr = GetLastError();
        }
        if (attempt < 2) Sleep(80);
    }
    return false;
}

void WriteRegistration(const std::wstring& dir, const std::wstring& dst, bool enableStartup,
                       bool forceRefresh, const std::wstring& displayVer = L"") {
    if (forceRefresh || !Exists(ShortcutPath())) CreateShortcut(dst, ShortcutPath());

    SetStr(HKEY_CURRENT_USER, kArpKey, L"DisplayName", L"ClickGuard");
    SetStr(HKEY_CURRENT_USER, kArpKey, L"DisplayVersion",
           displayVer.empty() ? std::wstring(APP_VERSION_W) : displayVer);
    SetStr(HKEY_CURRENT_USER, kArpKey, L"Publisher", L"ClickGuard");
    SetStr(HKEY_CURRENT_USER, kArpKey, L"DisplayIcon", dst + L",0");
    SetStr(HKEY_CURRENT_USER, kArpKey, L"InstallLocation", dir);
    SetStr(HKEY_CURRENT_USER, kArpKey, L"UninstallString", L"\"" + dst + L"\" --uninstall");
    SetStr(HKEY_CURRENT_USER, kArpKey, L"QuietUninstallString", L"\"" + dst + L"\" --uninstall");
    SetDw(HKEY_CURRENT_USER, kArpKey, L"NoModify", 1);
    SetDw(HKEY_CURRENT_USER, kArpKey, L"NoRepair", 1);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &fad))
        SetDw(HKEY_CURRENT_USER, kArpKey, L"EstimatedSize", (fad.nFileSizeLow + 1023) / 1024);

    if (enableStartup && (forceRefresh || HasRunKeyStartup() || !ScheduledStartupUpToDate(dst)))
        SetStartup(true);
}

void ClearPendingUpdate() {
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kSettingsKey, kPendingVerVal);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kSettingsKey, kPendingSrcVal);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunOnceKey, kRunOnceName);
}

std::wstring StageUpdateCopy(const std::wstring& src, const std::wstring& dir) {
    std::wstring cand1 = dir + L"\\ClickGuard.update.exe";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    ClearAttributes(cand1);
    if (CopyFileW(src.c_str(), cand1.c_str(), FALSE)) return cand1;

    std::wstring cand2 = KnownFolder(FOLDERID_LocalAppData) + L"\\ClickGuard.update.exe";
    ClearAttributes(cand2);
    if (CopyFileW(src.c_str(), cand2.c_str(), FALSE)) return cand2;
    return L"";
}

bool RequestWindowsReboot() {
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        TOKEN_PRIVILEGES tp = {};
        if (LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) {
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
        }
        CloseHandle(tok);
    }
    if (ExitWindowsEx(EWX_REBOOT, SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_UPGRADE))
        return true;

    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + sys + L"\\shutdown.exe\" /r /t 0";
    STARTUPINFOW si = {sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::wstring mut = cmd;
    if (CreateProcessW(nullptr, &mut[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys,
                       &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

void ScheduleSelfDeleteFile(const std::wstring& path) {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + sys + L"\\cmd.exe\" /d /c for /l %i in (1,1,15) do (" +
                       L"ping -n 2 127.0.0.1 >nul & del /f /q \"" + path + L"\" 2>nul & " +
                       L"if not exist \"" + path + L"\" exit)";
    STARTUPINFOW si = {sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::wstring mut = cmd;
    if (CreateProcessW(nullptr, &mut[0], nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, sys, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

bool LaunchExe(const std::wstring& exe, const std::wstring& args) {
    std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
    std::wstring cmd = L"\"" + exe + L"\"" + (args.empty() ? L"" : (L" " + args));
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si,
                        &pi)) {
        return false;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

}  // namespace

int Ver::Compare(const Ver& o) const {
    if (major != o.major) return major < o.major ? -1 : 1;
    if (minor != o.minor) return minor < o.minor ? -1 : 1;
    if (patch != o.patch) return patch < o.patch ? -1 : 1;
    if (build != o.build) return build < o.build ? -1 : 1;
    return 0;
}

std::wstring Ver::ToString() const {
    wchar_t b[64];
    if (build > 0) swprintf(b, ARRAYSIZE(b), L"%lu.%lu.%lu.%lu", major, minor, patch, build);
    else swprintf(b, ARRAYSIZE(b), L"%lu.%lu.%lu", major, minor, patch);
    return b;
}

std::wstring SelfPath() {
    static const std::wstring cached = []() {
        wchar_t b[MAX_PATH * 4];
        DWORD n = GetModuleFileNameW(nullptr, b, ARRAYSIZE(b));
        return std::wstring(b, n);
    }();
    return cached;
}

std::wstring InstallDir() {
    static const std::wstring cached = KnownFolder(FOLDERID_LocalAppData) + L"\\Programs\\ClickGuard";
    return cached;
}

std::wstring InstalledExe() {
    static const std::wstring cached = InstallDir() + L"\\ClickGuard.exe";
    return cached;
}

bool IsInstalled() { return Exists(InstalledExe()); }

bool RunningFromInstall() { return lstrcmpiW(SelfPath().c_str(), InstalledExe().c_str()) == 0; }

Ver SelfVersion() {
    Ver v;
    DWORD nums[4] = {APP_VERSION_NUM};
    v.major = nums[0];
    v.minor = nums[1];
    v.patch = nums[2];
    v.build = nums[3];
    v.valid = true;
    return v;
}

Ver FileVersion(const std::wstring& path) {
    Ver v;
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (sz == 0) return v;
    std::vector<BYTE> data(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, data.data())) return v;
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&fi), &len) || !fi ||
        len < sizeof(VS_FIXEDFILEINFO)) {
        return v;
    }
    v.major = HIWORD(fi->dwFileVersionMS);
    v.minor = LOWORD(fi->dwFileVersionMS);
    v.patch = HIWORD(fi->dwFileVersionLS);
    v.build = LOWORD(fi->dwFileVersionLS);
    v.valid = true;
    return v;
}

Ver InstalledVersion() {
    if (RunningFromInstall()) return SelfVersion();
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    const std::wstring& exe = InstalledExe();
    if (!GetFileAttributesExW(exe.c_str(), GetFileExInfoStandard, &fad)) {
        InvalidateInstalledVersionCache();
        return Ver{};
    }
    if (g_verCacheValid &&
        fad.ftLastWriteTime.dwLowDateTime == g_verCacheWriteLow &&
        fad.ftLastWriteTime.dwHighDateTime == g_verCacheWriteHigh &&
        fad.nFileSizeHigh == g_verCacheSizeHigh &&
        fad.nFileSizeLow == g_verCacheSizeLow) {
        return g_verCache;
    }
    Ver v = FileVersion(exe);
    if (!v.valid) v = ParseVer(GetStr(HKEY_CURRENT_USER, kArpKey, L"DisplayVersion"));
    g_verCache = v;
    g_verCacheWriteLow = fad.ftLastWriteTime.dwLowDateTime;
    g_verCacheWriteHigh = fad.ftLastWriteTime.dwHighDateTime;
    g_verCacheSizeHigh = fad.nFileSizeHigh;
    g_verCacheSizeLow = fad.nFileSizeLow;
    g_verCacheValid = true;
    return v;
}

bool IsUpdateAvailable() {
    if (!IsInstalled() || RunningFromInstall()) return false;
    Ver iv = InstalledVersion();
    if (!iv.valid) return true;
    return SelfVersion().Compare(iv) > 0;
}

bool ShouldReplaceRunningInstance(HWND otherWnd) {
    if (!otherWnd) return false;
    DWORD otherPid = 0;
    GetWindowThreadProcessId(otherWnd, &otherPid);
    if (!otherPid || otherPid == GetCurrentProcessId()) return false;
    std::wstring otherPath = ProcessImagePath(otherPid);
    if (otherPath.empty() || lstrcmpiW(SelfPath().c_str(), otherPath.c_str()) == 0) return false;
    Ver otherVer = FileVersion(otherPath);
    if (!otherVer.valid) return true;
    return SelfVersion().Compare(otherVer) > 0;
}

bool StopOtherInstances(bool allowTerminate, DWORD skipPid, const std::wstring& onlyPath) {
    const DWORD selfPid = GetCurrentProcessId();
    EnumCtx ctx;
    ctx.selfPid = selfPid;
    ctx.skipPid = skipPid;
    ctx.onlyPath = onlyPath;
    EnumWindows(EnumClickGuardWnds, reinterpret_cast<LPARAM>(&ctx));

    auto procs = FindMatchingPids(selfPid, skipPid, onlyPath);
    for (DWORD p : procs) AddUniquePid(ctx.pids, p);
    if (ctx.pids.empty()) return true;

    // Wait directly on SYNCHRONIZE handles (0% CPU, wakes immediately on exit).
    std::vector<HANDLE> waitHandles;
    for (DWORD pid : ctx.pids) {
        if (waitHandles.size() >= MAXIMUM_WAIT_OBJECTS) break;
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (h) waitHandles.push_back(h);
    }
    if (!waitHandles.empty()) {
        WaitForMultipleObjects((DWORD)waitHandles.size(), waitHandles.data(), TRUE, 1500);
        for (HANDLE h : waitHandles) CloseHandle(h);
    }

    auto rem = FindMatchingPids(selfPid, skipPid, onlyPath);
    if (rem.empty()) return true;
    if (!allowTerminate) return false;

    for (DWORD p : ctx.pids) AddUniquePid(rem, p);
    bool allGone = true;
    for (DWORD pid : rem) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!h) {
            // Confirm it didn't already exit.
            HANDLE q = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (q) {
                DWORD ec = 0;
                if (GetExitCodeProcess(q, &ec) && ec == STILL_ACTIVE) allGone = false;
                CloseHandle(q);
            }
            continue;
        }
        TerminateProcess(h, 0);
        if (WaitForSingleObject(h, 2000) != WAIT_OBJECT_0) allGone = false;
        CloseHandle(h);
    }
    if (!allGone) return false;
    return FindMatchingPids(selfPid, skipPid, onlyPath).empty();
}

void DeleteMatchingFiles(const std::wstring& dir, const wchar_t* pattern,
                         const std::wstring& skipPath) {
    if (dir.empty()) return;
    std::wstring fullPat = dir + (dir.back() == L'\\' ? L"" : L"\\") + pattern;
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(fullPat.c_str(), &fd);
    if (fh == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring p = dir + (dir.back() == L'\\' ? L"" : L"\\") + fd.cFileName;
        if (lstrcmpiW(p.c_str(), skipPath.c_str()) != 0) {
            ClearAttributes(p);
            DeleteFileW(p.c_str());
        }
    } while (FindNextFileW(fh, &fd));
    FindClose(fh);
}

std::wstring TempDir() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetTempPathW(ARRAYSIZE(buf), buf);
    if (n == 0 || n >= ARRAYSIZE(buf)) return L"";
    std::wstring out(buf, n);
    while (out.size() > 3 && out.back() == L'\\') out.pop_back();
    return out;
}

void CleanupStaleUpdateFiles() {
    const std::wstring self = SelfPath();
    const std::wstring dir = InstallDir();
    DeleteMatchingFiles(dir, L"*.old", self);
    const std::wstring staged1 = dir + L"\\ClickGuard.update.exe";
    const std::wstring staged2 = KnownFolder(FOLDERID_LocalAppData) + L"\\ClickGuard.update.exe";
    if (lstrcmpiW(staged1.c_str(), self.c_str()) != 0) { ClearAttributes(staged1); DeleteFileW(staged1.c_str()); }
    if (lstrcmpiW(staged2.c_str(), self.c_str()) != 0) { ClearAttributes(staged2); DeleteFileW(staged2.c_str()); }
    const std::wstring tmp = TempDir();
    DeleteMatchingFiles(tmp, L"ClickGuard-update*.part", self);
    DeleteMatchingFiles(tmp, L"ClickGuard-update*.exe", self);
}

bool GetStartup() { return HasScheduledStartup() || HasRunKeyStartup(); }

void SetStartup(bool on) {
    if (on) {
        std::wstring exe = IsInstalled() ? InstalledExe() : SelfPath();
        // Prefer a 0-second per-user Task Scheduler logon task (bypasses Explorer's
        // Run-key startup delay); fall back to HKCU\...\Run if Task Scheduler fails.
        if (CreateScheduledStartup(exe)) {
            RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kValueName);
        } else {
            SetStr(HKEY_CURRENT_USER, kRunKey, kValueName, L"\"" + exe + L"\" --tray");
        }
    } else {
        DeleteScheduledStartup();
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kValueName);
    }
}

void MigrateLegacyStartup() {
    if (HasRunKeyStartup()) SetStartup(true);
}

int RunElevatedUpdate(const std::wstring& dst, DWORD callerPid) {
    StopOtherInstances(true, callerPid, dst);
    DWORD err = 0;
    if (TryReplaceFile(SelfPath(), dst, err)) return 0;

    // Even as admin the file couldn't be replaced live: schedule kernel boot-time replace.
    size_t slash = dst.find_last_of(L'\\');
    std::wstring dir = (slash == std::wstring::npos) ? InstallDir() : dst.substr(0, slash);
    std::wstring staged = StageUpdateCopy(SelfPath(), dir);
    if (!staged.empty() &&
        MoveFileExW(staged.c_str(), dst.c_str(),
                    MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING)) {
        return 2;
    }
    return 3;
}

InstallResult InstallOrUpdate(HWND owner) {
    InstallResult res;
    const std::wstring dir = InstallDir();
    const std::wstring dst = InstalledExe();
    const bool wasInstalled = IsInstalled();
    res.wasUpdate = wasInstalled && IsUpdateAvailable();
    const bool enableStartup = wasInstalled ? GetStartup() : true;

    if (RunningFromInstall()) {
        ClearPendingUpdate();
        CleanupStaleUpdateFiles();
        WriteRegistration(dir, dst, enableStartup, true);
        res.status = InstallStatus::UpdatedLive;
        return res;
    }

    // Stage 1: Stop conflicting instances and replace normally (with NTFS rename-aside).
    StopOtherInstances(true, 0);
    DWORD err = 0;
    if (TryReplaceFile(SelfPath(), dst, err)) {
        ClearPendingUpdate();
        CleanupStaleUpdateFiles();
        WriteRegistration(dir, dst, enableStartup, !wasInstalled);
        res.status = InstallStatus::UpdatedLive;
        return res;
    }

    // Stage 2: Auto-escalate to administrator via UAC to close elevated locks / replace file.
    std::wstring params =
        L"--elevated-update \"" + dst + L"\" --caller-pid " + std::to_wstring(GetCurrentProcessId());
    SHELLEXECUTEINFOW sei = {sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = owner;
    sei.lpVerb = L"runas";
    sei.lpFile = SelfPath().c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        DWORD se = GetLastError();
        if (se == ERROR_CANCELLED) {
            int ans = MessageBoxW(
                owner,
                L"Administrator permission was canceled, so ClickGuard couldn't replace the old file right now.\n\n"
                L"Schedule the update for your next Windows restart instead?",
                L"ClickGuard Update",
                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND);
            if (ans != IDYES) {
                res.status = InstallStatus::Canceled;
                res.errorCode = ERROR_CANCELLED;
                return res;
            }
        }
    } else if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 30000);
        DWORD exitCode = 3;
        GetExitCodeProcess(sei.hProcess, &exitCode);
        CloseHandle(sei.hProcess);
        if (exitCode == 0) {
            ClearPendingUpdate();
            CleanupStaleUpdateFiles();
            WriteRegistration(dir, dst, enableStartup, !wasInstalled);
            res.status = InstallStatus::UpdatedLive;
            return res;
        }
        err = exitCode;
    }

    // Stage 3: Stage update copy + RunOnce verification and prompt Restart Now / Later.
    std::wstring staged;
    if (err == 2 && Exists(dir + L"\\ClickGuard.update.exe")) {
        staged = dir + L"\\ClickGuard.update.exe";
    } else {
        staged = StageUpdateCopy(SelfPath(), dir);
    }
    if (staged.empty()) {
        res.status = InstallStatus::Failed;
        res.errorCode = err;
        res.message = L"Could not update ClickGuard in:\n" + dir + L"\n\n" +
                      LastErrorText(err) +
                      L"\n\nPlease delete that folder manually and run the new ClickGuard.exe.";
        return res;
    }

    SetStr(HKEY_CURRENT_USER, kSettingsKey, kPendingVerVal, APP_VERSION_W);
    SetStr(HKEY_CURRENT_USER, kSettingsKey, kPendingSrcVal, staged);
    SetStr(HKEY_CURRENT_USER, kRunOnceKey, kRunOnceName, L"\"" + staged + L"\" --finish-update");

    int ans = MessageBoxW(
        owner,
        L"ClickGuard couldn't replace the old version right now because Windows is still locking the file.\n\n"
        L"The update to v" APP_VERSION_W
        L" is ready to finish automatically after a restart.\n\n"
        L"Click Yes to restart Windows now, or No to restart later (this new version will keep running for now).",
        L"Restart to Finish Update",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND);

    res.status = InstallStatus::StagedReboot;
    res.errorCode = err;
    if (ans == IDYES) {
        res.rebootInitiated = RequestWindowsReboot();
    }
    return res;
}

bool HandlePendingUpdateOnLaunch(bool fromRunOnce, HWND owner) {
    std::wstring pendingVerStr = GetStr(HKEY_CURRENT_USER, kSettingsKey, kPendingVerVal);
    if (pendingVerStr.empty() && !fromRunOnce) return false;

    const std::wstring dir = InstallDir();
    const std::wstring dst = InstalledExe();
    std::wstring staged = GetStr(HKEY_CURRENT_USER, kSettingsKey, kPendingSrcVal);
    Ver targetVer = pendingVerStr.empty() ? SelfVersion() : ParseVer(pendingVerStr);
    bool enableStartup = IsInstalled() ? GetStartup() : true;

    // If kernel boot rename (or previous run) already installed targetVer, finalize cleanly.
    Ver cur = InstalledVersion();
    if (cur.valid && targetVer.valid && cur.Compare(targetVer) >= 0) {
        ClearPendingUpdate();
        CleanupStaleUpdateFiles();
        WriteRegistration(dir, dst, enableStartup, false);
        if (fromRunOnce) {
            bool launched = LaunchExe(dst, L"--updated");
            if (lstrcmpiW(SelfPath().c_str(), dst.c_str()) != 0) ScheduleSelfDeleteFile(SelfPath());
            return launched;
        }
        return false;
    }

    // Try finishing the replacement now (after reboot, file locks are normally gone).
    std::wstring src = (!staged.empty() && Exists(staged)) ? staged : SelfPath();
    if (lstrcmpiW(src.c_str(), dst.c_str()) != 0 && Exists(src)) {
        StopOtherInstances(true, GetCurrentProcessId(), dst);
        DWORD err = 0;
        if (TryReplaceFile(src, dst, err)) {
            cur = InstalledVersion();
            if (cur.valid && targetVer.valid && cur.Compare(targetVer) >= 0) {
                ClearPendingUpdate();
                WriteRegistration(dir, dst, enableStartup, false);
                bool launched = LaunchExe(dst, L"--updated");
                if (lstrcmpiW(SelfPath().c_str(), dst.c_str()) != 0)
                    ScheduleSelfDeleteFile(SelfPath());
                else
                    CleanupStaleUpdateFiles();
                return launched;
            }
        }
    }

    // Stage 4: Still stuck after restart — clear pending flag and ask user to delete manually.
    ClearPendingUpdate();
    std::wstring msg =
        L"ClickGuard still could not update after restarting Windows.\n\n"
        L"Please delete the old ClickGuard folder manually, then run the new ClickGuard.exe to install:\n\n" +
        dir + L"\n\nOpen that folder in File Explorer now?";
    int ans = MessageBoxW(owner, msg.c_str(), L"ClickGuard Update Failed",
                          MB_YESNO | MB_ICONERROR | MB_SETFOREGROUND);
    if (ans == IDYES) {
        ShellExecuteW(owner, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (fromRunOnce && lstrcmpiW(SelfPath().c_str(), dst.c_str()) != 0)
        ScheduleSelfDeleteFile(SelfPath());
    return false;
}

void RemoveRegistration() {
    ClearPendingUpdate();
    DeleteScheduledStartup();
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kValueName);
    RegDeleteTreeW(HKEY_CURRENT_USER, kArpKey);
    RegDeleteKeyW(HKEY_CURRENT_USER, kArpKey);
    RegDeleteTreeW(HKEY_CURRENT_USER, kSettingsKey);
    RegDeleteKeyW(HKEY_CURRENT_USER, kSettingsKey);
    DeleteFileW(ShortcutPath().c_str());
}

void RemoveFiles() {
    const std::wstring dir = InstallDir();
    if (!RunningFromInstall()) {
        ClearAttributes(InstalledExe());
        DeleteFileW(InstalledExe().c_str());
        InvalidateInstalledVersionCache();
        CleanupStaleUpdateFiles();
        RemoveDirectoryW(dir.c_str());
        return;
    }
    // We can't delete our own exe while running: let a hidden cmd retry for a
    // few seconds after we exit.
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + sys + L"\\cmd.exe\" /d /c for /l %i in (1,1,15) do (" +
                       L"ping -n 2 127.0.0.1 >nul & rmdir /s /q \"" + dir + L"\" 2>nul & " +
                       L"if not exist \"" + dir + L"\" exit)";
    STARTUPINFOW si = {sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::wstring mutableCmd = cmd;
    if (CreateProcessW(nullptr, &mutableCmd[0], nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, sys, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

namespace {

const wchar_t* kGitHubApiLatestUrl =
    L"https://api.github.com/repos/petrustjoi/ClickGuard/releases/latest";
const wchar_t* kGitHubWebLatestUrl =
    L"https://github.com/petrustjoi/ClickGuard/releases/latest";
const wchar_t* kGitHubDownloadBase =
    L"https://github.com/petrustjoi/ClickGuard/releases/download/";

std::wstring ToLowerW(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    }
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
    return out;
}

std::wstring StripLeadingV(const std::wstring& tag) {
    if (!tag.empty() && (tag[0] == L'v' || tag[0] == L'V')) return tag.substr(1);
    return tag;
}

struct ReleaseAsset {
    std::wstring name;
    std::wstring url;
    uint64_t size = 0;
};

struct ReleaseInfo {
    std::wstring tagName;
    bool draft = false;
    bool prerelease = false;
    std::vector<ReleaseAsset> assets;
};

class JsonReader {
  public:
    explicit JsonReader(const std::string& s) : s_(s) {}

    bool ParseRelease(ReleaseInfo& out) {
        SkipWs();
        if (!Consume('{')) return false;
        SkipWs();
        if (Consume('}')) return true;
        for (;;) {
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (!Consume(':')) return false;
            SkipWs();
            if (key == "tag_name") {
                std::string v;
                if (!ParseString(v)) return false;
                out.tagName = Utf8ToWide(v);
            } else if (key == "draft") {
                if (!ParseBool(out.draft)) return false;
            } else if (key == "prerelease") {
                if (!ParseBool(out.prerelease)) return false;
            } else if (key == "assets") {
                if (!ParseAssets(out.assets)) return false;
            } else {
                if (!SkipValue(0)) return false;
            }
            SkipWs();
            if (Consume('}')) return true;
            if (!Consume(',')) return false;
            SkipWs();
        }
    }

  private:
    const std::string& s_;
    size_t p_ = 0;

    void SkipWs() {
        while (p_ < s_.size()) {
            char c = s_[p_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++p_;
            else break;
        }
    }
    bool Consume(char ch) {
        if (p_ < s_.size() && s_[p_] == ch) { ++p_; return true; }
        return false;
    }
    bool ParseHex4(uint32_t& out) {
        if (p_ + 4 > s_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[p_++];
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (uint32_t)(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') d = (uint32_t)(10 + c - 'A');
            else return false;
            out = (out << 4) | d;
        }
        return true;
    }
    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back((char)cp);
        } else if (cp <= 0x7FF) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    bool ParseString(std::string& out) {
        out.clear();
        if (!Consume('"')) return false;
        while (p_ < s_.size()) {
            char c = s_[p_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (p_ >= s_.size()) return false;
                char e = s_[p_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!ParseHex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && p_ + 6 <= s_.size() &&
                            s_[p_] == '\\' && s_[p_ + 1] == 'u') {
                            size_t saved = p_;
                            p_ += 2;
                            uint32_t low = 0;
                            if (ParseHex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            } else {
                                p_ = saved;
                            }
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool ParseBool(bool& out) {
        if (s_.compare(p_, 4, "true") == 0) { out = true; p_ += 4; return true; }
        if (s_.compare(p_, 5, "false") == 0) { out = false; p_ += 5; return true; }
        return false;
    }
    bool ParseUint64(uint64_t& out) {
        out = 0;
        size_t start = p_;
        while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') {
            out = out * 10 + (uint64_t)(s_[p_++] - '0');
        }
        return p_ > start;
    }
    bool ParseAssets(std::vector<ReleaseAsset>& out) {
        if (!Consume('[')) return false;
        SkipWs();
        if (Consume(']')) return true;
        for (;;) {
            SkipWs();
            if (!Consume('{')) return false;
            SkipWs();
            ReleaseAsset a;
            if (!Consume('}')) {
                for (;;) {
                    std::string k;
                    if (!ParseString(k)) return false;
                    SkipWs();
                    if (!Consume(':')) return false;
                    SkipWs();
                    if (k == "name") {
                        std::string v;
                        if (!ParseString(v)) return false;
                        a.name = Utf8ToWide(v);
                    } else if (k == "browser_download_url") {
                        std::string v;
                        if (!ParseString(v)) return false;
                        a.url = Utf8ToWide(v);
                    } else if (k == "size") {
                        if (!ParseUint64(a.size)) return false;
                    } else {
                        if (!SkipValue(0)) return false;
                    }
                    SkipWs();
                    if (Consume('}')) break;
                    if (!Consume(',')) return false;
                    SkipWs();
                }
            }
            if (!a.name.empty() && !a.url.empty()) out.push_back(a);
            SkipWs();
            if (Consume(']')) return true;
            if (!Consume(',')) return false;
        }
    }
    bool SkipNumber() {
        Consume('-');
        size_t digits = 0;
        while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') { ++p_; ++digits; }
        if (digits == 0) return false;
        if (Consume('.')) {
            size_t frac = 0;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') { ++p_; ++frac; }
            if (frac == 0) return false;
        }
        if (Consume('e') || Consume('E')) {
            if (!Consume('+')) Consume('-');
            size_t exp = 0;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') { ++p_; ++exp; }
            if (exp == 0) return false;
        }
        return true;
    }
    bool SkipValue(int depth) {
        if (depth > 64 || p_ >= s_.size()) return false;
        char c = s_[p_];
        if (c == '"') { std::string tmp; return ParseString(tmp); }
        if (c == '{') {
            ++p_;
            SkipWs();
            if (Consume('}')) return true;
            for (;;) {
                std::string k;
                if (!ParseString(k)) return false;
                SkipWs();
                if (!Consume(':')) return false;
                SkipWs();
                if (!SkipValue(depth + 1)) return false;
                SkipWs();
                if (Consume('}')) return true;
                if (!Consume(',')) return false;
                SkipWs();
            }
        }
        if (c == '[') {
            ++p_;
            SkipWs();
            if (Consume(']')) return true;
            for (;;) {
                SkipWs();
                if (!SkipValue(depth + 1)) return false;
                SkipWs();
                if (Consume(']')) return true;
                if (!Consume(',')) return false;
            }
        }
        if (c == 't' && s_.compare(p_, 4, "true") == 0) { p_ += 4; return true; }
        if (c == 'f' && s_.compare(p_, 5, "false") == 0) { p_ += 5; return true; }
        if (c == 'n' && s_.compare(p_, 4, "null") == 0) { p_ += 4; return true; }
        return SkipNumber();
    }
};

void EraseAll(std::wstring& s, const wchar_t* sub) {
    size_t len = wcslen(sub);
    size_t pos = 0;
    while ((pos = s.find(sub, pos)) != std::wstring::npos) {
        s.erase(pos, len);
    }
}

bool ContainsAny(const std::wstring& s, std::initializer_list<const wchar_t*> needles) {
    for (const wchar_t* n : needles) {
        if (s.find(n) != std::wstring::npos) return true;
    }
    return false;
}

int ScoreExeAsset(const std::wstring& name, CpuArch arch) {
    std::wstring low = ToLowerW(name);
    if (low.size() < 4 || low.compare(low.size() - 4, 4, L".exe") != 0) return -1;

    const bool hasArm64 = ContainsAny(low, {L"arm64", L"aarch64"});
    const bool hasX64 = ContainsAny(
        low, {L"x64", L"amd64", L"win64", L"x86_64", L"x86-64", L"64bit", L"64-bit"});
    std::wstring noX64 = low;
    EraseAll(noX64, L"x86_64");
    EraseAll(noX64, L"x86-64");
    const bool hasX86 = ContainsAny(
        noX64, {L"x86", L"win32", L"i686", L"i386", L"32bit", L"32-bit"});
    const bool isUntagged = !hasArm64 && !hasX64 && !hasX86;
    const int bonus = (low.rfind(L"clickguard", 0) == 0) ? 5 : 0;

    switch (arch) {
        case CpuArch::X64:
            if (hasArm64) return -1;
            if (hasX64) return 100 + bonus;
            if (isUntagged) return 80 + bonus;
            if (hasX86) return 20 + bonus;
            return -1;
        case CpuArch::ARM64:
            if (hasArm64) return 100 + bonus;
            if (hasX64) return 80 + bonus;
            if (isUntagged) return 70 + bonus;
            if (hasX86) return 30 + bonus;
            return -1;
        case CpuArch::X86:
            if (hasArm64 || hasX64) return -1;
            if (hasX86) return 100 + bonus;
            if (isUntagged) return 40 + bonus;
            return -1;
    }
    return -1;
}

uint16_t ReadLe16(const BYTE* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
uint32_t ReadLe32(const BYTE* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool ValidateDownloadedPe(const std::wstring& path, CpuArch arch, std::wstring& outErr) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        outErr = L"Could not read the downloaded file.";
        return false;
    }
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 65536 || sz.QuadPart > 100LL * 1024 * 1024) {
        CloseHandle(h);
        outErr = L"Downloaded file size is unexpected.";
        return false;
    }
    BYTE dos[64] = {};
    DWORD rd = 0;
    if (!ReadFile(h, dos, sizeof(dos), &rd, nullptr) || rd != sizeof(dos) ||
        ReadLe16(dos) != 0x5A4D) {
        CloseHandle(h);
        outErr = L"Downloaded file is not a valid Windows executable.";
        return false;
    }
    uint32_t lfanew = ReadLe32(dos + 60);
    if (lfanew < 64 || (int64_t)lfanew + 24 > sz.QuadPart) {
        CloseHandle(h);
        outErr = L"Downloaded executable header is invalid.";
        return false;
    }
    LARGE_INTEGER off = {};
    off.QuadPart = (LONGLONG)lfanew;
    BYTE nt[24] = {};
    if (!SetFilePointerEx(h, off, nullptr, FILE_BEGIN) ||
        !ReadFile(h, nt, sizeof(nt), &rd, nullptr) || rd != sizeof(nt) ||
        ReadLe32(nt) != 0x00004550) {
        CloseHandle(h);
        outErr = L"Downloaded file has an invalid PE signature.";
        return false;
    }
    CloseHandle(h);

    const uint16_t machine = ReadLe16(nt + 4);
    const uint16_t characteristics = ReadLe16(nt + 22);
    if ((characteristics & 0x0002) == 0 || (characteristics & 0x2000) != 0) {
        outErr = L"Downloaded file is not a runnable Windows app.";
        return false;
    }
    bool archOk = false;
    switch (arch) {
        case CpuArch::X64: archOk = (machine == 0x8664 || machine == 0x014C); break;
        case CpuArch::ARM64: archOk = (machine == 0xAA64 || machine == 0x8664 || machine == 0x014C); break;
        case CpuArch::X86: archOk = (machine == 0x014C); break;
    }
    if (!archOk) {
        outErr = L"Downloaded executable does not match your CPU architecture.";
        return false;
    }
    return true;
}

struct HttpHandle {
    HINTERNET h = nullptr;
    explicit HttpHandle(HINTERNET handle = nullptr) : h(handle) {}
    ~HttpHandle() { if (h) WinHttpCloseHandle(h); }
    HttpHandle(const HttpHandle&) = delete;
    HttpHandle& operator=(const HttpHandle&) = delete;
    operator HINTERNET() const { return h; }
};

struct ParsedUrl {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool secure = false;
};

bool CrackUrl(const std::wstring& url, ParsedUrl& out) {
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) return false;
    if (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP) return false;
    out.secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out.port = uc.nPort;
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0)
        out.path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (out.path.empty()) out.path = L"/";
    return !out.host.empty();
}

HINTERNET OpenHttpSession() {
    const wchar_t* ua = L"ClickGuard/" APP_VERSION_W;
    HINTERNET s = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) {
        s = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (s) WinHttpSetTimeouts(s, 8000, 10000, 15000, 20000);
    return s;
}

bool QueryHttpStatus(HINTERNET hReq, DWORD& outStatus) {
    outStatus = 0;
    DWORD sz = sizeof(outStatus);
    return WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                               WINHTTP_HEADER_NAME_BY_INDEX, &outStatus, &sz,
                               WINHTTP_NO_HEADER_INDEX) != FALSE;
}

bool HttpGetString(HINTERNET hSess, const std::wstring& url, const wchar_t* acceptHeader,
                   DWORD& outStatus, std::string& outBody, std::wstring& outErr) {
    outStatus = 0;
    outBody.clear();
    ParsedUrl u;
    if (!CrackUrl(url, u)) {
        outErr = L"Invalid update URL.";
        return false;
    }
    HttpHandle hConn(WinHttpConnect(hSess, u.host.c_str(), u.port, 0));
    if (!hConn) {
        outErr = L"Could not connect to GitHub. Check your internet connection.";
        return false;
    }
    DWORD reqFlags = u.secure ? WINHTTP_FLAG_SECURE : 0;
    HttpHandle hReq(WinHttpOpenRequest(hConn, L"GET", u.path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       reqFlags));
    if (!hReq) {
        outErr = L"Could not create update request.";
        return false;
    }
    if (acceptHeader) {
        WinHttpAddRequestHeaders(hReq, acceptHeader, (DWORD)-1,
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
#ifdef WINHTTP_OPTION_REDIRECT_POLICY
    if (u.secure) {
        DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof(pol));
    }
#endif
    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
                            0) ||
        !WinHttpReceiveResponse(hReq, nullptr)) {
        outErr = L"Could not reach GitHub. Check your internet connection.";
        return false;
    }
    if (!QueryHttpStatus(hReq, outStatus)) {
        outErr = L"Could not read response from GitHub.";
        return false;
    }
    std::vector<char> chunk(16384);
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
        if (outBody.size() > 4 * 1024 * 1024) break;
        DWORD toRead = avail < chunk.size() ? avail : (DWORD)chunk.size();
        DWORD read = 0;
        if (!WinHttpReadData(hReq, chunk.data(), toRead, &read) || read == 0) break;
        outBody.append(chunk.data(), read);
    }
    return true;
}

bool HttpGetRedirectTag(HINTERNET hSess, const std::wstring& url, std::wstring& outTag) {
    outTag.clear();
    ParsedUrl u;
    if (!CrackUrl(url, u)) return false;
    HttpHandle hConn(WinHttpConnect(hSess, u.host.c_str(), u.port, 0));
    if (!hConn) return false;
    DWORD reqFlags = u.secure ? WINHTTP_FLAG_SECURE : 0;
    HttpHandle hReq(WinHttpOpenRequest(hConn, L"GET", u.path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       reqFlags));
    if (!hReq) return false;
    DWORD dis = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &dis, sizeof(dis));
    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
                            0) ||
        !WinHttpReceiveResponse(hReq, nullptr)) {
        return false;
    }
    DWORD status = 0;
    if (!QueryHttpStatus(hReq, status) ||
        (status != 301 && status != 302 && status != 303 && status != 307 && status != 308)) {
        return false;
    }
    DWORD sz = 0;
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &sz,
                        WINHTTP_NO_HEADER_INDEX);
    if (sz == 0) return false;
    std::wstring loc(sz / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, &loc[0],
                             &sz, WINHTTP_NO_HEADER_INDEX)) {
        return false;
    }
    while (!loc.empty() && loc.back() == L'\0') loc.pop_back();
    const std::wstring marker = L"/releases/tag/";
    size_t pos = loc.find(marker);
    if (pos == std::wstring::npos) return false;
    std::wstring tag = loc.substr(pos + marker.size());
    size_t cut = tag.find_first_of(L"/?#");
    if (cut != std::wstring::npos) tag.resize(cut);
    if (tag.empty()) return false;
    outTag = tag;
    return true;
}

std::wstring EnvVar(const wchar_t* name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring buf(n, L'\0');
    DWORD got = GetEnvironmentVariableW(name, &buf[0], n);
    if (got == 0) return L"";
    buf.resize(got);
    return buf;
}

bool HttpDownloadFile(HINTERNET hSess, const std::wstring& url, const std::wstring& partPath,
                      uint64_t expectedSize, const std::wstring& verStr, CpuArch arch,
                      OnlineProgressFn onProgress, void* user, volatile LONG* cancelFlag,
                      DWORD& outStatus, bool& outCanceled, std::wstring& outErr) {
    outStatus = 0;
    outCanceled = false;
    ParsedUrl u;
    if (!CrackUrl(url, u)) {
        outErr = L"Invalid download URL.";
        return false;
    }
    HttpHandle hConn(WinHttpConnect(hSess, u.host.c_str(), u.port, 0));
    if (!hConn) {
        outErr = L"Could not connect to download server.";
        return false;
    }
    DWORD reqFlags = u.secure ? WINHTTP_FLAG_SECURE : 0;
    HttpHandle hReq(WinHttpOpenRequest(hConn, L"GET", u.path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       reqFlags));
    if (!hReq) {
        outErr = L"Could not create download request.";
        return false;
    }
#ifdef WINHTTP_OPTION_REDIRECT_POLICY
    if (u.secure) {
        DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof(pol));
    }
#endif
    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
                            0) ||
        !WinHttpReceiveResponse(hReq, nullptr)) {
        outErr = L"Download failed. Check your internet connection.";
        return false;
    }
    if (!QueryHttpStatus(hReq, outStatus) || outStatus != 200) {
        outErr = L"Download server returned HTTP " + std::to_wstring(outStatus) + L".";
        return false;
    }

    uint64_t totalExpected = expectedSize;
    if (totalExpected == 0) {
        wchar_t cl[64] = {};
        DWORD clSz = sizeof(cl);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                cl, &clSz, WINHTTP_NO_HEADER_INDEX)) {
            totalExpected = _wcstoui64(cl, nullptr, 10);
        }
    }

    ClearAttributes(partPath);
    HANDLE hf = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        outErr = L"Could not create temporary download file.";
        return false;
    }

    std::vector<BYTE> buf(32768);
    uint64_t totalRead = 0;
    ULONGLONG lastTick = 0;
    int lastPct = -2;
    bool ioOk = true;

    for (;;) {
        if (cancelFlag && *cancelFlag) {
            outCanceled = true;
            ioOk = false;
            break;
        }
        DWORD read = 0;
        if (!WinHttpReadData(hReq, buf.data(), (DWORD)buf.size(), &read)) {
            outErr = L"Connection interrupted while downloading the update.";
            ioOk = false;
            break;
        }
        if (read == 0) break;
        DWORD written = 0;
        if (!WriteFile(hf, buf.data(), read, &written, nullptr) || written != read) {
            outErr = L"Could not write the downloaded update to disk.";
            ioOk = false;
            break;
        }
        totalRead += read;
        if (totalRead > 100ULL * 1024 * 1024) {
            outErr = L"Downloaded file is unexpectedly large.";
            ioOk = false;
            break;
        }
        if (onProgress) {
            int pct = (totalExpected > 0) ? (int)((totalRead * 100ULL) / totalExpected) : -1;
            if (pct > 100) pct = 100;
            ULONGLONG now = GetTickCount64();
            if (lastTick == 0 || pct == 100 || (now - lastTick >= 60 && pct != lastPct)) {
                lastTick = now;
                lastPct = pct;
                onProgress(true, verStr, pct, user);
            }
        }
    }
    CloseHandle(hf);

    if (!ioOk) {
        DeleteFileW(partPath.c_str());
        return false;
    }
    if (expectedSize > 0 && totalRead != expectedSize) {
        DeleteFileW(partPath.c_str());
        outErr = L"Downloaded file was incomplete.";
        return false;
    }
    if (!ValidateDownloadedPe(partPath, arch, outErr)) {
        DeleteFileW(partPath.c_str());
        return false;
    }
    if (onProgress) onProgress(true, verStr, 100, user);
    return true;
}

DWORD WINAPI CleanupTempThreadProc(LPVOID param) {
    auto* path = static_cast<std::wstring*>(param);
    if (path && !path->empty()) {
        for (int i = 0; i < 30; ++i) {
            ClearAttributes(*path);
            if (DeleteFileW(path->c_str()) || !Exists(*path)) break;
            Sleep(80);
        }
    }
    delete path;
    CleanupStaleUpdateFiles();
    return 0;
}

}  // namespace

CpuArch DetectCpuArch() {
    typedef BOOL(WINAPI * IsWow64Process2Fn)(HANDLE, USHORT*, USHORT*);
    auto fn = reinterpret_cast<IsWow64Process2Fn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"));
    if (fn) {
        USHORT processMachine = 0, nativeMachine = 0;
        if (fn(GetCurrentProcess(), &processMachine, &nativeMachine)) {
            if (nativeMachine == 0xAA64) return CpuArch::ARM64;
            if (nativeMachine == 0x8664) return CpuArch::X64;
            if (nativeMachine == 0x014C) return CpuArch::X86;
        }
    }
    SYSTEM_INFO si = {};
    GetNativeSystemInfo(&si);
    if (si.wProcessorArchitecture == 12 /*PROCESSOR_ARCHITECTURE_ARM64*/) return CpuArch::ARM64;
    if (si.wProcessorArchitecture == 9 /*PROCESSOR_ARCHITECTURE_AMD64*/) return CpuArch::X64;
    if (si.wProcessorArchitecture == 0 /*PROCESSOR_ARCHITECTURE_INTEL*/) return CpuArch::X86;
#ifdef _WIN64
    return CpuArch::X64;
#else
    return CpuArch::X86;
#endif
}

const wchar_t* CpuArchName(CpuArch a) {
    switch (a) {
        case CpuArch::ARM64: return L"ARM64";
        case CpuArch::X64: return L"64-bit";
        case CpuArch::X86: return L"32-bit";
    }
    return L"64-bit";
}

OnlineUpdateResult CheckAndDownloadGitHubUpdate(OnlineProgressFn onProgress, void* user,
                                                volatile LONG* cancelFlag) {
    OnlineUpdateResult res;
    if (onProgress) onProgress(false, L"", -1, user);

    HttpHandle hSess(OpenHttpSession());
    if (!hSess) {
        res.error = L"Could not initialize Windows networking.";
        return res;
    }

    const std::wstring overrideUrl = EnvVar(L"CLICKGUARD_UPDATE_URL");
    const std::wstring apiUrl = overrideUrl.empty() ? kGitHubApiLatestUrl : overrideUrl;
    const CpuArch arch = DetectCpuArch();

    DWORD status = 0;
    std::string body;
    std::wstring netErr;
    ReleaseInfo info;
    bool haveRelease = false;

    if (HttpGetString(hSess, apiUrl, L"Accept: application/vnd.github+json\r\n",
                      status, body, netErr)) {
        if (status == 404) {
            res.status = OnlineCheckStatus::UpToDate;
            res.remoteVer = SelfVersion();
            return res;
        }
        if (status == 200) {
            JsonReader jr(body);
            if (!jr.ParseRelease(info) || info.tagName.empty()) {
                res.error = L"Could not read release information from GitHub.";
                return res;
            }
            haveRelease = true;
        }
    }

    // Fallback if GitHub API is rate-limited (403/429) or returning 5xx.
    if (!haveRelease && overrideUrl.empty() &&
        (status == 403 || status == 429 || status >= 500)) {
        std::wstring tag;
        if (HttpGetRedirectTag(hSess, kGitHubWebLatestUrl, tag)) {
            info.tagName = tag;
            const std::wstring base = std::wstring(kGitHubDownloadBase) + tag + L"/";
            if (arch == CpuArch::ARM64) {
                info.assets.push_back({L"ClickGuard-arm64.exe", base + L"ClickGuard-arm64.exe", 0});
                info.assets.push_back({L"ClickGuard-x64.exe", base + L"ClickGuard-x64.exe", 0});
                info.assets.push_back({L"ClickGuard.exe", base + L"ClickGuard.exe", 0});
            } else if (arch == CpuArch::X64) {
                info.assets.push_back({L"ClickGuard-x64.exe", base + L"ClickGuard-x64.exe", 0});
                info.assets.push_back({L"ClickGuard.exe", base + L"ClickGuard.exe", 0});
            } else {
                info.assets.push_back({L"ClickGuard-x86.exe", base + L"ClickGuard-x86.exe", 0});
                info.assets.push_back({L"ClickGuard.exe", base + L"ClickGuard.exe", 0});
            }
            haveRelease = true;
        }
    }

    if (!haveRelease) {
        if (!netErr.empty()) res.error = netErr;
        else if (status == 403 || status == 429)
            res.error = L"GitHub rate limit reached. Please try again in a few minutes.";
        else
            res.error = L"GitHub returned HTTP " + std::to_wstring(status) + L".";
        return res;
    }

    if (cancelFlag && *cancelFlag) {
        res.status = OnlineCheckStatus::Canceled;
        return res;
    }

    res.tag = info.tagName;
    res.remoteVer = ParseVer(StripLeadingV(info.tagName));
    if (!res.remoteVer.valid) {
        res.error = L"Latest GitHub release has an unrecognized version tag: " + info.tagName;
        return res;
    }

    Ver curVer = SelfVersion();
    if (IsInstalled()) {
        Ver iv = InstalledVersion();
        if (iv.valid && iv.Compare(curVer) > 0) curVer = iv;
    }
    if (res.remoteVer.Compare(curVer) <= 0) {
        res.status = OnlineCheckStatus::UpToDate;
        return res;
    }

    std::vector<std::pair<int, ReleaseAsset>> ranked;
    for (const auto& a : info.assets) {
        int sc = ScoreExeAsset(a.name, arch);
        if (sc >= 0) ranked.push_back({sc, a});
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const std::pair<int, ReleaseAsset>& a,
                        const std::pair<int, ReleaseAsset>& b) { return a.first > b.first; });
    if (ranked.empty()) {
        res.error = std::wstring(L"Release ") + info.tagName +
                    L" has no compatible .exe for " + CpuArchName(arch) + L" Windows.";
        return res;
    }

    const std::wstring tmp = TempDir();
    if (tmp.empty()) {
        res.error = L"Could not locate Windows temp folder.";
        return res;
    }
    const std::wstring verStr = res.remoteVer.ToString();
    const std::wstring partPath =
        tmp + L"\\ClickGuard-update-" + std::to_wstring(GetCurrentProcessId()) + L".part";
    std::wstring lastErr;

    for (const auto& entry : ranked) {
        const ReleaseAsset& a = entry.second;
        DWORD dlStatus = 0;
        bool canceled = false;
        if (HttpDownloadFile(hSess, a.url, partPath, a.size, verStr, arch, onProgress, user,
                             cancelFlag, dlStatus, canceled, lastErr)) {
            std::wstring finalPath = tmp + L"\\ClickGuard-update.exe";
            ClearAttributes(finalPath);
            if (!MoveFileExW(partPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                finalPath =
                    tmp + L"\\ClickGuard-update-" + std::to_wstring(GetCurrentProcessId()) + L".exe";
                ClearAttributes(finalPath);
                if (!MoveFileExW(partPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    DeleteFileW(partPath.c_str());
                    res.error = L"Could not finalize the downloaded update file.";
                    return res;
                }
            }
            res.status = OnlineCheckStatus::Downloaded;
            res.assetName = a.name;
            res.downloadedExe = finalPath;
            return res;
        }
        if (canceled) {
            res.status = OnlineCheckStatus::Canceled;
            return res;
        }
        if (dlStatus != 404) break;
    }

    res.error = lastErr.empty() ? L"Could not download the latest ClickGuard executable." : lastErr;
    return res;
}

InstallResult InstallFromFile(const std::wstring& srcExe, HWND owner) {
    (void)owner;
    InstallResult res;
    const std::wstring dir = InstallDir();
    const std::wstring dst = InstalledExe();
    const bool wasInstalled = IsInstalled();
    const bool enableStartup = wasInstalled ? GetStartup() : true;

    StopOtherInstances(true, 0);
    DWORD err = 0;
    if (!TryReplaceFile(srcExe, dst, err)) {
        res.status = InstallStatus::Failed;
        res.errorCode = err;
        res.message = L"Could not install the downloaded update in:\n" + dir + L"\n\n" +
                      LastErrorText(err);
        return res;
    }
    Ver newVer = FileVersion(dst);
    ClearPendingUpdate();
    WriteRegistration(dir, dst, enableStartup, !wasInstalled,
                      newVer.valid ? newVer.ToString() : L"");
    if (lstrcmpiW(srcExe.c_str(), SelfPath().c_str()) != 0) {
        ClearAttributes(srcExe);
        DeleteFileW(srcExe.c_str());
    }
    CleanupStaleUpdateFiles();
    res.status = InstallStatus::UpdatedLive;
    res.wasUpdate = wasInstalled;
    return res;
}

void AsyncCleanupTempInstaller(const std::wstring& path) {
    auto* copy = new std::wstring(path);
    HANDLE h = CreateThread(nullptr, 0, CleanupTempThreadProc, copy, 0, nullptr);
    if (h) CloseHandle(h);
    else delete copy;
}

}  // namespace Inst
