#include <os/file_writer.h>
#include <os/logger.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
    constexpr size_t kMaxQueuedBytes = 16u << 20;
    constexpr auto kSlowWrite = std::chrono::milliseconds(50);

    struct Record
    {
        std::string data;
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
        std::vector<Record> records;
        size_t bytes = 0;

        Writer()
        {
            std::thread([this] { Run(); }).detach();
            g_started = true;
        }

        void Run()
        {
            t_isWriter = true;
            std::vector<Record> batch;
            while (true)
            {
                {
                    std::unique_lock lock(mutex);
                    added.wait(lock, [this] { return !records.empty(); });
                    batch.swap(records);
                    bytes = 0;
                }
                taken.notify_all();
                for (const Record& record : batch)
                {
                    const auto start = std::chrono::steady_clock::now();
                    record.write(record.data);
                    const auto time = std::chrono::steady_clock::now() - start;
                    if (time >= kSlowWrite)
                        LOGF_IMPL(Warning, "Disk", "held up a write for {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(time).count());
                    g_written.fetch_add(1, std::memory_order_release);
                }
                batch.clear();
            }
        }
    };
}

void os::file_writer::Queue(std::string record, void (*write)(const std::string& record))
{
    static Writer* s_writer = new Writer(); // never destroyed: threads log until the process is gone
    {
        std::unique_lock lock(s_writer->mutex);
        s_writer->taken.wait(lock, [] { return s_writer->bytes < kMaxQueuedBytes || t_isWriter; });
        s_writer->bytes += record.size();
        s_writer->records.push_back({ std::move(record), write });
        g_added.fetch_add(1, std::memory_order_release);
    }
    s_writer->added.notify_one();
}

void os::file_writer::Flush(std::chrono::milliseconds timeout)
{
    if (!g_started || t_isWriter)
        return;
    const uint64_t target = g_added.load(std::memory_order_acquire);
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (g_written.load(std::memory_order_acquire) < target && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
