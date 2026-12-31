// reliberty-builder-cli, the builder's command line (reliberty-builder is the window). The engine
// bundle is the folder this executable is in.
//
//   reliberty-builder-cli --game-files <folder> [--game-files <folder>] --output <folder> [options]
//
// See docs/builder.md.

#include "builder.h"
#include "process.h"

#include <cstdio>
#include <cstdlib>
#include <string>

static void Usage()
{
    fprintf(stderr,
        "Usage: reliberty-builder-cli --game-files <folder> [--game-files <folder>] --output <folder> [options]\n"
        "\n"
        "Builds reliberty from your copy of Grand Theft Auto IV or Episodes from Liberty City for\n"
        "Xbox 360 (the contents of the disc: default.xex, common.rpf, ...) into <output>, ready to\n"
        "play. Give --game-files once for each game to build them all into the same folder; a game\n"
        "that is already there and not given is left as it is.\n"
        "\n"
        "  --copy-game-files   copy the game files into <output>/gamefiles-<game> (default: link to them)\n"
        "  --no-game-files     leave them where they are (start the game with --gamefiles <folder>)\n"
        "  --jobs <n>          parallel compiles (default: processors - 1)\n"
        "  --keep-work         keep <output>/.reliberty-build (generated code, objects, logs)\n"
        "  --bundle <folder>   the engine bundle (default: the folder of this program)\n"
        "  --any-game-version  build from a default.xex this bundle does not list (unsupported)\n");
}

int main(int argc, char** argv)
{
    Builder::Options options;
    options.bundle = Builder::ExecutableDirectory();
    for (int i = 1; i < argc; i++)
    {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--game-files" && hasValue)
            options.gameFiles.emplace_back(argv[++i]);
        else if (arg == "--output" && hasValue)
            options.output = argv[++i];
        else if (arg == "--bundle" && hasValue)
            options.bundle = argv[++i];
        else if (arg == "--jobs" && hasValue)
            options.jobs = unsigned(strtoul(argv[++i], nullptr, 10));
        else if (arg == "--copy-game-files")
            options.gameFilesMode = Builder::GameFilesMode::Copy;
        else if (arg == "--no-game-files")
            options.gameFilesMode = Builder::GameFilesMode::None;
        else if (arg == "--keep-work")
            options.keepWork = true;
        else if (arg == "--any-game-version")
            options.anyGameVersion = true;
        else
        {
            Usage();
            return arg == "-h" || arg == "--help" ? 0 : 1;
        }
    }
    if (options.gameFiles.empty() || options.output.empty())
    {
        Usage();
        return 1;
    }

    std::string lastStep, lastDetail, lastGame;
    const Builder::Result result = Builder::Build(options, [&](const Builder::Progress& progress)
    {
        if (progress.game.id != lastGame && progress.id != Builder::Step::CleanUp)
        {
            printf("\n%s (%s), %zu of %zu\n", progress.game.title.c_str(), progress.game.id.c_str(), progress.gameIndex + 1, progress.gameCount);
            lastGame = progress.game.id;
            lastStep.clear();
        }
        // Copying reports every few MB: one line per file.
        const bool repeated = progress.step == lastStep && progress.detail == lastDetail && progress.done != progress.total;
        lastDetail = progress.detail;
        if (progress.total != 0 && progress.done != 0)
        {
            if (repeated)
                return;
            const int width = int(std::to_string(progress.total).size());
            printf("[%*zu/%zu] %s %s\n", width, progress.done, progress.total, progress.step.c_str(), progress.detail.c_str());
        }
        else if (progress.step != lastStep)
            printf("==> %s\n", progress.step.c_str());
        lastStep = progress.step;
        fflush(stdout);
    });

    if (!result.error.empty())
    {
        fprintf(stderr, "\nreliberty-builder-cli: %s\n", result.error.c_str());
        return 1;
    }
    printf("\nreliberty is ready in %s:\n", options.output.string().c_str());
    for (const auto& game : result.games)
        printf("  %s  %s\n", Builder::ExecutableName(game.id).c_str(), game.title.c_str());
    for (const auto& note : result.notes)
        printf("%s\n", note.c_str());
    printf("It contains code recompiled from your game: do not share this folder.\n");
    return 0;
}
