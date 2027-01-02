// Cheats menu actions (issue #53), on top of the script commands from the host (#51,
// gta4_script_commands.cpp). The menu (ui/cheats_menu.cpp) calls these from the render thread;
// each posts its commands to the game thread, which runs them at the next script update.
//
// Toggles are re-applied every 100 ms while on, as missions and cutscenes reset them:
//   god mode               SET_PLAYER_INVINCIBLE, SET_CHAR_PROOFS (bullet, fire, explosion,
//                          collision, melee), health topped up to 200
//   infinite ammo          the current weapon's clip and total ammo kept at their maximum
//   indestructible cars    the player's car and the last spawned one: SET_CAR_CAN_BE_DAMAGED 0,
//                          SET_CAR_CAN_BE_VISIBLY_DAMAGED 0, SET_CAN_BURST_CAR_TYRES 0,
//                          SET_CAR_PROOFS, FIX_CAR when its health drops
//   lock wanted level      SET_MAX_WANTED_LEVEL to the locked level, so no stars are added,
//                          and the level set again when it changes (stars fading, lost cops)
//   never wanted           SET_MAX_WANTED_LEVEL 0, CLEAR_WANTED_LEVEL
// Turning one off undoes it (the maximum goes back to the game's). None is saved: every start begins
// with all off. Setting a level: CLEAR_WANTED_LEVEL first when lowering, ALTER_WANTED_LEVEL,
// APPLY_WANTED_LEVEL_CHANGE_NOW. The game's scripts set their own limit every update
// (GET_MAX_WANTED_LEVEL: 4 in the first missions), and the level is cut to it, so levels above
// it can't be set.
//
// Bookmarks: <user dir>/bookmarks.txt (switch BOOKMARKS=<file> in dev builds), one per line,
// `<name>\t<x> <y> <z> <heading>[ <camera heading> <camera pitch>]`. The name is the local date
// and time of the save, "YYYY-MM-DD hh:mm", with " #2", " #3" for more in the same minute. The
// camera angles are those of the on-foot follow camera (gta4_camera_look.cpp), in radians. A
// teleport line (live file, SETUP) takes a bookmark name too.
//
// Dev live file `cheat`, one action per line, as the menu does them: open [tab], close, god on|off,
// ammo max, ammo infinite on|off, weapon <name or id>, car <model> [drive], indestructible on|off,
// wanted <0-6>, wanted lock on|off, wanted never on|off,
// time <hh> <mm> [freeze] | release, weather <name> | release, bookmark save [view],
// bookmark load <name>, bookmark delete <name>, camera <heading> <pitch> (the follow camera's
// angles in radians, as a bookmark's view angle is restored).

#include <stdafx.h>
#include "gta4_cheats.h"
#include "gta4_script_commands.h"
#include <ui/cheats_menu.h>
#include <ui/settings_menu.h>
#include <user/config.h>
#include <user/paths.h>
#include <os/logger.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

bool GTA4_FollowCameraAngles(float& heading, float& pitch); // gta4_camera_look.cpp
void GTA4_SetFollowCameraAngles(float heading, float pitch);

namespace
{
    using namespace ScriptCommands;

    // The scripts' weapon types (WEAPON_*); data/weaponinfo.xml lists the same weapons.
    constexpr Cheats::Weapon kWeapons[] = {
        { "Baseball bat", 1, "Melee" },
        { "Pool cue", 2, "Melee" },
        { "Knife", 3, "Melee" },
        { "Pistol", 7, "Handguns" },
        { "Combat pistol", 9, "Handguns" },
        { "Pump shotgun", 10, "Shotguns" },
        { "Combat shotgun", 11, "Shotguns" },
        { "Micro SMG", 12, "SMGs" },
        { "SMG", 13, "SMGs" },
        { "Assault rifle", 14, "Rifles" },
        { "Carbine rifle", 15, "Rifles" },
        { "Sniper rifle", 16, "Snipers" },
        { "Combat sniper", 17, "Snipers" },
        { "Rocket launcher", 18, "Heavy" },
        { "Grenade", 4, "Thrown" },
        { "Molotov", 5, "Thrown" },
    };

    // data/vehicles.ide, without the trains.
    constexpr const char* kSports[] = { "banshee", "comet", "coquette", "feltzer", "infernus", "sultanrs", "supergt", "turismo" };
    constexpr const char* kCars[] = {
        "admiral", "blista", "bobcat", "buccaneer", "cavalcade", "chavos", "cognoscenti", "df8", "dilettante", "dukes",
        "e109", "emperor", "emperor2", "esperanto", "faction", "feroci", "feroci2", "fortune", "futo", "fxt", "habanero",
        "hakumai", "huntley", "ingot", "intruder", "landstalker", "lokus", "manana", "marbella", "merit", "minivan",
        "moonbeam", "oracle", "patriot", "perennial", "perennial2", "peyote", "pinnacle", "pmp600", "premier", "pres",
        "primo", "rancher", "rebla", "romero", "ruiner", "sabre", "sabre2", "sabregt", "schafter", "sentinel", "solair",
        "stalion", "stratum", "stretch", "sultan", "uranus", "vigero", "vigero2", "vincent", "virgo", "voodoo",
        "washington", "willard" };
    constexpr const char* kService[] = {
        "ambulance", "fbi", "firetruk", "noose", "nstockade", "police", "police2", "polpatriot", "pstockade",
        "cabby", "taxi", "taxi2", "rom" };
    constexpr const char* kWork[] = {
        "airtug", "benson", "biff", "boxville", "burrito", "burrito2", "bus", "flatbed", "forklift", "mrtasty", "mule",
        "packer", "phantom", "pony", "ripley", "speedo", "steed", "stockade", "trash", "yankee" };
    constexpr const char* kBikes[] = { "bobber", "faggio", "hellfury", "nrg900", "pcj", "sanchez", "zombieb" };
    constexpr const char* kHelicopters[] = { "annihilator", "maverick", "polmav", "tourmav" };
    constexpr const char* kBoats[] = { "dinghy", "jetmax", "marquis", "predator", "reefer", "squalo", "tropic", "tuga" };

    constexpr Cheats::VehicleGroup kVehicleGroups[] = {
        { "Sports", kSports },
        { "Cars", kCars },
        { "Emergency and taxis", kService },
        { "Vans and trucks", kWork },
        { "Bikes", kBikes },
        { "Helicopters", kHelicopters },
        { "Boats", kBoats },
    };

    std::mutex g_mutex; // g_status, g_models, the bookmarks file
    std::string g_status;
    std::unordered_map<std::string, bool> g_models; // IS_MODEL_IN_CDIMAGE, once
    std::atomic<bool> g_modelsChecked{ false };

    std::array<std::atomic<bool>, size_t(Cheats::Toggle::Count)> g_toggles{};

    void SetStatus(std::string text)
    {
        LOGF_IMPL(Utility, "Cheats", "{}", text);
        std::lock_guard lock(g_mutex);
        g_status = std::move(text);
    }

    // Bookmarks

    std::filesystem::path BookmarksPath()
    {
        if (const char* path = Debug::Get("BOOKMARKS"))
            return path;
        return GetUserPath() / "bookmarks.txt";
    }

    std::vector<Cheats::Bookmark> ReadBookmarks()
    {
        std::vector<Cheats::Bookmark> bookmarks;
        std::ifstream file(BookmarksPath());
        for (std::string line; std::getline(file, line);)
        {
            const size_t tab = line.find('\t');
            if (tab == std::string::npos || line[0] == '#')
                continue;
            Cheats::Bookmark bookmark;
            bookmark.name = line.substr(0, tab);
            std::istringstream stream(line.substr(tab + 1));
            stream.imbue(std::locale::classic());
            if (!(stream >> bookmark.x >> bookmark.y >> bookmark.z >> bookmark.heading))
                continue;
            float heading, pitch;
            if (stream >> heading >> pitch)
                bookmark.view = { heading, pitch };
            bookmarks.push_back(std::move(bookmark));
        }
        return bookmarks;
    }

    bool WriteBookmarks(const std::vector<Cheats::Bookmark>& bookmarks)
    {
        const std::filesystem::path path = BookmarksPath();
        std::filesystem::path temp = path;
        temp += ".tmp";
        std::error_code ec;
        if (path.has_parent_path())
            std::filesystem::create_directories(path.parent_path(), ec);
        {
            std::ofstream file(temp, std::ios::trunc);
            for (const Cheats::Bookmark& b : bookmarks)
            {
                file << fmt::format("{}\t{:.2f} {:.2f} {:.2f} {:.1f}", b.name, b.x, b.y, b.z, b.heading);
                if (b.view)
                    file << fmt::format(" {:.4f} {:.4f}", b.view->first, b.view->second);
                file << '\n';
            }
            if (!file)
                return false;
        }
        std::filesystem::rename(temp, path, ec);
        return !ec;
    }

    std::string NewBookmarkName(const std::vector<Cheats::Bookmark>& bookmarks)
    {
        const std::time_t now = std::time(nullptr);
        char minute[32];
        std::strftime(minute, sizeof(minute), "%Y-%m-%d %H:%M", std::localtime(&now));
        const auto taken = [&](const std::string& name)
        {
            return std::any_of(bookmarks.begin(), bookmarks.end(), [&](const Cheats::Bookmark& b) { return b.name == name; });
        };
        std::string name = minute;
        for (int n = 2; taken(name); n++)
            name = fmt::format("{} #{}", minute, n);
        return name;
    }

    // Toggles

    struct CarState
    {
        uint32_t handle;
    };

    std::set<uint32_t> g_protectedCars; // cars made indestructible, to undo

    bool CarExists(uint32_t car)
    {
        Result result;
        return car != 0 && Run("DOES_VEHICLE_EXIST", { Int(car) }, result) && result.value != 0;
    }

    void SetCarProtected(uint32_t car, bool on)
    {
        Run("SET_CAR_CAN_BE_DAMAGED", { Int(car), Int(!on) });
        Run("SET_CAR_CAN_BE_VISIBLY_DAMAGED", { Int(car), Int(!on) });
        Run("SET_CAN_BURST_CAR_TYRES", { Int(car), Int(!on) });
        Run("SET_CAR_PROOFS", { Int(car), Int(on), Int(on), Int(on), Int(on), Int(on) });
    }

    void ApplyGodMode(uint32_t id, uint32_t ped, bool on)
    {
        Run("SET_PLAYER_INVINCIBLE", { Int(id), Int(on) });
        Run("SET_CHAR_PROOFS", { Int(ped), Int(on), Int(on), Int(on), Int(on), Int(on) });
        if (!on)
            return;
        Result health;
        if (Run("GET_CHAR_HEALTH", { Int(ped), Out() }, health) && int32_t(health.outs[1]) < 200)
            Run("SET_CHAR_HEALTH", { Int(ped), Int(200) });
    }

    void ApplyInfiniteAmmo(uint32_t ped)
    {
        Result weapon, clip, max;
        if (!Run("GET_CURRENT_CHAR_WEAPON", { Int(ped), Out() }, weapon))
            return;
        const uint32_t w = weapon.outs[1];
        if (w == 0 || w > 60)
            return;
        if (Run("GET_MAX_AMMO_IN_CLIP", { Int(ped), Int(w), Out() }, clip) && clip.outs[2] != 0)
            Run("SET_AMMO_IN_CLIP", { Int(ped), Int(w), Int(clip.outs[2]) });
        if (Run("GET_MAX_AMMO", { Int(ped), Int(w), Out() }, max) && max.outs[2] != 0)
            Run("SET_CHAR_AMMO", { Int(ped), Int(w), Int(max.outs[2]) });
    }

    void ApplyIndestructible(uint32_t ped)
    {
        for (const uint32_t car : { PlayerCar(ped), LastSpawnedCar() })
        {
            if (!CarExists(car))
                continue;
            SetCarProtected(car, true);
            g_protectedCars.insert(car);
            Result health;
            if (Run("GET_CAR_HEALTH", { Int(car), Out() }, health) && int32_t(health.outs[1]) < 1000)
                Run("FIX_CAR", { Int(car) });
        }
    }

    // Wanted level

    std::atomic<int> g_wanted{ -1 };      // as last read
    std::atomic<int> g_lockedWanted{ -1 }; // LockWanted: -1 until read when turned on
    std::atomic<int> g_gameMaxWanted{ 6 }; // the game's own limit (its scripts set it every update)
    constexpr int kMaxWanted = 6;

    int ReadWanted(uint32_t id)
    {
        Result result, max;
        // The limit is the game's only while no wanted toggle sets it.
        if (!Cheats::IsOn(Cheats::Toggle::LockWanted) && !Cheats::IsOn(Cheats::Toggle::NeverWanted)
            && Run("GET_MAX_WANTED_LEVEL", { Out() }, max))
            g_gameMaxWanted = int(max.outs[0]);
        if (!Run("STORE_WANTED_LEVEL", { Int(id), Out() }, result))
            return -1;
        g_wanted = int(result.outs[1]);
        return g_wanted;
    }

    void WriteWanted(uint32_t id, int stars)
    {
        const int current = ReadWanted(id);
        if (current == stars)
            return;
        if (current > stars || stars == 0)
            Run("CLEAR_WANTED_LEVEL", { Int(id) });
        if (stars > 0)
        {
            Run("ALTER_WANTED_LEVEL", { Int(id), Int(stars) });
            Run("APPLY_WANTED_LEVEL_CHANGE_NOW", { Int(id) });
        }
        ReadWanted(id);
    }

    void ApplyWanted(uint32_t id, bool lock, bool never)
    {
        if (never)
        {
            Run("SET_MAX_WANTED_LEVEL", { Int(0) });
            WriteWanted(id, 0);
            return;
        }
        if (!lock)
        {
            // Off again: the game's limit as it was before.
            Run("SET_MAX_WANTED_LEVEL", { Int(g_gameMaxWanted.load()) });
            return;
        }
        int locked = g_lockedWanted;
        if (locked < 0)
        {
            locked = std::max(ReadWanted(id), 0);
            g_lockedWanted = locked;
        }
        // The maximum first: ALTER_WANTED_LEVEL doesn't go above it.
        Run("SET_MAX_WANTED_LEVEL", { Int(locked) });
        WriteWanted(id, locked);
    }

    // The toggles as last applied, to undo one that was turned off.
    std::array<bool, size_t(Cheats::Toggle::Count)> g_applied{};

    void StepToggles()
    {
        const bool god = Cheats::IsOn(Cheats::Toggle::GodMode);
        const bool ammo = Cheats::IsOn(Cheats::Toggle::InfiniteAmmo);
        const bool cars = Cheats::IsOn(Cheats::Toggle::IndestructibleCars);
        const bool lock = Cheats::IsOn(Cheats::Toggle::LockWanted);
        const bool never = Cheats::IsOn(Cheats::Toggle::NeverWanted);
        const std::array<bool, size_t(Cheats::Toggle::Count)> on = { god, ammo, cars, lock, never };
        const bool any = std::find(on.begin(), on.end(), true) != on.end()
            || std::find(g_applied.begin(), g_applied.end(), true) != g_applied.end();
        if (!any)
        {
            if (CheatsMenu::IsOpen())
                if (uint32_t id; PlayerId(id))
                    ReadWanted(id);
            return;
        }
        uint32_t id, ped;
        if (!PlayerId(id) || !PlayerPed(ped))
            return;
        if (god || g_applied[size_t(Cheats::Toggle::GodMode)])
            ApplyGodMode(id, ped, god);
        if (ammo)
            ApplyInfiniteAmmo(ped);
        if (cars)
        {
            ApplyIndestructible(ped);
        }
        else if (g_applied[size_t(Cheats::Toggle::IndestructibleCars)])
        {
            for (const uint32_t car : g_protectedCars)
                if (CarExists(car))
                    SetCarProtected(car, false);
            g_protectedCars.clear();
        }
        const bool wantedWas = g_applied[size_t(Cheats::Toggle::LockWanted)] || g_applied[size_t(Cheats::Toggle::NeverWanted)];
        if (lock || never || wantedWas)
            ApplyWanted(id, lock, never);
        else if (CheatsMenu::IsOpen())
            ReadWanted(id);
        g_applied = on;
    }

    // Dev live file `cheat`.
    void RunCheatLine(const std::string& line)
    {
        std::istringstream stream(line);
        std::string what, arg;
        stream >> what;
        std::getline(stream >> std::ws, arg);
        const auto on = [&] { return arg.rfind("on", 0) == 0 || arg.find(" on") != std::string::npos; };
        if (what.empty() || what[0] == '#')
            return;
        if (what == "open" || what == "close")
        {
            CheatsMenu::SetOpen(what == "open");
            if (!arg.empty())
                CheatsMenu::ShowTab(arg);
        }
        else if (what == "settings" && arg.rfind("press ", 0) == 0)
            SettingsMenu::Press(arg.substr(6)); // a key for the slot being assigned (no keyboard in headless tests)
        else if (what == "settings")
        {
            // The PC settings window alone, without the pause menu (screenshots).
            SettingsMenu::SetOpen(arg != "close");
            if (arg != "close")
                SettingsMenu::ShowTab(arg);
        }
        else if (what == "god")
            Cheats::Set(Cheats::Toggle::GodMode, on());
        else if (what == "ammo" && arg == "max")
            Cheats::MaxAmmo();
        else if (what == "ammo")
            Cheats::Set(Cheats::Toggle::InfiniteAmmo, on());
        else if (what == "indestructible")
            Cheats::Set(Cheats::Toggle::IndestructibleCars, on());
        else if (what == "wanted" && arg.rfind("lock", 0) == 0)
            Cheats::Set(Cheats::Toggle::LockWanted, on());
        else if (what == "wanted" && arg.rfind("never", 0) == 0)
            Cheats::Set(Cheats::Toggle::NeverWanted, on());
        else if (what == "wanted")
            Cheats::SetWantedLevel(atoi(arg.c_str()));
        else if (what == "weapon")
        {
            for (const Cheats::Weapon& weapon : kWeapons)
                if (arg == weapon.name || arg == std::to_string(weapon.id))
                    Cheats::EquipWeapon(weapon.id);
        }
        else if (what == "car")
        {
            std::istringstream args(arg);
            std::string model, drive;
            args >> model >> drive;
            Cheats::SpawnVehicle(model, drive == "drive");
        }
        else if (what == "camera")
        {
            float heading = 0.0f, pitch = 0.0f;
            std::istringstream args(arg);
            args.imbue(std::locale::classic());
            args >> heading >> pitch;
            GTA4_SetFollowCameraAngles(heading, pitch);
        }
        else if (what == "time")
            Time(arg);
        else if (what == "weather")
            Weather(arg);
        else if (what == "bookmark")
        {
            std::istringstream args(arg);
            std::string action, name;
            args >> action;
            std::getline(args >> std::ws, name);
            if (action == "save")
                Cheats::SaveBookmark(name == "view");
            else if (action == "load")
                Cheats::GoToBookmark(name);
            else if (action == "delete")
                Cheats::DeleteBookmark(name);
        }
        else
            SetStatus(fmt::format("cheat: unknown line \"{}\"", line));
    }

    void PollLiveCheats()
    {
        if (!Debug::LiveExists("cheat"))
            return;
        std::error_code ec;
        const auto path = Debug::Live("cheat");
        std::vector<std::string> lines;
        {
            std::ifstream file(path);
            for (std::string line; std::getline(file, line);)
                lines.push_back(line);
        }
        std::filesystem::remove(path, ec);
        for (const std::string& line : lines)
            RunCheatLine(line);
    }

    void CheckModels()
    {
        std::unordered_map<std::string, bool> models;
        for (const Cheats::VehicleGroup& group : kVehicleGroups)
            for (const char* model : group.models)
            {
                Result result;
                models[model] = Run("IS_MODEL_IN_CDIMAGE", { Int(Hash(model)) }, result) && result.value != 0;
            }
        std::lock_guard lock(g_mutex);
        g_models = std::move(models);
    }
}

void Cheats::Step()
{
    if (!Config::CheatsMenu && !Debug::kEnabled)
        return;
    static auto s_next = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now < s_next)
        return;
    s_next = now + std::chrono::milliseconds(100);
    if constexpr (Debug::kEnabled)
        PollLiveCheats();
    StepToggles();
}

bool Cheats::LoadBookmark(const std::string& name)
{
    std::vector<Bookmark> bookmarks;
    {
        std::lock_guard lock(g_mutex);
        bookmarks = ReadBookmarks();
    }
    const auto it = std::find_if(bookmarks.begin(), bookmarks.end(), [&](const Bookmark& b) { return b.name == name; });
    if (it == bookmarks.end())
        return false;
    TeleportTo(it->x, it->y, it->z, it->heading);
    if (it->view)
        GTA4_SetFollowCameraAngles(it->view->first, it->view->second);
    SetStatus(fmt::format("Teleported to {}{}", name, it->view ? " (with view angle)" : ""));
    return true;
}

bool Cheats::IsOn(Toggle toggle)
{
    return g_toggles[size_t(toggle)].load();
}

void Cheats::Set(Toggle toggle, bool on)
{
    if (on && toggle == Toggle::LockWanted)
    {
        g_lockedWanted = -1; // the current level, read on the game thread
        g_toggles[size_t(Toggle::NeverWanted)] = false;
    }
    if (on && toggle == Toggle::NeverWanted)
        g_toggles[size_t(Toggle::LockWanted)] = false;
    g_toggles[size_t(toggle)] = on;
    constexpr const char* names[] = { "God mode", "Infinite ammo", "Indestructible cars", "Lock wanted level", "Never wanted" };
    static_assert(std::size(names) == size_t(Toggle::Count));
    SetStatus(fmt::format("{} {}", names[size_t(toggle)], on ? "on" : "off"));
}

void Cheats::SetWantedLevel(int stars)
{
    stars = std::clamp(stars, 0, WantedLimit());
    if (IsOn(Toggle::LockWanted))
        g_lockedWanted = stars;
    else if (stars > 0)
        g_toggles[size_t(Toggle::NeverWanted)] = false;
    Post([=]
    {
        uint32_t id;
        if (!PlayerId(id))
            return;
        if (IsOn(Toggle::LockWanted))
            Run("SET_MAX_WANTED_LEVEL", { Int(stars) });
        WriteWanted(id, stars);
    });
    SetStatus(stars == 0 ? std::string("Wanted level cleared") : fmt::format("Wanted level {} star{}{}", stars, stars == 1 ? "" : "s",
        IsOn(Toggle::LockWanted) ? " (locked)" : ""));
}

int Cheats::WantedLevel()
{
    return g_wanted;
}

int Cheats::WantedLimit()
{
    return std::clamp(g_gameMaxWanted.load(), 0, kMaxWanted);
}

void Cheats::SetTime(int hour, int minute, bool freeze)
{
    Post([=] { Time(fmt::format("{} {}{}", hour, minute, freeze ? " freeze" : "")); });
    SetStatus(fmt::format("Time {:02}:{:02}{}", hour, minute, freeze ? ", clock stopped" : ""));
}

void Cheats::ReleaseTime()
{
    Post([] { Time("release"); });
    SetStatus("Clock runs again");
}

void Cheats::SetWeather(int weather)
{
    if (weather < 0 || weather >= int(kWeathers.size()))
        return;
    Post([=] { Weather(kWeathers[weather]); });
    SetStatus(fmt::format("Weather {}", kWeathers[weather]));
}

void Cheats::ReleaseWeather()
{
    Post([] { Weather("release"); });
    SetStatus("Weather back to the game's");
}

void Cheats::MaxAmmo()
{
    Post([]
    {
        uint32_t ped;
        if (!PlayerPed(ped))
            return;
        int count = 0;
        for (const Weapon& weapon : kWeapons)
        {
            Result has, max;
            if (Run("HAS_CHAR_GOT_WEAPON", { Int(ped), Int(weapon.id) }, has) && has.value != 0
                && Run("GET_MAX_AMMO", { Int(ped), Int(weapon.id), Out() }, max) && max.outs[2] != 0)
            {
                Run("SET_CHAR_AMMO", { Int(ped), Int(weapon.id), Int(max.outs[2]) });
                count++;
            }
        }
        SetStatus(fmt::format("Max ammo for {} weapon{}", count, count == 1 ? "" : "s"));
    });
}

void Cheats::EquipWeapon(uint32_t id)
{
    Post([=]
    {
        uint32_t ped;
        if (!PlayerPed(ped))
            return;
        Result max;
        Run("GIVE_WEAPON_TO_CHAR", { Int(ped), Int(id), Int(1), Int(0) });
        if (Run("GET_MAX_AMMO", { Int(ped), Int(id), Out() }, max) && max.outs[2] != 0)
            Run("SET_CHAR_AMMO", { Int(ped), Int(id), Int(max.outs[2]) });
        Run("SET_CURRENT_CHAR_WEAPON", { Int(ped), Int(id), Int(1) });
        const auto it = std::find_if(std::begin(kWeapons), std::end(kWeapons), [&](const Weapon& w) { return w.id == id; });
        SetStatus(fmt::format("Equipped {}", it != std::end(kWeapons) ? it->name : std::to_string(id)));
    });
}

void Cheats::SpawnVehicle(const std::string& model, bool drive)
{
    Post([=] { QueueSpawn(true, drive ? model + " drive" : model); });
    SetStatus(fmt::format("Spawning {}{}", model, drive ? ", driving" : ""));
}

std::vector<Cheats::Bookmark> Cheats::Bookmarks()
{
    std::lock_guard lock(g_mutex);
    return ReadBookmarks();
}

void Cheats::SaveBookmark(bool includeView)
{
    Post([=]
    {
        uint32_t ped;
        if (!PlayerPed(ped))
            return;
        const uint32_t car = PlayerCar(ped);
        Result where, heading;
        const bool ok = car != 0
            ? Run("GET_CAR_COORDINATES", { Int(car), Out(), Out(), Out() }, where) && Run("GET_CAR_HEADING", { Int(car), Out() }, heading)
            : Run("GET_CHAR_COORDINATES", { Int(ped), Out(), Out(), Out() }, where) && Run("GET_CHAR_HEADING", { Int(ped), Out() }, heading);
        if (!ok)
            return;
        Bookmark bookmark;
        bookmark.x = AsFloat(where.outs[1]);
        bookmark.y = AsFloat(where.outs[2]);
        bookmark.z = AsFloat(where.outs[3]);
        bookmark.heading = AsFloat(heading.outs[1]);
        float cameraHeading, cameraPitch;
        const bool view = includeView && car == 0 && GTA4_FollowCameraAngles(cameraHeading, cameraPitch);
        if (view)
            bookmark.view = { cameraHeading, cameraPitch };
        std::lock_guard lock(g_mutex);
        std::vector<Bookmark> bookmarks = ReadBookmarks();
        bookmark.name = NewBookmarkName(bookmarks);
        bookmarks.push_back(bookmark);
        const bool written = WriteBookmarks(bookmarks);
        g_status = written
            ? fmt::format("Saved {}{}", bookmark.name, view ? " with view angle" : includeView ? " (no view angle: on foot only)" : "")
            : fmt::format("Can't write {}", BookmarksPath().string());
        LOGF_IMPL(Utility, "Cheats", "{}: {:.2f} {:.2f} {:.2f} {:.1f}", g_status, bookmark.x, bookmark.y, bookmark.z, bookmark.heading);
    });
}

void Cheats::GoToBookmark(const std::string& name)
{
    Post([=]
    {
        if (!LoadBookmark(name))
            SetStatus(fmt::format("No bookmark {}", name));
    });
}

void Cheats::DeleteBookmark(const std::string& name)
{
    std::lock_guard lock(g_mutex);
    std::vector<Bookmark> bookmarks = ReadBookmarks();
    const auto it = std::remove_if(bookmarks.begin(), bookmarks.end(), [&](const Bookmark& b) { return b.name == name; });
    if (it == bookmarks.end())
        return;
    bookmarks.erase(it, bookmarks.end());
    g_status = WriteBookmarks(bookmarks) ? fmt::format("Deleted {}", name) : fmt::format("Can't write {}", BookmarksPath().string());
    LOGF_IMPL(Utility, "Cheats", "{}", g_status);
}

std::span<const Cheats::Weapon> Cheats::Weapons()
{
    return kWeapons;
}

std::span<const Cheats::VehicleGroup> Cheats::Vehicles()
{
    if (!g_modelsChecked.exchange(true))
        Post(CheckModels);
    return kVehicleGroups;
}

bool Cheats::HasModel(const char* model)
{
    std::lock_guard lock(g_mutex);
    const auto it = g_models.find(model);
    return it == g_models.end() || it->second;
}

bool Cheats::Supported(Toggle toggle)
{
    switch (toggle)
    {
    case Toggle::GodMode:
        return Find("SET_PLAYER_INVINCIBLE") != 0 && Find("SET_CHAR_PROOFS") != 0;
    case Toggle::InfiniteAmmo:
        return Find("SET_AMMO_IN_CLIP") != 0 && Find("GET_MAX_AMMO_IN_CLIP") != 0;
    case Toggle::IndestructibleCars:
        return Find("SET_CAR_CAN_BE_DAMAGED") != 0 && Find("FIX_CAR") != 0;
    case Toggle::LockWanted:
    case Toggle::NeverWanted:
        return Find("SET_MAX_WANTED_LEVEL") != 0 && Find("STORE_WANTED_LEVEL") != 0 && Find("ALTER_WANTED_LEVEL") != 0;
    default:
        return false;
    }
}

std::string Cheats::Status()
{
    std::lock_guard lock(g_mutex);
    return g_status;
}
