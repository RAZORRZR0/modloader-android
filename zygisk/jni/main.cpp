// Zygisk module: loads Mod Loader into the unmodified GTA SA 2.11 (classic), right after libGame.so, in the same
// linker namespace as libGame (what tools/patch_apk.sh does with smali).
// The libraries are read from the module's libs/ while still privileged, then written as the app into
// <app data>/files/ml_zygisk/, so libmodloader.so finds its libstd.*.so plugins next to itself.
#include <android/dlext.h>
#include <android/log.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

#include "zygisk.hpp"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "MLZygisk", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "MLZygisk", __VA_ARGS__)

static const char kPackage[] = "com.rockstargames.gtasa";

struct Lib { std::string name; std::vector<char> bytes; };

static JavaVM* g_vm;
static std::vector<Lib>* g_libs;   // read in preAppSpecialize, freed once loaded
static std::string* g_dir;         // <app data>/files/ml_zygisk/
static std::atomic<bool> g_done{false};
static void* (*orig_dlopen_ext)(const char*, int, const android_dlextinfo*);

static bool EndsWith(const char* s, const char* suffix)
{
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcmp(s + n - m, suffix) == 0;
}

static bool WriteFile(const std::string& path, const std::vector<char>& bytes)
{
    unlink(path.c_str());
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < bytes.size())
    {
        ssize_t w = write(fd, bytes.data() + done, bytes.size() - done);
        if (w <= 0) break;
        done += w;
    }
    close(fd);
    return done == bytes.size();
}

static void LoadModloader(const android_dlextinfo* gameInfo)
{
    std::string files = g_dir->substr(0, g_dir->size() - strlen("ml_zygisk/"));
    mkdir(files.c_str(), 0771);
    mkdir(g_dir->c_str(), 0700);
    for (const Lib& lib : *g_libs)
        if (!WriteFile(*g_dir + lib.name, lib.bytes)) { LOGE("write %s%s failed", g_dir->c_str(), lib.name.c_str()); return; }
    delete g_libs; g_libs = nullptr;

    android_dlextinfo info{};
    if (gameInfo) info = *gameInfo;   // libGame's classloader namespace
    info.flags &= ~(ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_USE_LIBRARY_FD_OFFSET);
    std::string path = *g_dir + "libmodloader.so";
    void* h = orig_dlopen_ext(path.c_str(), RTLD_NOW, &info);
    if (!h) { LOGE("dlopen %s: %s", path.c_str(), dlerror()); return; }
    auto onLoad = (jint (*)(JavaVM*, void*))dlsym(h, "JNI_OnLoad");
    if (!onLoad) { LOGE("libmodloader.so has no JNI_OnLoad"); return; }
    onLoad(g_vm, nullptr);
    LOGI("Mod Loader loaded");
}

static void* my_dlopen_ext(const char* name, int flags, const android_dlextinfo* info)
{
    void* h = orig_dlopen_ext(name, flags, info);
    if (h && name && g_libs && EndsWith(name, "/libGame.so") && !g_done.exchange(true)) LoadModloader(info);
    return h;
}

static bool FindLib(const char* suffix, dev_t* dev, ino_t* inode)
{
    FILE* f = fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f))
    {
        unsigned maj, min; unsigned long ino; char path[256] = "";
        if (sscanf(line, "%*s %*s %*s %x:%x %lu %255s", &maj, &min, &ino, path) == 4 && EndsWith(path, suffix))
        {
            *dev = makedev(maj, min); *inode = ino; found = true;
        }
    }
    fclose(f);
    return found;
}

class ModloaderModule : public zygisk::ModuleBase
{
public:
    void onLoad(zygisk::Api* api, JNIEnv* env) override { api_ = api; env_ = env; env->GetJavaVM(&g_vm); }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override
    {
        bool target = false;
        if (args->nice_name)
        {
            const char* name = env_->GetStringUTFChars(args->nice_name, nullptr);
            target = name && strcmp(name, kPackage) == 0;
            if (name) env_->ReleaseStringUTFChars(args->nice_name, name);
        }
        if (target && args->app_data_dir)
        {
            const char* dir = env_->GetStringUTFChars(args->app_data_dir, nullptr);
            if (dir) g_dir = new std::string(std::string(dir) + "/files/ml_zygisk/");
            if (dir) env_->ReleaseStringUTFChars(args->app_data_dir, dir);
        }
        if (!g_dir || !ReadLibs()) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs*) override
    {
        if (!g_libs) return;
        dev_t dev; ino_t inode;
        if (!FindLib("/libnativeloader.so", &dev, &inode)) { LOGE("libnativeloader.so not mapped"); return; }
        api_->pltHookRegister(dev, inode, "android_dlopen_ext", (void*)my_dlopen_ext, (void**)&orig_dlopen_ext);
        if (!api_->pltHookCommit() || !orig_dlopen_ext) LOGE("hook on android_dlopen_ext failed");
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs*) override { api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY); }

private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;

    // Every lib*.so in the module's libs/: libmodloader.so, the libstd.*.so plugins, libshadowhook_nothing.so.
    bool ReadLibs()
    {
        int dfd = openat(api_->getModuleDir(), "libs", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        DIR* d = dfd >= 0 ? fdopendir(dfd) : nullptr;
        if (!d) { LOGE("libs/ missing in module dir"); if (dfd >= 0) close(dfd); return false; }
        auto* libs = new std::vector<Lib>;
        bool ok = true, hasLoader = false;
        while (dirent* e = readdir(d))
        {
            if (strncmp(e->d_name, "lib", 3) != 0 || !EndsWith(e->d_name, ".so")) continue;
            int fd = openat(dfd, e->d_name, O_RDONLY | O_CLOEXEC);
            struct stat st;
            if (fd < 0 || fstat(fd, &st) != 0) { ok = false; if (fd >= 0) close(fd); break; }
            Lib lib{e->d_name, std::vector<char>(st.st_size)};
            size_t got = 0;
            while (got < lib.bytes.size())
            {
                ssize_t r = read(fd, lib.bytes.data() + got, lib.bytes.size() - got);
                if (r <= 0) break;
                got += r;
            }
            close(fd);
            if (got != lib.bytes.size()) { ok = false; break; }
            hasLoader |= lib.name == "libmodloader.so";
            libs->push_back(std::move(lib));
        }
        closedir(d);
        if (!ok || !hasLoader) { LOGE("reading libs/ failed"); delete libs; return false; }
        g_libs = libs;
        return true;
    }
};

REGISTER_ZYGISK_MODULE(ModloaderModule)
