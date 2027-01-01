#pragma once

#include <chrono>
#include <string>

// Writes small records (the log's lines, new pipelines) from a thread of its own, so that no game,
// render or audio thread waits for the disk: a file system can hold up a write for 0.2 s
// (docs/engine-notes.md, "A freeze every 30 seconds"), and the game thread logs in almost every frame.
//
// Records are written within microseconds, in the order they were added. What is still queued is
// lost when the process ends, so call Flush before ending it on purpose or in a crash handler.
namespace os::file_writer
{
    // `write` is called with `record` on the writer thread. Waits only when 16 MB are queued.
    void Queue(std::string record, void (*write)(const std::string& record));

    // Waits until the records queued so far are written, `timeout` at most. Takes no lock and
    // allocates nothing, so a crash handler may call it.
    void Flush(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000));
}
