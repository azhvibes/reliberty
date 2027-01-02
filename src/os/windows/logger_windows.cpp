#include <os/logger.h>
#include <os/file_writer.h>
#include <debugging/debug_options.h>
#include <os/process.h>
#include <reports/run_log.h>

#include <cstdio>
#include <io.h>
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

static void PrintLine(FILE* file, const std::string& line)
{
    try
    {
        fmt::println(file, "{}", line);
    }
    catch (const std::system_error&)
    {
        clearerr(file);
    }
}

// On the file writer's thread.
static void WriteLine(const std::string& line)
{
    // Without a console or redirection there is no stdout: every line would fail.
    static const bool s_hasOutput = _fileno(stdout) >= 0;
    if (s_hasOutput || os::process::g_consoleVisible)
        PrintLine(stdout, line);
    if (FILE* file = LogFile())
        PrintLine(file, line);
}

void os::logger::Log(const std::string_view str, ELogType type, const char* func)
{
    RunLog::Write(func ? fmt::format("[{}] {}", func, str) : std::string(str));
    file_writer::Queue(func ? fmt::format("[{}] {}", func, str) : std::string(str), WriteLine);
}
