#pragma once

// The log of this run, kept in every build: <user folder>/logs/<yyyymmdd-hhmmss>-<game>/log.txt, with
// what a bug report needs at its start (version, system, GPU, changed settings). A crash adds
// crash.txt and, on Windows, crash.dmp (crash_report.h). See docs/debugging.md "Logs and crash reports".
//
// The home folder and the user's name are replaced in everything written here.

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace RunLog
{
    // Removes the oldest runs so that `keep` are left with this one (negative: removes none), creates this
    // run's folder and takes over stderr: what libraries print there (Vulkan errors above all) goes to the
    // log too. Without it (the launcher), or with `keep` 0, nothing is written.
    void Start(std::string_view gameId, int keep);

    // This run's folder; empty when it was not started or could not be made.
    const std::filesystem::path& Folder();

    // <user folder>/logs
    std::filesystem::path Root();

    // The newest folder of any game made at or after `since`; empty if there is none.
    std::filesystem::path FindRun(std::chrono::system_clock::time_point since);

    // One line, without its line break. The file writer's thread writes it (os/file_writer.h).
    void Write(std::string_view line);

    // Whether stderr goes only to the log (Windows, started without a console or redirection).
    bool OwnsStderr();

    std::string Scrub(std::string text);

    void WriteSystem();
    void WriteSettings();
}
