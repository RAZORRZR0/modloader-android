/*
 * Standard Text Loader Plugin for Mod Loader
 * Copyright (C) 2013-2014  LINK/2012 <dma_2012@hotmail.com>
 * Licensed under the MIT License, see LICENSE at top level directory.
 * 
 *  std.text -- Standard GTA Text Loader Plugin for Mod Loader
 *
 */
#include <stdinc.hpp>
#include <modloader/gta3/fxt.hpp>
using namespace modloader;

#ifdef __ANDROID__
#include <cstdio>
#include <cstring>
#include <vector>
/*
 *  ParseGXT (Android)
 *      Adds every text of a San Andreas .gxt to the fxt manager under `table`, by the hash the file stores for its key.
 *      PC files have 8-bit characters, the game's 16-bit ones (header 04 00 08 00 / 04 00 10 00); both are read, so a
 *      mod's file adds and replaces single texts instead of replacing the game's whole language file.
 *      Returns the number of texts, or -1 if it isn't such a file.
 */
static int ParseGXT(modloader::fxt_manager& fxt, const char* path, uint32_t table)
{
    std::vector<uint8_t> d;
    if(FILE* f = fopen(path, "rb"))
    {
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        d.resize(n > 0? size_t(n) : 0);
        d.resize(fread(d.data(), 1, d.size(), f));
        fclose(f);
    }
    auto u32 = [&](size_t at) { uint32_t v = 0; if(at + 4 <= d.size()) memcpy(&v, &d[at], 4); return v; };
    auto tag = [&](size_t at, const char* t) { return at + 4 <= d.size() && !memcmp(&d[at], t, 4); };
    if(d.size() < 12 || !tag(4, "TABL")) return -1;
    const unsigned bits = d[2] | d[3] << 8;
    if(bits != 8 && bits != 16) return -1;

    int count = 0;
    const size_t tables = u32(8) / 12;
    for(size_t t = 0; t < tables; ++t)
    {
        size_t at = u32(12 + 12 * t + 8);
        if(t > 0) at += 8;                              // a mission table repeats its name before TKEY
        if(!tag(at, "TKEY")) return count? count : -1;
        const size_t keys = at + 8, nkeys = u32(at + 4) / 8, dat = keys + 8 * nkeys;
        if(!tag(dat, "TDAT")) return count? count : -1;
        const size_t text = dat + 8, end = std::min(d.size(), text + u32(dat + 4));
        for(size_t k = 0; k < nkeys; ++k)
        {
            std::vector<char> value;                    // 16-bit, two extra nulls as fxt_manager's texts
            for(size_t i = text + u32(keys + 8 * k); i + bits / 8 <= end; i += bits / 8)
            {
                const uint16_t c = bits == 8? d[i] : uint16_t(d[i] | d[i + 1] << 8);
                if(!c) break;
                value.push_back(char(c & 0xFF)); value.push_back(char(c >> 8));
            }
            value.insert(value.end(), 4, '\0');
            fxt.add_keyed(u32(keys + 8 * k + 4), std::move(value), table);
            ++count;
        }
    }
    return count;
}

/*
 *  Only a mod's .gxt named like the language file the game reads (american.gxt, french.gxt ...) is used. The game opens
 *  that file when it loads its texts: then the right mod files are read again.
 */
#include <ml_android.h>
#include <mutex>
static std::mutex gxt_mutex;
static std::map<uint32_t, const modloader::file*> gxt_files;    // every mod .gxt, by file hash
static std::string gxt_language;                                // lowercase name of the game's .gxt, once it opened one
static modloader::fxt_manager* gxt_fxt;

static void ApplyGXT(const modloader::file& file)               // with gxt_mutex held
{
    gxt_fxt->remove_table(file.hash);
    if(gxt_language.empty() || strcasecmp(file.filename(), gxt_language.c_str())) return;
    int n = ParseGXT(*gxt_fxt, file.fullpath().c_str(), file.hash);
    if(n >= 0) plugin_ptr->Log("Texts from \"%s\": %d", file.filepath(), n);
    else plugin_ptr->Log("Failed to read GXT file \"%s\"", file.filepath());
}

static const char* WatchLanguage(void*, const char* path)
{
    size_t len = strlen(path);
    if(len > 4 && !strcasecmp(path + len - 4, ".gxt"))
    {
        const char* base = strrchr(path, '/'); const char* b2 = strrchr(path, '\\');
        base = std::max(base, b2); base = base? base + 1 : path;
        std::lock_guard<std::mutex> lock(gxt_mutex);
        if(strcasecmp(base, gxt_language.c_str()))
        {
            gxt_language = base;
            for(auto& f : gxt_files) ApplyGXT(*f.second);
        }
    }
    return nullptr;
}
#endif

static const uint64_t hash_mask   = 0x00000000FFFFFFFF;     // Mask for the hash on the behaviour
static const uint64_t is_fxt_mask = 0x0000000100000000;     // Mask for is_fxt on the behaviour

/*
 *  The plugin object
 */
class TextPlugin : public modloader::basic_plugin
{
    private:
        std::map<uint32_t, const modloader::file*> gxt; // GXT Files Map<hash, file>
        modloader::fxt_manager fxt;                     // FXT Files Manager

        LoadFileDetour<0x6A0228> gxt_d1_gta3;           // CText::Load detour for GTA III
        OpenFileDetour<0x6A0228> gxt_d1;                // CText::Load detour
        OpenFileDetour<0x69FD5A> gxt_d2;                // CText::LoadMissionText detour

        void ReloadGXT();                               // Reload current language file

    public:
         // Standard plugin methods
        const info& GetInfo();
        bool OnStartup();
        bool OnShutdown();
        int GetBehaviour(modloader::file&);
        bool InstallFile(const modloader::file&);
        bool ReinstallFile(const modloader::file&);
        bool UninstallFile(const modloader::file&);

} text_plugin;

REGISTER_ML_PLUGIN(::text_plugin);

/*
 *  TextPlugin::GetInfo
 *      Returns information about this plugin 
 */
const TextPlugin::info& TextPlugin::GetInfo()
{
    static const char* extable[] = { "gxt", "fxt", 0 };
    static const info xinfo      = { "std.text", get_version_by_date(), "LINK/2012", -1, extable };
    return xinfo;
}

/*
 *  TextPlugin::OnStartup
 *      Startups the plugin
 */
bool TextPlugin::OnStartup()
{
    if(gvm.IsIII() || gvm.IsVC() || gvm.IsSA())
    {
        this->fxt.make_samp_compatible();

        // Returns the overriden gxt file path (relative to gamedir)
        auto transformer = [this](std::string filename)
        {
            auto it = gxt.find(modloader::hash(filename, ::tolower));
            return std::string(it != gxt.end()? it->second->filepath() : "");
        };
        
#ifdef __ANDROID__
        (void)transformer;  // .gxt texts are merged by key (ParseGXT), not swapped as whole files
        gxt_fxt = &this->fxt;
        ml_add_open_transform(&WatchLanguage, nullptr);
#else
        // Patch the game with detours
        if(gvm.IsIII())
        {
            gxt_d1_gta3.make_call();
            gxt_d1_gta3.OnTransform(transformer);
        }
        else
        {
            gxt_d1.make_call();
            gxt_d1.OnTransform(transformer);
            gxt_d2.make_call();
            gxt_d2.OnTransform(transformer);
        }
#endif
        return true;
    }
    return false;
}

/*
 *  TextPlugin::OnShutdown
 *      Shutdowns the plugin
 */
bool TextPlugin::OnShutdown()
{
#ifdef __ANDROID__
    ml_remove_open_transform(&WatchLanguage, nullptr);
#endif
    return true;
}


/*
 *  TextPlugin::GetBehaviour
 *      Gets the relationship between this plugin and the file
 */
int TextPlugin::GetBehaviour(modloader::file& file)
{
    if(!file.is_dir())
    {
        if(file.is_ext("fxt"))
        {
            file.behaviour = file.hash | is_fxt_mask;
            return MODLOADER_BEHAVIOUR_YES;
        }
        else if(file.is_ext("gxt"))
        {
            file.behaviour = file.hash;
            return MODLOADER_BEHAVIOUR_YES;
        }
    }
    return MODLOADER_BEHAVIOUR_NO;
}


/*
 *  TextPlugin::InstallFile
 *      Installs a file using this plugin
 */
bool TextPlugin::InstallFile(const modloader::file& file)
{
    if(file.behaviour & is_fxt_mask)    // Is FXT
    {
        auto table = (uint32_t)(file.behaviour & hash_mask);

        // Remove the previous table related to this FXT then load it again
        this->fxt.remove_table(table);
        if(ParseFXT(this->fxt, file.fullpath().c_str(), table))
            return true;

        Log("Failed to inject FXT file \"%s\"", file.filepath());
    }
    else // Is GXT
    {
#ifdef __ANDROID__
        std::lock_guard<std::mutex> lock(gxt_mutex);
        gxt_files[file.hash] = &file;
        ApplyGXT(file);
        return true;
#endif
        this->gxt[file.hash] = &file;
        this->ReloadGXT();
        return true;
    }
    return false;
}

/*
 *  TextPlugin::ReinstallFile
 *      Reinstall a file previosly installed that has been updated
 */
bool TextPlugin::ReinstallFile(const modloader::file& file)
{
    return InstallFile(file);
}

/*
 *  TextPlugin::UninstallFile
 *      Uninstall a previosly installed file
 */
bool TextPlugin::UninstallFile(const modloader::file& file)
{
    if(file.behaviour & is_fxt_mask)
    {
        // Simply remove it from the fxt manager table
        this->fxt.remove_table(file.hash);
        return true;
    }
    else
    {
#ifdef __ANDROID__
        std::lock_guard<std::mutex> lock(gxt_mutex);
        gxt_files.erase(file.hash);
        this->fxt.remove_table(file.hash);
        return true;
#endif
        //  Erase from our gxt map and reload the current gxt
        this->gxt.erase(file.hash);
        this->ReloadGXT();
        return true;
    }
    return false;
}

/*
 *  TextPlugin::ReloadGXT
 *      Reloads the current GXT file
 */
void TextPlugin::ReloadGXT()
{
    if(loader->has_game_started)    // Only if game has started up...
    {
#ifdef __ANDROID__
        // android: CText::Load(TheText, 0) re-reads the current language's GXT through NvFOpen
        static auto Load = ml::sym<void(void*, unsigned char)>("_ZN5CText4LoadEh");
        if(void* text = ml::sym<void>("TheText")) Load(text, 0);
#else

        injector::scoped_nop<10> nop_check;
        nop_check.make_nop(0x57326E, gvm.IsIII()? 2 : 6);                       // NOP some menu field check that avoids reloading of text
        void* menumgr = lazy_pointer<0xBA6748>().get();                         // FrontEndManager
        if(gvm.IsSA())
            injector::thiscall<void(void*, bool)>::call<0x573260>(menumgr, false);  // CMenuManager::InitialiseChangedLanguageSettings
        else
            injector::thiscall<void(void*)>::call<0x573260>(menumgr);  // CMenuManager::InitialiseChangedLanguageSettings (?)
#endif
    }
}
