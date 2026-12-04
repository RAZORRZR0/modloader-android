// Minimal native mod for std.asi: build for arm64-v8a, drop the .so in any modloader/<mod>/ folder.
// Its constructor runs when Mod Loader loads it (before the game initialises), like an .asi's DllMain.
#include <android/log.h>
#include <dlfcn.h>
#include <stdio.h>

__attribute__((constructor)) static void sample_init(void)
{
    void* game = dlopen("libGame.so", RTLD_NOW | RTLD_NOLOAD);
    void* process = game ? dlsym(game, "_ZN5CGame7ProcessEv") : NULL;
    __android_log_print(ANDROID_LOG_INFO, "samplemod", "sample .so loaded; CGame::Process at %p", process);
    // Relative paths resolve in the game folder (Mod Loader's working directory)
    FILE* f = fopen("modloader/.data/samplemod-was-here.txt", "w");
    if (f) { fprintf(f, "CGame::Process at %p\n", process); fclose(f); }
}
