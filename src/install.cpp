#include "install.h"

#include <objbase.h>
#include <oleauto.h>
#include <sddl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <taskschd.h>
#include <vector>

#include "version.h"

namespace Inst {
namespace {

const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kArpKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ClickGuard";
const wchar_t* kSettingsKey = L"Software\\ClickGuard";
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
    return s;
}

}  // namespace

std::wstring SelfPath() {
    wchar_t b[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, b, ARRAYSIZE(b));
    return std::wstring(b, n);
}

std::wstring InstallDir() { return KnownFolder(FOLDERID_LocalAppData) + L"\\Programs\\ClickGuard"; }
std::wstring InstalledExe() { return InstallDir() + L"\\ClickGuard.exe"; }

bool IsInstalled() { return Exists(InstalledExe()); }

bool RunningFromInstall() { return lstrcmpiW(SelfPath().c_str(), InstalledExe().c_str()) == 0; }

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

bool Install(std::wstring& error) {
    const std::wstring dir = InstallDir();
    const std::wstring dst = InstalledExe();
    int rc = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (rc != ERROR_SUCCESS && rc != ERROR_ALREADY_EXISTS && rc != ERROR_FILE_EXISTS) {
        error = L"Could not create the install folder:\n" + dir + L"\n\n" + LastErrorText(rc);
        return false;
    }
    if (!RunningFromInstall()) {
        if (!CopyFileW(SelfPath().c_str(), dst.c_str(), FALSE)) {
            DWORD e = GetLastError();
            error = L"Could not copy ClickGuard to:\n" + dst + L"\n\n" + LastErrorText(e) +
                    L"\nIf the installed copy is running, exit it from the tray and try again.";
            return false;
        }
    }

    CreateShortcut(dst, ShortcutPath());

    // "Installed apps" / "Apps & features" entry.
    SetStr(HKEY_CURRENT_USER, kArpKey, L"DisplayName", L"ClickGuard");
    SetStr(HKEY_CURRENT_USER, kArpKey, L"DisplayVersion", APP_VERSION_W);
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

    SetStartup(true);  // points at the installed copy now
    return true;
}

void RemoveRegistration() {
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
        DeleteFileW(InstalledExe().c_str());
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

}  // namespace Inst
