#include <os/process.h>
#include <reports/run_log.h>
#include <windows.h>

std::filesystem::path os::process::GetExecutablePath()
{
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0)
        return {};
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

std::filesystem::path os::process::GetExecutableRoot()
{
    return GetExecutablePath().remove_filename();
}

std::filesystem::path os::process::GetWorkingDirectory()
{
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetCurrentDirectoryW(static_cast<DWORD>(buffer.size()), buffer.data());
    if (length == 0 || length >= buffer.size())
        return {};
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

bool os::process::SetWorkingDirectory(const std::filesystem::path& path)
{
    return SetCurrentDirectoryW(path.c_str()) != 0;
}

bool os::process::StartProcess(const std::filesystem::path& path, const std::vector<std::string>& args, std::filesystem::path work)
{
    std::wstring command = L"\"" + path.wstring() + L"\"";
    for (const std::string& arg : args)
    {
        command += L" ";
        command += std::filesystem::path(arg).wstring();
    }
    std::wstring workDirectory = work.empty() ? std::wstring() : work.wstring();

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
            nullptr, workDirectory.empty() ? nullptr : workDirectory.c_str(), &startup, &process))
        return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

void os::process::CheckConsole()
{
    g_consoleVisible = GetConsoleWindow() != nullptr;
}

void os::process::ShowConsole()
{
    if (GetConsoleWindow() == nullptr && !AllocConsole())
        return;
    FILE* stream = nullptr;
    freopen_s(&stream, "CONOUT$", "w", stdout);
    if (!RunLog::OwnsStderr()) // the log has it
        freopen_s(&stream, "CONOUT$", "w", stderr);
    g_consoleVisible = true;
}
