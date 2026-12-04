// Android replacement for upstream watcher.cpp (ReadDirectoryChangesW auto-refresh).
// shortcut: no live auto-refresh; mods are scanned at startup. Upgrade with inotify if hot-reload is wanted.
#include <stdinc.hpp>
#include "../src/core/loader.hpp"

void Loader::StartupWatcher() {}
void Loader::ShutdownWatcher() {}
void Loader::CheckWatcher() {}
