// Minimal Win32 surface used by the upstream modloader core, implemented on POSIX/Android.
// Every path argument goes through ml_path(): '\' -> '/' (upstream normalizes to backslashes).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <cwchar>
#include <string>
#include <mutex>
#include <unordered_map>
#include <dirent.h>
#include <dlfcn.h>
#include <fnmatch.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define WINAPI
#define CALLBACK
#define APIENTRY
#define __stdcall
#define __cdecl
#define __declspec(x) __attribute__((visibility("default")))
#define MAX_PATH 4096

typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned short WORD;
typedef uint32_t DWORD;
typedef int64_t LONGLONG;
typedef char CHAR;
typedef wchar_t WCHAR;
typedef char* LPSTR;
typedef const char* LPCSTR;
typedef const wchar_t* LPCWSTR;
typedef void* LPVOID;
typedef void* HANDLE;
typedef void* HMODULE;
typedef void* HINSTANCE;
typedef void* HWND;
typedef void* FARPROC;
typedef struct _SECURITY_ATTRIBUTES* LPSECURITY_ATTRIBUTES;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define ERROR_ALREADY_EXISTS 183
#define MB_OK 0
#define MB_ICONERROR 0x10
#define MB_ICONWARNING 0x30
#define MB_ICONINFORMATION 0x40

// Windows paths are case-insensitive and upstream lowercases them, but Android/data is case-sensitive.
// So '\\' -> '/', and when the path does not exist as written, match each missing component case-insensitively.
// android/fileopen.cpp: config.ini [Config] LogFileOpens
void ml_set_fileopen_trace(bool on);
bool ml_get_fileopen_trace();

// Real name of `comp` in directory `dir`, case ignored; `comp` itself when there is none. Listings are cached: under
// /storage every opendir/access is a FUSE round trip, and std.stream resolves thousands of paths per directory at
// startup (one listing per path made that O(files x directory size), ~35 s). A miss re-lists only when the
// directory's mtime changed, so files created later are still found.
inline std::string ml_dir_match(const std::string& dir, const std::string& comp)
{
    struct listing { timespec mtime{}; bool listed = false; std::unordered_map<std::string, std::string> names; };
    static std::mutex m;
    static std::unordered_map<std::string, listing> cache;
    auto lower = [](std::string v) { for (auto& c : v) c = (char)tolower((unsigned char)c); return v; };
    const std::string key = lower(comp), path = dir.empty() ? "." : dir;
    std::lock_guard<std::mutex> lock(m);
    listing& l = cache[path];
    if (l.listed)
        if (auto f = l.names.find(key); f != l.names.end()) return f->second;
    struct stat st{};
    stat(path.c_str(), &st);
    if (l.listed && st.st_mtim.tv_sec == l.mtime.tv_sec && st.st_mtim.tv_nsec == l.mtime.tv_nsec) return comp;
    l.listed = true; l.mtime = st.st_mtim; l.names.clear();
    if (DIR* d = opendir(path.c_str()))
    {
        while (dirent* e = readdir(d)) l.names.emplace(lower(e->d_name), e->d_name);   // first of equal names wins
        closedir(d);
    }
    auto f = l.names.find(key);
    return f != l.names.end() ? f->second : comp;
}

inline std::string ml_path(const char* p)
{
    std::string s = p ? p : "";
    for (auto& c : s) if (c == '\\') c = '/';
    if (s.empty()) return s;
    // Upstream lowercases absolute paths too, and the app can't list /storage/emulated/0 to recover the case:
    // take the game root (cwd, real case) as is, and match only the components after it.
    std::string out = s[0] == '/' ? "/" : "";
    char cwd[512];
    if (s[0] == '/' && getcwd(cwd, sizeof(cwd)))
    {
        size_t n = strlen(cwd);
        if (s.size() > n && s[n] == '/' && !strncasecmp(s.c_str(), cwd, n)) out = std::string(cwd) + '/';
    }
    size_t i = out.size();
    while (i <= s.size())
    {
        size_t j = s.find('/', i); if (j == s.npos) j = s.size();
        std::string comp = s.substr(i, j - i);
        if (!comp.empty())
        {
            out += comp == "." || comp == ".." ? comp : ml_dir_match(out, comp);
            if (j < s.size()) out += '/';
        }
        i = j + 1;
    }
    return out;
}

// ---- strings ----
inline int _stricmp(const char* a, const char* b) { return strcasecmp(a, b); }
inline int _strnicmp(const char* a, const char* b, size_t n) { return strncasecmp(a, b, n); }
inline int _wcsicmp(const wchar_t* a, const wchar_t* b) { return wcscasecmp(a, b); }

// ---- errors ----
inline DWORD GetLastError() { return errno == EEXIST ? ERROR_ALREADY_EXISTS : (DWORD)errno; }

// ---- files and directories ----
struct FILETIME { DWORD dwLowDateTime, dwHighDateTime; };
struct WIN32_FIND_DATAA
{
    DWORD dwFileAttributes;
    FILETIME ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
    char cFileName[256];
};
struct WIN32_FILE_ATTRIBUTE_DATA
{
    DWORD dwFileAttributes;
    FILETIME ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
};
enum GET_FILEEX_INFO_LEVELS { GetFileExInfoStandard };

inline void ml_fill_stat(const struct stat& st, DWORD& attr, FILETIME& t, DWORD& hi, DWORD& lo)
{
    attr = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    uint64_t mt = (uint64_t)st.st_mtim.tv_sec * 10000000ull + st.st_mtim.tv_nsec / 100;
    t.dwLowDateTime = (DWORD)mt; t.dwHighDateTime = (DWORD)(mt >> 32);
    lo = (DWORD)st.st_size; hi = (DWORD)((uint64_t)st.st_size >> 32);
}

inline DWORD GetFileAttributesA(LPCSTR p)
{
    struct stat st;
    if (stat(ml_path(p).c_str(), &st) != 0) return INVALID_FILE_ATTRIBUTES;
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
inline DWORD GetFileAttributesW(LPCWSTR) { return INVALID_FILE_ATTRIBUTES; } // shortcut: no wide paths on Android
inline BOOL GetFileAttributesExA(LPCSTR p, GET_FILEEX_INFO_LEVELS, WIN32_FILE_ATTRIBUTE_DATA* d)
{
    struct stat st;
    if (stat(ml_path(p).c_str(), &st) != 0) return FALSE;
    ml_fill_stat(st, d->dwFileAttributes, d->ftLastWriteTime, d->nFileSizeHigh, d->nFileSizeLow);
    return TRUE;
}
inline BOOL CreateDirectoryA(LPCSTR p, void*) { return mkdir(ml_path(p).c_str(), 0777) == 0; }
inline BOOL RemoveDirectoryA(LPCSTR p) { return rmdir(ml_path(p).c_str()) == 0; }
inline BOOL DeleteFileA(LPCSTR p) { return unlink(ml_path(p).c_str()) == 0; }
inline BOOL CopyFileA(LPCSTR from, LPCSTR to, BOOL failIfExists)
{
    std::string f = ml_path(from), t = ml_path(to);
    if (failIfExists && access(t.c_str(), F_OK) == 0) return FALSE;
    FILE* in = fopen(f.c_str(), "rb");
    if (!in) return FALSE;
    FILE* out = fopen(t.c_str(), "wb");
    if (!out) { fclose(in); return FALSE; }
    char buf[65536]; size_t n; bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    fclose(in);
    return (fclose(out) == 0 && ok) ? TRUE : FALSE;
}

inline DWORD GetCurrentDirectoryA(DWORD n, LPSTR buf) { return getcwd(buf, n) ? (DWORD)strlen(buf) : 0; }
inline BOOL SetCurrentDirectoryA(LPCSTR p) { return chdir(ml_path(p).c_str()) == 0; }

// FindFirstFile: only "dir/<glob>" masks, as FilesWalk uses.
struct ml_find_t { DIR* dir; std::string base, glob; };
inline BOOL ml_find_next(ml_find_t* h, WIN32_FIND_DATAA* fd)
{
    while (dirent* e = readdir(h->dir))
    {
        if (fnmatch(h->glob == "*.*" ? "*" : h->glob.c_str(), e->d_name, FNM_CASEFOLD) != 0) continue;
        struct stat st;
        if (stat((h->base + e->d_name).c_str(), &st) != 0) continue;
        memset(fd, 0, sizeof(*fd));
        ml_fill_stat(st, fd->dwFileAttributes, fd->ftLastWriteTime, fd->nFileSizeHigh, fd->nFileSizeLow);
        strncpy(fd->cFileName, e->d_name, sizeof(fd->cFileName) - 1);
        return TRUE;
    }
    return FALSE;
}
inline HANDLE FindFirstFileA(LPCSTR mask, WIN32_FIND_DATAA* fd)
{
    std::string m = ml_path(mask);
    auto slash = m.find_last_of('/');
    auto* h = new ml_find_t;
    h->base = slash == std::string::npos ? "" : m.substr(0, slash + 1);
    h->glob = slash == std::string::npos ? m : m.substr(slash + 1);
    h->dir = opendir(h->base.empty() ? "." : h->base.c_str());
    if (!h->dir || !ml_find_next(h, fd)) { if (h->dir) closedir(h->dir); delete h; return INVALID_HANDLE_VALUE; }
    return h;
}
inline BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA* fd) { return ml_find_next((ml_find_t*)h, fd); }
#define FindNextFile FindNextFileA
inline BOOL FindClose(HANDLE h) { auto* f = (ml_find_t*)h; closedir(f->dir); delete f; return TRUE; }
inline BOOL CloseHandle(HANDLE) { return TRUE; }

// ---- modules ----
// Plugin .so files under /sdcard cannot be mapped executable: copy them into the app's private dir first.
HMODULE ml_load_library(const char* path);   // android/platform.cpp
inline HMODULE LoadLibraryA(LPCSTR p) { return ml_load_library(ml_path(p).c_str()); }
inline FARPROC GetProcAddress(HMODULE m, LPCSTR name) { return dlsym(m, name); }
inline BOOL FreeLibrary(HMODULE m) { return dlclose(m) == 0; }
DWORD GetModuleFileNameA(HMODULE m, LPSTR buf, DWORD n);   // android/platform.cpp
HMODULE GetModuleHandleA(LPCSTR name);                      // android/platform.cpp

// ---- UI ----
int MessageBoxA(HWND, LPCSTR text, LPCSTR caption, unsigned type);  // android/platform.cpp: logcat; MB_YESNO answers IDNO
inline short GetKeyState(int) { return 0; }
#define VK_F4 0x73

// ---- sync ----
struct CRITICAL_SECTION { std::recursive_mutex m; };
inline void InitializeCriticalSection(CRITICAL_SECTION*) {}
inline void DeleteCriticalSection(CRITICAL_SECTION*) {}
inline void EnterCriticalSection(CRITICAL_SECTION* c) { c->m.lock(); }
inline void LeaveCriticalSection(CRITICAL_SECTION* c) { c->m.unlock(); }
inline void Sleep(DWORD ms) { usleep(ms * 1000); }

// ---- shell folders: %LocalAppData% / %ProgramData% map to the app's private files dir ----
typedef long HRESULT;
#define SUCCEEDED(hr) (((HRESULT)(hr)) >= 0)
#define CSIDL_COMMON_APPDATA 0x23
#define CSIDL_LOCAL_APPDATA 0x1c
#define CSIDL_FLAG_CREATE 0x8000
#define SHGFP_TYPE_CURRENT 0
std::string ml_package_name();   // android/platform.cpp
inline HRESULT SHGetFolderPathA(HWND, int, HANDLE, DWORD, LPSTR out)
{
    std::string p = "/data/data/" + ml_package_name() + "/files";
    mkdir(p.c_str(), 0700);
    strncpy(out, p.c_str(), MAX_PATH - 1);
    return 0;
}

// ---- misc ----
union LARGE_INTEGER { struct { DWORD LowPart; int32_t HighPart; }; LONGLONG QuadPart; };
#define MB_YESNO 0x4
#define IDYES 6
#define IDNO 7
#define CP_ACP 0
// No command line on Android: an empty argv.
inline LPCWSTR GetCommandLineW() { return L""; }
inline wchar_t** CommandLineToArgvW(LPCWSTR, int* argc) { static wchar_t* argv[1] = { nullptr }; *argc = 0; return argv; }
inline int WideCharToMultiByte(unsigned, DWORD, LPCWSTR w, int, LPSTR out, int n, LPCSTR, BOOL*)
{ size_t r = wcstombs(out, w, n); return r == (size_t)-1 ? 0 : (int)r + 1; }
inline void* LocalFree(void*) { return nullptr; }
