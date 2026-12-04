// POSIX/Android implementations of the non-inline Win32 shims in compat/windows.h.
#include <windows.h>
#include <android/log.h>
#include <string>

#define LOG_TAG "modloader"

std::string ml_package_name()
{
    char buf[256] = {};
    if (FILE* f = fopen("/proc/self/cmdline", "rb")) { fread(buf, 1, sizeof(buf) - 1, f); fclose(f); }
    std::string s = buf;
    if (auto c = s.find(':'); c != std::string::npos) s.resize(c);   // strip ":process" suffix
    return s;
}

// Plugins can't be mapped executable from /sdcard (noexec): copy into the app's private dir, then dlopen.
HMODULE ml_load_library(const char* path)
{
    if (!strncmp(path, "/data/app/", 10))   // already in the APK's native lib dir: executable as is
    {
        void* h = dlopen(path, RTLD_NOW);
        if (!h) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "dlopen %s: %s", path, dlerror());
        return h;
    }
    std::string dir = "/data/data/" + ml_package_name() + "/files/ml_plugins/";
    mkdir(("/data/data/" + ml_package_name() + "/files").c_str(), 0700);
    mkdir(dir.c_str(), 0700);
    std::string name = path;
    name = name.substr(name.find_last_of('/') + 1);
    std::string dst = dir + name;
    if (!CopyFileA(path, dst.c_str(), FALSE))
    {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "copy %s -> %s failed", path, dst.c_str());
        return nullptr;
    }
    void* h = dlopen(dst.c_str(), RTLD_NOW);
    if (!h) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "dlopen %s: %s", dst.c_str(), dlerror());
    return h;
}

DWORD GetModuleFileNameA(HMODULE m, LPSTR buf, DWORD n)
{
    Dl_info info;
    // m is any address inside the module (we pass a function of our own lib).
    if (!m || !dladdr(m, &info) || !info.dli_fname) return 0;
    strncpy(buf, info.dli_fname, n - 1);
    buf[n - 1] = 0;
    return (DWORD)strlen(buf);
}

HMODULE GetModuleHandleA(LPCSTR name)
{
    std::string n = name ? name : "";
    if (n.size() > 4 && !strcasecmp(n.c_str() + n.size() - 4, ".dll")) n.replace(n.size() - 4, 4, ".so");
    return dlopen(n.c_str(), RTLD_NOW | RTLD_NOLOAD);
}

int MessageBoxA(HWND, LPCSTR text, LPCSTR caption, unsigned type)
{
    int prio = (type & MB_ICONERROR) ? ANDROID_LOG_ERROR : (type & MB_ICONWARNING) ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
    __android_log_print(prio, LOG_TAG, "[%s] %s", caption ? caption : "", text ? text : "");
    return (type & MB_YESNO) ? IDNO : IDYES;   // fatal errors stop the game, as "No" does on PC
}
