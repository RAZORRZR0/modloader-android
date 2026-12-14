// libAML.so: an AML (AndroidModLoader) host, so AML mods dropped in a mod folder run under Mod Loader.
// An AML mod's static constructor does dlopen("libAML.so") + GetInterface("AMLInterface") and keeps the IAML*;
// with no AML present that pointer is null and the mod crashes at its first call. std.asi loads this library
// before any mod, then reports each AML mod (aml_mod_loaded) and the end of a load batch (aml_mods_ready).
// The interface is AML 1.4.1's (third_party/aml/iaml.h, unchanged, so the vtable layout matches).
// "libGTASA.so" (the name every AML mod for SA asks for) is mapped to 2.11's libGame.so.
#define GetInterface mod_side_GetInterface   // interface.h's inline for mods; ours is the exported one below
#include "iaml.h"
#undef GetInterface
#include "icfg.h"
#include <shadowhook.h>
#include <xdl.h>
#include <android/api-level.h>
#include <android/log.h>
#include <dirent.h>
#include <elf.h>
#include <cerrno>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#define EXPORT extern "C" __attribute__((visibility("default")))
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "AML", __VA_ARGS__)

namespace
{
    // ModInfo's fields (amlmod.h): guid[48], name[48], version[24], author[48]
    struct ModInfoRaw { char guid[48], name[48], version[24], author[48]; };

    struct Mod { void* handle; ModInfoRaw* info; std::string where; bool loaded; };
    std::vector<Mod> g_mods;
    std::map<std::string, void*> g_interfaces;
    std::set<void*> g_xdl;              // handles from GetLibHandle (xdl, so local .symtab symbols resolve too)
    std::map<uintptr_t, size_t> g_allocs;

    std::string g_pkg, g_dataRoot, g_files, g_cfgDir, g_libDir, g_apk;

    const char* lib_name(const char* n)
    {
        if (!n) return n;
        const char* b = strrchr(n, '/'); b = b ? b + 1 : n;
        return !strcmp(b, "libGTASA.so") || !strcmp(b, "libGTASA") ? "libGame.so" : n;
    }

    // Base and loaded size of a library by file name
    bool find_lib(const char* name, uintptr_t* base, size_t* len)
    {
        struct Q { const char* n; uintptr_t base; size_t len; } q{ lib_name(name), 0, 0 };
        dl_iterate_phdr([](dl_phdr_info* i, size_t, void* d) {
            auto q = (Q*)d;
            if (!i->dlpi_name) return 0;
            const char* b = strrchr(i->dlpi_name, '/'); b = b ? b + 1 : i->dlpi_name;
            if (strcmp(b, q->n) && strcmp(i->dlpi_name, q->n)) return 0;
            q->base = i->dlpi_addr;
            for (int k = 0; k < i->dlpi_phnum; ++k)
                if (i->dlpi_phdr[k].p_type == PT_LOAD)
                    q->len = std::max(q->len, size_t(i->dlpi_phdr[k].p_vaddr + i->dlpi_phdr[k].p_memsz));
            return 1;
        }, &q);
        if (base) *base = q.base;
        if (len) *len = q.len;
        return q.base != 0;
    }

    void flush(uintptr_t a, size_t n) { __builtin___clear_cache((char*)a, (char*)a + n); }

    int unprot(uintptr_t a, size_t n)
    {
        uintptr_t p = a & ~uintptr_t(PAGE_SIZE - 1);
        return mprotect((void*)p, ((a + n + PAGE_SIZE - 1) & ~uintptr_t(PAGE_SIZE - 1)) - p, PROT_READ | PROT_WRITE | PROT_EXEC);
    }

    void write(uintptr_t dst, const void* src, size_t n) { unprot(dst, n); memcpy((void*)dst, src, n); flush(dst, n); }
    void write32(uintptr_t dst, uint32_t v) { write(dst, &v, 4); }

    bool in_b_range(uintptr_t from, uintptr_t to) { intptr_t d = intptr_t(to - from); return d >= -(1 << 27) && d < (1 << 27); }

    // "AA BB ? CC" / "??" wildcards
    std::vector<int> parse_pattern(const char* p)
    {
        std::vector<int> out;
        while (*p)
        {
            if (*p == ' ') { ++p; continue; }
            if (*p == '?') { out.push_back(-1); while (*p == '?') ++p; continue; }
            char* e; long v = strtol(p, &e, 16);
            if (e == p) break;
            out.push_back(int(v & 0xff)); p = e;
        }
        return out;
    }

    bool match(const uint8_t* m, const std::vector<int>& pat)
    {
        for (size_t i = 0; i < pat.size(); ++i) if (pat[i] >= 0 && m[i] != pat[i]) return false;
        return true;
    }

    void scan(const std::vector<int>& pat, uintptr_t start, size_t len, std::vector<uintptr_t>* all, uintptr_t* first)
    {
        if (pat.empty() || len < pat.size()) return;
        for (uintptr_t a = start; a + pat.size() <= start + len; ++a)
            if (match((const uint8_t*)a, pat)) { if (first) { *first = a; return; } all->push_back(a); }
    }

    // Readable PT_LOAD segments of a library only: the gaps between them are not mapped
    uintptr_t scan_lib(const char* pattern, const char* lib)
    {
        struct Q { const char* n; std::vector<int> pat; uintptr_t hit; } q{ lib_name(lib), parse_pattern(pattern), 0 };
        dl_iterate_phdr([](dl_phdr_info* i, size_t, void* d) {
            auto q = (Q*)d;
            if (!i->dlpi_name) return 0;
            const char* b = strrchr(i->dlpi_name, '/'); b = b ? b + 1 : i->dlpi_name;
            if (strcmp(b, q->n)) return 0;
            for (int k = 0; k < i->dlpi_phnum && !q->hit; ++k)
            {
                auto& ph = i->dlpi_phdr[k];
                if (ph.p_type == PT_LOAD && (ph.p_flags & PF_R)) scan(q->pat, i->dlpi_addr + ph.p_vaddr, ph.p_filesz, nullptr, &q->hit);
            }
            return 1;
        }, &q);
        return q.hit;
    }

    int cmp_version(const char* a, const char* b)
    {
        unsigned x[4]{}, y[4]{};
        sscanf(a, "%u.%u.%u.%u", &x[0], &x[1], &x[2], &x[3]);
        sscanf(b, "%u.%u.%u.%u", &y[0], &y[1], &y[2], &y[3]);
        for (int i = 0; i < 4; ++i) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
        return 0;
    }

    Mod* find_mod(const char* guid)
    {
        for (auto& m : g_mods) if (!strcasecmp(m.info->guid, guid)) return &m;
        return nullptr;
    }

    JavaVM* java_vm()
    {
        static JavaVM* vm = [] {
            using Fn = jint (*)(JavaVM**, jsize, jsize*);
            auto fn = (Fn)dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs");
            JavaVM* v = nullptr; jsize n = 0;
            if (fn) fn(&v, 1, &n);
            return n ? v : nullptr;
        }();
        return vm;
    }

    void init_paths()
    {
        char buf[256] = {};
        FILE* f = fopen("/proc/self/cmdline", "rb");
        if (f) { fread(buf, 1, sizeof(buf) - 1, f); fclose(f); }
        g_pkg = buf;
        if (auto c = g_pkg.find(':'); c != std::string::npos) g_pkg.resize(c);
        g_dataRoot = "/storage/emulated/0/Android/data/" + g_pkg;
        g_files = "/data/data/" + g_pkg + "/files";
        g_cfgDir = g_dataRoot + "/files/configs/";
        Dl_info di{}; uintptr_t base = 0;
        if (find_lib("libGame.so", &base, nullptr) && dladdr((void*)base, &di) && di.dli_fname)
        {
            g_libDir = di.dli_fname;
            g_libDir.resize(g_libDir.rfind('/') + 1);                       // .../lib/arm64/
            g_apk = g_libDir.substr(0, g_libDir.rfind("/lib/") + 1) + "base.apk";
        }
    }

    bool mkdirs(const char* path)
    {
        std::string p(path);
        for (size_t i = 1; i <= p.size(); ++i)
            if (i == p.size() || p[i] == '/') { std::string s = p.substr(0, i); mkdir(s.c_str(), 0775); }
        struct stat st{};
        return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    }

    bool rmdir_r(const std::string& path)
    {
        if (DIR* d = opendir(path.c_str()))
        {
            while (dirent* e = readdir(d))
            {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                std::string c = path + "/" + e->d_name;
                if (e->d_type == DT_DIR) rmdir_r(c); else unlink(c.c_str());
            }
            closedir(d);
        }
        return rmdir(path.c_str()) == 0;
    }

    uint32_t murmur3(const void* key, size_t len)
    {
        const uint8_t* d = (const uint8_t*)key; uint32_t h = 0, k;
        size_t i = 0;
        for (; i + 4 <= len; i += 4)
        {
            memcpy(&k, d + i, 4); k *= 0xcc9e2d51; k = (k << 15) | (k >> 17); k *= 0x1b873593;
            h ^= k; h = (h << 13) | (h >> 19); h = h * 5 + 0xe6546b64;
        }
        k = 0;
        switch (len & 3) { case 3: k ^= d[i + 2] << 16; [[fallthrough]]; case 2: k ^= d[i + 1] << 8; [[fallthrough]];
                           case 1: k ^= d[i]; k *= 0xcc9e2d51; k = (k << 15) | (k >> 17); k *= 0x1b873593; h ^= k; }
        h ^= uint32_t(len); h ^= h >> 16; h *= 0x85ebca6b; h ^= h >> 13; h *= 0xc2b2ae35; h ^= h >> 16;
        return h;
    }

    // ---- AMLConfig: one ini per Config, kept in the mod's own folder (std.asi sets ML_PLUGIN_DIR while loading it) ----
    struct Ini
    {
        std::string path;
        std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> sections;
        std::vector<std::pair<std::string, std::string>>* section(const char* s, bool add)
        {
            for (auto& x : sections) if (!strcasecmp(x.first.c_str(), s)) return &x.second;
            if (!add) return nullptr;
            sections.push_back({ s, {} });
            return &sections.back().second;
        }
        std::string* key(const char* s, const char* k, bool add)
        {
            auto sec = section(s, add);
            if (!sec) return nullptr;
            for (auto& x : *sec) if (!strcasecmp(x.first.c_str(), k)) return &x.second;
            if (!add) return nullptr;
            sec->push_back({ k, "" });
            return &sec->back().second;
        }
    };

    std::string trim(std::string s)
    {
        size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    class Cfg : public ICFG
    {
    public:
        void* InitIniPointer() override { return new Ini; }
        void ParseInputStream(void* p, const char* name) override
        {
            auto ini = (Ini*)p;
            const char* dir = getenv("ML_PLUGIN_DIR");
            ini->path = dir ? std::string(dir) + "/" + name + ".ini" : g_cfgDir + name + ".ini";
            if (!dir) mkdirs(g_cfgDir.c_str());
            FILE* f = fopen(ini->path.c_str(), "r");
            if (!f) return;
            char line[1024]; std::string sec;
            while (fgets(line, sizeof(line), f))
            {
                std::string l = trim(line);
                if (l.empty() || l[0] == ';' || l[0] == '#') continue;
                if (l[0] == '[') { sec = trim(l.substr(1, l.find(']') - 1)); ini->section(sec.c_str(), true); continue; }
                size_t eq = l.find('=');
                if (eq == std::string::npos) continue;
                *ini->key(sec.c_str(), trim(l.substr(0, eq)).c_str(), true) = trim(l.substr(eq + 1));
            }
            fclose(f);
        }
        void GenerateToOutputStream(void* p, const char*) override
        {
            auto ini = (Ini*)p;
            FILE* f = fopen(ini->path.c_str(), "w");
            if (!f) return;
            for (auto& s : ini->sections)
            {
                fprintf(f, "[%s]\n", s.first.c_str());
                for (auto& k : s.second) fprintf(f, "%s = %s\n", k.first.c_str(), k.second.c_str());
                fputc('\n', f);
            }
            fclose(f);
        }
        const char* GetValueFrom(void* p, const char* s, const char* k) override
        {
            auto v = ((Ini*)p)->key(s, k, false);
            return v ? v->c_str() : "";
        }
        void SetValueTo(void* p, const char* s, const char* k, const char* v) override { *((Ini*)p)->key(s, k, true) = v ? v : ""; }
        bool GetValueFrom(void* p, const char* s, const char* k, char* out, int maxLen) override
        {
            auto v = ((Ini*)p)->key(s, k, false);
            if (!v || maxLen <= 0) return false;
            snprintf(out, maxLen, "%s", v->c_str());
            return true;
        }
        bool HasSection(void* p, const char* s) override { return ((Ini*)p)->section(s, false) != nullptr; }
        bool HasKey(void* p, const char* s, const char* k) override { return ((Ini*)p)->key(s, k, false) != nullptr; }
        bool HasSectionComment(void*, const char*) override { return false; }   // comments are not kept
        bool HasKeyComment(void*, const char*, const char*) override { return false; }
    } g_cfg;
}

// ---- Game files for 2.10-era mods ----
// 2.10 kept the game's files loose in Android/data/<pkg>/files; 2.11 keeps them in the APK. An AML mod that fopen()s
// one there (GPS reads texdb/gta3.img) gets a FILE* reading through the game's own NvF API instead: no copy, and
// Mod Loader's file overrides apply.
namespace
{
    using NvFOpenFn = void* (*)(const char*);
    void* game_sym(const char* s) { static void* h = dlopen("libGame.so", RTLD_NOW | RTLD_NOLOAD); return h ? dlsym(h, s) : nullptr; }

    int nvf_read(void* f, char* buf, int n)
    {
        static auto rd = (size_t (*)(void*, size_t, size_t, void*))game_sym("_Z7NvFReadPvmmS_");
        return int(rd(buf, 1, size_t(n), f));
    }
    fpos_t nvf_seek(void* f, fpos_t off, int whence)
    {
        static auto sk = (int (*)(void*, long, int))game_sym("_Z7NvFSeekPvli");
        static auto tl = (long (*)(void*))game_sym("_Z7NvFTellPv");
        sk(f, long(off), whence);
        return fpos_t(tl(f));
    }
    int nvf_close(void* f) { static auto cl = (void (*)(void*))game_sym("_Z8NvFClosePv"); cl(f); return 0; }

    FILE* mod_fopen(const char* path, const char* mode)
    {
        if (FILE* f = fopen(path, mode)) return f;
        int err = errno;
        std::string dir = g_dataRoot + "/files/";
        static auto open = (NvFOpenFn)game_sym("_Z7NvFOpenPKc");
        bool canRedirect = path && mode && !strpbrk(mode, "wa+") && !strncmp(path, dir.c_str(), dir.size())
                        && open && game_sym("_Z7NvFReadPvmmS_") && game_sym("_Z7NvFSeekPvli") && game_sym("_Z7NvFTellPv") && game_sym("_Z8NvFClosePv");
        void* h = canRedirect ? open(path + dir.size()) : nullptr;
        if (!h) { errno = err; return nullptr; }
        LOG("%s: read from the game's files", path);
        return funopen(h, nvf_read, nullptr, nvf_seek, nvf_close);
    }

    // Points the mod's GOT entries for `name` at `fn` (its own imports only; other libraries are untouched)
    void patch_import(void* handle, const char* name, void* fn)
    {
        Dl_info di{};
        void* any = dlsym(handle, "__GetModInfo");
        if (!any || !dladdr(any, &di) || !di.dli_fbase) return;
        auto base = (uintptr_t)di.dli_fbase;
        auto eh = (const Elf64_Ehdr*)base;
        auto ph = (const Elf64_Phdr*)(base + eh->e_phoff);
        const Elf64_Dyn* dyn = nullptr;
        for (int i = 0; i < eh->e_phnum; ++i) if (ph[i].p_type == PT_DYNAMIC) dyn = (const Elf64_Dyn*)(base + ph[i].p_vaddr);
        if (!dyn) return;
        uintptr_t symtab = 0, strtab = 0, rel[2] = {}; size_t relsz[2] = {};
        auto addr = [&](uint64_t v) { return v < base ? base + v : uintptr_t(v); };   // bionic leaves d_ptr unrelocated
        for (auto d = dyn; d->d_tag != DT_NULL; ++d)
            switch (d->d_tag)
            {
                case DT_SYMTAB: symtab = addr(d->d_un.d_ptr); break;
                case DT_STRTAB: strtab = addr(d->d_un.d_ptr); break;
                case DT_JMPREL: rel[0] = addr(d->d_un.d_ptr); break;
                case DT_PLTRELSZ: relsz[0] = d->d_un.d_val; break;
                case DT_RELA: rel[1] = addr(d->d_un.d_ptr); break;
                case DT_RELASZ: relsz[1] = d->d_un.d_val; break;
            }
        if (!symtab || !strtab) return;
        for (int t = 0; t < 2; ++t)
            for (auto r = (const Elf64_Rela*)rel[t]; r && (uintptr_t)r < rel[t] + relsz[t]; ++r)
            {
                uint32_t type = ELF64_R_TYPE(r->r_info);
                if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT) continue;
                auto sym = (const Elf64_Sym*)symtab + ELF64_R_SYM(r->r_info);
                if (strcmp((const char*)strtab + sym->st_name, name)) continue;
                uintptr_t slot = base + r->r_offset, page = slot & ~uintptr_t(PAGE_SIZE - 1);
                mprotect((void*)page, PAGE_SIZE, PROT_READ | PROT_WRITE);   // GOT may sit in RELRO
                *(void**)slot = fn;
            }
    }
}

// ---- IAML: every method of AML 1.4.1, in the header's order ----
const char* IAML::GetCurrentGame() { return g_pkg.c_str(); }
const char* IAML::GetConfigPath() { return g_cfgDir.c_str(); }
bool IAML::HasMod(const char* guid) { return find_mod(guid) != nullptr; }
bool IAML::HasModOfVersion(const char* guid, const char* ver) { auto m = find_mod(guid); return m && cmp_version(m->info->version, ver) >= 0; }
uintptr_t IAML::GetLib(const char* lib) { uintptr_t b = 0; find_lib(lib, &b, nullptr); return b; }
uintptr_t IAML::GetSym(void* handle, const char* sym)
{
    if (!handle || !sym) return 0;
    void* r = !g_xdl.count(handle) ? dlsym(handle, sym) : xdl_sym(handle, sym, nullptr);
    if (!r && g_xdl.count(handle)) r = xdl_dsym(handle, sym, nullptr);
    if (!r) LOG("GetSym: %s not found", sym);   // usually a mod built for another game version
    return (uintptr_t)r;
}
bool IAML::Hook(void* addr, void* fn, void** orig)
{
    if (!addr || !fn) { LOG("Hook: null address"); return false; }
    Dl_info di{};
    LOG("Hook %s", dladdr(addr, &di) && di.dli_sname ? di.dli_sname : "(no symbol)");
    if (shadowhook_hook_func_addr(addr, fn, orig)) return true;
    LOG("Hook %p failed: %s", addr, shadowhook_to_errmsg(shadowhook_get_errno()));
    return false;
}
bool IAML::HookPLT(void* slot, void* fn, void** orig)
{
    if (!slot) return false;
    if (orig) *orig = *(void**)slot;
    write((uintptr_t)slot, &fn, sizeof(fn));
    return true;
}
int IAML::Unprot(uintptr_t a, size_t n) { return unprot(a, n); }
void IAML::Write(uintptr_t dst, uintptr_t src, size_t n) { write(dst, (const void*)src, n); }
void IAML::Read(uintptr_t src, uintptr_t dst, size_t n) { memcpy((void*)dst, (const void*)src, n); }
int IAML::PlaceNOP(uintptr_t a, size_t count) { for (size_t i = 0; i < count; ++i) write32(a + i * 4, 0xd503201f); return 0; }
int IAML::PlaceJMP(uintptr_t a, uintptr_t dest)
{
    if (!in_b_range(a, dest)) return Redirect(a, dest);   // B reaches ±128 MB; else a 16-byte absolute jump
    write32(a, 0x14000000 | (uint32_t((intptr_t(dest - a) >> 2)) & 0x3ffffff));
    return 0;
}
int IAML::PlaceRET(uintptr_t a) { write32(a, 0xd65f03c0); return 0; }
const char* IAML::GetDataPath() { return g_files.c_str(); }
const char* IAML::GetAndroidDataPath() { static std::string s = g_dataRoot + "/files"; return s.c_str(); }
uintptr_t IAML::GetSym(uintptr_t libAddr, const char* sym) { return GetSym(GetLibHandle(libAddr), sym); }
uintptr_t IAML::GetLibLength(const char* lib) { size_t n = 0; find_lib(lib, nullptr, &n); return n; }
int IAML::Redirect(uintptr_t a, uintptr_t to) { RedirectReg(a, to, false, GlossRegisters::X16); return 0; }
void IAML::PlaceBL(uintptr_t a, uintptr_t dest) { write32(a, 0x94000000 | (uint32_t((intptr_t(dest - a) >> 2)) & 0x3ffffff)); }
void IAML::PlaceBLX(uintptr_t a, uintptr_t dest) { PlaceBL(a, dest); }   // no Thumb on arm64
uintptr_t IAML::PatternScan(const char* pattern, const char* lib) { return scan_lib(pattern, lib); }
uintptr_t IAML::PatternScan(const char* pattern, uintptr_t start, uintptr_t len)
{
    uintptr_t hit = 0; scan(parse_pattern(pattern), start, len, nullptr, &hit); return hit;
}
void IAML::PatchForThumb(bool) {}
const char* IAML::GetFeatures() { return "MODLOADER XDL"; }
void IAML::HookVtableFunc(void* vt, unsigned int i, void* fn, void** orig, bool) { HookPLT((void**)vt + i, fn, orig); }
bool IAML::IsGameFaked() { return false; }
const char* IAML::GetRealCurrentGame() { return g_pkg.c_str(); }
void* IAML::GetLibHandle(const char* lib)
{
    void* h = xdl_open(lib_name(lib), XDL_DEFAULT);
    if (h) g_xdl.insert(h);
    return h;
}
void* IAML::GetLibHandle(uintptr_t addr)
{
    Dl_info di{};
    return dladdr((void*)addr, &di) && di.dli_fname ? GetLibHandle(di.dli_fname) : nullptr;
}
bool IAML::IsCorrectXDLHandle(void* p) { return g_xdl.count(p) != 0; }
uintptr_t IAML::GetLibXDL(void* p) { xdl_info_t i{}; return g_xdl.count(p) && !xdl_info(p, XDL_DI_DLINFO, &i) ? (uintptr_t)i.dli_fbase : 0; }
uintptr_t IAML::GetAddrBaseXDL(uintptr_t a) { xdl_info_t i{}; void* c = nullptr; uintptr_t r = xdl_addr((void*)a, &i, &c) ? (uintptr_t)i.dli_saddr : 0; xdl_addr_clean(&c); return r; }
size_t IAML::GetSymSizeXDL(void* a) { xdl_info_t i{}; void* c = nullptr; size_t r = xdl_addr(a, &i, &c) ? i.dli_ssize : 0; xdl_addr_clean(&c); return r; }
const char* IAML::GetSymNameXDL(void* a) { xdl_info_t i{}; void* c = nullptr; const char* r = xdl_addr(a, &i, &c) ? i.dli_sname : nullptr; xdl_addr_clean(&c); return r; }
void IAML::ShowToast(bool, const char* fmt, ...)   // shortcut: logged, not shown on screen; add a JNI Toast if mods rely on it
{
    char buf[512]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    LOG("Toast: %s", buf);
}
bool IAML::DownloadFile(const char*, const char*) { return false; }   // downloads are off, as AML lets users set
bool IAML::DownloadFileToData(const char*, char*, size_t) { return false; }
void IAML::FileMD5(const char*, char* out, size_t n) { if (n) out[0] = 0; }   // shortcut: no MD5; empty string
int IAML::GetModsLoadedCount() { return int(g_mods.size()); }
JNIEnv* IAML::GetJNIEnvironment()
{
    JavaVM* vm = java_vm(); JNIEnv* env = nullptr;
    if (vm && vm->GetEnv((void**)&env, JNI_VERSION_1_6) == JNI_EDETACHED) vm->AttachCurrentThread(&env, nullptr);
    return env;
}
jobject IAML::GetAppContextObject() { return nullptr; }
bool IAML::HasModOfBiggerVersion(const char* guid, const char* ver) { auto m = find_mod(guid); return m && cmp_version(m->info->version, ver) > 0; }
void IAML::HookVtableFunc(void* vt, unsigned int i, unsigned int count, void* fn, void** orig, bool)
{
    for (unsigned k = 0; k < count; ++k) HookPLT((void**)vt + i + k, fn, k ? nullptr : orig);
}
int IAML::PlaceNOP4(uintptr_t a, size_t count) { return PlaceNOP(a, count); }
const char* IAML::GetAndroidDataRootPath() { return g_dataRoot.c_str(); }
// B/BL hooks: the instruction at `a` is a branch; the original target goes to *orig, the branch is pointed at fn
bool IAML::HookB(void* a, void* fn, void** orig)
{
    uintptr_t d = GetBranchDest((uintptr_t)a);
    if (!d || !in_b_range((uintptr_t)a, (uintptr_t)fn)) return false;
    if (orig) *orig = (void*)d;
    PlaceJMP((uintptr_t)a, (uintptr_t)fn);
    return true;
}
bool IAML::HookBL(void* a, void* fn, void** orig)
{
    uintptr_t d = GetBranchDest((uintptr_t)a);
    if (!d || !in_b_range((uintptr_t)a, (uintptr_t)fn)) return false;
    if (orig) *orig = (void*)d;
    PlaceBL((uintptr_t)a, (uintptr_t)fn);
    return true;
}
bool IAML::HookBLX(void* a, void* fn, void** orig) { return HookBL(a, fn, orig); }
// shortcut: MLS (AML's saved key/value store) keeps nothing; implement if a mod needs saved values
void IAML::MLSSaveFile() {}
bool IAML::MLSHasValue(const char*) { return false; }
void IAML::MLSDeleteValue(const char*) {}
void IAML::MLSSetInt(const char*, int32_t) {}
void IAML::MLSSetFloat(const char*, float) {}
void IAML::MLSSetInt64(const char*, int64_t) {}
void IAML::MLSSetStr(const char*, const char*) {}
bool IAML::MLSGetInt(const char*, int32_t*) { return false; }
bool IAML::MLSGetFloat(const char*, float*) { return false; }
bool IAML::MLSGetInt64(const char*, int64_t*) { return false; }
bool IAML::MLSGetStr(const char*, char*, size_t) { return false; }
bool IAML::IsThumbAddr(uintptr_t) { return false; }
uintptr_t IAML::GetBranchDest(uintptr_t a)
{
    uint32_t i = *(uint32_t*)a;
    if ((i & 0x7c000000) != 0x14000000) return 0;   // B or BL
    return a + (intptr_t(int32_t(i << 6)) >> 4);      // imm26 * 4, sign-extended
}
int IAML::GetAndroidVersion() { return android_get_device_api_level(); }
bool IAML::CopyFile(const char* from, const char* to)
{
    FILE* in = fopen(from, "rb"); if (!in) return false;
    FILE* out = fopen(to, "wb"); if (!out) { fclose(in); return false; }
    char buf[65536]; size_t n; bool ok = true;
    while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    fclose(in);
    return (fclose(out) == 0) && ok;
}
void IAML::RedirectReg(uintptr_t a, uintptr_t to, bool, GlossRegisters::e_reg r)
{
    uint32_t code[4] = { 0x58000040u | r, 0xd61f0000u | (uint32_t(r) << 5), uint32_t(to), uint32_t(to >> 32) };   // ldr xR, #8; br xR; .quad to
    write(a, code, sizeof(code));
}
bool IAML::HasAddrExecFlag(uintptr_t a)
{
    FILE* f = fopen("/proc/self/maps", "r"); if (!f) return false;
    char line[512]; bool x = false;
    while (fgets(line, sizeof(line), f))
    {
        uintptr_t lo, hi; char perm[5];
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perm) == 3 && a >= lo && a < hi) { x = perm[2] == 'x'; break; }
    }
    fclose(f);
    return x;
}
// shortcut: Gloss register hooks are not provided (shadowhook's intercept has another register layout); add if a mod needs them
void IAML::ToggleHook(PHookHandle, bool) {}
void IAML::DeHook(PHookHandle) {}
PHookHandle IAML::HookInline(void* a, HookWithRegistersFn, bool) { LOG("HookInline %p: not supported", a); return nullptr; }
bool IAML::HasFastmanAPKModified() { return false; }
const char* IAML::GetInternalPath() { return "/storage/emulated/0"; }
const char* IAML::GetInternalModsPath() { static std::string s = "/storage/emulated/0/AMLMods/" + g_pkg; return s.c_str(); }
JavaVM* IAML::GetJavaVM() { return java_vm(); }
jobject IAML::GetCurrentContext() { return nullptr; }
void IAML::DoVibro(int) {}
void IAML::DoVibro(jlong*, int) {}
void IAML::CancelVibro() {}
float IAML::GetBatteryLevel() { return 100.0f; }
const char* IAML::GetNativeLibsPath() { return g_libDir.c_str(); }
bool IAML::PushToJavaUIThread(void (*)(void*), void*) { return false; }
AAssetManager* IAML::GetAssetManager() { return nullptr; }
void* IAML::OpenAsset(const char*, int) { return nullptr; }
void IAML::CloseAsset(void*) {}
size_t IAML::GetAssetSize(void*) { return 0; }
const void* IAML::GetAssetBuffer(void*) { return nullptr; }
void IAML::ReadAsset(void*, void*, size_t) {}
jobject IAML::InjectSmaliDEX(const uint8_t*, size_t, const char*) { return nullptr; }
jobject IAML::GetInjectedSmaliDEX(const char*) { return nullptr; }
void IAML::GetDisplaySize(int* w, int* h) { if (w) *w = 0; if (h) *h = 0; }
uintptr_t IAML::AllocateMemory(size_t n, bool exec)
{
    void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE | (exec ? PROT_EXEC : 0), MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 0;
    g_allocs[(uintptr_t)p] = n;
    return (uintptr_t)p;
}
bool IAML::FreeMemory(uintptr_t p)
{
    auto it = g_allocs.find(p);
    if (it == g_allocs.end()) return false;
    munmap((void*)p, it->second); g_allocs.erase(it);
    return true;
}
uintptr_t IAML::ReadPointerChain(uintptr_t a, std::initializer_list<int> offs)
{
    for (int o : offs) { if (!a) return 0; a = *(uintptr_t*)a + o; }
    return a;
}
std::vector<uintptr_t> IAML::FindAllPatterns(const char* pattern, uintptr_t start, uintptr_t len)
{
    std::vector<uintptr_t> r; scan(parse_pattern(pattern), start, len, &r, nullptr); return r;
}
bool IAML::ComparePattern(uintptr_t a, const char* pattern) { auto p = parse_pattern(pattern); return !p.empty() && match((const uint8_t*)a, p); }
void IAML::ShowDialog(const char* title, const char* msg, const char*, int) { LOG("Dialog: %s: %s", title, msg); }
bool IAML::FileExists(const char* p) { return access(p, F_OK) == 0; }
size_t IAML::FileSize(const char* p) { struct stat s{}; return stat(p, &s) ? 0 : size_t(s.st_size); }
bool IAML::IsDirectory(const char* p) { struct stat s{}; return !stat(p, &s) && S_ISDIR(s.st_mode); }
bool IAML::RemoveFile(const char* p) { return unlink(p) == 0; }
bool IAML::RemoveDir(const char* p, bool recursive) { return recursive ? rmdir_r(p) : rmdir(p) == 0; }
bool IAML::CreateDirRecursive(const char* p) { return mkdirs(p); }
jobject IAML::GetCurrentActivity() { return nullptr; }
void IAML::GetNewsString(char* buf, size_t n) { if (n) buf[0] = 0; }
int IAML::GetAndroidSystemResID(const char*, const char*) { return 0; }
int IAML::ListDir(const char* path, ListDirCallback cb, void* data)
{
    DIR* d = opendir(path); if (!d) return 0;
    int n = 0;
    while (dirent* e = readdir(d))
    {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        cb(e->d_name, e->d_type == DT_DIR, data); ++n;
    }
    closedir(d);
    return n;
}
int IAML::ReadFileToBuffer(const char* p, char* out, size_t max)
{
    FILE* f = fopen(p, "rb"); if (!f) return -1;
    size_t n = fread(out, 1, max, f); fclose(f);
    return int(n);
}
bool IAML::WriteBufferToFile(const char* p, const void* buf, size_t n)
{
    FILE* f = fopen(p, "wb"); if (!f) return false;
    bool ok = fwrite(buf, 1, n, f) == n;
    return (fclose(f) == 0) && ok;
}
bool IAML::MoveFile(const char* a, const char* b) { return rename(a, b) == 0; }
time_t IAML::GetFileModTime(const char* p) { struct stat s{}; return stat(p, &s) ? 0 : s.st_mtime; }
void IAML::OpenURL(const char* url) { LOG("OpenURL: %s (not opened)", url); }
jobject IAML::CallStaticJavaMethod(const char*, const char*, const char*, ...) { return nullptr; }
jobject IAML::GetStaticJavaField(const char*, const char*, const char*) { return nullptr; }
bool IAML::SetStaticJavaField(const char*, const char*, const char*, jobject) { return false; }
int IAML::GetFailedModsCount() { return 0; }
bool IAML::IsFileDownloadsEnabled() { return false; }
bool IAML::IsMLSInManualSave() { return false; }
int IAML::GetDownloadTimeout() { return 0; }
void IAML::ListMods(ListModsCallback cb, void* data, bool latestFirst)
{
    if (latestFirst) { for (auto it = g_mods.rbegin(); it != g_mods.rend(); ++it) cb(it->info->guid, it->info->version, data); }
    else for (auto& m : g_mods) cb(m.info->guid, m.info->version, data);
}
bool IAML::IsMainThread() { return gettid() == getpid(); }
void IAML::DataMD5(void*, size_t, char* out, size_t n) { if (n) out[0] = 0; }   // shortcut: no MD5, as FileMD5
int IAML::GetLatestDownloadErrorCode() { return 0; }
int IAML::GetCPUCores() { return int(sysconf(_SC_NPROCESSORS_CONF)); }
void IAML::ListInterfaces(ListInterfacesCallback cb, void* data) { for (auto& i : g_interfaces) cb(i.first.c_str(), i.second, data); }
const char* IAML::GetAppVersionName() { return ""; }
int64_t IAML::GetAppVersionCode() { return 0; }
const char* IAML::GetApkPath() { return g_apk.c_str(); }
const char* IAML::GetApkMD5() { return ""; }
uint32_t IAML::GetStringHash(const char* s, size_t len) { return murmur3(s, len ? len : strlen(s)); }
uint32_t IAML::GetCRC32(const void* d, size_t len) { return uint32_t(crc32(0, (const Bytef*)d, uInt(len))); }

namespace { IAML g_aml; }

// ---- The C API AML mods use (mod/interface.h) ----
EXPORT void* GetInterface(const char* name)
{
    if (!strcmp(name, "AMLInterface")) return &g_aml;
    if (!strcmp(name, "AMLConfig")) return &g_cfg;
    auto it = g_interfaces.find(name);
    return it != g_interfaces.end() ? it->second : nullptr;
}

EXPORT void CreateInterface(const char* name, void* ptr)
{
    g_interfaces[name] = ptr;
    for (auto& m : g_mods)
        if (auto fn = (void (*)(const char*, const void*))dlsym(m.handle, "OnInterfaceAdded")) fn(name, ptr);
}

// ---- For std.asi ----
// After dlopen of a mod: if it is an AML mod, registers it and runs OnModPreLoad. Returns 0 if not an AML mod,
// 1 if registered, -1 if refused (written to `why`).
EXPORT int aml_mod_loaded(void* handle, const char* where, char* why, size_t whyLen)
{
    auto getInfo = (ModInfoRaw* (*)())dlsym(handle, "__GetModInfo");
    if (!getInfo) return 0;
    if (g_pkg.empty()) init_paths();
    ModInfoRaw* info = getInfo();
    if (!info) { snprintf(why, whyLen, "it has no mod info"); return -1; }
    if (auto game = (const char* (*)())dlsym(handle, "__INeedASpecificGame"); game && strcmp(game(), g_pkg.c_str()))
    {
        snprintf(why, whyLen, "it is made for %s", game());
        return -1;
    }
    if (find_mod(info->guid)) { snprintf(why, whyLen, "AML mod %s is already loaded", info->guid); return -1; }
    g_mods.push_back({ handle, info, where, false });
    patch_import(handle, "fopen", (void*)mod_fopen);
    if (auto fn = (void (*)())dlsym(handle, "OnModPreLoad")) fn();
    return 1;
}

// After a batch of mods: OnModLoad for each new one, then OnAllModsLoaded (AML's order)
EXPORT void aml_mods_ready()
{
    std::vector<Mod*> fresh;
    for (auto& m : g_mods) if (!m.loaded) { m.loaded = true; fresh.push_back(&m); }
    for (auto m : fresh) if (auto fn = (void (*)())dlsym(m->handle, "OnModLoad")) fn();
    for (auto m : fresh) if (auto fn = (void (*)())dlsym(m->handle, "OnAllModsLoaded")) fn();
}

__attribute__((constructor)) static void aml_init() { init_paths(); }
