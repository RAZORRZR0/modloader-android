// Host test of ml_path in compat/windows.h (macOS: add -Dst_mtim=st_mtimespec):
//   c++ -std=c++17 -I compat tools/test/ml_path_test.cpp && ./a.out
#include "windows.h"
#include <cassert>
#include <cstdlib>
void ml_set_fileopen_trace(bool) {}
bool ml_get_fileopen_trace() { return false; }
int main()
{
    char tmpl[] = "/tmp/mlpathXXXXXX"; std::string root = mkdtemp(tmpl);
    chdir(root.c_str());
    mkdir("Mods", 0777); mkdir("Mods/Eagle", 0777); fclose(fopen("Mods/Eagle/Tex.PNG", "w"));
    std::string lroot = root; for (auto& c : lroot) c = (char)tolower((unsigned char)c);
    assert(ml_path((lroot + "\\mods\\eagle\\tex.png").c_str()) == root + "/Mods/Eagle/Tex.PNG");   // cwd prefix + case
    assert(ml_path("mods/eagle/tex.png") == "Mods/Eagle/Tex.PNG");                                // relative
    assert(ml_path("mods/eagle/new.txt") == "Mods/Eagle/new.txt");                                // missing: as written
    sleep(1);   // directory mtime must change for the re-list
    fclose(fopen("Mods/Eagle/New.TXT", "w"));
    assert(ml_path("mods/eagle/new.txt") == "Mods/Eagle/New.TXT");                                // created after listing
    assert(ml_path("mods/./eagle/../eagle/tex.png") == "Mods/./Eagle/../Eagle/Tex.PNG");
    puts("ml_path ok");
}
