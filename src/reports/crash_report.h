#pragma once

// Writes crash.txt into this run's folder (run_log.h) when the program crashes: what happened and where,
// the registers, the call stack with function names and the guest's state. Every build has it. The names
// come from the executable's own symbol table, which builds made by reliberty-builder keep too, so a
// report can be read without the executable it came from. Windows also gets crash.dmp, a small minidump.

namespace CrashReport
{
    // After RunLog::Start.
    void Install();

    // For threads that run guest code: lets a stack overflow be reported (Linux).
    void InitThread();

    // Testing aid (dev builds), on the calling thread: the live file `crash` holds segv, null-call, abort,
    // throw or stack.
    void PollTest();

    // The launcher's executable has these two in a row: that launcher knows --crash-report. Apart here, so
    // that a game's executable, which one may find under the launcher's name, does not match.
    inline constexpr char kWindowMarker1[] = "reliberty-launcher-", kWindowMarker2[] = "shows-crash-reports";
}
