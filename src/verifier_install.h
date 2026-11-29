#pragma once

#include <windows.h>

BOOL Verifier_IsInstalled(void);
BOOL Verifier_GetMachineDir(wchar_t* out, DWORD count);
BOOL Verifier_EnsureMachineDir(wchar_t* message, size_t count);
BOOL Verifier_ProtectPath(const wchar_t* path, BOOL directory);
BOOL Verifier_HashFile(const wchar_t* path, wchar_t* hex, DWORD hexCount);
BOOL Verifier_CheckRelease(const wchar_t* sourceDir, wchar_t* message, size_t count);
BOOL Verifier_Install(const wchar_t* sourceDir, wchar_t* message, size_t count);
BOOL Verifier_Uninstall(wchar_t* message, size_t count);
