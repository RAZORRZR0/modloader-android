// Host test of android/txd_convert.hpp: c++ -std=c++17 -I android tools/test/txd_test.cpp -lz
#include "txd_convert.hpp"
#include <cassert>
#include <map>
int main(int argc, char** argv)
{
    FILE* f = fopen(argv[1], "rb"); std::vector<uint8_t> d(1 << 16); d.resize(fread(d.data(), 1, d.size(), f)); fclose(f);
    std::map<std::string, txd::texture> got; std::map<std::string, std::string> skipped;
    assert(txd::convert(d.data(), d.size(), [&](txd::texture& t) { got[t.name] = t; },
                        [&](const std::string& n, const std::string& why) { skipped[n] = why; }));
    auto px = [&](const char* n, int i) { auto& t = got.at(n); return std::vector<int>(t.rgba.begin() + i * 4, t.rgba.begin() + i * 4 + 4); };
    assert((px("tex8888", 0) == std::vector<int>{255, 0, 0, 255}));
    assert((px("tex8888", 1) == std::vector<int>{0, 255, 0, 128}));
    assert((px("texdxt1", 0) == std::vector<int>{255, 0, 0, 255}));
    assert((px("texdxt1", 15) == std::vector<int>{0, 0, 255, 255}));
    assert((px("texdxt5", 5) == std::vector<int>{255, 255, 255, 0}));
    assert((px("texpal8", 0) == std::vector<int>{10, 20, 30, 40}));
    assert((px("texpal8", 1) == std::vector<int>{0, 0, 0, 0}));
    assert((px("tex565", 0) == std::vector<int>{0, 255, 0, 255}));
    assert(skipped.count("texps2") && !got.count("texps2"));
    assert(txd::write_png(std::string(argv[2]), got.at("texdxt1")));
    assert(!txd::convert((const uint8_t*)"nope", 4, [](txd::texture&) {}, [](auto&, auto&) {}));
    printf("txd_test: ok (%zu decoded, %zu skipped)\n", got.size(), skipped.size());
}
