#include <os/logger.h>
#include <os/file_writer.h>
#include <debugging/debug_options.h>
#include <reports/run_log.h>

#include <cstdio>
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
    // Line-buffer stdout so logs redirected to a file are complete even if the game is killed.
    setvbuf(stdout, nullptr, _IOLBF, 0);
}

// fmt throws when a write fails. Under Steam stdout is a non-blocking pipe: a burst of lines
// (a capture's full trace) fills it, the write fails with EAGAIN and the exception aborted the
// game. Drop the line instead (reliberty.log still has it) and clear the error for the next one.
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
    PrintLine(stdout, line);
    if (FILE* file = LogFile())
        PrintLine(file, line);
}

void os::logger::Log(const std::string_view str, ELogType type, const char* func)
{
    RunLog::Write(func ? fmt::format("[{}] {}", func, str) : std::string(str));
    file_writer::Queue(func ? fmt::format("[{}] {}", func, str) : std::string(str), WriteLine);
}
