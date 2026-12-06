// Android replacement for upstream watcher.cpp (ReadDirectoryChangesW auto-refresh).
// shortcut: no live refresh of file mods (models, textures, data); they are scanned at startup. Upgrade with inotify
// and working ReinstallFile handlers if hot-reload of files is wanted.
// What it does watch: the .ini files next to each native plugin, for live settings (ml_android.h).
#include <stdinc.hpp>
#include "../src/core/loader.hpp"
#include <ml_android.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <chrono>
#include <map>

namespace
{
    struct Watched
    {
        std::string dir;                              // absolute, no trailing '/'
        int (*changed)(const char*);                  // the plugin's ML_ConfigChanged, or null
        std::map<std::string, timespec> inis;         // file name -> last seen mtime
        bool restart = false;
    };
    std::vector<Watched> g_watched;
    bool g_restart;   // a change outside the watched plugins

    bool IsIni(const char* name) { size_t n = strlen(name); return n > 4 && !strcasecmp(name + n - 4, ".ini"); }

    std::map<std::string, timespec> Scan(const std::string& dir)
    {
        std::map<std::string, timespec> out;
        if (DIR* d = opendir(dir.c_str()))
        {
            while (dirent* e = readdir(d))
            {
                struct stat st{};
                if (IsIni(e->d_name) && stat((dir + "/" + e->d_name).c_str(), &st) == 0) out[e->d_name] = st.st_mtim;
            }
            closedir(d);
        }
        return out;
    }

    void Check(Watched& w)
    {
        for (auto& [name, time] : Scan(w.dir))
        {
            auto it = w.inis.find(name);
            if (it != w.inis.end() && it->second.tv_sec == time.tv_sec && it->second.tv_nsec == time.tv_nsec) continue;
            w.inis[name] = time;
            const std::string path = w.dir + "/" + name;
            w.restart = w.changed ? w.changed(path.c_str()) != 0 : true;
            loader.Log("Settings \"%s\" changed: %s.", path.c_str(), w.restart ? "restart the game to apply them" : "applied");
        }
    }

    Watched* Find(const char* path)   // the plugin whose folder holds `path` (a folder or a file in it)
    {
        char abs[PATH_MAX];
        if (!path || !realpath(path, abs)) return nullptr;
        for (auto& w : g_watched)
            if (w.dir == abs || (!strncmp(abs, w.dir.c_str(), w.dir.size()) && abs[w.dir.size()] == '/' && !strchr(abs + w.dir.size() + 1, '/')))
                return &w;
        return nullptr;
    }
}

extern "C" void ml_watch_plugin(const char* dir, void* handle)
{
    char abs[PATH_MAX];
    if (!realpath(dir, abs)) return;
    auto changed = (int (*)(const char*))dlsym(handle, "ML_ConfigChanged");
    if (Watched* w = Find(abs)) { if (changed) w->changed = changed; return; }   // two plugins in one folder: either applies
    g_watched.push_back({ abs, changed, Scan(abs) });
}

extern "C" void ml_config_written(const char* ini)
{
    if (Watched* w = Find(ini)) Check(*w);
    else g_restart = true;
}

extern "C" void ml_need_restart() { g_restart = true; }

extern "C" int ml_restart_needed(const char* dir)
{
    if (dir) { Watched* w = Find(dir); return w ? w->restart : g_restart; }
    if (g_restart) return 1;
    for (auto& w : g_watched) if (w.restart) return 1;
    return 0;
}

void Loader::StartupWatcher() {}
void Loader::ShutdownWatcher() {}
void Loader::CheckWatcher()   // every frame, on the game's main thread
{
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return;
    last = now;
    for (auto& w : g_watched) Check(w);
}
