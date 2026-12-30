// Script commands from the host (issue #51).
//
// Mission scripts drive the game through ~2700 named commands (SET_CHAR_COORDINATES,
// FORCE_WEATHER_NOW, CREATE_CAR, ...). At startup the game registers each one by the hash of its
// name: sub_827D6C90(name, handler) for the game commands and sub_827D76F8 for the VM's own
// (WAIT, ...) hash the name with sub_827D8498 (joaat, see Hash) and insert { hash, handler } into
// the table at 0x830F4FE0 with sub_827D7F48(table, hash, handler). Overriding the insert records
// every handler, so a command can be looked up by name.
//
// A handler takes one argument, the call context: +0 pointer to the return value, +4 argument
// count, +8 pointer to the arguments (4 bytes each: ints, floats, handles, guest pointers for
// out parameters and strings). Commands touch the world, so they must run on the game thread
// while a script runs: they are called from the handler of WAIT (0x827D4F00), which every
// script calls once per update, before the wait itself.
//
// Live file `script_cmd` (dev builds): one command per line, run in order at the next WAIT and
// reported in the log and `script_cmd.out`. Arguments:
//   12, -3, 0x1F, true/false   ints          1.5, -0.25, 3e2      floats (a '.' or exponent)
//   "text"                     guest string  #infernus            hash of a name (models)
//   @player, @playerid         the player's ped handle / player index
//   &i, &f [:name]             out parameter (int / float); the value is reported, and with
//                              :name kept for later lines as $name
//   $name                      a value kept by an earlier out parameter
// Arguments are not checked against the command: a missing out parameter makes the command
// write to guest address 0. Extra argument slots read as 0. Lines starting with # are comments.
//
// Shortcuts, live files with one line (the log says what was done):
//   teleport   "<x> <y> [z] [heading]", a cheats menu bookmark name (gta4_cheats.cpp) or a location
//              name (lines `<name> <x> <y> <z> [heading]` in
//              the file of switch LOCATIONS, else locations.txt in the debug directory). Moves
//              the player, or the car the player is in, then loads the scene there (LOAD_SCENE);
//              without z the player is held up until the ground there is found (up to 15 s)
//   time       "<hh> <mm>" (the clock runs on), "<hh> <mm> freeze", "release"
//   weather    extrasunny, sunny, sunny_windy, cloudy, rain, drizzle, foggy, lightning, 0-7, or
//              "release"; held until released
//   position   (touch) writes position.txt: "<x> <y> <z> <heading>" and the time and weather (and
//              on foot the follow camera's heading and pitch)
//   spawn_car  "<model> [drive]", one per line: a car 6 m in front of the player (in it: drive)
//   spawn_ped  "<model> [ped type]", one per line: a ped 2 m in front, facing the player
//              (spawns queued together go side by side, 3.5 m / 1.5 m apart)
//
// ScriptCommands::Post and the functions of gta4_script_commands.h serve the cheats menu, in
// release builds too.
//
// Setup (see Sequence): SETUP=<file> runs the file at every gameplay start, and input replays and
// CAPTURE_AT start when it is done (the pad reads idle meanwhile); the live file `setup` runs its
// lines at once. Lines: the
// shortcuts above (`teleport dukes_expressway`), script_cmd lines, `wait <seconds>`, # comments.
// A wait, a teleport's ground search and queued spawns hold the next line.

#include <stdafx.h>
#include "gta4_script_commands.h"
#include "gta4_cheats.h"
#include <cpu/guest_stack_var.h>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

extern std::atomic<int64_t> g_gameplayStartNs; // kernel/xam.cpp
extern std::atomic<bool> g_gameplayHeld; // kernel/xam.cpp
bool GTA4_FollowCameraAngles(float& heading, float& pitch); // gta4_camera_look.cpp

namespace
{
    constexpr uint32_t kCommandTable = GuestAddress(0x830F4FE0);

    std::mutex g_mutex;
    std::unordered_map<uint32_t, uint32_t> g_handlers; // name hash -> guest handler

    using ScriptCommands::Arg;
    using ScriptCommands::AsFloat;
    using ScriptCommands::Float;
    using ScriptCommands::FloatBits;
    using ScriptCommands::Int;
    using ScriptCommands::kMaxArgs;
    using ScriptCommands::kWeathers;
    using ScriptCommands::Out;
    using ScriptCommands::Ref;
    using ScriptCommands::Result;

    // Guest block for one call, on the guest stack: return value, call context, arguments, out
    // parameter slots and strings.
    constexpr uint32_t kReturn = 0x000;
    constexpr uint32_t kContext = 0x010;
    constexpr uint32_t kArgs = 0x040;
    constexpr uint32_t kOuts = kArgs + kMaxArgs * 4;
    constexpr uint32_t kStrings = kOuts + kMaxArgs * 4;
    constexpr uint32_t kBlockSize = 0x400;

    void Write32(uint8_t* host, uint32_t value)
    {
        *reinterpret_cast<be<uint32_t>*>(host) = value;
    }

    uint32_t Read32(const uint8_t* host)
    {
        return *reinterpret_cast<const be<uint32_t>*>(host);
    }

    // Calls a handler with the arguments; game thread, inside a recompiled function.
    bool Call(uint32_t handler, const std::vector<Arg>& args, Result& result, std::string& error)
    {
        if (args.size() > kMaxArgs)
        {
            error = fmt::format("more than {} arguments", kMaxArgs);
            return false;
        }
        guest_stack_var<std::array<uint8_t, kBlockSize>, false> block;
        uint8_t* host = block.get()->data();
        memset(host, 0, kBlockSize);
        const uint32_t guest = g_memory.MapVirtual(host);
        uint32_t strings = kStrings;
        for (size_t i = 0; i < args.size(); i++)
        {
            const Arg& arg = args[i];
            uint32_t value = arg.value;
            if (arg.kind == Arg::Kind::OutInt || arg.kind == Arg::Kind::OutFloat || arg.kind == Arg::Kind::Ref)
            {
                if (arg.kind == Arg::Kind::Ref)
                    Write32(host + kOuts + i * 4, arg.value);
                value = guest + kOuts + uint32_t(i) * 4;
            }
            else if (arg.kind == Arg::Kind::String)
            {
                const uint32_t size = uint32_t(arg.text.size()) + 1;
                if (strings + size > kBlockSize)
                {
                    error = "strings too long";
                    return false;
                }
                memcpy(host + strings, arg.text.c_str(), size);
                value = guest + strings;
                strings = (strings + size + 3) & ~3u;
            }
            Write32(host + kArgs + i * 4, value);
        }
        Write32(host + kContext + 0, guest + kReturn);
        Write32(host + kContext + 4, uint32_t(args.size()));
        Write32(host + kContext + 8, guest + kArgs);
        GuestToHostFunction<void>(handler, guest + kContext);
        result.value = Read32(host + kReturn);
        for (size_t i = 0; i < args.size(); i++)
            result.outs[i] = Read32(host + kOuts + i * 4);
        return true;
    }

    bool CallByName(std::string_view name, const std::vector<Arg>& args, Result& result, std::string& error)
    {
        const uint32_t handler = ScriptCommands::Find(name);
        if (handler == 0)
        {
            error = fmt::format("unknown command {}", name);
            return false;
        }
        return Call(handler, args, result, error);
    }

    std::vector<std::string> Tokenize(const std::string& line)
    {
        std::vector<std::string> tokens;
        size_t i = 0;
        while (i < line.size())
        {
            if (isspace(static_cast<unsigned char>(line[i])))
            {
                i++;
                continue;
            }
            size_t end = i;
            if (line[i] == '"')
            {
                end = line.find('"', i + 1);
                end = end == std::string::npos ? line.size() : end + 1;
            }
            else
            {
                while (end < line.size() && !isspace(static_cast<unsigned char>(line[end])))
                    end++;
            }
            tokens.push_back(line.substr(i, end - i));
            i = end;
        }
        return tokens;
    }

    // Player index and ped handle, from the game's own commands.
    bool PlayerValue(bool ped, uint32_t& value, std::string& error)
    {
        Result id;
        if (!CallByName("GET_PLAYER_ID", {}, id, error))
            return false;
        if (!ped)
        {
            value = id.value;
            return true;
        }
        Result result;
        if (!CallByName("GET_PLAYER_CHAR", { { Arg::Kind::Value, id.value }, { Arg::Kind::OutInt } }, result, error))
            return false;
        value = result.outs[1];
        return true;
    }

    bool ParseArg(const std::string& token, Arg& arg, const std::unordered_map<std::string, uint32_t>& vars, std::string& error)
    {
        if (token.front() == '"')
        {
            arg.kind = Arg::Kind::String;
            arg.text = token.substr(1, token.size() >= 2 && token.back() == '"' ? token.size() - 2 : std::string::npos);
            return true;
        }
        if (token.front() == '&')
        {
            const size_t colon = token.find(':');
            const std::string type = token.substr(1, colon == std::string::npos ? std::string::npos : colon - 1);
            if (type != "i" && type != "f" && !type.empty())
            {
                error = fmt::format("out parameter {}: &i or &f", token);
                return false;
            }
            arg.kind = type == "f" ? Arg::Kind::OutFloat : Arg::Kind::OutInt;
            if (colon != std::string::npos)
                arg.text = token.substr(colon + 1);
            return true;
        }
        if (token.front() == '#')
        {
            arg.value = ScriptCommands::Hash(std::string_view(token).substr(1));
            return true;
        }
        if (token.front() == '$')
        {
            const auto it = vars.find(token.substr(1));
            if (it == vars.end())
            {
                error = fmt::format("{} is not set", token);
                return false;
            }
            arg.value = it->second;
            return true;
        }
        if (token == "@player" || token == "@playerid")
            return PlayerValue(token == "@player", arg.value, error);
        if (token == "true" || token == "false")
        {
            arg.value = token == "true";
            return true;
        }
        const char* text = token.c_str();
        char* end = nullptr;
        if (token.find_first_of(".eE") != std::string::npos && token.find("0x") == std::string::npos)
        {
            const float value = strtof(text, &end);
            if (*end == '\0')
            {
                arg.value = FloatBits(value);
                return true;
            }
        }
        else
        {
            const long long value = strtoll(text, &end, 0);
            if (*end == '\0')
            {
                arg.value = uint32_t(value);
                return true;
            }
        }
        error = fmt::format("can't read argument {}", token);
        return false;
    }

    // Runs one line of the live file, appending its report.
    void RunLine(const std::string& line, std::unordered_map<std::string, uint32_t>& vars, std::string& report)
    {
        const std::vector<std::string> tokens = Tokenize(line);
        if (tokens.empty() || tokens[0][0] == '#')
            return;
        std::string error;
        std::vector<Arg> args;
        for (size_t i = 1; i < tokens.size() && error.empty(); i++)
            ParseArg(tokens[i], args.emplace_back(), vars, error);

        Result result;
        std::string text = fmt::format("{}", line);
        if (error.empty() && CallByName(tokens[0], args, result, error))
        {
            text += fmt::format(" -> {} ({:g})", int32_t(result.value), AsFloat(result.value));
            for (size_t i = 0; i < args.size(); i++)
            {
                const Arg& arg = args[i];
                if (arg.kind != Arg::Kind::OutInt && arg.kind != Arg::Kind::OutFloat)
                    continue;
                const uint32_t value = result.outs[i];
                if (arg.kind == Arg::Kind::OutFloat)
                    text += fmt::format(", &{} = {:g}", i + 1, AsFloat(value));
                else
                    text += fmt::format(", &{} = {} (0x{:X})", i + 1, int32_t(value), value);
                if (!arg.text.empty())
                {
                    vars[arg.text] = value;
                    text += fmt::format(" as ${}", arg.text);
                }
            }
        }
        else
        {
            text += fmt::format(" -> error: {}", error);
        }
        LOGF_IMPL(Utility, "Script", "{}", text);
        report += text;
        report += '\n';
    }

    // Shortcuts: live files teleport, time, weather and position, a few commands each.

    using ScriptCommands::Run;

    bool PlayerPed(uint32_t& ped)
    {
        std::string error;
        if (PlayerValue(true, ped, error))
            return true;
        LOGF_IMPL(Utility, "Script", "player: {}", error);
        return false;
    }

    // The car the player is in, 0 on foot.
    uint32_t PlayerCar(uint32_t ped)
    {
        Result in, car;
        if (!Run("IS_CHAR_IN_ANY_CAR", { Int(ped) }, in) || in.value == 0)
            return 0;
        return Run("GET_CAR_CHAR_IS_USING", { Int(ped), Out() }, car) ? car.outs[1] : 0;
    }

    // Named places: lines `<name> <x> <y> <z> [heading]` in the file of switch LOCATIONS, else
    // locations.txt in the debug directory.
    bool FindLocation(const std::string& name, std::string& coordinates)
    {
        const char* path = Debug::Get("LOCATIONS");
        std::ifstream file(path != nullptr ? std::filesystem::path(path) : Debug::LiveDirectory() / "locations.txt");
        for (std::string line; std::getline(file, line);)
        {
            std::istringstream stream(line);
            std::string first;
            if (stream >> first && first == name)
            {
                std::getline(stream, coordinates);
                return true;
            }
        }
        return false;
    }

    // A teleport without z: the player (or car) is held at kSearchHeight until the collision
    // there is in and the ground can be found. LOAD_SCENE loads it, but GET_GROUND_Z_FOR_3D_COORD
    // only finds it on a later update; unheld, the player falls as soon as it appears.
    constexpr float kSearchHeight = 200.0f;

    struct GroundSearch
    {
        bool active = false;
        float x = 0.0f, y = 0.0f;
        uint32_t ped = 0, car = 0;
        std::chrono::steady_clock::time_point deadline;
    };

    GroundSearch g_search;

    bool Place(uint32_t ped, uint32_t car, float x, float y, float z)
    {
        return car != 0
            ? Run("SET_CAR_COORDINATES", { Int(car), Float(x), Float(y), Float(z) })
            : Run("SET_CHAR_COORDINATES", { Int(ped), Float(x), Float(y), Float(z) });
    }

    void Hold(const GroundSearch& search, bool hold)
    {
        if (search.car != 0)
            Run("FREEZE_CAR_POSITION", { Int(search.car), Int(hold) });
        else
            Run("FREEZE_CHAR_POSITION", { Int(search.ped), Int(hold) });
    }

    // Each live poll while a search runs: the highest ground below kSearchHeight, for 15 s.
    void SearchGround()
    {
        if (!g_search.active)
            return;
        // A probe from kSearchHeight does not always reach the street (0, 600: none in 15 s,
        // ground at 10), so lower starts are tried too; the highest hit wins (roofs).
        bool found = false;
        float z = 0.0f;
        for (const float start : { kSearchHeight, 150.0f, 100.0f, 50.0f, 25.0f })
        {
            Result result;
            if (Run("GET_GROUND_Z_FOR_3D_COORD", { Float(g_search.x), Float(g_search.y), Float(start), Out() }, result) && result.value != 0)
            {
                found = true;
                z = AsFloat(result.outs[3]);
                break;
            }
        }
        if (found)
        {
            Hold(g_search, false);
            Place(g_search.ped, g_search.car, g_search.x, g_search.y, z);
            LOGF_IMPL(Utility, "Script", "teleport: ground at {:.2f}", z);
            g_search.active = false;
        }
        else if (std::chrono::steady_clock::now() > g_search.deadline)
        {
            Hold(g_search, false);
            LOGF_IMPL(Utility, "Script", "teleport: no ground found below {:g}, released there", kSearchHeight);
            g_search.active = false;
        }
    }

    // The player (or the car the player is in) is moved first and the scene (collision and
    // models) loaded there after, as the game's scripts do.
    void TeleportTo(float x, float y, std::optional<float> zIn, std::optional<float> heading)
    {
        const float z = zIn.value_or(kSearchHeight);
        uint32_t ped;
        if (!PlayerPed(ped))
            return;
        const uint32_t car = PlayerCar(ped);
        if (g_search.active)
            Hold(g_search, false);
        g_search.active = false;
        if (!Place(ped, car, x, y, z))
            return;
        if (heading)
        {
            if (car != 0)
                Run("SET_CAR_HEADING", { Int(car), Float(*heading) });
            else
                Run("SET_CHAR_HEADING", { Int(ped), Float(*heading) });
        }
        if (!zIn)
        {
            g_search = { true, x, y, ped, car, std::chrono::steady_clock::now() + std::chrono::seconds(15) };
            Hold(g_search, true);
        }
        Run("LOAD_SCENE", { Float(x), Float(y), Float(z) });
        LOGF_IMPL(Utility, "Script", "teleport{}: {:.2f} {:.2f} {}{}", car != 0 ? " (car)" : "", x, y,
            zIn ? fmt::format("{:.2f}", z) : "(ground)", heading ? fmt::format(" heading {:g}", *heading) : "");
    }

    // "<x> <y> [z] [heading]", "<location>" or a bookmark name (gta4_cheats.cpp).
    void Teleport(const std::string& text)
    {
        if (Cheats::LoadBookmark(text))
            return;
        std::string coordinates = text;
        std::istringstream first(text);
        std::string name;
        first >> name;
        if (!name.empty() && !isdigit(static_cast<unsigned char>(name[0])) && name[0] != '-' && name[0] != '.')
        {
            if (!FindLocation(name, coordinates))
            {
                LOGF_IMPL(Utility, "Script", "teleport: no location or bookmark {}", text);
                return;
            }
        }
        std::istringstream stream(coordinates);
        std::array<float, 4> v{};
        size_t count = 0;
        while (count < v.size() && stream >> v[count])
            count++;
        if (count < 2)
        {
            LOGF_IMPL(Utility, "Script", "teleport: \"{}\": <x> <y> [z] [heading], a location or a bookmark", text);
            return;
        }
        TeleportTo(v[0], v[1], count >= 3 ? std::optional(v[2]) : std::nullopt, count >= 4 ? std::optional(v[3]) : std::nullopt);
    }

    // A stopped clock ("<hh> <mm> freeze", the cheats menu's "Stop the clock"). FORCE_TIME_OF_DAY
    // holds the time the game shows and lights the scene with, but the game clock runs on under
    // it from wherever it was, and street lamps follow that clock: with a save from 18:24 frozen at
    // 09:00, the park's 63 lamp lights came on two minutes later in full sun (3 ms of the GPU at
    // 4K). No command stops the clock, so it is set to the frozen time as well and set again once
    // a second (HoldFrozenClock, from WAIT).
    std::optional<std::pair<int, int>> g_frozenTime;

    void HoldFrozenClock()
    {
        if (!g_frozenTime)
            return;
        static auto s_next = std::chrono::steady_clock::time_point{};
        if (const auto now = std::chrono::steady_clock::now(); now >= s_next)
        {
            s_next = now + std::chrono::seconds(1);
            Run("SET_TIME_OF_DAY", { Int(g_frozenTime->first), Int(g_frozenTime->second) });
        }
    }

    // "<hh> <mm> [freeze]" or "release": the clock runs on from that time, or stays there.
    void Time(const std::string& text)
    {
        std::istringstream stream(text);
        std::string first, mode;
        stream >> first;
        if (first == "release")
        {
            g_frozenTime.reset();
            Run("RELEASE_TIME_OF_DAY", {});
            LOG_IMPL(Utility, "Script", "time: released");
            return;
        }
        int hour = -1, minute = 0;
        std::istringstream(first) >> hour;
        stream >> minute >> mode;
        if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
        {
            LOGF_IMPL(Utility, "Script", "time: \"{}\": <hh> <mm> [freeze] or release", text);
            return;
        }
        const bool freeze = mode == "freeze";
        if (freeze)
        {
            Run("SET_TIME_OF_DAY", { Int(hour), Int(minute) });
            Run("FORCE_TIME_OF_DAY", { Int(hour), Int(minute) });
            g_frozenTime = std::pair(hour, minute);
        }
        else
        {
            g_frozenTime.reset();
            Run("RELEASE_TIME_OF_DAY", {});
            Run("SET_TIME_OF_DAY", { Int(hour), Int(minute) });
        }
        LOGF_IMPL(Utility, "Script", "time: {:02}:{:02}{}", hour, minute, freeze ? " (frozen)" : "");
    }

    // "<name>" (kWeathers) or "<n>", held until "release".
    void Weather(const std::string& text)
    {
        std::string name;
        std::istringstream(text) >> name;
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(tolower(c)); });
        if (name == "release")
        {
            Run("RELEASE_WEATHER", {});
            LOG_IMPL(Utility, "Script", "weather: released");
            return;
        }
        int weather = -1;
        for (size_t i = 0; i < kWeathers.size(); i++)
        {
            if (name == kWeathers[i])
                weather = int(i);
        }
        if (weather < 0 && !name.empty() && isdigit(static_cast<unsigned char>(name[0])))
            weather = atoi(name.c_str());
        if (weather < 0 || weather >= int(kWeathers.size()))
        {
            LOGF_IMPL(Utility, "Script", "weather: \"{}\": extrasunny, sunny, sunny_windy, cloudy, rain, drizzle, foggy, lightning, 0-7 or release", text);
            return;
        }
        Run("FORCE_WEATHER_NOW", { Int(weather) });
        LOGF_IMPL(Utility, "Script", "weather: {} ({})", kWeathers[weather], weather);
    }

    // position.txt: "<x> <y> <z> <heading>" of the player (or the car), ready for a teleport or a
    // locations line, then the time and weather as a comment.
    void Position()
    {
        uint32_t ped;
        if (!PlayerPed(ped))
            return;
        const uint32_t car = PlayerCar(ped);
        Result where, heading, time, weather;
        const bool ok = car != 0
            ? Run("GET_CAR_COORDINATES", { Int(car), Out(), Out(), Out() }, where) && Run("GET_CAR_HEADING", { Int(car), Out() }, heading)
            : Run("GET_CHAR_COORDINATES", { Int(ped), Out(), Out(), Out() }, where) && Run("GET_CHAR_HEADING", { Int(ped), Out() }, heading);
        if (!ok || !Run("GET_TIME_OF_DAY", { Out(), Out() }, time) || !Run("GET_CURRENT_WEATHER", { Out() }, weather))
            return;
        const uint32_t w = weather.outs[0];
        float cameraHeading, cameraPitch;
        const bool camera = car == 0 && GTA4_FollowCameraAngles(cameraHeading, cameraPitch);
        const std::string text = fmt::format("{:.2f} {:.2f} {:.2f} {:.1f}\n# {}, {:02}:{:02}, weather {}{}\n",
            AsFloat(where.outs[1]), AsFloat(where.outs[2]), AsFloat(where.outs[3]), AsFloat(heading.outs[1]),
            car != 0 ? "in a car" : "on foot", time.outs[0], time.outs[1], w < kWeathers.size() ? kWeathers[w] : std::to_string(w),
            camera ? fmt::format(", camera heading {:.4f} pitch {:.4f}", cameraHeading, cameraPitch) : "");
        std::ofstream(Debug::Live("position.txt"), std::ios::trunc) << text;
        LOGF_IMPL(Utility, "Script", "position: {}", text.substr(0, text.find('\n')));
    }

    // Reads and removes live file <name>; false when it doesn't exist.
    bool TakeLive(const char* name, std::vector<std::string>& lines)
    {
        std::error_code ec;
        const auto path = Debug::Live(name);
        if (!std::filesystem::exists(path, ec))
            return false;
        {
            std::ifstream file(path);
            for (std::string line; std::getline(file, line);)
                lines.push_back(line);
        }
        std::filesystem::remove(path, ec);
        return true;
    }

    // Values kept by script_cmd out parameters (&i:name) and by spawns ($car, $ped).
    std::unordered_map<std::string, uint32_t> g_vars;

    // Spawns (live files spawn_car, spawn_ped, one per line; setup lines): the model is requested
    // and the car or ped created next to the player once it is loaded (up to 10 s), then handed
    // to the game as no longer needed, as for traffic: it stays while in use or near the player
    // and the game removes it later, so spawns don't pile up. The script that happens to be
    // running owns it until then. Its handle is kept as $car / $ped for script_cmd.
    struct Spawn
    {
        bool car = false;
        bool drive = false;    // car: put the player in the driver's seat
        uint32_t pedType = 4;  // ped: CREATE_CHAR type (4: civilian male)
        uint32_t model = 0;
        uint32_t slot = 0;     // place in a row of spawns: 0 ahead, then alternately right and left
        std::string name;
        bool requested = false;
        std::chrono::steady_clock::time_point deadline;
    };

    std::deque<Spawn> g_spawns;
    uint32_t g_spawnSlot = 0;
    std::chrono::steady_clock::time_point g_lastSpawn;
    uint32_t g_lastCar = 0;

    // "<model> [drive]" (car) or "<model> [ped type]" (ped); the model by name or as a 0x hash.
    void QueueSpawn(bool car, const std::string& text)
    {
        std::istringstream stream(text);
        Spawn spawn;
        spawn.car = car;
        std::string option;
        stream >> spawn.name >> option;
        if (spawn.name.empty())
        {
            LOGF_IMPL(Utility, "Script", "spawn_{}: \"{}\": <model> {}", car ? "car" : "ped", text, car ? "[drive]" : "[ped type]");
            return;
        }
        spawn.model = spawn.name.rfind("0x", 0) == 0 ? uint32_t(strtoul(spawn.name.c_str(), nullptr, 16)) : ScriptCommands::Hash(spawn.name);
        if (car)
            spawn.drive = option == "drive";
        else if (!option.empty())
            spawn.pedType = uint32_t(atoi(option.c_str()));
        // Spawns queued together go side by side (stacked cars destroyed each other).
        if (g_spawns.empty() && std::chrono::steady_clock::now() > g_lastSpawn + std::chrono::seconds(3))
            g_spawnSlot = 0;
        spawn.slot = g_spawnSlot++;
        g_spawns.push_back(spawn);
    }

    void CreateSpawn(const Spawn& spawn)
    {
        uint32_t player;
        Result offset, heading, created;
        const float side = float((spawn.slot + 1) / 2) * (spawn.slot % 2 != 0 ? 1.0f : -1.0f) * (spawn.car ? 3.5f : 1.5f);
        if (!PlayerPed(player)
            || !Run("GET_OFFSET_FROM_CHAR_IN_WORLD_COORDS", { Int(player), Float(side), Float(spawn.car ? 6.0f : 2.0f), Float(0.0f), Out(), Out(), Out() }, offset)
            || !Run("GET_CHAR_HEADING", { Int(player), Out() }, heading))
            return;
        const float x = AsFloat(offset.outs[4]), y = AsFloat(offset.outs[5]), z = AsFloat(offset.outs[6]);
        const float facing = AsFloat(heading.outs[1]);
        uint32_t handle = 0;
        if (spawn.car)
        {
            if (!Run("CREATE_CAR", { Int(spawn.model), Float(x), Float(y), Float(z), Out(), Int(1) }, created))
                return;
            handle = created.outs[4];
            Run("SET_CAR_HEADING", { Int(handle), Float(facing) });
            Run("SET_CAR_ON_GROUND_PROPERLY", { Int(handle) });
            if (spawn.drive && PlayerCar(player) == 0)
                Run("WARP_CHAR_INTO_CAR", { Int(player), Int(handle) });
            Run("MARK_CAR_AS_NO_LONGER_NEEDED", { Ref(handle) });
        }
        else
        {
            if (!Run("CREATE_CHAR", { Int(spawn.pedType), Int(spawn.model), Float(x), Float(y), Float(z), Out(), Int(1) }, created))
                return;
            handle = created.outs[5];
            Run("SET_CHAR_HEADING", { Int(handle), Float(std::fmod(facing + 180.0f, 360.0f)) });
            Run("MARK_CHAR_AS_NO_LONGER_NEEDED", { Ref(handle) });
        }
        g_vars[spawn.car ? "car" : "ped"] = handle;
        if (spawn.car)
            g_lastCar = handle;
        g_lastSpawn = std::chrono::steady_clock::now();
        LOGF_IMPL(Utility, "Script", "spawn_{}: {} at {:.2f} {:.2f} {:.2f}, handle 0x{:X} (${}){}", spawn.car ? "car" : "ped",
            spawn.name, x, y, z, handle, spawn.car ? "car" : "ped", spawn.drive ? ", player driving" : "");
    }

    // Each live poll: the first queued spawn.
    void StepSpawns()
    {
        if (g_spawns.empty())
            return;
        Spawn& spawn = g_spawns.front();
        Result result;
        if (!spawn.requested)
        {
            if (!Run("IS_MODEL_IN_CDIMAGE", { Int(spawn.model) }, result) || result.value == 0)
            {
                LOGF_IMPL(Utility, "Script", "spawn_{}: no model {}", spawn.car ? "car" : "ped", spawn.name);
                g_spawns.pop_front();
                return;
            }
            Run("REQUEST_MODEL", { Int(spawn.model) });
            spawn.requested = true;
            spawn.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        }
        if (Run("HAS_MODEL_LOADED", { Int(spawn.model) }, result) && result.value != 0)
            CreateSpawn(spawn);
        else if (std::chrono::steady_clock::now() < spawn.deadline)
            return;
        else
            LOGF_IMPL(Utility, "Script", "spawn_{}: model {} not loaded after 10 s", spawn.car ? "car" : "ped", spawn.name);
        Run("MARK_MODEL_AS_NO_LONGER_NEEDED", { Int(spawn.model) });
        g_spawns.pop_front();
    }

    // Setup sequences: lines run in order, each a shortcut (teleport, time, weather, position,
    // spawn_car, spawn_ped), a script command line as in script_cmd, `wait <seconds>` or a #
    // comment. A wait, a teleport's ground search or a queued spawn holds the next line.
    // SETUP=<file> runs its file at every gameplay start and holds the gameplay start time (input
    // replays, CAPTURE_AT) at 0 until it is done, so a replay starts after the setup. The live
    // file `setup` runs its lines at once.
    struct Sequence
    {
        bool active = false;
        bool holdsGameplay = false;
        std::deque<std::string> lines;
        std::chrono::steady_clock::time_point resume;
        std::chrono::steady_clock::time_point started;
    };

    Sequence g_sequence;
    int64_t g_setupStart = 0; // the gameplay start the SETUP file ran for

    void StartSequence(std::vector<std::string> lines, bool holdsGameplay)
    {
        g_sequence = { true, holdsGameplay, std::deque<std::string>(lines.begin(), lines.end()), {}, std::chrono::steady_clock::now() };
    }

    int64_t NowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void StepSequence(std::unordered_map<std::string, uint32_t>& vars)
    {
        if (!g_sequence.active)
            return;
        while (true)
        {
            if (g_search.active || !g_spawns.empty() || std::chrono::steady_clock::now() < g_sequence.resume)
                return;
            if (g_sequence.lines.empty())
                break;
            const std::string line = g_sequence.lines.front();
            g_sequence.lines.pop_front();
            std::istringstream stream(line);
            std::string first, rest;
            stream >> first;
            std::getline(stream >> std::ws, rest);
            if (first.empty() || first[0] == '#')
                continue;
            if (first == "wait")
            {
                const float seconds = float(atof(rest.c_str()));
                g_sequence.resume = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(seconds * 1000.0f));
                LOGF_IMPL(Utility, "Script", "setup: wait {:g} s", seconds);
            }
            else if (first == "teleport")
                Teleport(rest);
            else if (first == "time")
                Time(rest);
            else if (first == "weather")
                Weather(rest);
            else if (first == "position")
                Position();
            else if (first == "spawn_car" || first == "spawn_ped")
                QueueSpawn(first == "spawn_car", rest);
            else
            {
                std::string report;
                RunLine(line, vars, report);
            }
        }
        g_sequence.active = false;
        const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - g_sequence.started).count();
        if (g_sequence.holdsGameplay)
        {
            g_setupStart = NowNs();
            g_gameplayStartNs = g_setupStart;
            g_gameplayHeld = false;
            LOGF_IMPL(Utility, "Script", "setup done after {:.1f} s: gameplay timing (replays, CAPTURE_AT) starts now", seconds);
        }
        else
        {
            LOGF_IMPL(Utility, "Script", "setup done after {:.1f} s", seconds);
        }
    }

    // SETUP=<file>: at every gameplay start (a save loaded), before the replay.
    void StartSetup()
    {
        static const char* s_setup = Debug::Get("SETUP");
        if (s_setup == nullptr || g_sequence.active)
            return;
        const int64_t start = g_gameplayStartNs.load();
        if (start == 0 || start == g_setupStart)
            return;
        g_setupStart = start;
        std::ifstream file(s_setup);
        if (!file)
        {
            LOGF_IMPL(Utility, "Script", "setup: can't read {}", s_setup);
            return;
        }
        std::vector<std::string> lines;
        for (std::string line; std::getline(file, line);)
            lines.push_back(line);
        g_gameplayStartNs = 0;
        g_gameplayHeld = true;
        StartSequence(std::move(lines), true);
        LOGF_IMPL(Utility, "Script", "setup: {} lines from {}, gameplay timing held", g_sequence.lines.size(), s_setup);
    }

    void PollLive()
    {
        static auto s_next = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now < s_next)
            return;
        s_next = now + std::chrono::milliseconds(250);

        std::vector<std::string> lines;
        if (TakeLive("script_cmd", lines))
        {
            std::string report;
            for (const std::string& line : lines)
                RunLine(line, g_vars, report);
            std::ofstream(Debug::Live("script_cmd.out"), std::ios::trunc) << report;
        }
        const std::pair<const char*, void (*)(const std::string&)> shortcuts[] = {
            { "teleport", Teleport }, { "time", Time }, { "weather", Weather } };
        for (const auto& [name, run] : shortcuts)
        {
            lines.clear();
            if (TakeLive(name, lines))
                run(lines.empty() ? std::string() : lines[0]);
        }
        lines.clear();
        if (TakeLive("position", lines))
            Position();
        lines.clear();
        if (TakeLive("setup", lines))
            StartSequence(std::move(lines), false);
        StartSetup();
        SearchGround();
        for (const char* name : { "spawn_car", "spawn_ped" })
        {
            lines.clear();
            if (TakeLive(name, lines))
            {
                for (const std::string& line : lines)
                    QueueSpawn(name == std::string_view("spawn_car"), line);
            }
        }
        StepSpawns();
        StepSequence(g_vars);
    }

    // ScriptCommands::Post: work for the game thread.
    std::mutex g_postMutex;
    std::vector<std::function<void()>> g_posted;
    std::atomic<bool> g_hasPosted{ false };

    void RunPosted()
    {
        if (!g_hasPosted.load(std::memory_order_acquire))
            return;
        std::vector<std::function<void()>> posted;
        {
            std::lock_guard lock(g_postMutex);
            posted.swap(g_posted);
            g_hasPosted = false;
        }
        for (auto& f : posted)
            f();
    }
}

void ScriptCommands::Post(std::function<void()> f)
{
    std::lock_guard lock(g_postMutex);
    g_posted.push_back(std::move(f));
    g_hasPosted = true;
}

bool ScriptCommands::Run(std::string_view name, const std::vector<Arg>& args, Result& result)
{
    std::string error;
    if (CallByName(name, args, result, error))
        return true;
    LOGF_IMPL(Utility, "Script", "{}: {}", name, error);
    return false;
}

bool ScriptCommands::Run(std::string_view name, const std::vector<Arg>& args)
{
    Result result;
    return Run(name, args, result);
}

bool ScriptCommands::PlayerId(uint32_t& id)
{
    std::string error;
    if (PlayerValue(false, id, error))
        return true;
    LOGF_IMPL(Utility, "Script", "player: {}", error);
    return false;
}

bool ScriptCommands::PlayerPed(uint32_t& ped)
{
    return ::PlayerPed(ped);
}

uint32_t ScriptCommands::PlayerCar(uint32_t ped)
{
    return ::PlayerCar(ped);
}

void ScriptCommands::TeleportTo(float x, float y, std::optional<float> z, std::optional<float> heading)
{
    ::TeleportTo(x, y, z, heading);
}

bool ScriptCommands::Busy()
{
    return g_search.active || !g_spawns.empty();
}

void ScriptCommands::Time(const std::string& text)
{
    ::Time(text);
}

void ScriptCommands::Weather(const std::string& text)
{
    ::Weather(text);
}

void ScriptCommands::QueueSpawn(bool car, const std::string& text)
{
    ::QueueSpawn(car, text);
}

uint32_t ScriptCommands::LastSpawnedCar()
{
    return g_lastCar;
}

uint32_t ScriptCommands::Hash(std::string_view name)
{
    // sub_827D8498: a leading '"' quotes the name up to the next '"'; results 0 and 1 are moved up.
    size_t i = 0;
    const bool quoted = !name.empty() && name[0] == '"';
    if (quoted)
        i = 1;
    uint32_t hash = 0;
    for (; i < name.size(); i++)
    {
        char c = name[i];
        if (quoted && c == '"')
            break;
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        else if (c == '\\')
            c = '/';
        hash += uint32_t(int32_t(int8_t(c)));
        hash += hash << 10;
        hash ^= hash >> 6;
    }
    hash += hash << 3;
    hash ^= hash >> 11;
    hash += hash << 15;
    return hash < 2 ? hash + 2 : hash;
}

uint32_t ScriptCommands::Find(std::string_view name)
{
    std::lock_guard lock(g_mutex);
    const auto it = g_handlers.find(Hash(name));
    return it != g_handlers.end() ? it->second : 0;
}

// The command table insert: record { hash, handler }.
extern "C" PPC_FUNC(__imp__sub_827D7F48);
PPC_FUNC(sub_827D7F48)
{
    const uint32_t table = ctx.r3.u32, hash = ctx.r4.u32, handler = ctx.r5.u32;
    __imp__sub_827D7F48(ctx, base);
    if (table != kCommandTable)
        return;
    std::lock_guard lock(g_mutex);
    g_handlers[hash] = handler;
}

// WAIT: the game thread inside a running script, once per script update.
extern "C" PPC_FUNC(__imp__sub_827D4F00);
PPC_FUNC(sub_827D4F00)
{
    // The guest stack blocks are taken from the current context, which must be this one.
    if (GetPPCContext() == &ctx)
    {
        if (Debug::kEnabled)
        {
            static const bool s_logged = [] { LOGF_IMPL(Utility, "Script", "{} script commands registered", g_handlers.size()); return true; }();
            (void)s_logged;
            PollLive();
        }
        RunPosted();
        HoldFrozenClock();
        Cheats::Step();
        if (!Debug::kEnabled)
        {
            // The cheats menu's teleports and spawns (PollLive steps them in dev builds), as often
            // as PollLive: WAIT runs many times per frame, once for every script.
            static auto s_next = std::chrono::steady_clock::time_point{};
            if (const auto now = std::chrono::steady_clock::now(); now >= s_next)
            {
                s_next = now + std::chrono::milliseconds(250);
                SearchGround();
                StepSpawns();
            }
        }
    }
    __imp__sub_827D4F00(ctx, base);
}
