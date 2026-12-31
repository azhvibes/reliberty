#pragma once

// reliberty-builder (issue #72): builds the games on the player's machine from their own game
// files and an engine bundle (tools/build/make_bundle.py), which holds everything that is not
// derived from a game. The CLI (cli.cpp) and the GUI (gui/) drive Build().
//
// One output folder holds any of the supported games: reliberty-<id>[.exe] and gamefiles-<id> each,
// where <id> is the game and its region ("gta4-us"), and reliberty[.exe], the launcher that starts them.
// It has no game code: the bundle brings it ready to run.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace Builder
{
    enum class GameFilesMode
    {
        Link, // gamefiles-<id>/ in the output is a symbolic link to the game files
        Copy, // gamefiles-<id>/ is a copy
        None, // each game finds its files elsewhere (--gamefiles, $RELIBERTY_GAMEFILES, ...)
    };

    struct Options
    {
        std::filesystem::path bundle;    // the engine bundle (manifest.toml)
        std::vector<std::filesystem::path> gameFiles; // a disc's contents (default.xex, common.rpf, ...) per game, all different games
        std::filesystem::path output;    // the folder to play from; games already there that are not in gameFiles are left alone
        GameFilesMode gameFilesMode = GameFilesMode::Link;
        unsigned jobs = 0;               // parallel compiles; 0: DefaultJobs()
        bool keepWork = false;           // keep <output>/.reliberty-build (generated code, objects, logs)
        bool anyGameVersion = false;     // build from a default.xex the bundle does not list, as the supported game it looks most like
        const std::atomic<bool>* cancel = nullptr; // set to stop the build (running tools are stopped)
    };

    // A game version the bundle can build.
    struct Game
    {
        std::string id;     // "gta4-us"
        std::string title;  // "Grand Theft Auto IV"
        std::string region; // "us"
    };

    // reliberty-<id>, with .exe on Windows.
    std::string ExecutableName(const std::string& id);

    // reliberty, with .exe on Windows: the launcher (src/launcher/).
    std::string LauncherName();

    // Whether `executable` is a launcher. Before the games had names of their own, GTA IV was called reliberty.
    bool IsLauncher(const std::filesystem::path& executable);

    // The steps of one game's build, in order (CleanUp and Done: once, after the last game). A step whose inputs have not changed since the last build
    // in the same output folder is skipped without a report.
    enum class Step
    {
        CheckGameFiles,
        ExtractShaders,
        RecompileCode,
        RecompileShaders,
        Compile,
        Link,
        PlaceGameFiles,
        InstallLauncher, // once, after the last game
        CleanUp,
        Done,
    };

    struct Progress
    {
        Step id = Step::CheckGameFiles;
        Game game;            // the game being built; empty while the game files are checked
        size_t gameIndex = 0; // of gameCount
        size_t gameCount = 0;
        std::string step;   // "Recompiling code", "Compiling", ...
        std::string detail; // the file being worked on, if any
        size_t done = 0;    // items of this step finished
        size_t total = 0;   // 0: the step has no countable items
    };

    using ProgressCallback = std::function<void(const Progress&)>;

    // What Build() returns when Options::cancel stopped it.
    inline constexpr const char* kCancelled = "The build was cancelled.";

    struct Result
    {
        std::string error;              // empty on success, else what went wrong (with the log to look at)
        std::vector<std::string> notes; // what the player should know about a finished build
        std::vector<Game> games;        // the games built, in the order of Options::gameFiles
    };

    Result Build(const Options& options, const ProgressCallback& progress);

    struct Identified
    {
        Game game;
        std::string error; // empty when the folder holds a version the bundle supports, else what is wrong
    };

    // Which game the files in `gameFiles` are. Reads default.xex (a few MB).
    Identified IdentifyGame(const std::filesystem::path& bundle, const std::filesystem::path& gameFiles);

    // The supported games (ids) whose files are in `output` in a folder of their own rather than
    // through a link: a build with GameFilesMode::Copy does not copy those again.
    std::vector<std::string> InstalledGameFiles(const std::filesystem::path& bundle, const std::filesystem::path& output);

    // Parallel compiles when Options::jobs is 0: processors - 1, and no more than the memory
    // allows (a compile of the generated code peaks at ~320 MB).
    unsigned DefaultJobs();

    // Disk space each game's build needs in the output folder besides copied game files: its work
    // folder at its largest (generated code and objects; kept until all games are built) and the
    // executable.
    inline constexpr uint64_t kBuildSpace = 3ull << 30;
}
