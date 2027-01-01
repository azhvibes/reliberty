#include "crash_report.h"

#ifdef RELIBERTY_DEBUG_TOOLS
#include <stdexcept>

// At the end of a stack overflow's every call, so that it is not turned into a loop.
static volatile int g_sink;

[[clang::noinline]] static int Overflow(int depth)
{
    volatile char block[1024];
    block[depth & 1023] = char(depth);
    const int result = Overflow(depth + 1) + block[0];
    g_sink = result;
    return result;
}

void CrashReport::PollTest()
{
    std::string kind;
    {
        std::ifstream in(Debug::Live("crash"));
        if (!(in >> kind))
            return;
    }
    std::error_code ec;
    std::filesystem::remove(Debug::Live("crash"), ec);
    if (kind == "segv")
        *reinterpret_cast<volatile int*>(uintptr_t(0x10)) = 1;
    else if (kind == "null-call")
        reinterpret_cast<void (*)()>(uintptr_t(g_sink))();
    else if (kind == "abort")
        abort();
    else if (kind == "throw")
        std::thread([] { throw std::runtime_error("test of the crash report"); }).join();
    else if (kind == "stack")
        g_sink = Overflow(0);
}
#else
void CrashReport::PollTest()
{
}
#endif
