#include "games.h"

#include <known_games.h>
#include <user/paths.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

#include <os/logger.h>
#include <os/file_writer.h>
#include <os/process.h>
#include <reports/run_log.h>

std::vector<InstalledGame> FindInstalledGames(const std::filesystem::path& folder)
{
#ifdef _WIN32
    constexpr const char* kSuffix = ".exe";
#else
    constexpr const char* kSuffix = "";
#endif
    std::vector<InstalledGame> games;
    const auto add = [&](const char* name, int episode)
    {
        const size_t first = games.size();
        for (const char* region : { "us", "eu", "jp" })
        {
            const std::string id = std::string(name) + "-" + region;
            const std::filesystem::path executable = folder / ("reliberty-" + id + kSuffix);
            std::error_code ec;
            if (!std::filesystem::is_regular_file(executable, ec))
                continue;
            InstalledGame game;
            game.game = PlayedGame::Of(id, episode);
            game.id = id;
            game.executable = executable;
            game.title = game.game.title;
            games.push_back(std::move(game));
        }
        if (games.size() - first < 2)
            return;
        for (size_t i = first; i < games.size(); i++)
        {
            games[i].showRegion = true;
            games[i].title += " (" + games[i].game.region + ")";
        }
    };
    add("gta4", 0);
    add("eflc", 1);
    add("eflc", 2);
    return games;
}

std::filesystem::path FindFilesOf(const InstalledGame& game)
{
    for (const KnownGame& known : kKnownGames)
        if (game.id == known.id)
            return FindGameFiles(known.id, known.mediaId, known.imageSize).found;
    return {};
}

namespace
{
    const char* EpisodeName(const InstalledGame& game)
    {
        return game.game.episode == 1 ? "tlad" : "tbogt";
    }
}

#ifdef _WIN32
static HANDLE g_process = nullptr;

bool StartGame(const InstalledGame& game, int, char**)
{
    // The options as they were given: what follows the program's name.
    const wchar_t* rest = GetCommandLineW();
    for (bool quoted = false; *rest != 0 && (quoted || (*rest != L' ' && *rest != L'\t')); rest++)
        if (*rest == L'"')
            quoted = !quoted;
    std::wstring command = L"\"" + game.executable.wstring() + L"\"" + rest;
    if (game.game.episode != 0)
        command += L" --episode " + std::filesystem::path(EpisodeName(game)).wstring();

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(game.executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
    {
        LOGFN_ERROR("Could not start {}: error {}", game.executable.string(), GetLastError());
        return false;
    }
    AllowSetForegroundWindow(process.dwProcessId);
    CloseHandle(process.hThread);
    g_process = process.hProcess;
    return true;
}

// A crash window of its own, which this process does not wait for: whoever started reliberty is told at
// once that the game has ended. On Linux the game's crash handler does this (crash_report_linux.cpp).
static void ShowCrash(DWORD code, std::chrono::system_clock::time_point start)
{
    const std::filesystem::path folder = RunLog::FindRun(start);
    std::error_code ec;
    if (folder.empty())
        return;
    if (!std::filesystem::exists(folder / "crash.txt", ec))
    {
        // Ended by Windows without a word to the game (a fail-fast, a corrupted stack).
        if (code < 0xC0000000 || code == STATUS_CONTROL_C_EXIT)
            return;
        std::ofstream(folder / "crash.txt") << fmt::format("The game ended with exit code 0x{:08X} and could not write a report.\n", code);
    }
    const std::filesystem::path self = os::process::GetExecutablePath();
    std::wstring command = L"\"" + self.wstring() + L"\" --crash-report \"" + folder.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
        return;
    AllowSetForegroundWindow(process.dwProcessId);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}

int WaitForGame()
{
    DWORD code = 0;
    const auto start = std::chrono::system_clock::now() - std::chrono::seconds(2); // it may have begun already
    WaitForSingleObject(g_process, INFINITE);
    GetExitCodeProcess(g_process, &code);
    ShowCrash(code, start);
    return int(code);
}
#else
bool StartGame(const InstalledGame& game, int argc, char** argv)
{
    std::string path = game.executable.string(), episode = "--episode", name = EpisodeName(game);
    std::vector<char*> args{ path.data() };
    for (int i = 1; i < argc; i++)
        args.push_back(argv[i]);
    if (game.game.episode != 0)
    {
        args.push_back(episode.data());
        args.push_back(name.data());
    }
    args.push_back(nullptr);
    os::file_writer::Flush();
    fflush(nullptr);
    execv(path.c_str(), args.data());
    LOGFN_ERROR("Could not start {}: {}", path, strerror(errno));
    return false;
}

int WaitForGame()
{
    return 0;
}
#endif
