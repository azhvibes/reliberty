#include <os/logger.h>
#include <debugging/debug_options.h>
#include <os/process.h>
#include <reports/run_log.h>

#include <cstdio>
#include <io.h>
#include <mutex>
#include <system_error>

// Dev builds also keep the log in <debug dir>/reliberty.log (rewritten each run), so captures
// ("=" key) can include it even when stdout is a terminal.
static FILE* LogFile()
{
    if constexpr (!Debug::kEnabled)
        return nullptr;
    static FILE* s_file = [] {
        FILE* f = OpenHostFile(Debug::Live("reliberty.log"), "w");
        if (f != nullptr)
            setvbuf(f, nullptr, _IOLBF, 0);
        return f;
    }();
    return s_file;
}

void os::logger::Init()
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
}

static void PrintLine(FILE* file, const std::string_view str, const char* func)
{
    try
    {
        if (func)
            fmt::println(file, "[{}] {}", func, str);
        else
            fmt::println(file, "{}", str);
    }
    catch (const std::system_error&)
    {
        clearerr(file);
    }
}

void os::logger::Log(const std::string_view str, ELogType type, const char* func)
{
    // Without a console or redirection there is no stdout: every line would fail.
    static const bool s_hasOutput = _fileno(stdout) >= 0;
    if (s_hasOutput || os::process::g_consoleVisible)
        PrintLine(stdout, str, func);
    if (!RunLog::Folder().empty())
        RunLog::Write(func ? fmt::format("[{}] {}", func, str) : std::string(str));

    if (FILE* file = LogFile())
    {
        static std::mutex s_mutex;
        std::lock_guard lock(s_mutex);
        PrintLine(file, str, func);
    }
}
