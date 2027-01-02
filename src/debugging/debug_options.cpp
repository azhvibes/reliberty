#include "debug_options.h"

#ifdef RELIBERTY_DEBUG_TOOLS

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <toml++/toml.hpp>
#include <user/paths.h>

namespace Debug
{
    // The [Debug] table of config.toml, keys upper-cased, read once on first use.
    static const std::unordered_map<std::string, std::string>& ConfigValues()
    {
        static const std::unordered_map<std::string, std::string> values = []
        {
            std::unordered_map<std::string, std::string> result;
            try
            {
                const auto path = GetConfigPath() / "config.toml";
                std::error_code ec;
                if (!std::filesystem::exists(path, ec))
                    return result;

                auto config = toml::parse_file(path.string());
                if (auto* table = config["Debug"].as_table())
                {
                    for (auto&& [key, node] : *table)
                    {
                        std::string name(key.str());
                        for (auto& c : name)
                            c = char(std::toupper(static_cast<unsigned char>(c)));

                        if (auto b = node.value<bool>())
                        {
                            if (*b)
                                result[name] = "1";
                        }
                        else if (auto i = node.value<int64_t>())
                            result[name] = std::to_string(*i);
                        else if (auto d = node.value<double>())
                            result[name] = std::to_string(*d);
                        else if (auto s = node.value<std::string>())
                            result[name] = *s;
                    }
                }
            }
            catch (...)
            {
                // A broken config is reported by Config::Load; debug switches just stay off.
            }
            return result;
        }();
        return values;
    }

    const char* Get(const char* name)
    {
        const std::string variable = std::string("RELIBERTY_") + name;
        if (const char* value = getenv(variable.c_str()))
            return value;

        const auto& values = ConfigValues();
        if (auto it = values.find(name); it != values.end())
            return it->second.c_str();

        return nullptr;
    }

    const std::filesystem::path& LiveDirectory()
    {
        static const std::filesystem::path directory = []
        {
            std::filesystem::path path;
            if (const char* live = getenv("RELIBERTY_LIVE_DIR"); live != nullptr && live[0] != 0)
                path = std::filesystem::absolute(live);
            else
                path = GetUserPath() / "debug"; // ~/.local/share/reliberty/debug (next to the binary when portable)
            std::error_code ec;
            std::filesystem::create_directories(path, ec);
            // One-shot triggers left over from an earlier run (the directory is on disk).
            for (const char* name : { "screenshot", "screenshot.tmp", "trace", "capture" })
                std::filesystem::remove(path / name, ec);
            return path;
        }();
        return directory;
    }

    std::filesystem::path Live(const char* name)
    {
        return LiveDirectory() / name;
    }

    namespace
    {
        struct LiveNames
        {
            std::mutex mutex;
            std::unordered_set<std::string> names;

            LiveNames()
            {
                List();
                std::thread([this]
                {
                    while (true)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        List();
                    }
                }).detach();
            }

            void List()
            {
                std::unordered_set<std::string> found;
                std::error_code ec;
                for (std::filesystem::directory_iterator it(LiveDirectory(), ec), end; !ec && it != end; it.increment(ec))
                    found.insert(it->path().filename().string());
                std::lock_guard lock(mutex);
                names.swap(found);
            }
        };
    }

    bool LiveExists(const char* name)
    {
        static LiveNames* s_live = new LiveNames(); // never destroyed: its thread runs until the process is gone
        {
            std::lock_guard lock(s_live->mutex);
            if (!s_live->names.contains(name))
                return false;
        }
        // The list may be older than the caller's own removal of the file.
        std::error_code ec;
        return std::filesystem::exists(Live(name), ec);
    }

    FILE* OpenLive(const char* name)
    {
        return LiveExists(name) ? OpenHostFile(Live(name), "r") : nullptr;
    }
}

#endif
