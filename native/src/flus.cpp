#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <filesystem>
#include <string>
#include <vector>

namespace {
std::wstring argValue(int argc, wchar_t** argv, const wchar_t* key) {
    for (int i = 1; i + 1 < argc; ++i) if (_wcsicmp(argv[i], key) == 0) return argv[i + 1];
    return {};
}
bool launch(const std::wstring& target) {
    STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + target + L"\"";
    const BOOL ok = CreateProcessW(target.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    if (ok) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); return true; }
    return false;
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0; wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 2;
    const auto pidText = argValue(argc, argv, L"--pid");
    const auto target = argValue(argc, argv, L"--target");
    const auto staged = argValue(argc, argv, L"--staged");
    const auto backup = argValue(argc, argv, L"--backup");
    LocalFree(argv);
    if (pidText.empty() || target.empty() || staged.empty() || backup.empty()) return 2;
    DWORD pid = 0; try { pid = static_cast<DWORD>(std::stoul(pidText)); } catch (...) { return 2; }
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (parent) {
        const DWORD waitResult = WaitForSingleObject(parent, 60000);
        CloseHandle(parent);
        if (waitResult != WAIT_OBJECT_0) return 7;
    }
    const std::filesystem::path targetPath(target), stagedPath(staged), backupPath(backup);
    if (!std::filesystem::exists(stagedPath) || !std::filesystem::exists(targetPath)) return 3;
    DeleteFileW(backupPath.c_str());
    if (!MoveFileExW(targetPath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 4;
    if (!MoveFileExW(stagedPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        MoveFileExW(backupPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        return 5;
    }
    if (!launch(target)) {
        DeleteFileW(targetPath.c_str());
        MoveFileExW(backupPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        return 6;
    }
    return 0;
}
