#pragma once
#include <windows.h>
#include <string>

// Per-user install (no admin needed):
//   %LOCALAPPDATA%\Programs\ClickGuard\ClickGuard.exe
//   Start menu shortcut, "Apps & features" entry, optional Run-at-login.
namespace Inst {

std::wstring SelfPath();
std::wstring InstallDir();
std::wstring InstalledExe();

bool IsInstalled();
bool RunningFromInstall();

// Copies the running exe to the install dir (if not already running from
// there) and (re)creates shortcut, uninstall entry and startup entry.
bool Install(std::wstring& error);

// Removes startup entry, shortcut, uninstall entry and settings.
void RemoveRegistration();
// Deletes installed files. If we're running from the install dir, a hidden
// helper deletes the folder a moment after this process exits.
void RemoveFiles();

bool GetStartup();
void SetStartup(bool on);
void MigrateLegacyStartup();

}  // namespace Inst
