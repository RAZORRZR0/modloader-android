// std.bank for GTA SA Android 2.11: sound effect and stream (radio, cutscene, ...) replacement.
// Covers what upstream's std.bank and std.tracks do on PC, for the Android audio layout:
//   audio/sfx/<pak>.osw, audio/streams/<archive>.osw = stored ZIP of Bank_NNN/sound_NNN.mp3 / Track_NNN.mp3,
//   indexed by <name>.osw.idx and read through ZIPFile (Find -> Open / ReadExisting) or, for streams,
//   ZIPFile::Find -> CAEDataStream(id, file, offset, length).
// Mod files (upstream's naming, plus .mp3 since that's Android's format):
//   <pak>/Bank_NNN/sound_NNN.wav|mp3   sound effect   (Bank_NNN/sound_NNN.* alone means GENRL, as upstream)
//   <archive>/Track_NNN.mp3            stream track   (archive = AA, ADVERTS, AMBIENCE, BEATS, CH, ... TK)
//   <pak>.osw + <pak>.osw.idx          whole Android archive (redirected as is)
// A replaced entry gets a synthetic ZipEntry whose offset has the top bit set (archives are < 2 GiB); Open,
// ReadExisting and CAEDataStream then read the mod file instead, opened through NvFOpen by an alias name.
// The game asks ".mp3" first, then ".wav", so a .wav replacement answers "not found" to ".mp3".
#include <stdinc.hpp>
#include <ml_hook.hpp>
#include <ml_android.h>
#include <map>
#include <string>
#include <vector>
using namespace modloader;

namespace
{
    const char* const kPaks[]    = { "feet", "genrl", "pain_a", "script", "spc_ea", "spc_fa", "spc_ga", "spc_na", "spc_pa" };
    const char* const kStreams[] = { "aa", "adverts", "ambience", "beats", "ch", "co", "cr", "cutscene", "ds", "hc",
                                     "mh", "mr", "nj", "re", "rg", "tk" };
    const uint32_t kMine = 0x80000000;

    struct source { const modloader::file* file; std::string ext; };   // ext: "mp3" or "wav"
    std::vector<source> g_sources;                          // index = synthetic entry id
    std::map<std::string, size_t> g_entries;                // "<archive>|<bank_001/sound_001 or track_001>" -> id
    std::map<std::string, const modloader::file*> g_whole;  // "<name>.osw" / "<name>.osw.idx" -> file
    bool g_layout_ok;

    std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
    bool in(const char* const* t, size_t n, const std::string& s) { for (size_t i = 0; i < n; ++i) if (s == t[i]) return true; return false; }

    // Last `n` path components of a mod file, lowercase, '/'-separated
    std::vector<std::string> tail(const modloader::file& f, size_t n)
    {
        std::string p = lower(f.filedir());
        for (auto& c : p) if (c == '\\') c = '/';
        std::vector<std::string> parts;
        for (size_t i = 0, j; i <= p.size(); i = j + 1)
        {
            j = p.find('/', i); if (j == std::string::npos) j = p.size();
            if (j > i) parts.push_back(p.substr(i, j - i));
        }
        if (parts.size() > n) parts.erase(parts.begin(), parts.end() - n);
        return parts;
    }

    // "" if a mono 16-bit PCM wave (what SA's sound banks hold, as upstream checks), else why not
    std::string check_wav(const modloader::file& f)
    {
        FILE* fp = fopen(ml_path(f.fullpath().c_str()).c_str(), "rb");
        if (!fp) return "cannot be read";
        uint8_t h[12]; std::string why = "not a WAVE file";
        if (fread(h, 1, 12, fp) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4))
        {
            uint8_t c[8];
            while (fread(c, 1, 8, fp) == 8)
            {
                uint32_t len = c[4] | c[5] << 8 | c[6] << 16 | uint32_t(c[7]) << 24;
                if (!memcmp(c, "fmt ", 4))
                {
                    uint8_t fmt[16] = {};
                    fread(fmt, 1, 16, fp);
                    int format = fmt[0] | fmt[1] << 8, channels = fmt[2] | fmt[3] << 8, bits = fmt[14] | fmt[15] << 8;
                    why = (format == 1 && channels == 1 && bits == 16) ? "" : "must be mono 16-bit PCM";
                    break;
                }
                fseek(fp, long(len + (len & 1)), SEEK_CUR);
            }
        }
        fclose(fp);
        return why;
    }

    // ZipEntry is { u32 offset; u32 size } (ZIPFile::Open/ReadExisting read it so); Find returns it by value + found flag
    struct ZipEntry  { uint32_t offset, size; };
    struct FindResult { uint64_t entry; uint64_t found; };

    FindResult (*Find_orig)(void*, std::string*);
    void* (*Open_orig)(void*, const ZipEntry*, int, uint32_t*);
    int   (*ReadExisting_orig)(void*, void*, const ZipEntry*, void*, uint32_t);
    void  (*DataStream_orig)(void*, int, char*, int, int, bool);
    int   (*OS_FileOpen)(int, void**, const char*, int);
    int   (*OS_FileRead)(void*, void*, int);
    void  (*OS_FileClose)(void*);

    // Alias the game opens for entry `id`; transform() maps it to the mod file. Short: it is also written over the
    // stream's own filename buffer (an .osw path, always longer).
    std::string alias(uint32_t id) { return "mla_" + std::to_string(id); }

    const char* transform(void*, const char* path)
    {
        const char* base = strrchr(path, '/'); base = base ? base + 1 : path;
        if (!strncasecmp(base, "mla_", 4))
        {
            char* end; unsigned long id = strtoul(base + 4, &end, 10);
            if (end != base + 4 && !*end && id < g_sources.size()) return g_sources[id].file->filepath();
        }
        if (!g_whole.empty())
        {
            auto it = g_whole.find(lower(base));
            if (it != g_whole.end()) return it->second->filepath();
        }
        return nullptr;
    }

    // ZIPFile keeps its archive path in a std::string at +0x30 (ZIPFile::Open opens it)
    std::string archive_of(void* zip)
    {
        const std::string& path = *(const std::string*)((char*)zip + 0x30);
        std::string name = lower(path);
        if (auto s = name.find_last_of("/\\"); s != std::string::npos) name.erase(0, s + 1);
        if (auto d = name.find('.'); d != std::string::npos) name.resize(d);
        return name;
    }

    FindResult Find_hook(void* zip, std::string* name)
    {
        if (g_layout_ok && !g_entries.empty() && name)
        {
            std::string n = lower(*name), ext;
            if (auto d = n.rfind('.'); d != std::string::npos) { ext = n.substr(d + 1); n.resize(d); }
            auto it = g_entries.find(archive_of(zip) + "|" + n);
            if (it != g_entries.end())
            {
                const source& s = g_sources[it->second];
                if (s.ext != ext) return { 0, 0 };          // the game will ask again with the other extension
                ZipEntry e{ kMine | uint32_t(it->second), uint32_t(s.file->size) };
                FindResult r{ 0, 1 };
                memcpy(&r.entry, &e, sizeof(e));
                return r;
            }
        }
        return Find_orig(zip, name);
    }

    void* Open_hook(void* zip, const ZipEntry* e, int access, uint32_t* size)
    {
        if (e && (e->offset & kMine))
        {
            void* h = nullptr;
            if (OS_FileOpen(0, &h, alias(e->offset & ~kMine).c_str(), access) != 0) h = nullptr;
            if (size) *size = e->size;
            return h;
        }
        return Open_orig(zip, e, access, size);
    }

    int ReadExisting_hook(void* zip, void* handle, const ZipEntry* e, void* buf, uint32_t n)
    {
        if (e && (e->offset & kMine))
        {
            void* h = nullptr;
            if (OS_FileOpen(0, &h, alias(e->offset & ~kMine).c_str(), 0) != 0 || !h) return -1;
            int r = OS_FileRead(h, buf, int(e->size));
            OS_FileClose(h);
            return r;
        }
        return ReadExisting_orig(zip, handle, e, buf, n);
    }

    void DataStream_hook(void* self, int track, char* file, int start, int length, bool flag)
    {
        if (file && (uint32_t(start) & kMine))
        {
            std::string a = alias(uint32_t(start) & ~kMine);
            if (a.size() <= strlen(file)) strcpy(file, a.c_str());   // the stream owns (delete[]s) this buffer
            start = 0;
        }
        DataStream_orig(self, track, file, start, length, flag);
    }

    // Checks the ZIPFile layout this relies on: ZIPFile::Open starts with `add x24, x0, #0x31` (its path string)
    bool check_layout()
    {
        auto* code = ml::sym<uint32_t>("_ZN7ZIPFile4OpenERK8ZipEntry16OSFileAccessTypePj");
        for (int i = 0; code && i < 16; ++i) if (code[i] == 0x9100C418) return true;
        return false;
    }
}

class BankPlugin : public modloader::basic_plugin
{
    public:
        const info& GetInfo()
        {
            static const char* extable[] = { "", "wav", "mp3", "osw", "idx", 0 };
            static const info xinfo      = { "std.bank", get_version_by_date(), "LINK/2012", -1, extable };
            return xinfo;
        }

        bool OnStartup()
        {
            OS_FileOpen  = ml::sym<int(int, void**, const char*, int)>("_Z11OS_FileOpen14OSFileDataAreaPPvPKc16OSFileAccessType");
            OS_FileRead  = ml::sym<int(void*, void*, int)>("_Z11OS_FileReadPvS_i");
            OS_FileClose = ml::sym<void(void*)>("_Z12OS_FileClosePv");
            g_layout_ok = check_layout() && OS_FileOpen && OS_FileRead && OS_FileClose
                && ml::hook("_ZN7ZIPFile4FindENSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE", &Find_hook, &Find_orig)
                && ml::hook("_ZN7ZIPFile4OpenERK8ZipEntry16OSFileAccessTypePj", &Open_hook, &Open_orig)
                && ml::hook("_ZN7ZIPFile12ReadExistingEPvRK8ZipEntryS0_j", &ReadExisting_hook, &ReadExisting_orig)
                && ml::hook("_ZN13CAEDataStreamC1EiPciib", &DataStream_hook, &DataStream_orig);
            if (!g_layout_ok) Log("Warning: unexpected audio code layout; per-sound replacement disabled.");
            ml_add_open_transform(&transform, nullptr);
            return true;
        }
        bool OnShutdown() { ml_remove_open_transform(&transform, nullptr); return true; }

        int GetBehaviour(modloader::file& f)
        {
            if (f.is_dir()) return MODLOADER_BEHAVIOUR_NO;
            std::string name = lower(f.filename());
            bool claim = false;
            if (f.is_ext(""))                                              // PC archives: told they don't fit
                claim = in(kPaks, std::size(kPaks), name) || in(kStreams, std::size(kStreams), name);
            else if (f.is_ext("osw") || (f.is_ext("idx") && name.size() > 8 && !name.compare(name.size() - 8, 8, ".osw.idx")))
            {
                std::string base = name.substr(0, name.find('.'));
                claim = in(kPaks, std::size(kPaks), base) || in(kStreams, std::size(kStreams), base);
            }
            else if (f.is_ext("wav") || f.is_ext("mp3"))
            {
                unsigned a, b;
                auto t = tail(f, 3);
                claim = (t.size() >= 2 && sscanf(t[t.size() - 2].c_str(), "bank_%u", &a) == 1 && sscanf(t.back().c_str(), "sound_%u", &b) == 1)
                     || (t.size() >= 2 && in(kStreams, std::size(kStreams), t[t.size() - 2]) && sscanf(t.back().c_str(), "track_%u", &a) == 1);
            }
            if (!claim) return MODLOADER_BEHAVIOUR_NO;
            f.behaviour = f.hash;
            return MODLOADER_BEHAVIOUR_YES;
        }

        bool InstallFile(const modloader::file& f)
        {
            if (plugin_ptr->loader->has_game_started)
                Log("Warning: \"%s\" needs a game restart to take effect.", f.filedir());
            std::string name = lower(f.filename());
            if (f.is_ext(""))
            {
                Log("Warning: \"%s\" is a PC audio archive; Android uses .osw archives. Use per-sound files "
                    "(BANK_NNN/SOUND_NNN.wav) or an Android .osw + .osw.idx pair instead.", f.filedir());
                return false;
            }
            if (f.is_ext("osw") || f.is_ext("idx"))
            {
                auto& cur = g_whole[name];
                if (!cur || f.parent->priority >= cur->parent->priority) cur = &f;
                return true;
            }

            unsigned bank, sound, track;
            auto t = tail(f, 3);
            std::string key, ext = lower(f.filext());
            if (sscanf(t.back().c_str(), "track_%u", &track) == 1)
            {
                if (ext != "mp3") { Log("Warning: \"%s\": stream tracks must be .mp3.", f.filedir()); return false; }
                char buf[32]; snprintf(buf, sizeof(buf), "track_%03u", track);
                key = t[t.size() - 2] + "|" + buf;
            }
            else
            {
                sscanf(t[t.size() - 2].c_str(), "bank_%u", &bank); sscanf(t.back().c_str(), "sound_%u", &sound);
                std::string pak = (t.size() == 3 && in(kPaks, std::size(kPaks), t[0])) ? t[0] : "genrl";
                if (ext == "wav")
                    if (auto why = check_wav(f); !why.empty()) { Log("Warning: \"%s\" %s; ignored.", f.filedir(), why.c_str()); return false; }
                char buf[48]; snprintf(buf, sizeof(buf), "bank_%03u/sound_%03u", bank, sound);
                key = pak + "|" + buf;
            }
            if (f.size >= kMine) { Log("Warning: \"%s\" is too big.", f.filedir()); return false; }

            auto it = g_entries.find(key);
            if (it != g_entries.end() && g_sources[it->second].file->parent->priority > f.parent->priority) return true;
            g_sources.push_back({ &f, ext });
            g_entries[key] = g_sources.size() - 1;
            return true;
        }

        bool ReinstallFile(const modloader::file&) { return true; }   // read from disk on each play
        bool UninstallFile(const modloader::file& f)
        {
            for (auto it = g_entries.begin(); it != g_entries.end();)
                it = g_sources[it->second].file == &f ? g_entries.erase(it) : std::next(it);
            for (auto it = g_whole.begin(); it != g_whole.end();)
                it = it->second == &f ? g_whole.erase(it) : std::next(it);
            return true;
        }
} bank_plugin;

REGISTER_ML_PLUGIN(::bank_plugin);
