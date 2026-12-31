#include "paths.h"
#include <kernel/xex_identity.h>
#include <known_games.h>
#include <os/process.h>

std::filesystem::path g_executableRoot = os::process::GetExecutableRoot();

static std::filesystem::path g_gameFilesOverride;

bool CheckPortable()
{
    return std::filesystem::exists(g_executableRoot / "portable.txt");
}

#ifdef _WIN32
// FOLDERID_RoamingAppData / FOLDERID_LocalAppData. Inlined so this file does not include shlobj.h.
static const GUID kRoamingAppData = { 0x3EB685DB, 0x65F9, 0x4CF6, { 0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D } };
static const GUID kLocalAppData = { 0xF1B32785, 0x6FBA, 0x4FCF, { 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91 } };

static std::filesystem::path KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR raw = nullptr;
    std::filesystem::path path;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw != nullptr)
        path = raw;
    CoTaskMemFree(raw);
    return path;
}

static std::filesystem::path ConfigDirectory()
{
    return KnownFolder(kRoamingAppData) / USER_DIRECTORY;
}

static std::filesystem::path DataDirectory()
{
    return KnownFolder(kLocalAppData) / USER_DIRECTORY;
}
#else
static std::filesystem::path XdgDirectory(const char* variable, const char* fallback)
{
    if (const char* value = getenv(variable); value != nullptr && value[0] == '/')
        return value;

    const char* home = getenv("HOME");
    if (home == nullptr)
        home = getpwuid(getuid())->pw_dir;
    return std::filesystem::path(home) / fallback;
}

static std::filesystem::path ConfigDirectory()
{
    return XdgDirectory("XDG_CONFIG_HOME", ".config") / USER_DIRECTORY;
}

static std::filesystem::path DataDirectory()
{
    return XdgDirectory("XDG_DATA_HOME", ".local/share") / USER_DIRECTORY;
}
#endif

const std::filesystem::path& GetConfigPath()
{
    static const std::filesystem::path path = CheckPortable() ? g_executableRoot : ConfigDirectory();
    return path;
}

const std::filesystem::path& GetUserPath()
{
    static const std::filesystem::path path = CheckPortable() ? g_executableRoot : DataDirectory();
    return path;
}

void SetGameFilesOverride(const std::filesystem::path& path)
{
    g_gameFilesOverride = path;
}

namespace
{
    struct GameFilesCandidate
    {
        std::filesystem::path path;
        bool chosen;    // by the player: another game there is an error, not a reason to look further
        bool plainName; // gamefiles, without the game's id
    };

    std::vector<GameFilesCandidate> GameFilesCandidates()
    {
        std::vector<GameFilesCandidate> candidates;
        if (!g_gameFilesOverride.empty())
            candidates.push_back({ g_gameFilesOverride, true, false });
        if (const char* value = getenv("RELIBERTY_GAMEFILES"); value != nullptr && value[0] != '\0')
            candidates.push_back({ value, true, false });
        for (const auto& folder : { g_executableRoot, DataDirectory() })
        {
            candidates.push_back({ folder / (std::string("gamefiles-") + g_game.id), false, false });
            candidates.push_back({ folder / "gamefiles", false, true });
        }
        return candidates;
    }

    // Why the default.xex is not the game this executable was made from; empty if it is.
    std::string WrongGame(const std::filesystem::path& xex, bool exactly)
    {
        const auto identity = XexIdentity::Read(xex);
        if (!identity)
            return "its default.xex is not an Xbox 360 executable";
        if (identity->mediaId == g_game.mediaId)
            return {};
        for (const KnownGame& game : kKnownGames)
        {
            if (game.mediaId == identity->mediaId)
                return std::string("it holds ") + game.title + " (" + game.id + ")";
        }
        // Another version of the game, which reliberty-builder --any-game-version may have been given.
        if (!exactly && identity->imageSize == g_game.imageSize)
            return {};
        char text[96];
        snprintf(text, sizeof(text), "it holds another game or version (title %08X, media %08X)", identity->titleId, identity->mediaId);
        return text;
    }

    struct GameFilesSearch
    {
        std::filesystem::path found;
        std::vector<std::string> notes;
    };

    const GameFilesSearch& SearchGameFiles()
    {
        static const GameFilesSearch search = []
        {
            GameFilesSearch result;
            std::error_code ec;
            for (const auto& candidate : GameFilesCandidates())
            {
                if (!std::filesystem::exists(candidate.path / "default.xex", ec))
                    continue;
                const std::string wrong = WrongGame(candidate.path / "default.xex", candidate.plainName);
                if (wrong.empty())
                {
                    result.found = std::filesystem::canonical(candidate.path, ec);
                    break;
                }
                result.notes.push_back(candidate.path.string() + ": " + wrong);
                if (candidate.chosen)
                    break;
            }
            return result;
        }();
        return search;
    }
}

std::vector<std::filesystem::path> GetGameFilesSearchPaths()
{
    std::vector<std::filesystem::path> paths;
    for (const auto& candidate : GameFilesCandidates())
        paths.push_back(candidate.path);
    return paths;
}

const std::filesystem::path& GetGameFilesPath()
{
    return SearchGameFiles().found;
}

const std::vector<std::string>& GetGameFilesNotes()
{
    return SearchGameFiles().notes;
}
