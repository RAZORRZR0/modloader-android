// std.asi for GTA SA Android 2.11: loads native plugins (.so) dropped in mod folders, as upstream loads .asi.
// dlopen runs the library's constructors, the counterpart of an .asi's DllMain; like upstream, at modloader startup
// (before the game initialises) and never unloaded.
// Android specifics:
//  - external storage is mounted noexec, so each .so is copied into the app's private dir first (per-file folder so
//    two mods' same-named libraries don't collide; refreshed when the source's size/time change);
//  - only 64-bit ARM ELF files can load into this process; anything else is refused with a clear message;
//  - PC .asi/.dll files are claimed only to tell the user they can't run here.
// CLEO scripts (.cs/.cm) are not handled: CLEO Android is a separate runtime.
// AML mods (they export __GetModInfo) get libAML.so, our AML host (android/aml.cpp): loaded here before any mod, so
// the mod's constructor finds it; then OnModPreLoad after its dlopen, OnModLoad/OnAllModsLoaded after the batch.
#include <stdinc.hpp>
#include <ml_android.h>
#include <dlfcn.h>
#include <elf.h>
#include <sys/stat.h>
#include <list>
using namespace modloader;

namespace
{
    struct loaded { const modloader::file* file; void* handle; };
    std::list<loaded> g_loaded;

    // libAML.so's entry points for std.asi (android/aml.cpp)
    int  (*aml_mod_loaded)(void* handle, const char* where, char* why, size_t whyLen);
    void (*aml_mods_ready)();

    // Libraries this process already has (or that are modloader itself): never load a second copy
    bool forbidden(const char* name)
    {
        return !strcasecmp(name, "libGame.so") || !strcasecmp(name, "libmodloader.so") || !strncasecmp(name, "libstd.", 7)
            || !strncasecmp(name, "libshadowhook", 13) || !strcasecmp(name, "libc++_shared.so") || !strcasecmp(name, "libAML.so");
    }

    // "" if `path` is a 64-bit ARM shared object, else why not
    std::string check_elf(const std::string& path)
    {
        Elf64_Ehdr h{};
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return "cannot be read";
        size_t r = fread(&h, 1, sizeof(h), f);
        fclose(f);
        if (r < EI_NIDENT || memcmp(h.e_ident, ELFMAG, SELFMAG)) return "not an ELF library";
        if (h.e_ident[EI_CLASS] != ELFCLASS64 || r < sizeof(h) || h.e_machine != EM_AARCH64)
            return "built for another CPU (the game is 64-bit ARM: build for arm64-v8a)";
        if (h.e_type != ET_DYN) return "not a shared library";
        return "";
    }

    bool copy_file(const std::string& from, const std::string& to)
    {
        FILE* in = fopen(from.c_str(), "rb");
        if (!in) return false;
        std::string tmp = to + ".tmp";
        FILE* out = fopen(tmp.c_str(), "wb");
        bool ok = out != nullptr;
        char buf[65536]; size_t n;
        while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
        fclose(in);
        if (out) ok = (fclose(out) == 0) && ok;
        if (ok) { chmod(tmp.c_str(), 0700); ok = rename(tmp.c_str(), to.c_str()) == 0; }
        if (!ok) remove(tmp.c_str());
        return ok;
    }
}

class AsiPlugin : public modloader::basic_plugin
{
    public:
        const info& GetInfo()
        {
            static const char* extable[] = { "so", "asi", "dll", "cleo", 0 };
            static const info xinfo      = { "std.asi", get_version_by_date(), "LINK/2012", -1, extable };
            return xinfo;
        }

        bool OnStartup()
        {
            // From our own folder: the APK's lib dir, or the Zygisk module's copy (not on the default search path).
            // Once loaded, a mod's dlopen("libAML.so") finds it by soname.
            Dl_info di{};
            std::string aml = "libAML.so";
            if (dladdr((void*)&check_elf, &di) && di.dli_fname)
            {
                aml = di.dli_fname;
                aml = aml.substr(0, aml.rfind('/') + 1) + "libAML.so";
            }
            if (void* h = dlopen(aml.c_str(), RTLD_NOW))
            {
                aml_mod_loaded = (decltype(aml_mod_loaded))dlsym(h, "aml_mod_loaded");
                aml_mods_ready = (decltype(aml_mods_ready))dlsym(h, "aml_mods_ready");
            }
            if (!aml_mod_loaded || !aml_mods_ready) Log("Warning: libAML.so not loaded (%s); AML mods will not work.", dlerror());
            return true;
        }

        void Update() { if (aml_mods_ready) aml_mods_ready(); }
        bool OnShutdown() { return true; }   // like upstream, plugins stay loaded until the process exits

        int GetBehaviour(modloader::file& f)
        {
            if (f.is_dir()) return MODLOADER_BEHAVIOUR_NO;
            if (f.is_ext("so") || f.is_ext("asi") || f.is_ext("cleo") || (f.is_ext("dll") && !_stricmp(f.filename(), "d3d9.dll")))
            {
                f.behaviour = f.hash;
                return MODLOADER_BEHAVIOUR_YES;
            }
            return MODLOADER_BEHAVIOUR_NO;
        }

        bool InstallFile(const modloader::file& f)
        {
            if (!f.is_ext("so"))
            {
                Log("Warning: \"%s\" is a Windows (PC) plugin and can't run on Android; skipped. "
                    "Look for an Android (.so, arm64-v8a) build of it.", f.filedir());
                return false;
            }
            if (forbidden(f.filename()))
            {
                Log("Warning: forbidden library \"%s\" (part of the game or Mod Loader); skipped.", f.filedir());
                return false;
            }
            if (plugin_ptr->loader->has_game_started)
            {
                Log("Warning: \"%s\" was added while the game runs; it loads at the next start.", f.filedir());
                return false;
            }

            std::string src = ml_path(f.fullpath().c_str());
            if (auto why = check_elf(src); !why.empty())
            {
                Log("Warning: cannot load \"%s\": %s.", f.filedir(), why.c_str());
                return false;
            }

            char key[48];
            snprintf(key, sizeof(key), "%08x", unsigned(modloader::hash(f.filepath(), ::tolower)));
            std::string dir = std::string(plugin_ptr->loader->localappdata) + "std.asi/";
            mkdir(dir.c_str(), 0700);
            dir += key; dir += "/";
            mkdir(dir.c_str(), 0700);
            std::string dst = dir + f.filename();

            struct stat s{}, d{};
            bool fresh = stat(dst.c_str(), &d) == 0 && stat(src.c_str(), &s) == 0
                      && d.st_size == s.st_size && d.st_mtime >= s.st_mtime;
            if (!fresh && !copy_file(src, dst))
            {
                Log("Error: could not copy \"%s\" to \"%s\".", f.filedir(), dst.c_str());
                return false;
            }

            // The plugin's own folder (its copy runs from the private dir), for its config: getenv("ML_PLUGIN_DIR") in its constructors
            const std::string pluginDir = src.substr(0, src.rfind('/'));
            setenv("ML_PLUGIN_DIR", pluginDir.c_str(), 1);
            void* h = dlopen(dst.c_str(), RTLD_NOW);
            unsetenv("ML_PLUGIN_DIR");
            if (h) ml_watch_plugin(pluginDir.c_str(), h);   // live settings (ml_android.h)
            if (!h)
            {
                Log("Error: failed to load \"%s\": %s", f.filedir(), dlerror());
                return false;
            }
            g_loaded.push_back({ &f, h });
            char why[128] = "";
            int aml = aml_mod_loaded ? aml_mod_loaded(h, f.filedir(), why, sizeof(why)) : 0;
            if (aml < 0)
            {
                Log("Warning: AML mod \"%s\" not started: %s.", f.filedir(), why);
                return true;   // already loaded: can't be unloaded safely
            }
            Log(aml ? "Loaded AML mod \"%s\"." : "Loaded native plugin \"%s\".", f.filedir());
            return true;
        }

        bool ReinstallFile(const modloader::file& f)
        {
            Log("Warning: \"%s\" changed; restart the game to load the new version.", f.filedir());
            return true;
        }
        bool UninstallFile(const modloader::file&) { return false; }   // can't safely unload code that may have hooked the game
} asi_plugin;

REGISTER_ML_PLUGIN(::asi_plugin);
