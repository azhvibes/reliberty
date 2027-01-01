#include <os/log_writer.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
    constexpr size_t kMaxQueuedBytes = 16u << 20;
    constexpr auto kSlowWrite = std::chrono::milliseconds(50);

    struct Line
    {
        std::string text;
        void (*write)(const std::string&);
    };

    std::atomic<uint64_t> g_added{ 0 };
    std::atomic<uint64_t> g_written{ 0 };
    std::atomic<bool> g_started{ false };
    thread_local bool t_isWriter = false;

    struct Writer
    {
        std::mutex mutex;
        std::condition_variable added;
        std::condition_variable taken;
        std::vector<Line> lines;
        size_t bytes = 0;

        Writer()
        {
            std::thread([this] { Run(); }).detach();
            g_started = true;
        }

        void Run()
        {
            t_isWriter = true;
            std::vector<Line> batch;
            while (true)
            {
                {
                    std::unique_lock lock(mutex);
                    added.wait(lock, [this] { return !lines.empty(); });
                    batch.swap(lines);
                    bytes = 0;
                }
                taken.notify_all();
                for (const Line& line : batch)
                {
                    const auto start = std::chrono::steady_clock::now();
                    line.write(line.text);
                    const auto time = std::chrono::steady_clock::now() - start;
                    if (time >= kSlowWrite)
                        line.write(fmt::format("[Log] the disk held up a write for {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(time).count()));
                    g_written.fetch_add(1, std::memory_order_release);
                }
                batch.clear();
            }
        }
    };
}

void os::logger::Queue(std::string line, void (*write)(const std::string& line))
{
    static Writer* s_writer = new Writer(); // never destroyed: threads log until the process is gone
    {
        std::unique_lock lock(s_writer->mutex);
        s_writer->taken.wait(lock, [] { return s_writer->bytes < kMaxQueuedBytes; });
        s_writer->bytes += line.size();
        s_writer->lines.push_back({ std::move(line), write });
        g_added.fetch_add(1, std::memory_order_release);
    }
    s_writer->added.notify_one();
}

void os::logger::Flush(std::chrono::milliseconds timeout)
{
    if (!g_started || t_isWriter)
        return;
    const uint64_t target = g_added.load(std::memory_order_acquire);
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (g_written.load(std::memory_order_acquire) < target && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
