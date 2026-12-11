// Android process setup used by Loader::Patch (upstream/src/core/loader.cpp, __ANDROID__ branch).
#include <windows.h>
#include <android/log.h>

// The game's writable root, where users drop the 'modloader' folder (like the game dir on PC).
void ml_android_set_cwd()
{
    // GTASA/ in internal storage when the morphe patches' Boot sets ML_GAME_ROOT (it has All files access and a
    // modloader/ folder there: only Java can ask for the first), else the game's own Android/data folder
    const char* given = getenv("ML_GAME_ROOT");
    std::string root = given && *given ? given : "/storage/emulated/0/Android/data/" + ml_package_name() + "/files";
    mkdir(root.c_str(), 0777);
    __android_log_print(ANDROID_LOG_INFO, "modloader", "game root %s", root.c_str());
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
