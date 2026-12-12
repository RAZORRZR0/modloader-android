// std.stream for GTA SA Android 2.11: replaces streamed resources (dff, col, ifp, ipl, rrr, scm, nodes .dat)
// with the ones dropped in mod folders, and loose ped.ifp. Same files accepted as upstream's std.stream.
//
// Upstream replaces the PC CdStream thread with x86 patches; Android has its own (OS_File*) thread, so instead:
// every mod stream file is packed into one IMG (VER2) under modloader/.data/cache, which is registered as a game
// image and has its directory read *before* the game's own. CStreaming::LoadCdDirectory keeps the first entry
// it sees for a name (GetCdPosnAndSize != 0 -> skip), exactly as on PC, so the mod entries win and the game's
// own stream thread reads them like any other model.
#include <stdinc.hpp>
#include <ml_hook.hpp>
#include <ml_android.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <dirent.h>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <algorithm>
#include <vector>
#include <map>
#include <set>
#include <mutex>
#include <shared_mutex>
#include "txd_convert.hpp"
using namespace modloader;

namespace
{
    // What the game opens (ms_files names hold < 40 chars). CStreaming::ConvertBufferToObject names a model's texture
    // database after its image, the part between the last '\\' and ".IMG" (TEXDB\\GTA3.IMG -> GTA3): without a folder
    // that is a null pointer + 1. Mod models get the world database, gta3, as the game's own map models do.
    const char kImgGamePath[] = "MLSTREAM\\GTA3.IMG";
    const size_t kSector = 2048;

    struct entry { const modloader::file* file; uint32_t offset = 0, size = 0; std::string imgsrc; };

    std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

    std::map<std::string, entry> g_entries;         // lowercase name in the IMG -> source
    std::map<std::string, const modloader::file*> g_nonstream;  // .col files gta.dat loads itself (COLFILE)
    const modloader::file* g_pedifp = nullptr;
    std::string g_imgpath;                          // absolute path of the built IMG
    int g_imgslot = -1;
    bool g_loaded_mine = false;

    void (*LoadCdDirectory_orig)(const char*, int);

    // A mod's .img that gta.dat (or a mod's loader.txt) names is a game image of its own: the game opens it through
    // transform() and reads it in place. Copying a big map's images into stream.img would take gigabytes. The others
    // are merged into stream.img as before, once LoadLevel has said which images it opens (prepare_pass).
    std::vector<const modloader::file*> g_imgs;     // every mod .img
    std::set<const modloader::file*> g_imgs_opened; // of those, the ones the game opened as images
    std::mutex g_imgs_mutex;

    // Texture databases in mods (texdb/<name>/<name>.txt with src/<texture>.png, the game's own PNG format): the game
    // reads them through transform(); a model streamed from an image named <folder>\<name>.IMG uses database <name>.
    std::map<std::string, std::string> g_texdbs;   // lowercase database name -> its mod folder, relative to the game root

    // The game asks for texdb/<name>/... in its own case (the database name lowercase); ml_path would then list the
    // folder of thousands of PNGs on every open. Each database's folders are listed once: lowercase -> real path.
    std::map<std::string, std::map<std::string, std::string>> g_texdb_files;
    std::mutex g_texdb_mutex;

    void list_dir(const std::string& dir, const std::string& prefix, std::map<std::string, std::string>& out)
    {
        if (DIR* d = opendir(dir.c_str()))
        {
            while (dirent* e = readdir(d))
                if (e->d_name[0] != '.') out[lower(prefix + e->d_name)] = dir + "/" + e->d_name;
            closedir(d);
        }
    }

    const char* texdb_path(const std::string& db, const char* rest)
    {
        std::lock_guard<std::mutex> lock(g_texdb_mutex);
        auto& files = g_texdb_files[db];
        if (files.empty())
        {
            std::string root = ml_path((std::string(plugin_ptr->loader->gamepath) + g_texdbs[db] + "texdb/" + db).c_str());
            list_dir(root, "", files);
            list_dir(root + "/src", "src/", files);
            files[""] = root;   // listed
        }
        auto it = files.find(lower(rest));
        return it != files.end() ? it->second.c_str() : nullptr;
    }

    bool is_texdb_path(const char* p) { return !strncasecmp(p, "texdb", 5) && (p[5] == '/' || p[5] == '\\'); }

    // "name" for a mod's texdb/<name>/<name>.txt, else ""
    std::string texdb_of(const modloader::file& f)
    {
        if (!is_texdb_path(f.filedir())) return "";
        std::string rel = lower(f.filedir() + 6);
        std::replace(rel.begin(), rel.end(), '\\', '/');
        size_t slash = rel.find('/');
        return slash != rel.npos && rel.compare(slash + 1, rel.npos, rel.substr(0, slash) + ".txt") == 0 ? rel.substr(0, slash) : "";
    }

    // ---- textures ----
    // Android has no streamed TXDs (CTxdStore::LoadTxd is a stub): textures come from TextureDatabaseRuntime by name.
    // Its LoadFullTexture(index) already has a PNG branch (taken when the database has no .dat file, field +0xa0 == 0):
    // GetPNGFilename(name) -> TextureDatabaseEntry::LoadPNG(path). A mod's <texture>.png takes that branch, and so do
    // the textures of a PC .txd, converted to PNGs once (cached under modloader/.data/cache/txd).
    struct tex_src
    {
        const modloader::file* owner;   // the .png or .txd in the mod
        std::string relpath;            // png to load, relative to the game root
        std::string filename;           // its file name (what RW asks the file layer for)
        std::string what;               // for the log
    };
    std::map<std::string, tex_src> g_textures;      // lowercase texture name -> png
    std::shared_mutex g_tex_mutex;
    std::set<void*> g_moddbs;               // TextureDatabaseRuntime* of mods' databases (SetCurrentTxd_hook loads them)          // unique while +0xa0 is flipped for one load, shared otherwise
    thread_local const tex_src* t_png;      // set while one of our textures loads on this thread
    thread_local bool t_moddb;              // set while a texture of a mod's database loads on this thread
    bool g_tex_layout_ok;
    const size_t kRtHasDat = 0xa0, kRtEntries = 0x28, kEntrySize = 31;   // as LoadFullTexture/GetRWTexture use them
    unsigned (*LoadFullTexture_orig)(void*, unsigned);
    void (*GetPNGFilename_orig)(void*, char*, const char*);

    // The offsets above come from 2.11's code; check LoadFullTexture still starts by testing `ldr w8, [x0, #0xa0]`.
    bool check_tex_layout()
    {
        auto* code = ml::sym<uint32_t>("_ZN22TextureDatabaseRuntime15LoadFullTextureEj");
        for (int i = 0; code && i < 24; ++i)
            if (code[i] == 0xB940A008) return true;
        return false;
    }

    // The clothes database names a texture twice (vest_vest) where the PC's clothes .txd says vest
    std::map<std::string, tex_src>::iterator find_texture(const char* name)
    {
        std::string key = lower(name);
        auto it = g_textures.find(key);
        size_t half = key.size() / 2;
        if (it == g_textures.end() && key.size() % 2 && key[half] == '_' && !key.compare(0, half, key, half + 1))
            it = g_textures.find(key.substr(0, half));
        return it;
    }

    unsigned LoadFullTexture_hook(void* self, unsigned index)
    {
        if (g_tex_layout_ok && !g_moddbs.empty())
        {
            std::unique_lock lock(g_tex_mutex);
            if (g_moddbs.count(self))
            {
                // A mod's database: its .dat is a stub, the texture is texdb/<name>/src/<texture>.png (GetPNGFilename)
                int& has_dat = *(int*)((char*)self + kRtHasDat);
                int saved = has_dat;
                has_dat = 0; t_moddb = true;
                unsigned r = LoadFullTexture_orig(self, index);
                has_dat = saved; t_moddb = false;
                return r;
            }
        }
        if (g_tex_layout_ok && !g_textures.empty())
        {
            const char* name = *(const char**)(*(char**)((char*)self + kRtEntries) + size_t(index) * kEntrySize);
            auto it = name ? find_texture(name) : g_textures.end();
            if (it != g_textures.end())
            {
                // RW's file layer opens only the file name (it strips directories): transform() maps it back to the mod file.
                // LoadPNG doesn't check RtPNGImageRead's result: decode once here so a bad file falls back instead of crashing
                static auto read_png = ml::sym<void*(const char*)>("_Z14RtPNGImageReadPKc");
                static auto destroy  = ml::sym<int(void*)>("_Z14RwImageDestroyP7RwImage");
                const tex_src& src = it->second;
                t_png = &src;
                void* img = (read_png && destroy) ? read_png(src.filename.c_str()) : nullptr;
                t_png = nullptr;
                if (img) destroy(img);
                else plugin_ptr->Log("Warning: cannot load texture %s (not a readable PNG?).", src.what.c_str());
                if (img)
                {
                    plugin_ptr->Log("Loading custom texture %s.", src.what.c_str());
                    std::unique_lock lock(g_tex_mutex);
                    int& has_dat = *(int*)((char*)self + kRtHasDat);
                    int saved = has_dat;
                    has_dat = 0; t_png = &src;
                    unsigned r = LoadFullTexture_orig(self, index);
                    has_dat = saved; t_png = nullptr;
                    return r;
                }
            }
        }
        std::shared_lock lock(g_tex_mutex);
        return LoadFullTexture_orig(self, index);
    }

    // CClothesBuilder::PlaceTextureOnTopOfTexture blends CJ's clothes textures by reading 4 bytes a pixel, but for a PNG
    // RenderWare may pick a smaller raster format: reading past it crashed the game. Mod PNGs are made 8888, one level.
    int (*FindRasterFormat_orig)(void*, int, int*, int*, int*, int*);
    int FindRasterFormat_hook(void* img, int type, int* w, int* h, int* depth, int* format)
    {
        int r = FindRasterFormat_orig(img, type, w, h, depth, format);
        if (r && (t_png || t_moddb) && (*depth != 32 || (*format & 0xFF00) != 0x0500))
        {
            static int logged;
            if (t_png && logged++ < 5) plugin_ptr->Log("Texture %s: raster format 0x%x (%d bits) made 8888.", t_png->what.c_str(), *format, *depth);
            *depth = 32;
            *format = (*format & 0xFF) | 0x0500;    // rwRASTERFORMAT8888, no mipmap flags
        }
        return r;
    }

    void GetPNGFilename_hook(void* self, char* out, const char* name)
    {
        if (t_png) strcpy(out, t_png->filename.c_str());
        else GetPNGFilename_orig(self, out, name);
    }


    // A mod texture whose name no database has (new props, new txds) can't go through LoadFullTexture: the lookup
    // TextureDatabaseRuntime::GetTexture(name) finds nothing and the model draws white. There it is built from the
    // PNG once and kept (one reference held here; callers add their own, as for database textures).
    void* (*GetTexture_orig)(const char*);
    std::map<std::string, void*> g_newtex;          // lowercase name -> RwTexture* (null: the PNG failed)
    std::mutex g_newtex_mutex;

    void* GetTexture_hook(const char* name)
    {
        void* tex = GetTexture_orig(name);
        if (tex || !name || !g_tex_layout_ok) return tex;
        auto it = find_texture(name);
        if (it == g_textures.end()) return nullptr;
        std::lock_guard<std::mutex> lock(g_newtex_mutex);
        auto made = g_newtex.find(it->first);
        if (made != g_newtex.end()) return made->second;

        static auto read_png   = ml::sym<void*(const char*)>("_Z14RtPNGImageReadPKc");
        static auto img_free   = ml::sym<int(void*)>("_Z14RwImageDestroyP7RwImage");
        static auto find_fmt   = ml::sym<void*(void*, int, int*, int*, int*, int*)>("_Z23RwImageFindRasterFormatP7RwImageiPiS1_S1_S1_");
        static auto ras_new    = ml::sym<void*(int, int, int, int)>("_Z14RwRasterCreateiiii");
        static auto ras_free   = ml::sym<int(void*)>("_Z15RwRasterDestroyP8RwRaster");
        static auto ras_set    = ml::sym<void*(void*, void*)>("_Z20RwRasterSetFromImageP8RwRasterP7RwImage");
        static auto tex_new    = ml::sym<void*(void*)>("_Z15RwTextureCreateP8RwRaster");
        static auto tex_name   = ml::sym<void*(void*, const char*)>("_Z16RwTextureSetNameP9RwTexturePKc");
        void* result = nullptr;
        if (read_png && img_free && find_fmt && ras_new && ras_free && ras_set && tex_new && tex_name)
        {
            const tex_src& src = it->second;
            t_png = &src;                               // transform() maps the file name back to the mod's PNG
            void* img = read_png(src.filename.c_str());
            t_png = nullptr;
            int w, h, d, flags;
            if (img && find_fmt(img, 4 /* rwRASTERTYPETEXTURE */, &w, &h, &d, &flags))
                if (void* ras = ras_new(w, h, d, flags))
                {
                    if (ras_set(ras, img) && (result = tex_new(ras)))
                    {
                        tex_name(result, name);
                        *(uint32_t*)((char*)result + 0x60) = 0x1102;   // filterAddressing: linear, wrap u and v
                    }
                    else ras_free(ras);
                }
            if (img) img_free(img);
            plugin_ptr->Log(result ? "Loading new texture %s." : "Warning: cannot load new texture %s.", src.what.c_str());
        }
        g_newtex.emplace(it->first, result);
        return result;
    }

    // GetNameAndDamage(frame name, out, damaged) copies a model's frame name, less its _dam/_L0 suffix, into `out`;
    // both callers (CFileLoader::SetRelatedModelInfoCB, FindRelatedModelInfoCB) pass a 21-byte stack buffer, and
    // mod models with longer frame names overflow it (the game aborts on the stack check). Cut to 20 characters.
    void (*GetNameAndDamage_orig)(const char*, char*, bool*);

    void GetNameAndDamage_hook(const char* name, char* out, bool* damaged)
    {
        char full[256];
        if (!name || strlen(name) >= sizeof full - 1) { out[0] = 0; *damaged = false; return; }
        GetNameAndDamage_orig(name, full, damaged);
        snprintf(out, 21, "%s", full);
    }

    // CFileLoader::LoadCollisionModel reads version-1 (COLL) collision models. The mobile game keeps collision vertices
    // as 16-bit fixed point (6 bytes, 1/128 m) and allocates that, but this loader copies the file's 12-byte float
    // vertices into it: a heap overflow (Project Props' tyre1) that crashed the game minutes later in unrelated code
    // (the GL driver, Java). Its faces are written in a layout the game does not read either. Each version-1 model is
    // rewritten here as COL3 and handed to the game's COL3 loader, which keeps the file layout as it is.
    void (*LoadCollisionModel_orig)(uint8_t*, void*, const char*);
    void (*LoadCollisionModelVer3)(uint8_t*, uint32_t, void*, const char*);

    // `col1` is the entry past its tag, size, name and id: bounds (radius, center, min, max), then the counted lists
    std::vector<uint8_t> Col1ToCol3(const uint8_t* col1, const char* name)
    {
        size_t in = 0;
        auto next = [&](size_t bytes) { const uint8_t* p = col1 + in; in += bytes; return p; };
        auto count = [&] { uint32_t n; memcpy(&n, next(4), 4); return n; };
        float bounds[10];   // radius, center, min, max
        memcpy(bounds, next(40), 40);

        std::vector<uint8_t> spheres, boxes, verts, faces;
        auto put = [](std::vector<uint8_t>& v, const void* p, size_t n) { v.insert(v.end(), (const uint8_t*)p, (const uint8_t*)p + n); };
        const uint32_t nSpheres = count();
        for (uint32_t i = 0; i < nSpheres; i++)
        {
            const uint8_t* s = next(20);   // radius, center, surface -> center, radius, surface
            put(spheres, s + 4, 12); put(spheres, s, 4); put(spheres, s + 16, 4);
        }
        next(24 * count());   // lines: the game has none since version 2
        const uint32_t nBoxes = count();
        put(boxes, next(28 * nBoxes), 28 * nBoxes);
        const uint32_t nVerts = count();
        bool clamped = false;
        for (uint32_t i = 0; i < nVerts; i++)
        {
            float f[3]; memcpy(f, next(12), 12);
            for (float c : f)
            {
                const float fixed = std::round(c * 128.0f);
                clamped |= !(fixed >= -32768.0f && fixed <= 32767.0f);
                const int16_t v = (int16_t)std::clamp(std::isfinite(fixed) ? fixed : 0.0f, -32768.0f, 32767.0f);
                put(verts, &v, 2);
            }
        }
        if (verts.size() % 4) verts.resize(verts.size() + 2);   // the faces start 4-aligned
        const uint32_t nFaces = count();
        for (uint32_t i = 0; i < nFaces; i++)
        {
            const uint8_t* f = next(16);   // u32 a, b, c; material, flag, brightness, light -> u16 a, b, c; material, light
            for (int k = 0; k < 3; k++) { uint32_t index; memcpy(&index, f + 4 * k, 4); const uint16_t i16 = (uint16_t)index; put(faces, &i16, 2); }
            put(faces, f + 12, 1); put(faces, f + 15, 1);
        }
        if (clamped) plugin_ptr->Log("Warning: collision model \"%s\" has vertices past 256 m; they were clamped.", name);

        // The COL3 header; its offsets count from just after the tag, as in a .col file
        std::vector<uint8_t> out(120, 0);
        memcpy(out.data(), "COL3", 4);
        const float col3Bounds[10] = { bounds[4], bounds[5], bounds[6], bounds[7], bounds[8], bounds[9],
                                       bounds[1], bounds[2], bounds[3], bounds[0] };   // min, max, center, radius
        memcpy(&out[32], col3Bounds, 40);
        const uint16_t counts[3] = { (uint16_t)std::min(nSpheres, 0xFFFFu), (uint16_t)std::min(nBoxes, 0xFFFFu), (uint16_t)std::min(nFaces, 0xFFFFu) };
        memcpy(&out[72], counts, 6);
        const uint32_t flags = (nSpheres || nBoxes || nFaces) ? 2 : 0;   // 2: not empty
        memcpy(&out[80], &flags, 4);
        const uint32_t oSpheres = 116, oBoxes = oSpheres + (uint32_t)spheres.size(), oVerts = oBoxes + (uint32_t)boxes.size(),
                       oFaces = oVerts + (uint32_t)verts.size();
        const uint32_t offsets[6] = { nSpheres ? oSpheres : 0, nBoxes ? oBoxes : 0, 0, nVerts ? oVerts : 0, nFaces ? oFaces : 0, 0 };
        memcpy(&out[84], offsets, 24);
        out.insert(out.end(), spheres.begin(), spheres.end());
        out.insert(out.end(), boxes.begin(), boxes.end());
        out.insert(out.end(), verts.begin(), verts.end());
        out.insert(out.end(), faces.begin(), faces.end());
        const uint32_t size = (uint32_t)out.size() - 8;
        memcpy(&out[4], &size, 4);
        return out;
    }

    void LoadCollisionModel_hook(uint8_t* col1, void* model, const char* name)
    {
        std::vector<uint8_t> col3 = Col1ToCol3(col1, name ? name : "");
        // The game's COL3 loader takes the entry from its bounds (+32) and the size past them, as LoadCollisionFile does
        LoadCollisionModelVer3(col3.data() + 32, (uint32_t)col3.size() - 32, model, name);
        static int logged;
        if (logged++ < 20) plugin_ptr->Log("Collision model \"%s\" (version 1) loaded as COL3.", name ? name : "");
    }

    // CStreaming::ConvertBufferToObject passes the database named after the model's image (the text after its first
    // '\\'); the game has loaded only its own, and registers a null one for any other (a crash in GetTexture). Load it
    // from the mods' texture databases, else use the world's, gta3, as for Mod Loader's stream image.
    void (*SetCurrentTxd_orig)(int, const char*);
    void SetCurrentTxd_hook(int slot, const char* name)
    {
        static auto get  = ml::sym<void*(const char*)>("_ZN22TextureDatabaseRuntime11GetDatabaseEPKc");
        static auto load = ml::sym<void*(const char*, bool, int)>("_ZN22TextureDatabaseRuntime4LoadEPKcb21TextureDatabaseFormat");
        if (name && get && load && !get(name))
        {
            const char* base = strrchr(name, '\\');
            base = base ? base + 1 : name;
            static std::mutex m;
            std::lock_guard<std::mutex> lock(m);
            if (get(base)) name = base;
            else if (g_texdbs.count(lower(base)) && load(base, false, 6 /* the GPU's format, as CGame::InitialiseRenderWare */) && get(base))
            {
                std::unique_lock tl(g_tex_mutex);
                g_moddbs.insert(get(base));
                plugin_ptr->Log("Loaded texture database \"%s\".", base);
                name = base;
            }
            else
            {
                static std::set<std::string> told;
                if (told.insert(base).second) plugin_ptr->Log("No texture database \"%s\"; models from its image use gta3.", base);
                name = "gta3";
            }
        }
        SetCurrentTxd_orig(slot, name);
    }

    bool better(const modloader::file* a, const modloader::file* b);

    void mkdirs(const std::string& dir)   // mkdir -p (MakeSureDirectoryExistA creates only the last level)
    {
        for (size_t i = dir.find('/', 1); i != std::string::npos; i = dir.find('/', i + 1))
            mkdir(dir.substr(0, i).c_str(), 0777);
        mkdir(dir.c_str(), 0777);
    }

    void add_texture(const std::string& name, tex_src src)
    {
        std::string key = lower(name);
        auto it = g_textures.find(key);
        if (it == g_textures.end() || better(src.owner, it->second.owner)) g_textures[key] = std::move(src);
    }

    // PC .txd -> one PNG per texture, converted once per (file, size, time) and cached.
    // shortcut: stale cache folders of changed/removed .txd files are never deleted; prune if disk use matters.
    void install_txd(const modloader::file& f)
    {
        char key[80];
        snprintf(key, sizeof(key), "%08x-%llx-%llx", unsigned(modloader::hash(lower(f.filepath()))),
                 (unsigned long long)f.size, (unsigned long long)f.time);
        std::string rel = std::string("modloader/.data/cache/txd/") + key + "/";
        std::string dir = std::string(plugin_ptr->loader->gamepath) + rel;
        std::string list = dir + "textures.lst";
        std::vector<std::pair<std::string, std::string>> names;     // texture name, png file name

        if (FILE* l = fopen(list.c_str(), "rb"))
        {
            char line[256];
            while (fgets(line, sizeof(line), l))
                if (char* tab = strchr(line, '\t'))
                {
                    *tab = 0; tab[1 + strcspn(tab + 1, "\r\n")] = 0;
                    names.emplace_back(line, tab + 1);
                }
            fclose(l);
        }
        else
        {
            std::vector<uint8_t> data;
            if (FILE* in = fopen(ml_path(f.fullpath().c_str()).c_str(), "rb"))
            {
                data.resize(size_t(f.size));
                data.resize(fread(data.data(), 1, data.size(), in));
                fclose(in);
            }
            mkdirs(dir);
            bool ok = txd::convert(data.data(), data.size(),
                [&](txd::texture& t)
                {
                    std::string fn = t.name;
                    for (auto& c : fn) if (!isalnum((unsigned char)c) && c != '_' && c != '-' && c != '.') c = '_';
                    fn += ".png";
                    if (txd::write_png(dir + fn, t)) names.emplace_back(t.name, fn);
                    else plugin_ptr->Log("Warning: could not write \"%s%s\".", dir.c_str(), fn.c_str());
                },
                [&](const std::string& name, const std::string& why)
                { plugin_ptr->Log("Warning: \"%s\": texture \"%s\" skipped: %s.", f.filedir(), name.c_str(), why.c_str()); });
            if (!ok) plugin_ptr->Log("Warning: \"%s\" is not a texture dictionary.", f.filedir());
            std::string tmp = list + ".tmp";
            if (FILE* l = fopen(tmp.c_str(), "wb"))
            {
                for (auto& [n, fn] : names) fprintf(l, "%s\t%s\n", n.c_str(), fn.c_str());
                if (fclose(l) == 0) rename(tmp.c_str(), list.c_str());
            }
            plugin_ptr->Log("Converted \"%s\": %zu textures.", f.filedir(), names.size());
        }
        for (auto& [n, fn] : names)
            add_texture(n, tex_src{ &f, rel + fn, fn, "\"" + n + "\" from \"" + std::string(f.filedir()) + "\"" });
    }

    // Same acceptance rules as upstream std.stream (GetBehaviour)
    bool accepts(const modloader::file& f)
    {
        const char* ext = f.filext();
        if (!_stricmp(ext, "dff") || !_stricmp(ext, "col") || !_stricmp(ext, "ifp")) return true;
        bool in_img_folder = !_stricmp(GetFileExtension(GetPathComponentBack<char>(f.filedir(), 2)).c_str(), "img");
        if (!_stricmp(ext, "scm")) return fnmatch("main*.scm", f.filename(), FNM_CASEFOLD) != 0;   // main.scm is std.scm's
        if (!_stricmp(ext, "rrr")) { int n; return in_img_folder || sscanf(f.filename(), "carrec%d", &n) == 1; }
        if (!_stricmp(ext, "dat")) return in_img_folder && !fnmatch("nodes*.dat", f.filename(), FNM_CASEFOLD);
        if (!_stricmp(ext, "ipl"))
        {
            char magic[4] = {};
            if (FILE* fp = fopen(f.fullpath().c_str(), "rb")) { fread(magic, 4, 1, fp); fclose(fp); }
            return !memcmp(magic, "bnry", 4);
        }
        return false;
    }

    bool better(const modloader::file* a, const modloader::file* b)   // does a override b?
    {
        return !b || a->parent->priority >= b->parent->priority;
    }

    // Reads the directory of a mod's .img and adds its entries (loose files of the same priority still win)
    void add_img_entries(const modloader::file& f)
    {
        std::string path = f.fullpath();
        FILE* fp = fopen(path.c_str(), "rb");
        if (!fp) return;
        char magic[4]; uint32_t n = 0;
        if (fread(magic, 4, 1, fp) == 1 && !memcmp(magic, "VER2", 4) && fread(&n, 4, 1, fp) == 1)
        {
            for (uint32_t i = 0; i < n; ++i)
            {
                struct { uint32_t off; uint16_t stream, archive; char name[24]; } d;
                if (fread(&d, sizeof(d), 1, fp) != 1) break;
                d.name[23] = 0;
                std::string key = lower(d.name);
                auto it = g_entries.find(key);
                if (it != g_entries.end())
                {
                    auto* o = it->second.file;
                    if (it->second.imgsrc.empty() ? o->parent->priority >= f.parent->priority : !better(&f, o)) continue;
                }
                entry e{ &f, d.off, uint32_t(d.archive ? d.archive : d.stream), path };
                g_entries[key] = e;
            }
        }
        else plugin_ptr->Log("Warning: \"%s\" is not a VER2 IMG, ignored.", f.filedir());
        fclose(fp);
    }

    // One file of an IMG being written: `bytes` from `src` at `offset`
    struct img_item { std::string name, src; uint64_t offset, bytes; };

    // Writes a VER2 IMG of `items` (in that order) to `path`, or keeps the one there when `key` (what it was built
    // from) is unchanged. Returns false on failure.
    bool write_img(const std::string& path, const std::vector<img_item>& items, const std::string& key)
    {
        std::string keypath = path.substr(0, path.size() - 4) + ".key", old;
        if (FILE* k = fopen(keypath.c_str(), "rb"))
        {
            char buf[4096]; size_t r;
            while ((r = fread(buf, 1, sizeof(buf), k)) > 0) old.append(buf, r);
            fclose(k);
        }
        struct stat st;
        if (old == key && stat(path.c_str(), &st) == 0) return true;

        std::string tmp = path + ".tmp";
        FILE* out = fopen(tmp.c_str(), "wb");
        if (!out) { plugin_ptr->Log("Error: cannot write \"%s\".", tmp.c_str()); return false; }

        uint32_t n = (uint32_t)items.size();
        uint32_t sector = uint32_t((8 + 32 * size_t(n) + kSector - 1) / kSector);
        std::vector<char> dirbuf(size_t(sector) * kSector, 0);
        memcpy(dirbuf.data(), "VER2", 4); memcpy(dirbuf.data() + 4, &n, 4);
        for (size_t i = 0; i < items.size(); ++i)   // the directory; sizes in sectors
        {
            uint32_t sectors = uint32_t((items[i].bytes + kSector - 1) / kSector);
            if (sectors > 0xFFFF) { plugin_ptr->Log("Warning: \"%s\" is too big for an IMG entry.", items[i].name.c_str()); sectors = 0; }
            char* d = dirbuf.data() + 8 + 32 * i;
            uint16_t s16 = (uint16_t)sectors, zero = 0;
            memcpy(d, &sector, 4); memcpy(d + 4, &s16, 2); memcpy(d + 6, &zero, 2);
            strncpy(d + 8, items[i].name.c_str(), 23);
            sector += sectors;
        }
        bool ok = fwrite(dirbuf.data(), 1, dirbuf.size(), out) == dirbuf.size();

        std::vector<char> buf;
        for (auto& it : items)
        {
            size_t padded = size_t((it.bytes + kSector - 1) / kSector * kSector);
            if (padded > 0xFFFF * kSector) continue;
            buf.assign(padded, 0);
            if (FILE* in = fopen(it.src.c_str(), "rb"))
            {
                fseek(in, long(it.offset), SEEK_SET);
                if (fread(buf.data(), 1, size_t(it.bytes), in) != it.bytes) plugin_ptr->Log("Warning: short read of \"%s\".", it.name.c_str());
                fclose(in);
            }
            else plugin_ptr->Log("Warning: cannot read \"%s\".", it.name.c_str());
            ok = ok && fwrite(buf.data(), 1, padded, out) == padded;
        }
        ok = (fclose(out) == 0) && ok;
        if (!ok || rename(tmp.c_str(), path.c_str()) != 0)
        {
            plugin_ptr->Log("Error: failed to build \"%s\".", path.c_str());
            remove(tmp.c_str());
            return false;
        }
        if (FILE* k = fopen(keypath.c_str(), "wb")) { fwrite(key.data(), 1, key.size(), k); fclose(k); }
        plugin_ptr->Log("Built \"%s\" with %u entries.", path.c_str(), n);
        return true;
    }

    // A mod's file for an IMG: loose, or an entry of the mod's own .img
    img_item mod_item(const std::string& name, const entry& e)
    {
        if (e.imgsrc.empty()) return { name, e.file->fullpath(), 0, e.file->size };
        return { name, e.imgsrc, uint64_t(e.offset) * kSector, uint64_t(e.size) * kSector };
    }
    std::string mod_key(const std::string& name, const entry& e)
    {
        return name + "|" + (e.imgsrc.empty() ? e.file->fullpath() : e.imgsrc) + "|" + std::to_string(e.file->size)
             + "|" + std::to_string(e.file->time) + "|" + std::to_string(e.offset) + "\n";
    }

    // Builds the stream IMG, or reuses the one from the previous run when no source changed. Returns false on failure.
    bool build_img()
    {
        std::string dir = std::string(plugin_ptr->loader->gamepath) + "modloader/.data/cache/";
        MakeSureDirectoryExistA(dir.c_str());
        g_imgpath = dir + "stream.img";
        std::string key;
        std::vector<img_item> items;
        for (auto& [name, e] : g_entries) { key += mod_key(name, e); items.push_back(mod_item(name, e)); }
        return write_img(g_imgpath, items, key);
    }

    // CJ's clothes are the models of TEXDB\PLAYER.IMG, a game image of its own (CClothesBuilder reads its directory,
    // RequestGeometry streams from its slot). A mod model named like one of them replaces it: the game is given a copy
    // of the image with the mod's file in its place, the directory and the order kept.
    const char kPlayerImg[] = "TEXDB\\PLAYER.IMG";
    std::string g_playerimg;                        // absolute path of the copy, empty: the game's own
    std::once_flag g_player_once;

    void build_player_img()
    {
        const char* stock = ml_original_file(kPlayerImg);
        std::string orig = stock ? stock : "";
        FILE* fp = orig.empty() ? nullptr : fopen(orig.c_str(), "rb");
        if (!fp) { plugin_ptr->Log("Warning: cannot read the game's player.img; clothes from mods are not used."); return; }
        struct stat st; stat(orig.c_str(), &st);
        std::vector<img_item> items;
        std::string key = std::to_string(st.st_size) + "\n";
        int replaced = 0;
        char magic[4]; uint32_t n = 0;
        if (fread(magic, 4, 1, fp) == 1 && !memcmp(magic, "VER2", 4) && fread(&n, 4, 1, fp) == 1)
            for (uint32_t i = 0; i < n; ++i)
            {
                struct { uint32_t off; uint16_t stream, archive; char name[24]; } d;
                if (fread(&d, sizeof(d), 1, fp) != 1) break;
                d.name[23] = 0;
                auto it = g_entries.find(lower(d.name));
                if (it != g_entries.end())
                {
                    items.push_back(mod_item(d.name, it->second));
                    key += mod_key(d.name, it->second);
                    plugin_ptr->Log("Clothes: \"%s\" from \"%s\".", d.name, it->second.file->filedir());
                    ++replaced;
                }
                else items.push_back({ d.name, orig, uint64_t(d.off) * kSector, uint64_t(d.archive ? d.archive : d.stream) * kSector });
            }
        fclose(fp);
        if (!replaced) return;
        std::string path = std::string(plugin_ptr->loader->gamepath) + "modloader/.data/cache/player.img";
        if (write_img(path, items, key)) g_playerimg = path;
    }

    // Does `path` end in `tail`, case and slash direction ignored?
    bool ends_with(const char* path, const char* tail)
    {
        size_t len = strlen(path), n = strlen(tail);
        if (len < n) return false;
        for (size_t i = 0; i < n; ++i)
        {
            char a = path[len - n + i], b = tail[i];
            if ((a == '/' ? '\\' : tolower((unsigned char)a)) != (b == '/' ? '\\' : tolower((unsigned char)b))) return false;
        }
        return true;
    }

    const char* transform(void*, const char* path)
    {
        if (t_png)
        {
            const char* base = strrchr(path, '/'); base = base ? base + 1 : path;
            if (!strcasecmp(base, t_png->filename.c_str())) return t_png->relpath.c_str();   // relative to the game root
        }
        size_t len = strlen(path);
        if (!g_texdbs.empty() && !strncasecmp(path, "texdb/", 6))
        {
            const char* db = path + 6;
            const char* slash = strchr(db, '/');
            auto it = slash ? g_texdbs.find(lower(std::string(db, slash))) : g_texdbs.end();
            if (it != g_texdbs.end()) return texdb_path(it->first, slash + 1);
        }
        if (len > 4 && !strcasecmp(path + len - 4, ".img"))
        {
            std::lock_guard<std::mutex> lock(g_imgs_mutex);
            for (auto* f : g_imgs)
                if (strpbrk(f->filedir(), "/\\") && ends_with(path, f->filedir()))   // in a folder: never one of the game's own
                {
                    if (g_imgs_opened.insert(f).second) plugin_ptr->Log("Game image \"%s\" read from \"%s\".", path, f->filepath());
                    static thread_local std::string p;
                    return (p = f->fullpath()).c_str();
                }
        }
        if (!g_imgpath.empty() && ends_with(path, kImgGamePath)) return g_imgpath.c_str();
        if (ends_with(path, kPlayerImg))
        {
            std::call_once(g_player_once, build_player_img);
            return g_playerimg.empty() ? nullptr : g_playerimg.c_str();
        }
        // COLFILE lines of gta.dat (and readmes) open the .col by path: send them to the mod's file of that name and keep
        // it out of the stream image, as PC's std.stream does (non-streamed resource). LoadLevel opens these on the game
        // thread before CStreaming::Init2 builds the image (prepare_pass), so nothing else reads g_entries meanwhile.
        if (len > 4 && !strcasecmp(path + len - 4, ".col"))
        {
            const char* base = strrchr(path, '/'); base = base ? base + 1 : path;
            std::string key = lower(base);
            auto ns = g_nonstream.find(key);
            if (ns == g_nonstream.end())
            {
                auto it = g_entries.find(key);
                if (it != g_entries.end() && it->second.imgsrc.empty())
                {
                    plugin_ptr->Log("Using non-streamed collision \"%s\".", it->second.file->filedir());
                    ns = g_nonstream.emplace(key, it->second.file).first;
                    g_entries.erase(it);
                }
            }
            if (ns != g_nonstream.end())
            {
                static thread_local std::string p;
                return (p = ns->second->fullpath()).c_str();
            }
        }
        if (g_pedifp && !strcasecmp(path, "anim/ped.ifp"))
        {
            static thread_local std::string p;
            return (p = g_pedifp->fullpath()).c_str();
        }
        return nullptr;
    }

    // CStreaming::Init2 inlines the all-images loop (LoadCdDirectory()), so the per-image call drives everything:
    // slot 0 starts a pass; register our image then and read its directory before the game's first one.
    void prepare_pass()
    {
        g_loaded_mine = false;
        {
            static bool merged;     // once: the image list and the mods don't change until a restart
            std::lock_guard<std::mutex> lock(g_imgs_mutex);
            for (auto* f : g_imgs)
                if (!merged && !g_imgs_opened.count(f)) add_img_entries(*f);
            merged = true;
        }
        if (g_entries.empty() || !build_img()) return;
        // Registered once: the image list is only cleared by CStreaming::InitImageList, at CGame::Init1. The slot comes
        // from AddImageToList and not from reading ms_files, which a limit adjuster may move to a larger table.
        if (g_imgslot >= 0) return;
        if (auto add = ml::sym<int(const char*, bool)>("_ZN10CStreaming14AddImageToListEPKcb"))
            if (int slot = add(kImgGamePath, true); slot > 0) g_imgslot = slot;    // 0 is gta3, and also "full"
        if (g_imgslot < 0) plugin_ptr->Log("Error: no free game image slot for the stream image.");
    }

    void LoadCdDirectory_hook(const char* name, int slot)
    {
        if (slot == 0) prepare_pass();
        if (g_imgslot >= 0 && slot == g_imgslot) return;            // already read first, below
        if (g_imgslot >= 0 && !g_loaded_mine)
        {
            g_loaded_mine = true;
            LoadCdDirectory_orig(kImgGamePath, g_imgslot);
            plugin_ptr->Log("Read stream image directory (game image slot %d).", g_imgslot);
        }
        LoadCdDirectory_orig(name, slot);
    }
}

class StreamPlugin : public modloader::basic_plugin
{
    public:
        const info& GetInfo()
        {
            static const char* extable[] = { "img", "dff", "col", "ipl", "dat", "ifp", "rrr", "scm", "txd", "png", "txt", 0 };
            static const info xinfo      = { "std.stream", get_version_by_date(), "LINK/2012", 52, extable };
            return xinfo;
        }

        bool OnStartup()
        {
            ml_add_open_transform(&transform, nullptr);
            g_tex_layout_ok = check_tex_layout();
            if (!g_tex_layout_ok) Log("Warning: unexpected TextureDatabaseRuntime layout; texture replacement disabled.");
            else if (!ml::hook("_ZN22TextureDatabaseRuntime15LoadFullTextureEj", &LoadFullTexture_hook, &LoadFullTexture_orig)
                  || !ml::hook("_ZN15TextureDatabase14GetPNGFilenameEPcPKc", &GetPNGFilename_hook, &GetPNGFilename_orig)
                  || !ml::hook("_ZN22TextureDatabaseRuntime10GetTextureEPKc", &GetTexture_hook, &GetTexture_orig)
                  || !ml::hook("_Z23RwImageFindRasterFormatP7RwImageiPiS1_S1_S1_", &FindRasterFormat_hook, &FindRasterFormat_orig))
                g_tex_layout_ok = false, Log("Warning: could not hook the texture database; texture replacement disabled.");
            if (!ml::hook("_ZN9CTxdStore13SetCurrentTxdEiPKc", &SetCurrentTxd_hook, &SetCurrentTxd_orig))
                Log("Warning: could not hook CTxdStore::SetCurrentTxd; models in images of their own crash the game.");
            if (!ml::hook("_Z16GetNameAndDamagePKcPcRb", &GetNameAndDamage_hook, &GetNameAndDamage_orig))
                Log("Warning: could not hook GetNameAndDamage; long frame names in models can crash the game.");
            LoadCollisionModelVer3 = ml::sym<void(uint8_t*, uint32_t, void*, const char*)>("_ZN11CFileLoader22LoadCollisionModelVer3EPhjR9CColModelPKc");
            if (!LoadCollisionModelVer3 || !ml::hook("_ZN11CFileLoader18LoadCollisionModelEPhR9CColModelPKc", &LoadCollisionModel_hook, &LoadCollisionModel_orig))
                Log("Warning: could not fix the version-1 collision loader; mods with COLL models can crash the game.");
            return ml::hook("_ZN10CStreaming15LoadCdDirectoryEPKci", &LoadCdDirectory_hook, &LoadCdDirectory_orig);
        }

        bool OnShutdown() { ml_remove_open_transform(&transform, nullptr); return true; }

        int GetBehaviour(modloader::file& f)
        {
            if (f.is_dir()) return MODLOADER_BEHAVIOUR_NO;
            if (is_texdb_path(f.filedir())) { f.behaviour = f.hash; return MODLOADER_BEHAVIOUR_YES; }
            if (f.is_ext("img") || f.is_ext("png") || f.is_ext("txd") || (!_stricmp(f.filename(), "ped.ifp") && !_stricmp(GetPathComponentBack<char>(f.filedir(), 2).c_str(), "anim"))
                || accepts(f))
            {
                f.behaviour = f.hash;
                return MODLOADER_BEHAVIOUR_YES;
            }
            return MODLOADER_BEHAVIOUR_NO;
        }

        bool InstallFile(const modloader::file& f)
        {
            if (plugin_ptr->loader->has_game_started)
            {
                Log("Warning: \"%s\" needs a game restart to take effect.", f.filedir());   // shortcut: no hot reload
            }
            if (is_texdb_path(f.filedir()))
            {
                // texdb/<name>/<name>.txt names a database; its other files are read through transform()
                if (std::string db = texdb_of(f); !db.empty())
                {
                    g_texdbs[db] = std::string(f.filepath(), f.filedir() - f.filepath());
                    Log("Texture database \"%s\" from \"%s\".", db.c_str(), g_texdbs[db].c_str());
                }
                return true;
            }
            if (f.is_ext("img")) { std::lock_guard<std::mutex> lock(g_imgs_mutex); g_imgs.push_back(&f); return true; }
            if (f.is_ext("txd")) { install_txd(f); return true; }
            if (f.is_ext("png"))
            {
                std::string name = f.filename(); name.resize(name.size() - 4);
                add_texture(name, tex_src{ &f, f.filepath(), f.filename(), "\"" + std::string(f.filedir()) + "\"" });
                return true;
            }
            if (!_stricmp(f.filename(), "ped.ifp") && !_stricmp(GetPathComponentBack<char>(f.filedir(), 2).c_str(), "anim"))
            {
                if (better(&f, g_pedifp)) g_pedifp = &f;
                return true;
            }
            std::string key = lower(f.filename());
            if (key.size() > 23) { Log("Warning: \"%s\": name longer than 23 characters, ignored.", f.filedir()); return false; }
            auto it = g_entries.find(key);
            if (it == g_entries.end() || better(&f, it->second.file)) g_entries[key] = entry{ &f };
            return true;
        }

        bool ReinstallFile(const modloader::file& f) { return true; }   // rebuilt from sizes/times at the next start
        bool UninstallFile(const modloader::file& f)
        {
            for (auto it = g_entries.begin(); it != g_entries.end();)
                it = it->second.file == &f ? g_entries.erase(it) : std::next(it);
            for (auto it = g_nonstream.begin(); it != g_nonstream.end();)
                it = it->second == &f ? g_nonstream.erase(it) : std::next(it);
            if (g_pedifp == &f) g_pedifp = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_imgs_mutex);
                g_imgs.erase(std::remove(g_imgs.begin(), g_imgs.end(), &f), g_imgs.end());
                g_imgs_opened.erase(&f);
            }
            if (std::string db = texdb_of(f); !db.empty()) g_texdbs.erase(db);
            for (auto it = g_textures.begin(); it != g_textures.end();)
                it = it->second.owner == &f ? g_textures.erase(it) : std::next(it);
            return true;
        }
} stream_plugin;

REGISTER_ML_PLUGIN(::stream_plugin);
