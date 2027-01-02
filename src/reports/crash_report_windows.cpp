#include "crash_report.h"
#include "crash_writer.h"
#include "run_log.h"

#include <os/file_writer.h>

#include <atomic>
#include <csignal>
#include <dbghelp.h>
#include <exception>
#include <psapi.h>

namespace
{
    using CrashReport::Writer;

    // g++ and clang raise C++ exceptions with these; they come through the filter before std::terminate.
    constexpr DWORD kCxxExceptionMask = 0x20FFFFFF, kCxxException = 0x20474343;
    constexpr DWORD kAborted = 0xE0000001; // ours: abort() and std::terminate

    using MiniDumpWriteDumpFn = decltype(&MiniDumpWriteDump);
    MiniDumpWriteDumpFn g_writeDump = nullptr;

    // Prepared while the program is well.
    wchar_t g_reportPath[1024];
    wchar_t g_dumpPath[1024];
    wchar_t g_exePath[1024];
    char g_reason[512]; // of std::terminate

    // The crashed thread only hands over and waits: it may have no stack left. The text and the dump
    // have a thread each, so that one failing does not take the other with it.
    HANDLE g_textWanted, g_textDone, g_dumpWanted, g_dumpDone;
    DWORD g_textThread, g_dumpThread;
    std::atomic<DWORD> g_crashedThread{ 0 };
    EXCEPTION_POINTERS* g_exception = nullptr;
    const PPCContext* g_guest = nullptr;
    HANDLE g_report = INVALID_HANDLE_VALUE;

    void Sink(const char* data, size_t size)
    {
        DWORD written = 0;
        if (g_report != INVALID_HANDLE_VALUE)
            WriteFile(g_report, data, DWORD(size), &written, nullptr);
        const HANDLE console = GetStdHandle(STD_ERROR_HANDLE);
        if (console != nullptr && console != INVALID_HANDLE_VALUE)
            WriteFile(console, data, DWORD(size), &written, nullptr);
    }

    bool Read(uint64_t address, void* to, size_t size)
    {
        SIZE_T got = 0;
        return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), to, size, &got) != 0 && got == size;
    }

    struct Executable
    {
        const uint8_t* data = nullptr;
        uint64_t size = 0;
        Executable()
        {
            const HANDLE file = CreateFileW(g_exePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (file == INVALID_HANDLE_VALUE)
                return;
            LARGE_INTEGER length{};
            GetFileSizeEx(file, &length);
            if (const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr))
            {
                data = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
                size = data != nullptr ? uint64_t(length.QuadPart) : 0;
                CloseHandle(mapping);
            }
            CloseHandle(file);
        }

        // The function at `offset` from where the executable is loaded, from its COFF symbol table.
        void WriteFunction(Writer& out, uint32_t offset) const
        {
            if (size < sizeof(IMAGE_DOS_HEADER))
                return;
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(data);
            if (uint64_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > size)
                return;
            const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(data + dos->e_lfanew);
            const IMAGE_FILE_HEADER& header = headers->FileHeader;
            const uint64_t table = header.PointerToSymbolTable, strings = table + uint64_t(header.NumberOfSymbols) * IMAGE_SIZEOF_SYMBOL;
            if (table == 0 || strings > size)
                return;
            const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(headers);
            int section = 0; // numbered from 1
            for (int i = 0; i < header.NumberOfSections; i++)
                if (offset >= sections[i].VirtualAddress && offset - sections[i].VirtualAddress < sections[i].Misc.VirtualSize)
                    section = i + 1;
            if (section == 0)
                return;
            const uint32_t value = offset - sections[section - 1].VirtualAddress;
            IMAGE_SYMBOL best{};
            bool found = false;
            for (uint32_t i = 0; i < header.NumberOfSymbols; i++)
            {
                IMAGE_SYMBOL symbol;
                memcpy(&symbol, data + table + uint64_t(i) * IMAGE_SIZEOF_SYMBOL, IMAGE_SIZEOF_SYMBOL);
                if (symbol.SectionNumber == section && symbol.Value <= value && symbol.N.ShortName[0] != '.' && (!found || symbol.Value >= best.Value))
                {
                    best = symbol;
                    found = true;
                }
                i += symbol.NumberOfAuxSymbols;
            }
            if (!found)
                return;
            out << " ";
            if (best.N.Name.Short != 0)
                out << std::string_view(reinterpret_cast<const char*>(best.N.ShortName), strnlen(reinterpret_cast<const char*>(best.N.ShortName), 8));
            else if (strings + best.N.Name.Long < size)
                out << std::string_view(reinterpret_cast<const char*>(data + strings + best.N.Name.Long),
                    strnlen(reinterpret_cast<const char*>(data + strings + best.N.Name.Long), size - strings - best.N.Name.Long));
            (out << "+0x").Hex(value - best.Value);
        }
    };

    // "nvoglv64.dll+0x1234". Not through the loader, whose lock the crashed thread may hold.
    void WriteCode(Writer& out, const Executable& exe, uint64_t address)
    {
        (out << "0x").Hex(address, 12);
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) == 0 || memory.Type != MEM_IMAGE)
        {
            out << " (no module)";
            return;
        }
        const uint64_t base = reinterpret_cast<uint64_t>(memory.AllocationBase);
        wchar_t path[1024]{};
        const DWORD length = K32GetMappedFileNameW(GetCurrentProcess(), memory.AllocationBase, path, 1023);
        const wchar_t* name = path;
        for (const wchar_t* it = path; it != path + length; it++)
            if (*it == L'\\')
                name = it + 1;
        char narrow[256]{};
        WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
        (out << " " << narrow << "+0x").Hex(address - base);
        if (base == reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr)))
            exe.WriteFunction(out, uint32_t(address - base));
    }

    void WriteStack(Writer& out, const Executable& exe, CONTEXT context)
    {
        out << "\nCall stack:\n";
        for (int i = 0; i < 64 && (i == 0 || context.Rip != 0); i++) // 0 first: a call to a null pointer
        {
            out << "  ";
            WriteCode(out, exe, context.Rip);
            out << "\n";
            out.Flush();
            DWORD64 image = 0;
            const uint64_t sp = context.Rsp;
            if (RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(context.Rip, &image, nullptr))
            {
                void* handlerData = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, context.Rip, function, &context, &handlerData, &frame, nullptr);
            }
            else
            {
                // A function without a frame, or a call to a wrong address: the return address is on top.
                if (!Read(context.Rsp, &context.Rip, sizeof(context.Rip)))
                    break;
                context.Rsp += 8;
            }
            if (context.Rsp <= sp)
                break;
        }
    }

    void WriteText()
    {
        const EXCEPTION_RECORD& record = *g_exception->ExceptionRecord;
        const CONTEXT& context = *g_exception->ContextRecord;
        Writer out(Sink);
        CrashReport::WriteHead(out);
        if (record.ExceptionCode == kAborted)
            out << "[Crash] abort";
        else
            (out << "[Crash] exception 0x").Hex(record.ExceptionCode, 8);
        if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2)
        {
            const uint64_t address = record.ExceptionInformation[1];
            (out << (record.ExceptionInformation[0] == 0 ? " reading 0x" : record.ExceptionInformation[0] == 1 ? " writing 0x" : " executing 0x")).Hex(address);
            CrashReport::WriteGuestAddress(out, address);
        }
        if (g_reason[0] != '\0')
            out << "\nReason: " << g_reason;
        (out << "\nThread: ").Dec(g_crashedThread.load()) << "\n";
        out.Flush();

        const Executable exe;
        out << "At: ";
        WriteCode(out, exe, reinterpret_cast<uint64_t>(record.ExceptionAddress));
        out << "\n";
        const std::pair<const char*, DWORD64> registers[] =
        {
            { "rip", context.Rip }, { "rsp", context.Rsp }, { "rbp", context.Rbp }, { "rax", context.Rax }, { "rbx", context.Rbx }, { "rcx", context.Rcx },
            { "rdx", context.Rdx }, { "rsi", context.Rsi }, { "rdi", context.Rdi }, { "r8 ", context.R8 }, { "r9 ", context.R9 }, { "r10", context.R10 },
            { "r11", context.R11 }, { "r12", context.R12 }, { "r13", context.R13 }, { "r14", context.R14 }, { "r15", context.R15 },
        };
        int column = 0;
        for (const auto& [name, value] : registers)
            (out << (column++ % 4 == 0 ? "\n" : "  ") << name << "=").Hex(value, 16);
        out << "\n";
        CrashReport::WriteGuest(out, g_guest);
        out.Flush();
        WriteStack(out, exe, context);
    }

    DWORD WINAPI TextThread(void*)
    {
        WaitForSingleObject(g_textWanted, INFINITE);
        os::file_writer::Flush(); // what led to the crash
        g_report = CreateFileW(g_reportPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        WriteText();
        SetEvent(g_textDone);
        return 0;
    }

    DWORD WINAPI DumpThread(void*)
    {
        WaitForSingleObject(g_dumpWanted, INFINITE);
        const HANDLE file = CreateFileW(g_dumpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
        {
            // Stacks, registers and the list of modules: no heap and no game data.
            MINIDUMP_EXCEPTION_INFORMATION exception{ g_crashedThread, g_exception, FALSE };
            g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), file, MINIDUMP_TYPE(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                &exception, nullptr, nullptr);
            CloseHandle(file);
        }
        SetEvent(g_dumpDone);
        return 0;
    }

    void Report(EXCEPTION_POINTERS* exception)
    {
        const DWORD thread = GetCurrentThreadId();
        if (thread == g_textThread || thread == g_dumpThread)
        {
            SetEvent(thread == g_textThread ? g_textDone : g_dumpDone);
            ExitThread(1);
        }
        DWORD expected = 0;
        if (!g_crashedThread.compare_exchange_strong(expected, thread))
        {
            if (expected == thread)
                return;
            Sleep(INFINITE); // another thread's crash is being reported
        }
        g_exception = exception;
        g_guest = GetPPCContext();
        SetEvent(g_textWanted);
        WaitForSingleObject(g_textDone, 10000);
        if (g_writeDump != nullptr && g_dumpPath[0] != 0)
        {
            SetEvent(g_dumpWanted);
            WaitForSingleObject(g_dumpDone, 20000);
        }
    }

    LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* exception)
    {
        const EXCEPTION_RECORD& record = *exception->ExceptionRecord;
        // Nobody catches this C++ exception: going on makes the runtime call std::terminate.
        if ((record.ExceptionCode & kCxxExceptionMask) == kCxxException && (record.ExceptionFlags & EXCEPTION_NONCONTINUABLE) == 0)
            return EXCEPTION_CONTINUE_EXECUTION;
        Report(exception);
        // Ends the process with the exception as its exit code. Passed on to the system, its error window
        // would keep the game, and the launcher waiting for it, until someone closes that.
        return EXCEPTION_EXECUTE_HANDLER;
    }

    void OnAbort(int)
    {
        CONTEXT context{};
        RtlCaptureContext(&context);
        EXCEPTION_RECORD record{};
        record.ExceptionCode = kAborted;
        record.ExceptionAddress = reinterpret_cast<void*>(context.Rip);
        EXCEPTION_POINTERS exception{ &record, &context };
        Report(&exception);
    }

    void OnTerminate()
    {
        try
        {
            if (const auto exception = std::current_exception())
                std::rethrow_exception(exception);
            snprintf(g_reason, sizeof(g_reason), "std::terminate");
        }
        catch (const std::exception& exception)
        {
            snprintf(g_reason, sizeof(g_reason), "uncaught exception: %s", RunLog::Scrub(exception.what()).c_str());
        }
        catch (...)
        {
            snprintf(g_reason, sizeof(g_reason), "uncaught exception");
        }
        abort();
    }
}

void CrashReport::InitThread()
{
    // What a stack overflow leaves for OnUnhandled, which needs little.
    ULONG size = 32 << 10;
    SetThreadStackGuarantee(&size);
}

void CrashReport::Install()
{
    if (RunLog::Folder().empty())
        return; // nowhere to write to: a crash is left to Windows' own error reporting
    const auto copy = [](wchar_t (&to)[1024], const std::filesystem::path& path)
    {
        if (path.native().size() < 1024)
            wmemcpy(to, path.c_str(), path.native().size() + 1);
    };
    copy(g_reportPath, std::filesystem::absolute(RunLog::Folder()) / "crash.txt");
    copy(g_dumpPath, std::filesystem::absolute(RunLog::Folder()) / "crash.dmp");
    GetModuleFileNameW(nullptr, g_exePath, 1023);
    // Windows' own, not one somebody put beside the game.
    if (const HMODULE library = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        g_writeDump = reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(library, "MiniDumpWriteDump"));

    for (HANDLE* event : { &g_textWanted, &g_textDone, &g_dumpWanted, &g_dumpDone })
        *event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (const HANDLE thread = CreateThread(nullptr, 256 << 10, TextThread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_textThread))
        CloseHandle(thread);
    if (const HANDLE thread = CreateThread(nullptr, 1 << 20, DumpThread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_dumpThread))
        CloseHandle(thread);

    InitThread();
    std::set_terminate(OnTerminate);
    signal(SIGABRT, OnAbort);
    SetUnhandledExceptionFilter(OnUnhandled);
}
