#include "install.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include "version.h"

namespace Inst {
namespace {

const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kArpKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ClickGuard";
const wchar_t* kSettingsKey = L"Software\\ClickGuard";
const wchar_t* kValueName = L"ClickGuard";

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

bool GetStartup() {
    DWORD sz = 0;
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kValueName, RRF_RT_REG_SZ, nullptr, nullptr,
                        &sz) == ERROR_SUCCESS;
}

void SetStartup(bool on) {
    if (on) {
        std::wstring exe = IsInstalled() ? InstalledExe() : SelfPath();
        SetStr(HKEY_CURRENT_USER, kRunKey, kValueName, L"\"" + exe + L"\" --tray");
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kValueName);
    }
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
