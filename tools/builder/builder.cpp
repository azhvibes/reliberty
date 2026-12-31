#include "builder.h"
#include "process.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <kernel/xex_identity.h>
#include <TinySHA1.hpp>
#include <toml++/toml.hpp>

namespace fs = std::filesystem;

namespace Builder
{
    namespace
    {
        // A game version the bundle was made for ([[game]], from recomp/config/<id>/game.toml).
        struct SupportedGame : Game
        {
            std::string xexSha1;      // of default.xex
            std::string looseShaders; // folder of effects outside common.rpf, if any
        };

        // The bundle's manifest.toml (tools/build/make_bundle.py). Paths are relative to the bundle;
        // {game} in a path, the link command or the executable's name is the game's id.
        struct Manifest
        {
            std::vector<SupportedGame> games;
            std::vector<std::string> compile;      // command template: {bundle} {gen} {source} {object}
            std::vector<std::string> link;         // command template: {bundle} {game} {objects} {output}
            std::string output;                    // the executable's name
            std::map<std::string, std::string> files; // xenon_recomp, xenos_recomp, xex_tool, tool_libraries,
                                                       // recomp_config, switch_tables, context_template,
                                                       // shader_common, ppc_config, launcher
        };

        struct BuildError
        {
            std::string message;
        };

        [[noreturn]] void Fail(std::string message)
        {
            throw BuildError{ std::move(message) };
        }

        std::vector<std::string> StringArray(const toml::node_view<const toml::node>& node, const char* name)
        {
            const toml::array* array = node.as_array();
            if (array == nullptr)
                Fail(std::string("manifest.toml: ") + name + " is missing");
            std::vector<std::string> result;
            for (const auto& item : *array)
                result.push_back(item.value_or(std::string()));
            return result;
        }

        Manifest LoadManifest(const fs::path& bundle)
        {
            const fs::path path = bundle / "manifest.toml";
            if (!fs::exists(path))
                Fail("No engine bundle in " + bundle.string() + " (manifest.toml is missing).");
            toml::table table;
            try
            {
                table = toml::parse_file(path.string());
            }
            catch (const toml::parse_error& error)
            {
                Fail("manifest.toml: " + std::string(error.description()));
            }

            Manifest manifest;
            const toml::table& constTable = table;
            if (const toml::array* games = constTable["game"].as_array())
            {
                for (const auto& node : *games)
                {
                    const toml::table* entry = node.as_table();
                    if (entry == nullptr)
                        continue;
                    const auto text = [&](const char* key) { return (*entry)[key].value_or(std::string()); };
                    manifest.games.push_back({ { text("id"), text("title"), text("region") }, text("xex_sha1"), text("loose_shaders") });
                    if (manifest.games.back().id.empty() || manifest.games.back().xexSha1.empty())
                        Fail("manifest.toml: a [[game]] without id or xex_sha1");
                }
            }
            if (manifest.games.empty())
                Fail("manifest.toml: no [[game]]");
            manifest.compile = StringArray(constTable["compile"]["command"], "compile.command");
            manifest.link = StringArray(constTable["link"]["command"], "link.command");
            manifest.output = constTable["link"]["output"].value_or(std::string("reliberty-{game}"));
            if (const toml::table* files = constTable["files"].as_table())
            {
                for (const auto& [key, value] : *files)
                    manifest.files[std::string(key.str())] = value.value_or(std::string());
            }
            for (const char* key : { "xenon_recomp", "xenos_recomp", "xex_tool", "tool_libraries", "recomp_config",
                     "switch_tables", "context_template", "shader_common", "ppc_config", "launcher" })
            {
                if (manifest.files[key].empty())
                    Fail(std::string("manifest.toml: files.") + key + " is missing");
            }
            return manifest;
        }

        std::string Sha1Hex(const fs::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            sha1::SHA1 sha;
            std::vector<char> buffer(1 << 20);
            while (in)
            {
                in.read(buffer.data(), std::streamsize(buffer.size()));
                if (in.gcount() > 0)
                    sha.processBytes(buffer.data(), size_t(in.gcount()));
            }
            sha1::SHA1::digest32_t digest;
            sha.finalize(digest);
            char hex[41];
            for (int i = 0; i < 5; i++)
                snprintf(hex + i * 8, 9, "%08x", digest[i]);
            return hex;
        }

        std::string ReadFile(const fs::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            std::ostringstream content;
            content << in.rdbuf();
            return content.str();
        }

        // The last lines of a log, for an error message.
        std::string Tail(const fs::path& log, size_t lines = 20)
        {
            std::vector<std::string> all;
            std::ifstream in(log);
            for (std::string line; std::getline(in, line);)
                all.push_back(line);
            std::string tail;
            for (size_t i = all.size() > lines ? all.size() - lines : 0; i < all.size(); i++)
                tail += "  " + all[i] + "\n";
            return tail;
        }

        // Replaces the {name} placeholders in a command template; {objects} expands to one
        // argument per object file.
        std::vector<std::string> Expand(const std::vector<std::string>& command, const std::map<std::string, std::string>& values,
            const std::vector<std::string>& objects = {})
        {
            std::vector<std::string> result;
            for (const auto& arg : command)
            {
                if (arg == "{objects}")
                {
                    result.insert(result.end(), objects.begin(), objects.end());
                    continue;
                }
                std::string expanded = arg;
                for (const auto& [name, value] : values)
                {
                    const std::string key = "{" + name + "}";
                    for (size_t at = expanded.find(key); at != std::string::npos; at = expanded.find(key, at + value.size()))
                        expanded.replace(at, key.size(), value);
                }
                result.push_back(std::move(expanded));
            }
            return result;
        }

        // Whether `output` is missing or older than any of `inputs` (a step's inputs changed).
        bool Stale(const fs::path& output, std::initializer_list<fs::path> inputs)
        {
            std::error_code ec;
            const auto outputTime = fs::last_write_time(output, ec);
            if (ec)
                return true;
            for (const auto& input : inputs)
            {
                if (fs::last_write_time(input, ec) > outputTime || ec)
                    return true;
            }
            return false;
        }

        void Touch(const fs::path& path)
        {
            std::ofstream(path, std::ios::trunc).close();
        }

        // A symbolic link or (Windows) a directory junction, which std::filesystem may not report
        // as a link.
        bool IsLink(const fs::path& path)
        {
#ifdef _WIN32
            const DWORD attributes = GetFileAttributesW(path.wstring().c_str());
            return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
            std::error_code ec;
            return fs::is_symlink(fs::symlink_status(path, ec));
#endif
        }

        // Removes the link itself, never what it points to.
        void RemoveLink(const fs::path& path)
        {
#ifdef _WIN32
            if (!RemoveDirectoryW(path.wstring().c_str()) && !DeleteFileW(path.wstring().c_str()))
                Fail("Could not remove the link " + path.string() + " (error " + std::to_string(GetLastError()) + ").");
#else
            fs::remove(path);
#endif
        }

        // Links the folder `target` to `source`; what is wrong, if it cannot. A relative source is
        // relative to the link's folder.
        std::string LinkFolder(const fs::path& source, const fs::path& target, const fs::path& log)
        {
            std::error_code ec;
            fs::create_directory_symlink(source, target, ec);
#ifdef _WIN32
            // A symbolic link needs developer mode or administrator rights; a directory junction
            // needs neither (local drives only, and an absolute path).
            if (ec)
            {
                const fs::path absolute = source.is_absolute() ? source : target.parent_path() / source;
                fs::remove(log);
                if (RunProcess({ "cmd.exe", "/d", "/c", "mklink", "/J", target.string(), absolute.string() }, log) == 0)
                    ec.clear();
            }
#endif
            return ec ? ec.message() : std::string();
        }

        std::string SupportedGames(const Manifest& manifest)
        {
            std::string text;
            for (const auto& game : manifest.games)
                text += "\n  " + game.title + " (" + game.id + ")";
            return text;
        }

        std::string RegionName(uint32_t regions)
        {
            if (regions == 0xFFFFFFFF)
                return "region-free";
            std::string text;
            const std::pair<uint32_t, const char*> names[] = { { 0x000000FF, "North America" }, { 0x0000FF00, "Japan and Asia" }, { 0x00FF0000, "Europe" } };
            for (const auto& [mask, name] : names)
            {
                if (regions & mask)
                    text += (text.empty() ? "" : ", ") + std::string(name);
            }
            return text.empty() ? "unknown region" : text;
        }

        // The supported game in a folder; Fail()s with what is wrong.
        const SupportedGame& Identify(const Manifest& manifest, const fs::path& gameFiles, bool anyVersion)
        {
            const fs::path xex = gameFiles / "default.xex";
            if (!fs::exists(xex) || !fs::exists(gameFiles / "common.rpf"))
                Fail("default.xex and common.rpf are not in " + gameFiles.string() +
                    ". Choose the folder with the contents of the game disc (see gamefiles/README.md).");
            const std::string sha1 = Sha1Hex(xex);
            const auto complete = [&](const SupportedGame& game) { return game.looseShaders.empty() || fs::is_directory(gameFiles / game.looseShaders); };
            for (const auto& game : manifest.games)
            {
                if (game.xexSha1 != sha1)
                    continue;
                if (!complete(game))
                    Fail("The files of " + game.title + " in " + gameFiles.string() + " are incomplete: " + game.looseShaders + " is missing.");
                return game;
            }

            const auto identity = XexIdentity::Read(xex);
            constexpr uint32_t kTitleId = 0x545407F2; // GTA IV and Episodes from Liberty City alike
            if (!identity || identity->titleId != kTitleId)
                Fail("The default.xex in " + gameFiles.string() + " is not Grand Theft Auto IV or Episodes from Liberty City "
                    "for Xbox 360. Supported:" + SupportedGames(manifest));
            if (anyVersion)
            {
                // The one whose extra effects are there (the episodes'), else the one that needs none.
                for (const bool loose : { true, false })
                {
                    for (const auto& game : manifest.games)
                    {
                        if (game.looseShaders.empty() != loose && complete(game))
                            return game;
                    }
                }
            }
            char media[9];
            snprintf(media, sizeof(media), "%08X", identity->mediaId);
            Fail("The game in " + gameFiles.string() + " is a version that is not supported: " + RegionName(identity->regions) + ", media ID " +
                media + ", SHA-1 of default.xex " + sha1 + ". Supported, as on the disc and without title updates:" + SupportedGames(manifest));
        }

        class Run
        {
        public:
            Run(const Options& options, const ProgressCallback& progress, Result& result)
                : m_options(options), m_progress(progress), m_result(result)
            {
            }

            void Execute()
            {
                m_bundle = fs::absolute(m_options.bundle);
                m_output = fs::absolute(m_options.output);
                m_manifest = LoadManifest(m_bundle);
                m_manifestPath = m_bundle / "manifest.toml";

                // Everything that can be wrong with the game files, before anything is built.
                Report(Step::CheckGameFiles, "Checking game files");
                std::vector<std::pair<const SupportedGame*, fs::path>> games;
                for (const auto& folder : m_options.gameFiles)
                {
                    const fs::path path = fs::absolute(folder);
                    const SupportedGame& game = Identify(m_manifest, path, m_options.anyGameVersion);
                    for (const auto& [other, otherPath] : games)
                    {
                        if (other->id == game.id)
                            Fail(otherPath.string() + " and " + path.string() + " are the same game, " + game.title + " (" + game.id + ").");
                    }
                    CheckPlace(game, path);
                    games.emplace_back(&game, path);
                }
                if (games.empty())
                    Fail("No game files.");

                const fs::path work = m_output / ".reliberty-build";
                RemoveOldWork(work);
                m_count = games.size();
                for (m_index = 0; m_index < m_count; m_index++)
                {
                    m_game = games[m_index].first;
                    m_gameFiles = games[m_index].second;
                    m_work = work / m_game->id;
                    m_xex = m_gameFiles / "default.xex";
                    m_rpf = m_gameFiles / "common.rpf";
                    fs::create_directories(m_work / "logs");
                    ExtractShaders();
                    RecompileCode();
                    RecompileShaders();
                    Compile();
                    Link();
                    PlaceGameFiles();
                    m_result.games.push_back(*m_game);
                }
                m_index = m_count - 1;
                InstallLauncher();
                if (!m_options.keepWork)
                {
                    Report(Step::CleanUp, "Cleaning up");
                    fs::remove_all(work);
                }
                Report(Step::Done, "Done");
            }

        private:
            void Report(Step id, const std::string& step, const std::string& detail = {}, size_t done = 0, size_t total = 0)
            {
                CheckCancel();
                if (m_progress)
                    m_progress(MakeProgress(id, step, detail, done, total));
            }

            Progress MakeProgress(Step id, const std::string& step, const std::string& detail, size_t done, size_t total) const
            {
                return { id, m_game != nullptr ? Game(*m_game) : Game(), m_index, m_count, step, detail, done, total };
            }

            bool Cancelled() const
            {
                return m_options.cancel != nullptr && m_options.cancel->load();
            }

            void CheckCancel() const
            {
                if (Cancelled())
                    Fail(kCancelled);
            }

            fs::path BundleFile(const std::string& key) const
            {
                return m_bundle / Expand({ m_manifest.files.at(key) }, { { "game", m_game->id } }).front();
            }

            Environment ToolEnvironment() const
            {
#ifdef _WIN32
                // dxcompiler.dll and dxil.dll are next to XenosRecomp.exe, where Windows looks first.
                return {};
#else
                // XenosRecomp loads dxcompiler from the bundle.
                std::string libraries = BundleFile("tool_libraries").string();
                if (const char* existing = getenv("LD_LIBRARY_PATH"); existing != nullptr && *existing != '\0')
                    libraries += ":" + std::string(existing);
                return { { "LD_LIBRARY_PATH", libraries } };
#endif
            }

            // `file` relative to `directory`, for XenonRecomp's config (it appends the paths to the
            // config's directory). A file on another drive has no relative path: it is copied in.
            std::string RelativeTo(const fs::path& file, const fs::path& directory)
            {
                fs::path relative = fs::relative(file, directory);
                if (relative.empty())
                {
                    fs::copy_file(file, directory / file.filename(), fs::copy_options::update_existing);
                    relative = file.filename();
                }
                return relative.generic_string();
            }

            void RunTool(const std::string& name, const std::vector<std::string>& argv)
            {
                const fs::path log = m_work / "logs" / (name + ".log");
                fs::remove(log);
                const int code = RunProcess(argv, log, ToolEnvironment(), m_options.cancel);
                CheckCancel();
                if (code != 0)
                    Fail(name + " failed (exit code " + std::to_string(code) + "). The end of " + log.string() + ":\n" + Tail(log));
            }

            // Versions with one game had its generated code and objects in the work folder itself.
            // Only their names: a work folder is the builder's own, but nothing else is touched.
            void RemoveOldWork(const fs::path& work)
            {
                for (const char* name : { "gen", "obj", "shaders", "logs", "shaders.stamp", "ppc.stamp" })
                    fs::remove_all(work / name);
            }

            void ExtractShaders()
            {
                const fs::path shaders = m_work / "shaders";
                const fs::path stamp = m_work / "shaders.stamp";
                const fs::path loose = m_game->looseShaders.empty() ? m_xex : m_gameFiles / m_game->looseShaders;
                if (!Stale(stamp, { m_xex, m_rpf, loose, m_manifestPath }))
                    return;
                Report(Step::ExtractShaders, "Extracting shaders");
                fs::remove_all(shaders);
                const std::string xexTool = BundleFile("xex_tool").string();
                RunTool("xex_tool-rpf", { xexTool, "rpf-shaders", m_xex.string(), m_rpf.string(), shaders.string() });
                RunTool("xex_tool-xex", { xexTool, "shaders", m_xex.string(), (shaders / "xex").string() });
                if (!m_game->looseShaders.empty())
                    RunTool("xex_tool-dir", { xexTool, "dir-shaders", loose.string(), (shaders / "loose").string() });
                Touch(stamp);
            }

            void RecompileCode()
            {
                const fs::path gen = m_work / "gen";
                const fs::path stamp = m_work / "ppc.stamp";
                if (Stale(stamp, { m_xex, m_manifestPath }))
                {
                    Report(Step::RecompileCode, "Recompiling code");
                    fs::remove_all(gen / "ppc");
                    fs::create_directories(gen / "ppc");

                    // XenonRecomp appends the config's paths to its directory as strings, so they
                    // are written relative to it.
                    std::istringstream config(ReadFile(BundleFile("recomp_config")));
                    std::string rewritten;
                    for (std::string line; std::getline(config, line);)
                    {
                        auto starts = [&](const char* key) { return line.rfind(key, 0) == 0; };
                        if (starts("file_path ="))
                            line = "file_path = \"" + RelativeTo(m_xex, gen) + "\"";
                        else if (starts("out_directory_path ="))
                            line = "out_directory_path = \"ppc\"";
                        else if (starts("switch_table_file_path ="))
                            line = "switch_table_file_path = \"" + RelativeTo(BundleFile("switch_tables"), gen) + "\"";
                        rewritten += line + "\n";
                    }
                    std::ofstream(gen / "recomp.toml", std::ios::trunc) << rewritten;

                    RunTool("XenonRecomp", { BundleFile("xenon_recomp").string(), (gen / "recomp.toml").string(),
                        BundleFile("context_template").string() });
                    Touch(stamp);
                }

                // The engine in the bundle was compiled against this configuration.
                if (ReadFile(gen / "ppc" / "ppc_config.h") != ReadFile(BundleFile("ppc_config")))
                    Fail("The recompiled code does not match the engine bundle (ppc/ppc_config.h differs from the "
                        "bundle's). This default.xex is not the version the bundle was made for.");
            }

            void RecompileShaders()
            {
                const fs::path output = m_work / "gen" / "shader_cache.cpp";
                if (!Stale(output, { m_work / "shaders.stamp", m_manifestPath }))
                    return;
                Report(Step::RecompileShaders, "Recompiling shaders");
                const fs::path temporary = output.string() + ".tmp";
                RunTool("XenosRecomp", { BundleFile("xenos_recomp").string(), (m_work / "shaders").string(), temporary.string(),
                    BundleFile("shader_common").string() });
                fs::rename(temporary, output);
            }

            void Compile()
            {
                const fs::path gen = m_work / "gen";
                const fs::path objects = m_work / "obj";
                fs::create_directories(objects);

                std::vector<fs::path> sources;
                for (const auto& entry : fs::directory_iterator(gen / "ppc"))
                {
                    if (entry.path().extension() == ".cpp")
                        sources.push_back(entry.path());
                }
                sources.push_back(gen / "shader_cache.cpp");
                // Largest first, so the long compiles do not end up last on one core.
                std::sort(sources.begin(), sources.end(), [](const fs::path& a, const fs::path& b) {
                    return fs::file_size(a) > fs::file_size(b);
                });

                m_objects.clear();
                for (const auto& source : sources)
                    m_objects.push_back((objects / source.filename()).replace_extension(".o").string());

                const size_t total = sources.size();
                std::atomic<size_t> next = 0, done = 0;
                std::mutex mutex;
                std::string error;
                auto compile = [&]()
                {
                    for (size_t index = next++; index < total; index = next++)
                    {
                        {
                            std::lock_guard lock(mutex);
                            if (!error.empty() || Cancelled())
                                return;
                        }
                        const fs::path& source = sources[index];
                        const fs::path object = m_objects[index];
                        if (Stale(object, { source, m_manifestPath }))
                        {
                            const fs::path log = m_work / "logs" / (source.filename().string() + ".log");
                            fs::remove(log);
                            const fs::path partial = object.string() + ".tmp";
                            const auto argv = Expand(m_manifest.compile, { { "bundle", m_bundle.string() }, { "gen", gen.string() },
                                { "source", source.string() }, { "object", partial.string() } });
                            const int code = RunProcess(argv, log, {}, m_options.cancel);
                            std::lock_guard lock(mutex);
                            if (Cancelled())
                                return;
                            if (code != 0)
                            {
                                if (error.empty())
                                    error = "Compiling " + source.filename().string() + " failed (exit code " + std::to_string(code) +
                                        "). The end of " + log.string() + ":\n" + Tail(log);
                                return;
                            }
                            fs::rename(partial, object);
                        }
                        std::lock_guard lock(mutex);
                        if (m_progress)
                            m_progress(MakeProgress(Step::Compile, "Compiling", source.filename().string(), ++done, total));
                    }
                };

                // An exception that leaves a thread ends the program: an unwritable or missing file is a failed build.
                auto worker = [&]()
                {
                    try
                    {
                        compile();
                    }
                    catch (const fs::filesystem_error& exception)
                    {
                        std::lock_guard lock(mutex);
                        if (error.empty())
                            error = exception.what();
                    }
                };

                const unsigned jobs = m_options.jobs != 0 ? m_options.jobs : DefaultJobs();
                Report(Step::Compile, "Compiling", {}, 0, total);
                std::vector<std::thread> threads;
                for (unsigned i = 0; i < std::min<size_t>(jobs, total); i++)
                    threads.emplace_back(worker);
                for (auto& thread : threads)
                    thread.join();
                CheckCancel();
                if (!error.empty())
                    Fail(error);
            }

            void Link()
            {
                Report(Step::Link, "Linking");
                const std::string name = Expand({ m_manifest.output }, { { "game", m_game->id } }).front();
                const fs::path linked = m_work / name;
                fs::remove(linked);
                const auto argv = Expand(m_manifest.link, { { "bundle", m_bundle.string() }, { "game", m_game->id }, { "output", linked.string() } }, m_objects);
                RunTool("link", argv);
                fs::create_directories(m_output);
                fs::rename(linked, m_output / name);
            }

            void InstallLauncher()
            {
                Report(Step::InstallLauncher, "Installing the launcher");
                const fs::path target = m_output / LauncherName(), partial = m_output / (LauncherName() + ".partial");
                std::error_code ec;
                // GTA IV from before the games had names of their own. Built again just now, or else kept
                // under its new name, where the launcher finds it.
                const fs::path game = m_output / ExecutableName("gta4-us");
                if (fs::exists(target, ec) && !IsLauncher(target) && !fs::exists(game, ec))
                {
                    fs::rename(target, game, ec);
                    if (!ec)
                        m_result.notes.push_back("The older " + target.filename().string() + " is Grand Theft Auto IV: it is " + game.filename().string() +
                            " now, and the launcher starts it. Build it again to update it.");
                }
                if (!ec)
                    fs::copy_file(BundleFile("launcher"), partial, fs::copy_options::overwrite_existing, ec);
                if (!ec)
                    fs::rename(partial, target, ec);
                if (ec)
                {
                    const std::string reason = ec.message();
                    fs::remove(partial, ec);
                    Fail("Could not write " + target.string() + " (" + reason + "). If reliberty is running, close it and build again: what is built is kept.");
                }
            }

            fs::path GameFilesFolder(const Game& game) const { return m_output / ("gamefiles-" + game.id); }

            // Whether `folder` holds the same default.xex as `gameFiles`.
            static bool HoldsGame(const fs::path& folder, const fs::path& gameFiles)
            {
                std::error_code ec;
                const auto size = fs::file_size(folder / "default.xex", ec);
                return !ec && size == fs::file_size(gameFiles / "default.xex", ec) && Sha1Hex(folder / "default.xex") == Sha1Hex(gameFiles / "default.xex");
            }

            // A folder of something else where the game files go: said before the build, not after it.
            void CheckPlace(const Game& game, const fs::path& gameFiles) const
            {
                const fs::path target = GameFilesFolder(game);
                std::error_code ec;
                if (m_options.gameFilesMode == GameFilesMode::None || IsLink(target) || !fs::exists(target, ec) || fs::is_empty(target, ec))
                    return;
                if (!HoldsGame(target, gameFiles))
                    Fail(target.string() + " is in the way: it does not hold " + game.title + ". Move it, or choose another folder to install to.");
            }

            // Installs from before there were several games have their files in gamefiles. A real
            // folder with this game gets the game's own name, and gamefiles becomes a link to it: the
            // old executable and links to the folder keep working, and nothing is copied. Where links
            // cannot be made everything stays as it was, and the game reads gamefiles
            // (src/user/paths.cpp). Returns whether the files are in place under either name.
            bool AdoptOldFolder(const fs::path& target)
            {
                const fs::path bare = m_output / "gamefiles";
                std::error_code ec;
                if (fs::exists(target, ec) || IsLink(target) || IsLink(bare) || !fs::is_directory(bare, ec) || !HoldsGame(bare, m_gameFiles))
                    return false;
                Report(Step::PlaceGameFiles, "Renaming gamefiles to " + target.filename().string());
                fs::rename(bare, target, ec);
                if (!ec && !LinkFolder(target.filename(), bare, m_work / "logs" / "junction.log").empty())
                    fs::rename(target, bare);
                return true;
            }

            void PlaceGameFiles()
            {
                if (m_options.gameFilesMode == GameFilesMode::None)
                    return;
                const fs::path target = GameFilesFolder(*m_game);
                const std::string name = target.filename().string();
                std::error_code ec;
                if (AdoptOldFolder(target) && !fs::exists(target, ec))
                    return;

                // What is there is kept when it is what was asked for. A link is replaced when it is
                // not. A real folder with this game is never removed: it may be the player's only
                // copy as well as one an earlier build made.
                const bool link = IsLink(target);
                const bool same = fs::equivalent(target, m_gameFiles, ec);
                if (same && (!link || m_options.gameFilesMode == GameFilesMode::Link))
                    return;
                if (!link && fs::exists(target))
                {
                    if (!fs::is_empty(target))
                    {
                        if (m_options.gameFilesMode == GameFilesMode::Link)
                            m_result.notes.push_back(name + " has the game files of " + m_game->title + " already and was kept. "
                                "To save the space, delete that folder and build again.");
                        return;
                    }
                    fs::remove(target);
                }

                if (m_options.gameFilesMode == GameFilesMode::Link)
                {
                    Report(Step::PlaceGameFiles, "Linking game files");
                    if (link)
                        RemoveLink(target);
                    const std::string error = LinkFolder(m_gameFiles, target, m_work / "logs" / "junction.log");
                    if (!error.empty())
                        Fail("Could not link " + target.string() + " to the game files (" + error +
                            "). Copy them instead (--copy-game-files).");
                    return;
                }

                // Progress in MiB: the archives are a few large files.
                std::vector<fs::path> files;
                uint64_t total = 0;
                for (const auto& entry : fs::recursive_directory_iterator(m_gameFiles))
                {
                    if (entry.is_regular_file())
                    {
                        files.push_back(entry.path());
                        total += entry.file_size();
                    }
                }
                const fs::path partial = m_output / (name + ".partial");
                fs::remove_all(partial);
                fs::remove_all(m_output / "gamefiles.partial"); // an unfinished copy of an older version
                std::vector<char> buffer(8 << 20);
                uint64_t copied = 0;
                for (const auto& file : files)
                {
                    const fs::path relative = fs::relative(file, m_gameFiles);
                    fs::create_directories((partial / relative).parent_path());
                    std::ifstream in(file, std::ios::binary);
                    std::ofstream out(partial / relative, std::ios::binary | std::ios::trunc);
                    while (in)
                    {
                        Report(Step::PlaceGameFiles, "Copying game files", relative.generic_string(), copied >> 20, total >> 20);
                        in.read(buffer.data(), std::streamsize(buffer.size()));
                        out.write(buffer.data(), in.gcount());
                        copied += uint64_t(in.gcount());
                    }
                    if (!out)
                        Fail("Could not copy " + file.string() + " to " + (partial / relative).string() + " (disk full?).");
                }
                if (link)
                    RemoveLink(target); // only now: the files may have been read through it
                fs::rename(partial, target);
                Report(Step::PlaceGameFiles, "Copying game files", {}, total >> 20, total >> 20);
            }

            const Options& m_options;
            const ProgressCallback& m_progress;
            Result& m_result;
            const SupportedGame* m_game = nullptr; // the one being built, m_index of m_count
            size_t m_index = 0, m_count = 0;
            Manifest m_manifest;
            fs::path m_manifestPath, m_bundle, m_gameFiles, m_output, m_work, m_xex, m_rpf;
            std::vector<std::string> m_objects;
        };
    }

    Identified IdentifyGame(const fs::path& bundle, const fs::path& gameFiles)
    {
        try
        {
            const Manifest manifest = LoadManifest(bundle);
            return { Identify(manifest, gameFiles, false), {} };
        }
        catch (const BuildError& error)
        {
            return { {}, error.message };
        }
        catch (const fs::filesystem_error& error)
        {
            return { {}, error.what() };
        }
    }

    std::vector<std::string> InstalledGameFiles(const fs::path& bundle, const fs::path& output)
    {
        std::vector<std::string> ids;
        try
        {
            const Manifest manifest = LoadManifest(bundle);
            for (const auto& game : manifest.games)
            {
                const fs::path folder = output / ("gamefiles-" + game.id);
                if (!IsLink(folder) && fs::exists(folder / "default.xex"))
                    ids.push_back(game.id);
            }
            // An older version's folder (Run::AdoptOldFolder). The window asks every few seconds:
            // the file is only read again when it has changed.
            const fs::path bare = output / "gamefiles", xex = bare / "default.xex";
            if (!IsLink(bare) && fs::exists(xex))
            {
                static std::mutex mutex;
                static std::map<std::pair<std::string, fs::file_time_type>, std::string> known;
                const std::pair key{ xex.string(), fs::last_write_time(xex) };
                std::lock_guard lock(mutex);
                if (known.find(key) == known.end())
                    known[key] = IdentifyGame(bundle, bare).game.id;
                if (!known[key].empty())
                    ids.push_back(known[key]);
            }
        }
        catch (const BuildError&)
        {
        }
        catch (const fs::filesystem_error&)
        {
        }
        return ids;
    }

    std::string ExecutableName(const std::string& id)
    {
#ifdef _WIN32
        return "reliberty-" + id + ".exe";
#else
        return "reliberty-" + id;
#endif
    }

    std::string LauncherName()
    {
#ifdef _WIN32
        return "reliberty.exe";
#else
        return "reliberty";
#endif
    }

    bool IsLauncher(const fs::path& executable)
    {
        // src/launcher/main.cpp has it. Put together here, for this program not to have it too.
        const std::string marker = std::string("reliberty-launcher") + "-marker";
        std::ifstream in(executable, std::ios::binary);
        std::string block(1 << 20, '\0');
        size_t kept = 0; // the end of the last block, for a marker across two
        while (in)
        {
            in.read(block.data() + kept, std::streamsize(block.size() - kept));
            const size_t size = kept + size_t(in.gcount());
            if (std::string_view(block.data(), size).find(marker) != std::string_view::npos)
                return true;
            kept = std::min(size, marker.size() - 1);
            block.replace(0, kept, block.substr(size - kept, kept));
        }
        return false;
    }

    unsigned DefaultJobs()
    {
        // ~320 MB at most per compile, with room for the rest of the system.
        constexpr uint64_t perJob = 512ull << 20, reserve = 1ull << 30;
        const uint64_t memory = PhysicalMemory();
        const unsigned byMemory = memory > reserve + perJob ? unsigned((memory - reserve) / perJob) : 1;
        const unsigned processors = std::thread::hardware_concurrency();
        return std::max(1u, std::min(processors > 1 ? processors - 1 : 1, byMemory));
    }

    Result Build(const Options& options, const ProgressCallback& progress)
    {
        Result result;
        try
        {
            Run(options, progress, result).Execute();
        }
        catch (const BuildError& error)
        {
            result.error = error.message;
        }
        catch (const fs::filesystem_error& error)
        {
            result.error = error.what();
        }
        return result;
    }
}
