// One NvFOpen hook for all plugins. Every game read goes OS_FileOpen -> NvFOpen(path) -> APK asset | APK pack | fopen.
// Mod files come first, then a loose copy of the file in the game folder, then the stock lookup.
// Plugins register "transformers" (upstream's OpenFileDetour::OnTransform); the first non-empty result,
// a path relative to the game root, is opened instead via the fopen fallback.
#include <stdinc.hpp>
#include "../src/core/loader.hpp"
#include <ml_hook.hpp>
#include <ml_android.h>
#include <vector>
#include <sys/stat.h>
#include <shared_mutex>

namespace
{
    struct transformer { ml_open_transform_fn fn; void* ctx; };
    std::vector<transformer> g_transformers;
    std::shared_mutex g_mutex;          // the game opens files from its streaming thread too
    void* (*NvFOpen_orig)(const char*);
    bool g_trace;

    void* NvFOpen_hook(const char* path)
    {
        if (path && *path)
        {
            std::string repl;
            {
                std::shared_lock lock(g_mutex);
                for (auto& t : g_transformers)
                    if (const char* r = t.fn(t.ctx, path); r && *r) { repl = r; break; }
            }
            if (!repl.empty())
            {
                std::string full = modloader::IsAbsolutePath(repl.c_str()) ? repl : std::string(loader.gamepath) + repl;
                full = ml_path(full.c_str());
                if (void* h = NvFOpen_orig(full.c_str()))
                {
                    if (g_trace) loader.Log("[fopen] %s -> %s", path, full.c_str());
                    return h;
                }
                loader.Log("Warning: override for \"%s\" could not be opened: \"%s\"", path, full.c_str());
            }
            else if (!modloader::IsAbsolutePath(path))
            {
                // A loose copy in the game folder (Android/data/<package>/files) replaces the APK's file. The stock lookup
                // tries the APK first, so texture packs and data files put there would never be read otherwise.
                std::string full = ml_path((std::string(loader.gamepath) + path).c_str());
                struct stat st;
                if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode))
                    if (void* h = NvFOpen_orig(full.c_str()))
                    {
                        if (g_trace) loader.Log("[fopen] %s -> %s (game folder)", path, full.c_str());
                        return h;
                    }
                if (g_trace) loader.Log("[fopen] %s", path);
            }
            else if (g_trace) loader.Log("[fopen] %s", path);
        }
        return NvFOpen_orig(path);
    }
}

extern "C" __attribute__((visibility("default")))
void ml_add_open_transform(ml_open_transform_fn fn, void* ctx)
{
    std::unique_lock lock(g_mutex);
    g_transformers.push_back({ fn, ctx });
}

extern "C" __attribute__((visibility("default")))
void ml_remove_open_transform(ml_open_transform_fn fn, void* ctx)
{
    std::unique_lock lock(g_mutex);
    g_transformers.erase(std::remove_if(g_transformers.begin(), g_transformers.end(),
                         [&](const transformer& t) { return t.fn == fn && t.ctx == ctx; }), g_transformers.end());
}

void ml_set_fileopen_trace(bool on) { g_trace = on; }
bool ml_get_fileopen_trace() { return g_trace; }

extern "C" __attribute__((visibility("default")))
const char* ml_original_file(const char* game_path)
{
    static auto NvFSize  = ml::sym<long(void*)>("_Z7NvFSizePv");
    static auto NvFRead  = ml::sym<size_t(void*, size_t, size_t, void*)>("_Z7NvFReadPvmmS_");
    static auto NvFClose = ml::sym<void(void*)>("_Z8NvFClosePv");
    thread_local std::string out;
    if (!game_path || !*game_path || !NvFOpen_orig || !NvFSize || !NvFRead || !NvFClose) return nullptr;

    std::string rel = game_path;
    for (auto& c : rel) c = (c == '\\') ? '/' : (char)tolower((unsigned char)c);
    if (modloader::IsAbsolutePath(rel.c_str())) return nullptr;     // already a real file, not a stock one

    void* f = NvFOpen_orig(rel.c_str());        // stock lookup: APK asset, APK pack, then game dir
    if (!f) return nullptr;
    long size = NvFSize(f);

    // shortcut: a game update that keeps a file's size reuses the old copy; key the cache by APK version if that bites
    out = loader.GetModLoaderPath() + ".data/cache/stock/" + rel;
    struct stat st;
    if (stat(out.c_str(), &st) == 0 && st.st_size == size) { NvFClose(f); return out.c_str(); }

    for (size_t i = out.find('/', 1); i != out.npos; i = out.find('/', i + 1))
        mkdir(out.substr(0, i).c_str(), 0777);
    std::vector<char> buf(size > 0 ? size : 0);
    size_t got = size > 0 ? NvFRead(buf.data(), 1, buf.size(), f) : 0;
    NvFClose(f);

    std::string tmp = out + ".tmp";
    FILE* o = fopen(tmp.c_str(), "wb");
    bool ok = o && fwrite(buf.data(), 1, got, o) == got;
    if (o) fclose(o);
    if (!ok || got != buf.size() || rename(tmp.c_str(), out.c_str()) != 0)
    {
        unlink(tmp.c_str());
        loader.Log("Warning: could not extract stock file \"%s\" to \"%s\"", rel.c_str(), out.c_str());
        return nullptr;
    }
    return out.c_str();
}

bool ml_install_fileopen_hook()
{
    return ml::hook("_Z7NvFOpenPKc", &NvFOpen_hook, &NvFOpen_orig);
}
