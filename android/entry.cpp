// Android process setup used by Loader::Patch (upstream/src/core/loader.cpp, __ANDROID__ branch).
#include <windows.h>
#include <android/log.h>

// The game's writable root, where users drop the 'modloader' folder (like the game dir on PC).
void ml_android_set_cwd()
{
    std::string root = "/storage/emulated/0/Android/data/" + ml_package_name() + "/files";
    mkdir(root.c_str(), 0777);
    mkdir((root + "/modloader").c_str(), 0777);   // PC requires the user to create it; we create it so it's discoverable
    // Like the PC release zip: refresh the *.ini.0 defaults the core copies into config.ini etc. when those are missing.
    std::string data = root + "/modloader/.data/";
    mkdir(data.c_str(), 0777);
    static const struct { const char* name; const char* text; } defaults[] = {
#include "ml_default_ini.h"
    };
    for (auto& d : defaults)
        if (FILE* f = fopen((data + d.name).c_str(), "wb")) { fputs(d.text, f); fclose(f); }
    if (chdir(root.c_str()) != 0)
        __android_log_print(ANDROID_LOG_ERROR, "modloader", "chdir %s failed: %s", root.c_str(), strerror(errno));
}
