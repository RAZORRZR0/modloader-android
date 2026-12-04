// Game access for Android plugins: every address comes from an exported symbol of libGame.so (no hardcoded offsets).
#pragma once
#include <dlfcn.h>
#include <shadowhook.h>

namespace ml
{
    inline constexpr const char* game_lib = "libGame.so";

    inline void* game_handle()
    {
        static void* h = dlopen(game_lib, RTLD_NOW | RTLD_NOLOAD);
        return h;
    }

    // Exported symbol (function or variable) of the game, or nullptr.
    template<class T = void>
    inline T* sym(const char* mangled) { return game_handle() ? (T*)dlsym(game_handle(), mangled) : nullptr; }

    // Inline-hooks an exported game function. Returns false (and leaves *orig null) on failure.
    template<class F>
    inline bool hook(const char* mangled, F* replacement, F** orig)
    {
        return shadowhook_hook_sym_name(game_lib, mangled, (void*)replacement, (void**)orig) != nullptr;
    }
}
