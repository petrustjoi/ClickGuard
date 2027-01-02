#pragma once
#include <windows.h>
#include <string>

// Per-user install & upgrade (no admin needed normally; escalates cleanly if locked):
//   %LOCALAPPDATA%\Programs\ClickGuard\ClickGuard.exe
//   Start menu shortcut, "Installed apps" entry, instant logon Task Scheduler entry.
namespace Inst {

const UINT kMsgAppExit = WM_APP + 12;

struct Ver {
    DWORD major = 0, minor = 0, patch = 0, build = 0;
    bool valid = false;

    int Compare(const Ver& o) const;
    std::wstring ToString() const;
};

enum class InstallStatus { UpdatedLive, StagedReboot, Canceled, Failed };

struct InstallResult {
    InstallStatus status = InstallStatus::Failed;
    bool wasUpdate = false;
    bool rebootInitiated = false;
    DWORD errorCode = 0;
    std::wstring message;
};

std::wstring SelfPath();
std::wstring InstallDir();
std::wstring InstalledExe();

bool IsInstalled();
bool RunningFromInstall();

Ver SelfVersion();
Ver FileVersion(const std::wstring& path);
Ver InstalledVersion();
bool IsUpdateAvailable();
bool ShouldReplaceRunningInstance(HWND otherWnd);

// Gracefully asks other running ClickGuard instances to close via WM_APP_EXIT,
// waits briefly, then optionally terminates any remaining matching process.
// Returns true if no conflicting instance remains.
bool StopOtherInstances(bool allowTerminate = true, DWORD skipPid = 0,
                        const std::wstring& onlyPath = L"");

// Removes leftover *.old / ClickGuard.update.exe files (never deletes SelfPath()).
void CleanupStaleUpdateFiles();

// 4-stage install/update flow:
//   1. Close old instances and replace file (delete/copy, then rename-aside fallback).
//   2. On failure, auto-escalate via UAC (--elevated-update).
//   3. If still locked, stage update for next boot and prompt Restart Now / Later.
//   4. On next Windows launch, verify result or ask to delete folder manually.
InstallResult InstallOrUpdate(HWND owner);

// Elevated worker invoked with: --elevated-update "<dst>" [--caller-pid <pid>]
// Exit codes: 0 = replaced live, 2 = staged MOVEFILE_DELAY_UNTIL_REBOOT, 3 = failed.
int RunElevatedUpdate(const std::wstring& dst, DWORD callerPid);

// Checks for a pending post-restart update (--finish-update or normal launch).
// Returns true if it handled launching the updated copy and the caller should exit.
bool HandlePendingUpdateOnLaunch(bool fromRunOnce, HWND owner);

// Removes startup entry, shortcut, uninstall entry, pending update keys and settings.
void RemoveRegistration();
// Deletes installed files. If running from the install dir, a hidden helper
// deletes the folder a moment after this process exits.
void RemoveFiles();

bool GetStartup();
void SetStartup(bool on);
void MigrateLegacyStartup();

enum class CpuArch { X64, X86, ARM64 };
CpuArch DetectCpuArch();
const wchar_t* CpuArchName(CpuArch a);

enum class OnlineCheckStatus { UpToDate, Downloaded, Failed, Canceled };

struct OnlineUpdateResult {
    OnlineCheckStatus status = OnlineCheckStatus::Failed;
    Ver remoteVer;
    std::wstring tag;
    std::wstring assetName;
    std::wstring downloadedExe;
    std::wstring error;
};

typedef void (*OnlineProgressFn)(bool downloading, const std::wstring& verStr, int percent,
                                 void* user);

// Checks GitHub releases/latest (or CLICKGUARD_UPDATE_URL override) for a newer version,
// downloads the best matching CPU architecture .exe, validates its PE header & machine,
// and saves it to %TEMP%\ClickGuard-update.exe.
OnlineUpdateResult CheckAndDownloadGitHubUpdate(OnlineProgressFn onProgress, void* user,
                                                volatile LONG* cancelFlag);

// Fallback direct install from a downloaded .exe if running from %TEMP% is blocked by policy.
InstallResult InstallFromFile(const std::wstring& srcExe, HWND owner);

// Background-deletes a temporary installer exe after the helper exits and sweeps stale temp files.
void AsyncCleanupTempInstaller(const std::wstring& path);

}  // namespace Inst
