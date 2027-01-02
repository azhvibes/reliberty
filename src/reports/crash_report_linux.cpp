#include "crash_report.h"
#include "crash_writer.h"
#include "run_log.h"

#include <os/file_writer.h>
#include <os/process.h>

#include <atomic>
#include <csetjmp>
#include <csignal>
#include <ctime>
#include <dlfcn.h>
#include <elf.h>
#include <execinfo.h>
#include <exception>
#include <fcntl.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>

extern char** environ;

namespace
{
    using CrashReport::Writer;

    // Prepared while the program is well.
    char g_reportPath[PATH_MAX];
    char g_folderPath[PATH_MAX];
    char g_launcherPath[PATH_MAX];
    char g_reason[512]; // of std::terminate

    int g_report = -1;
    std::atomic<int> g_crashedThread{ 0 };
    sigjmp_buf g_nextStage;
    char g_maps[4 << 20];
    size_t g_mapsSize = 0;

    void Sink(const char* data, size_t size)
    {
        for (const int file : { g_report, STDERR_FILENO })
            for (size_t done = 0; file >= 0 && done < size;)
            {
                const ssize_t written = write(file, data + done, size - done);
                if (written <= 0)
                    break;
                done += size_t(written);
            }
    }

    struct File
    {
        const uint8_t* data = nullptr;
        size_t size = 0;
        explicit File(const char* path)
        {
            const int file = open(path, O_RDONLY | O_CLOEXEC);
            struct stat info{};
            if (file >= 0 && fstat(file, &info) == 0 && info.st_size > 0)
            {
                void* mapped = mmap(nullptr, size_t(info.st_size), PROT_READ, MAP_PRIVATE, file, 0);
                if (mapped != MAP_FAILED)
                {
                    data = static_cast<const uint8_t*>(mapped);
                    size = size_t(info.st_size);
                }
            }
            if (file >= 0)
                close(file);
        }
        ~File()
        {
            if (data != nullptr)
                munmap(const_cast<uint8_t*>(data), size);
        }
    };

    // The function of this executable at `offset` from where it is loaded.
    bool WriteOwnFunction(Writer& out, const File& exe, uint64_t offset)
    {
        if (exe.size < sizeof(Elf64_Ehdr))
            return false;
        const auto* header = reinterpret_cast<const Elf64_Ehdr*>(exe.data);
        if (header->e_shoff == 0 || header->e_shoff + uint64_t(header->e_shnum) * sizeof(Elf64_Shdr) > exe.size)
            return false;
        const auto* sections = reinterpret_cast<const Elf64_Shdr*>(exe.data + header->e_shoff);
        for (int i = 0; i < header->e_shnum; i++)
        {
            const Elf64_Shdr& table = sections[i];
            if (table.sh_type != SHT_SYMTAB || table.sh_link >= header->e_shnum || table.sh_offset + table.sh_size > exe.size)
                continue;
            const Elf64_Shdr& strings = sections[table.sh_link];
            const auto* symbols = reinterpret_cast<const Elf64_Sym*>(exe.data + table.sh_offset);
            const Elf64_Sym* best = nullptr;
            for (size_t n = 0; n < table.sh_size / sizeof(Elf64_Sym); n++)
                if (ELF64_ST_TYPE(symbols[n].st_info) == STT_FUNC && symbols[n].st_shndx != SHN_UNDEF && symbols[n].st_value <= offset &&
                    (best == nullptr || symbols[n].st_value > best->st_value))
                    best = &symbols[n];
            if (best == nullptr || strings.sh_offset + best->st_name >= exe.size)
                return false;
            (out << " " << reinterpret_cast<const char*>(exe.data + strings.sh_offset + best->st_name) << "+0x").Hex(offset - best->st_value);
            return true;
        }
        return false;
    }

    void ReadMaps()
    {
        const int file = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
        if (file < 0)
            return;
        ssize_t got;
        while (g_mapsSize < sizeof(g_maps) && (got = read(file, g_maps + g_mapsSize, sizeof(g_maps) - g_mapsSize)) > 0)
            g_mapsSize += size_t(got);
        close(file);
    }

    // The file mapped at `address` and where its first mapping starts, from /proc/self/maps.
    bool FindModule(uint64_t address, std::string_view& path, uint64_t& base, bool* code = nullptr)
    {
        const auto hex = [](const char*& at)
        {
            uint64_t value = 0;
            for (;; at++)
            {
                if (*at >= '0' && *at <= '9')
                    value = value * 16 + uint64_t(*at - '0');
                else if (*at >= 'a' && *at <= 'f')
                    value = value * 16 + uint64_t(*at - 'a' + 10);
                else
                    return value;
            }
        };
        std::string_view current;
        uint64_t currentBase = 0;
        for (size_t at = 0; at < g_mapsSize;)
        {
            const void* newline = memchr(g_maps + at, '\n', g_mapsSize - at);
            if (newline == nullptr)
                return false;
            const size_t end = size_t(static_cast<const char*>(newline) - g_maps);
            const std::string_view line(g_maps + at, end - at);
            const char* text = line.data();
            const uint64_t from = hex(text);
            text++;
            const uint64_t to = hex(text);
            const size_t slash = line.find('/');
            const std::string_view file = slash == std::string_view::npos ? std::string_view() : line.substr(slash);
            if (!file.empty() && file != current)
            {
                current = file;
                currentBase = from;
            }
            if (address >= from && address < to)
            {
                path = file;
                base = currentBase;
                if (code != nullptr)
                    *code = line.size() > size_t(text - line.data()) + 3 && text[3] == 'x'; // " r-xp"
                return !file.empty();
            }
            at = end + 1;
        }
        return false;
    }

    // "libfoo.so+0x1234 function+0x56"
    void WriteCode(Writer& out, const File& exe, uint64_t address)
    {
        static const int s_ownCode = 0;
        std::string_view path, ownPath;
        uint64_t base = 0, ownBase = 0;
        (out << "0x").Hex(address, 12);
        if (!FindModule(address, path, base))
        {
            out << " (no module)";
            return;
        }
        (out << " " << path.substr(path.rfind('/') + 1) << "+0x").Hex(address - base);
        if (FindModule(reinterpret_cast<uint64_t>(&s_ownCode), ownPath, ownBase) && base == ownBase)
        {
            WriteOwnFunction(out, exe, address - base);
            return;
        }
        Dl_info info{};
        if (dladdr(reinterpret_cast<void*>(address), &info) != 0 && info.dli_sname != nullptr)
            (out << " " << info.dli_sname << "+0x").Hex(address - reinterpret_cast<uint64_t>(info.dli_saddr));
    }

    void WriteRegisters(Writer& out, const ucontext_t* context)
    {
        const auto& machine = context->uc_mcontext;
#if defined(__x86_64__)
        static constexpr std::pair<const char*, int> kRegisters[] =
        {
            { "rip", REG_RIP }, { "rsp", REG_RSP }, { "rbp", REG_RBP }, { "rax", REG_RAX }, { "rbx", REG_RBX }, { "rcx", REG_RCX },
            { "rdx", REG_RDX }, { "rsi", REG_RSI }, { "rdi", REG_RDI }, { "r8 ", REG_R8 }, { "r9 ", REG_R9 }, { "r10", REG_R10 },
            { "r11", REG_R11 }, { "r12", REG_R12 }, { "r13", REG_R13 }, { "r14", REG_R14 }, { "r15", REG_R15 },
        };
        int column = 0;
        for (const auto& [name, index] : kRegisters)
            (out << (column++ % 4 == 0 ? "\n" : "  ") << name << "=").Hex(uint64_t(machine.gregs[index]), 16);
#elif defined(__aarch64__)
        ((out << "\npc =").Hex(machine.pc, 16) << "  sp =").Hex(machine.sp, 16);
        for (int i = 0; i < 31; i++)
            ((out << (i % 4 == 0 ? "\n" : "  ") << "x").Dec(i) << (i < 10 ? " =" : "=")).Hex(machine.regs[i], 16);
#endif
        out << "\n";
    }

    // After a call to a wrong address the unwinder knows no way back. The return address is where the call
    // left it, and the callers' are further up the stack, among leftovers of earlier calls.
    void WriteStackScan(Writer& out, const File& exe, const ucontext_t* context)
    {
        out << "The address is not in any code. Return addresses found on the stack (some can be old):\n";
#if defined(__x86_64__)
        const auto* stack = reinterpret_cast<const uint64_t*>(context->uc_mcontext.gregs[REG_RSP]);
#elif defined(__aarch64__)
        const auto* stack = reinterpret_cast<const uint64_t*>(context->uc_mcontext.sp);
        out << "  ";
        WriteCode(out, exe, context->uc_mcontext.regs[30]);
        out << "\n";
#endif
        for (int i = 0, found = 0; i < 1024 && found < 32; i++)
        {
            std::string_view path;
            uint64_t base = 0;
            bool code = false;
            if (!FindModule(stack[i], path, base, &code) || !code)
                continue;
            out << "  ";
            WriteCode(out, exe, stack[i]);
            out << "\n";
            out.Flush();
            found++;
        }
    }

    uint64_t CodeAddress(const ucontext_t* context)
    {
#if defined(__x86_64__)
        return uint64_t(context->uc_mcontext.gregs[REG_RIP]);
#elif defined(__aarch64__)
        return context->uc_mcontext.pc;
#endif
    }

    bool HasMarker(const File& launcher)
    {
        constexpr size_t kFirst = sizeof(CrashReport::kWindowMarker1) - 1, kSecond = sizeof(CrashReport::kWindowMarker2) - 1;
        const uint8_t* const end = launcher.data + launcher.size;
        for (const uint8_t* at = launcher.data; at != nullptr && at < end; at++)
        {
            at = static_cast<const uint8_t*>(memmem(at, size_t(end - at), CrashReport::kWindowMarker1, kFirst));
            if (at == nullptr)
                return false;
            if (size_t(end - at) >= kFirst + kSecond && memcmp(at + kFirst, CrashReport::kWindowMarker2, kSecond) == 0)
                return true;
        }
        return false;
    }

    // The launcher beside the game shows a window about it (launcher/main.cpp). It has no window of the
    // game's process to use: that one is about to go.
    void OpenCrashWindow()
    {
        if (g_launcherPath[0] == '\0' || g_report < 0)
            return;
        {
            // The launcher of this version: an older one would start the game again.
            const File launcher(g_launcherPath);
            if (launcher.data == nullptr || !HasMarker(launcher))
                return;
        }
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        sigset_t none, all;
        sigemptyset(&none);
        sigfillset(&all);
        posix_spawnattr_setsigmask(&attributes, &none);
        posix_spawnattr_setsigdefault(&attributes, &all);
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
        static char s_option[] = "--crash-report";
        char* arguments[] = { g_launcherPath, s_option, g_folderPath, nullptr };
        pid_t child = 0;
        posix_spawn(&child, g_launcherPath, nullptr, &attributes, arguments, environ);
    }

    void OnCrash(int signal, siginfo_t* info, void* contextPointer)
    {
        const int thread = int(syscall(SYS_gettid));
        int expected = 0;
        if (!g_crashedThread.compare_exchange_strong(expected, thread))
        {
            // The report itself failed: on with its next part.
            if (expected == thread)
                siglongjmp(g_nextStage, 1);
            for (;;)
                pause(); // another thread is writing it
        }

        // A lock the crashed code held must not keep a dead game on the screen.
        struct sigaction byDefault{};
        byDefault.sa_handler = SIG_DFL;
        sigaction(SIGALRM, &byDefault, nullptr);
        sigset_t alarmOnly;
        sigemptyset(&alarmOnly);
        sigaddset(&alarmOnly, SIGALRM);
        pthread_sigmask(SIG_UNBLOCK, &alarmOnly, nullptr);
        alarm(15);

        os::file_writer::Flush(); // what led to the crash

        if (g_reportPath[0] != '\0')
            g_report = open(g_reportPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        const auto* context = static_cast<const ucontext_t*>(contextPointer);
        const uint64_t address = reinterpret_cast<uint64_t>(info->si_addr);

        {
            Writer out(Sink);
            out << "\n";
            CrashReport::WriteHead(out);
            (((out << "[Crash] signal ").Dec(signal) << " code ").Dec(info->si_code));
            if ((signal == SIGSEGV || signal == SIGBUS) && info->si_code > 0) // not sent by a process
            {
                (out << " fault=0x").Hex(address);
                CrashReport::WriteGuestAddress(out, address);
            }
            if (g_reason[0] != '\0')
                out << "\nReason: " << g_reason;
            char name[17]{};
            prctl(PR_GET_NAME, name);
            (out << "\nThread: ").Dec(thread) << " " << name << "\n";
        }
        // Each part stands by itself: one that crashes too is left where it is.
        if (sigsetjmp(g_nextStage, 1) == 0)
        {
            ReadMaps();
            const File exe("/proc/self/exe");
            Writer out(Sink);
            out << "At: ";
            WriteCode(out, exe, CodeAddress(context));
            out << "\n\nCall stack:\n";
            out.Flush();
            std::string_view path;
            uint64_t base = 0;
            bool code = false;
            void* frames[64];
            int count = 0;
            if (FindModule(CodeAddress(context), path, base, &code) && code)
                count = backtrace(frames, 64);
            else
                WriteStackScan(out, exe, context);
            bool below = false; // the crashed function; above it is this handler
            for (int pass = 0; pass < 2 && !below; pass++)
                for (int i = 0; i < count; i++)
                {
                    const uint64_t frame = reinterpret_cast<uint64_t>(frames[i]);
                    below = below || pass == 1 || frame == CodeAddress(context);
                    if (!below)
                        continue;
                    out << "  ";
                    WriteCode(out, exe, frame);
                    out << "\n";
                    out.Flush();
                }
        }
        if (sigsetjmp(g_nextStage, 1) == 0)
        {
            Writer out(Sink);
            WriteRegisters(out, context);
        }
        if (sigsetjmp(g_nextStage, 1) == 0)
        {
            Writer out(Sink);
            CrashReport::WriteGuest(out, GetPPCContext());
        }
        if (sigsetjmp(g_nextStage, 1) == 0)
            OpenCrashWindow();

        // On to what the system does with crashes (a core dump).
        alarm(0);
        sigaction(signal, &byDefault, nullptr);
        sigset_t self;
        sigemptyset(&self);
        sigaddset(&self, signal);
        pthread_sigmask(SIG_UNBLOCK, &self, nullptr);
        raise(signal);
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
    static constexpr size_t kSize = 128 << 10;
    struct Stack
    {
        void* memory = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Stack()
        {
            if (memory == MAP_FAILED)
                return;
            stack_t stack{};
            stack.ss_sp = memory;
            stack.ss_size = kSize;
            sigaltstack(&stack, nullptr);
        }
        ~Stack()
        {
            if (memory == MAP_FAILED)
                return;
            stack_t stack{};
            stack.ss_flags = SS_DISABLE;
            sigaltstack(&stack, nullptr);
            munmap(memory, kSize);
        }
    };
    static thread_local Stack s_stack;
}

void CrashReport::Install()
{
    const auto copy = [](char (&to)[PATH_MAX], const std::filesystem::path& path)
    {
        if (path.native().size() < sizeof(to))
            memcpy(to, path.c_str(), path.native().size() + 1);
    };
    if (!RunLog::Folder().empty())
    {
        copy(g_folderPath, std::filesystem::absolute(RunLog::Folder()));
        copy(g_reportPath, std::filesystem::absolute(RunLog::Folder()) / "crash.txt");
        copy(g_launcherPath, os::process::GetExecutableRoot() / "reliberty");
    }
    // The first call loads the unwinder, which allocates.
    void* frames[4];
    backtrace(frames, 4);

    InitThread();
    std::set_terminate(OnTerminate);
    struct sigaction action{};
    action.sa_sigaction = OnCrash;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    for (const int signal : { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGABRT })
        sigaction(signal, &action, nullptr);
}
