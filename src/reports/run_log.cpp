#include "run_log.h"

#include <build_id.h>
#include <os/file_writer.h>
#include <user/config.h>
#include <user/paths.h>

#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <cpuid.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <os/version.h>
#else
#include <sys/utsname.h>
#endif

namespace fs = std::filesystem;

namespace
{
    // A run keeps its first kPart bytes, then the newest kPart to 2 * kPart in two files used in turn.
    constexpr size_t kPart = 8u << 20;

    std::mutex g_mutex;
    fs::path g_folder;
    int g_file = -1;
    int g_part = 0;
    size_t g_written = 0;
    bool g_ownsStderr = false;
    std::string g_stderrLine;
    std::chrono::steady_clock::time_point g_start;

    int OpenFile(const fs::path& path)
    {
#ifdef _WIN32
        int file = -1;
        _wsopen_s(&file, path.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT, _SH_DENYNO, _S_IREAD | _S_IWRITE);
        return file;
#else
        return open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
    }

    void WriteAll(int file, const char* data, size_t size)
    {
        while (size != 0)
        {
#ifdef _WIN32
            const auto written = _write(file, data, unsigned(size));
#else
            const auto written = write(file, data, size);
            if (written < 0 && errno == EINTR)
                continue;
#endif
            if (written <= 0)
                return; // a full disk: the game goes on without the line
            data += written;
            size -= size_t(written);
        }
    }

    // stderr without a console to go to: straight into the log's file, sharing its position.
    void PointStderrAtLog()
    {
#ifdef _WIN32
        if (g_ownsStderr)
            _dup2(g_file, _fileno(stderr));
#endif
    }

    // Called with g_mutex held.
    void NextPart()
    {
        const int next = g_part == 1 ? 2 : 1;
        const int file = OpenFile(g_folder / (next == 1 ? "log-later-1.txt" : "log-later-2.txt"));
        g_written = 0;
        if (file < 0)
            return;
        const int old = g_file;
        g_file = file;
        g_part = next;
        PointStderrAtLog();
#ifdef _WIN32
        _close(old);
#else
        close(old);
#endif
    }

    bool IsSeparator(char c) { return c == '/' || c == '\\'; }

    bool SameChar(char a, char b)
    {
#ifdef _WIN32
        if (IsSeparator(a) && IsSeparator(b))
            return true;
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
#else
        return a == b;
#endif
    }

    struct Private
    {
        std::vector<std::string> homes; // in each encoding a path may be printed in
        std::vector<std::string> names;
    };

    const Private& PrivateTexts()
    {
        static const Private texts = []
        {
            Private result;
            fs::path home;
#ifdef _WIN32
            if (const wchar_t* profile = _wgetenv(L"USERPROFILE"))
                home = profile;
#else
            if (const char* value = getenv("HOME"); value != nullptr && value[0] == '/')
                home = value;
            else if (const passwd* user = getpwuid(getuid()))
                home = user->pw_dir;
#endif
            while (!home.has_filename() && home.has_relative_path())
                home = home.parent_path(); // a separator at the end
            if (!home.has_filename())
                return result;
            const auto add = [](std::vector<std::string>& list, std::string text)
            {
                if (!text.empty() && std::find(list.begin(), list.end(), text) == list.end())
                    list.push_back(std::move(text));
            };
            for (const auto& [path, list] : { std::pair{ home, &result.homes }, std::pair{ home.filename(), &result.names } })
            {
                const std::u8string utf8 = path.u8string();
                add(*list, std::string(utf8.begin(), utf8.end()));
                try
                {
                    add(*list, path.string());
                }
                catch (const std::exception&)
                {
                    // Not representable in the code page, so never printed in it.
                }
            }
            return result;
        }();
        return texts;
    }

    // Replaces `what` where it is a whole path component (or several).
    void Replace(std::string& text, const std::string& what, std::string_view with, bool afterSeparator)
    {
        for (size_t at = 0; at + what.size() <= text.size();)
        {
            const auto found = std::search(text.begin() + ptrdiff_t(at), text.end(), what.begin(), what.end(), SameChar);
            if (found == text.end())
                return;
            at = size_t(found - text.begin());
            const size_t end = at + what.size();
            const unsigned char next = end < text.size() ? static_cast<unsigned char>(text[end]) : 0;
            const bool whole = !(std::isalnum(next) || next == '-' || next == '_' || next == '.' || next >= 0x80);
            if (whole && (!afterSeparator || (at > 0 && IsSeparator(text[at - 1]))))
            {
                text.replace(at, what.size(), with);
                at += with.size();
            }
            else
                at++;
        }
    }

    bool IsRunFolder(const fs::directory_entry& entry)
    {
        std::error_code ec;
        if (entry.is_symlink(ec) || !entry.is_directory(ec))
            return false;
        // 20270101-221733-gta4-us
        const std::u8string name = entry.path().filename().u8string();
        if (name.size() < 17 || name[8] != u8'-' || name[15] != u8'-')
            return false;
        for (size_t i = 0; i < 15; i++)
            if (i != 8 && (name[i] < u8'0' || name[i] > u8'9'))
                return false;
        return true;
    }

    // Newest first.
    std::vector<fs::path> RunFolders()
    {
        std::vector<fs::path> runs;
        std::error_code ec;
        for (fs::directory_iterator it(RunLog::Root(), ec), end; !ec && it != end; it.increment(ec))
            if (IsRunFolder(*it))
                runs.push_back(it->path());
        std::sort(runs.begin(), runs.end(), std::greater<>());
        return runs;
    }

    // All but the `keep` newest.
    void RemoveOldRuns(size_t keep)
    {
        const std::vector<fs::path> runs = RunFolders();
        for (size_t i = keep; i < runs.size(); i++)
        {
            std::error_code ec;
            fs::remove_all(runs[i], ec);
        }
    }

    std::string TimeName(std::chrono::system_clock::time_point time)
    {
        const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
        std::tm local{};
#ifdef _WIN32
        localtime_s(&local, &seconds);
#else
        localtime_r(&seconds, &local);
#endif
        char text[32];
        strftime(text, sizeof(text), "%Y%m%d-%H%M%S", &local);
        return text;
    }

#ifndef _WIN32
    // stderr as it was, and the log.
    ssize_t OnStderr(void*, const char* data, size_t size)
    {
        WriteAll(STDERR_FILENO, data, size);
        std::string lines;
        {
            std::lock_guard lock(g_mutex);
            g_stderrLine.append(data, size);
            const size_t end = g_stderrLine.rfind('\n');
            if (end == std::string::npos)
                return ssize_t(size);
            lines = g_stderrLine.substr(0, end);
            g_stderrLine.erase(0, end + 1);
        }
        for (size_t at = 0; at <= lines.size();)
        {
            const size_t end = std::min(lines.find('\n', at), lines.size());
            RunLog::Write(std::string_view(lines).substr(at, end - at));
            at = end + 1;
        }
        return ssize_t(size);
    }
#endif

    void TakeStderr()
    {
#ifdef _WIN32
        // A console program's stays readable through the log; a file or pipe someone gave us is theirs.
        const HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
        const DWORD type = handle != nullptr && handle != INVALID_HANDLE_VALUE ? GetFileType(handle) : FILE_TYPE_UNKNOWN;
        if (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE)
            return;
        if (_fileno(stderr) < 0 && _wfreopen(L"NUL", L"w", stderr) == nullptr)
            return;
        g_ownsStderr = true;
        PointStderrAtLog();
        setvbuf(stderr, nullptr, _IONBF, 0);
#else
        static const cookie_io_functions_t functions{ .read = nullptr, .write = OnStderr, .seek = nullptr, .close = nullptr };
        if (FILE* file = fopencookie(nullptr, "w", functions))
        {
            setvbuf(file, nullptr, _IONBF, 0);
            stderr = file;
        }
#endif
    }

    // "key : value" and "KEY=value" files.
    std::string ReadValue(const char* path, std::string_view key)
    {
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);)
        {
            if (!line.starts_with(key))
                continue;
            size_t at = line.find_first_not_of(" \t", key.size());
            if (at == std::string::npos || (line[at] != ':' && line[at] != '='))
                continue;
            at = line.find_first_not_of(" \t\"", at + 1);
            if (at == std::string::npos)
                return {};
            return line.substr(at, line.find_last_not_of(" \t\"") - at + 1);
        }
        return {};
    }

#ifdef _WIN32
    std::string SystemName()
    {
        const auto version = os::version::GetOSVersion();
        char release[64]{};
        DWORD size = sizeof(release);
        RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion", RRF_RT_REG_SZ, nullptr, release, &size);
        std::string name = fmt::format("Windows {} {} ({}.{}.{})", version.Build >= 22000 ? 11 : version.Major, release, version.Major, version.Minor, version.Build);
        using WineVersionFn = const char*(CDECL*)();
        if (const auto wine = reinterpret_cast<WineVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")))
            name += fmt::format(", Wine {}", wine());
        return name;
    }

    std::string ProcessorName()
    {
        std::array<unsigned, 12> text{};
        for (unsigned i = 0; i < 3; i++)
            __get_cpuid(0x80000002 + i, &text[i * 4], &text[i * 4 + 1], &text[i * 4 + 2], &text[i * 4 + 3]);
        std::string name(reinterpret_cast<const char*>(text.data()), sizeof(text));
        name.resize(strlen(name.c_str()));
        return name;
    }

    uint64_t MemoryMegabytes()
    {
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        GlobalMemoryStatusEx(&status);
        return status.ullTotalPhys >> 20;
    }
#else
    std::string SystemName()
    {
        utsname kernel{};
        uname(&kernel);
        std::string name = ReadValue("/etc/os-release", "PRETTY_NAME");
        name += fmt::format(" ({} {})", kernel.release, kernel.machine);
        for (const char* variable : { "XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE" })
            if (const char* value = getenv(variable))
                name += fmt::format(", {}", value);
        if (getenv("GAMESCOPE_WAYLAND_DISPLAY") != nullptr)
            name += ", under gamescope";
        return name;
    }

    std::string ProcessorName()
    {
        std::string name = ReadValue("/proc/cpuinfo", "model name");
        if (name.empty())
        {
            std::ifstream in("/proc/device-tree/model"); // arm64
            std::getline(in, name, '\0');
        }
        return name;
    }

    uint64_t MemoryMegabytes()
    {
        return strtoull(ReadValue("/proc/meminfo", "MemTotal").c_str(), nullptr, 10) >> 10;
    }
#endif
}

fs::path RunLog::Root()
{
    return GetUserPath() / "logs";
}

const fs::path& RunLog::Folder()
{
    return g_folder;
}

bool RunLog::OwnsStderr()
{
    return g_ownsStderr;
}

void RunLog::Start(std::string_view gameId, int keep)
{
    if (keep == 0)
        return;
    if (keep > 0)
        RemoveOldRuns(size_t(keep) - 1); // and this run
    g_start = std::chrono::steady_clock::now();
    PrivateTexts();
    const std::string name = TimeName(std::chrono::system_clock::now()) + "-" + std::string(gameId);
    std::error_code ec;
    fs::create_directories(Root(), ec);
    // Two starts within a second get folders of their own.
    fs::path folder = Root() / name;
    for (int i = 2; !fs::create_directory(folder, ec); i++)
    {
        if (ec || i > 9)
        {
            fprintf(stderr, "No log of this run: its folder could not be made\n");
            return;
        }
        folder = Root() / (name + "-" + std::to_string(i));
    }
    const int file = OpenFile(folder / "log.txt");
    if (file < 0)
        return;
    {
        std::lock_guard lock(g_mutex);
        g_folder = folder;
        g_file = file;
    }
    TakeStderr();
}

fs::path RunLog::FindRun(std::chrono::system_clock::time_point since)
{
    const auto runs = RunFolders();
    if (runs.empty() || runs.front().filename().string() < TimeName(since))
        return {};
    return runs.front();
}

std::string RunLog::Scrub(std::string text)
{
    const Private& texts = PrivateTexts();
    for (const auto& home : texts.homes)
        Replace(text, home, "~", false);
    for (const auto& name : texts.names)
        Replace(text, name, "<user>", true);
    return text;
}

void RunLog::Write(std::string_view line)
{
    if (g_folder.empty())
        return;
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    os::file_writer::Queue(fmt::format("{:9.3f} {}", seconds, line), [](const std::string& record)
    {
        const std::string text = Scrub(record) + "\n";
        std::lock_guard lock(g_mutex);
        if (g_written + text.size() > kPart)
            NextPart();
        WriteAll(g_file, text.data(), text.size());
        g_written += text.size();
    });
}

void RunLog::WriteSystem()
{
    Write(fmt::format("reliberty {}{}", RELIBERTY_BUILD_ID, Debug::kEnabled ? " (dev build)" : ""));
    Write(fmt::format("System: {}", SystemName()));
    Write(fmt::format("Processor: {}, {} threads, {} MB memory", ProcessorName(), std::thread::hardware_concurrency(), MemoryMegabytes()));
}

void RunLog::WriteSettings()
{
    for (const IConfigDef* def : g_configDefinitions)
        if (!def->IsDefaultValue())
            Write(fmt::format("Setting: {}.{} = {}{}", def->GetSection(), def->GetName(), def->ToString(), def->IsGameOnly() ? " (only this game)" : ""));
}
