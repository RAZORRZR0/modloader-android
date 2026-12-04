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

#ifdef __cplusplus
}
#endif
