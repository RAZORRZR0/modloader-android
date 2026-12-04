// std.fx for GTA SA Android 2.11: the loose files under models/ that upstream's std.fx overrides
// (effects.fxp, grass and plant dffs), plus its "unused" list, claimed so std.stream doesn't pack them into the IMG.
// Upstream's .txd overrides (hud, fonts, particle, ...) are std.stream's job here: Android textures live in the texture
// database and std.stream replaces them by name. No in-game reload, as upstream for these files (only hud/fonts/menu
// reloaded there, which on Android are texture-database textures).
// Every Android read goes through NvFOpen, and RW stream opens pass only the file name, so files match by name.
#include <stdinc.hpp>
#include <ml_hook.hpp>
#include <ml_android.h>
#include <map>
using namespace modloader;

namespace
{
    // Overridable files (models/effects.fxp, models/grass/*.dff on Android)
    const char* const kFiles[] = {
        "effects.fxp", "plant1.dff",
        "grass0_1.dff", "grass0_2.dff", "grass0_3.dff", "grass0_4.dff",
        "grass1_1.dff", "grass1_2.dff", "grass1_3.dff", "grass1_4.dff",
        "grass2_1.dff", "grass2_2.dff", "grass2_3.dff", "grass2_4.dff",     // unused on PC, present on Android
        "grass3_1.dff", "grass3_2.dff", "grass3_3.dff", "grass3_4.dff",
    };
    // Upstream's SA "unused generic files": claimed and ignored so std.stream doesn't consume ids/slots for them
    const char* const kUnused[] = {
        "wheels.dff", "zonecylb.dff", "hoop.dff", "arrow.dff", "air_vlo.dff", "peds.col", "vehicles.col",
    };

    std::map<std::string, const modloader::file*> g_files;  // lowercase name -> override

    bool in(const char* const* table, size_t n, const char* name)
    {
        for (size_t i = 0; i < n; ++i) if (!strcasecmp(table[i], name)) return true;
        return false;
    }

    std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

    const char* transform(void*, const char* path)
    {
        if (g_files.empty()) return nullptr;
        const char* base = strrchr(path, '/'); base = base ? base + 1 : path;
        auto it = g_files.find(lower(base));
        return it != g_files.end() ? it->second->filepath() : nullptr;
    }
}

class FxPlugin : public modloader::basic_plugin
{
    public:
        const info& GetInfo()
        {
            static const char* extable[] = { "dff", "fxp", "col", 0 };
            static const info xinfo      = { "std.fx", get_version_by_date(), "LINK/2012", 48, extable };
            return xinfo;
        }

        bool OnStartup()  { ml_add_open_transform(&transform, nullptr); return true; }
        bool OnShutdown() { ml_remove_open_transform(&transform, nullptr); return true; }

        int GetBehaviour(modloader::file& f)
        {
            if (f.is_dir()) return MODLOADER_BEHAVIOUR_NO;
            if (!in(kFiles, std::size(kFiles), f.filename()) && !in(kUnused, std::size(kUnused), f.filename()))
                return MODLOADER_BEHAVIOUR_NO;
            f.behaviour = f.hash;
            return MODLOADER_BEHAVIOUR_YES;
        }

        bool InstallFile(const modloader::file& f)
        {
            if (in(kUnused, std::size(kUnused), f.filename())) return true;    // not used by the game
            if (plugin_ptr->loader->has_game_started)
                Log("Warning: \"%s\" needs a game restart to take effect.", f.filedir());
            auto& cur = g_files[lower(f.filename())];
            if (!cur || f.parent->priority >= cur->parent->priority) cur = &f;
            return true;
        }

        bool ReinstallFile(const modloader::file&) { return true; }
        bool UninstallFile(const modloader::file& f)
        {
            auto it = g_files.find(lower(f.filename()));
            if (it != g_files.end() && it->second == &f) g_files.erase(it);
            return true;
        }
} fx_plugin;

REGISTER_ML_PLUGIN(::fx_plugin);
