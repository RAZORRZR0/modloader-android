// C ABI shared by libmodloader.so (core) and the plugin .so files.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// Returns a path (relative to the game root, or absolute) to open instead of `game_path`, or NULL/"" for no override.
typedef const char* (*ml_open_transform_fn)(void* ctx, const char* game_path);
void ml_add_open_transform(ml_open_transform_fn fn, void* ctx);
void ml_remove_open_transform(ml_open_transform_fn fn, void* ctx);

// The game's stock files live inside the APK. Returns the absolute path of an on-disk copy of the stock
// `game_path` (extracted on first use, or when its size changed), or NULL if the game has no such file.
// The pointer stays valid until the calling thread calls this again.
const char* ml_original_file(const char* game_path);

// ---- Live settings ----
// A native plugin applies setting changes while the game runs by exporting
//     extern "C" __attribute__((visibility("default"))) int ML_ConfigChanged(const char* ini);
// Mod Loader calls it on the game's main thread, between frames, when an .ini in the plugin's folder is written (by its
// menu at once, or by any app within a second), with that file's absolute path. The plugin reads the file again and
// applies what it can; it returns 0 if every setting now in the file has taken effect, or 1 if some take effect only at
// the next start (the menu then says a restart is needed). A plugin without it needs a restart for any change.
void ml_watch_plugin(const char* dir, void* handle);   // std.asi, after loading the plugin in `dir`
void ml_config_written(const char* ini);               // the menu, after writing `ini`: checks it now
void ml_need_restart();                                // a change that only a restart applies (mods on or off...)
int ml_restart_needed(const char* dir);                // for a change in `dir`, or anywhere if NULL

#ifdef __cplusplus
}
#endif
