// Android FXT manager: same API as upstream injector::basic_fxt_manager (src/shared/fxt_parser/fxt.hpp),
// hooking the exported CText::Get by name. Android GXT text is 16 bits per character (header 04 00 10 00),
// so values are stored as 16-bit strings, as upstream does for III/VC (to_wchar).
#pragma once
#include <map>
#include <mutex>
#include <vector>
#include <cstdint>
#include <ml_hook.hpp>

namespace injector
{
    template<class TextMap, class UpperHashFunctor, uintptr_t /*unused PC address*/ = 0>
    class basic_fxt_manager
    {
        public:
            typedef typename TextMap::key_type hash_type;
            typedef std::map<hash_type, TextMap> TableMap;
            using string_container = typename TextMap::value_type::second_type;
            using GetType = const uint16_t* (*)(void* self, const char* key);

        private:
            struct static_data {
                bool is_enabled = false;
                bool patched    = false;
                TableMap tmap;
                std::map<hash_type, std::map<uint32_t, string_container>> keyed;   // .gxt texts: table -> game key hash
                GetType orig = nullptr;
                std::recursive_mutex mutex;
            };
            static static_data& data() { static static_data d; return d; }

            static hash_type GetHash(const char* key) { UpperHashFunctor f; return f(key); }

            static const char* FindFromKey(const char* key)
            {
                auto h = GetHash(key);
                for (auto& t : data().tmap)
                    if (auto it = t.second.find(h); it != t.second.end()) return it->second.data();
                return nullptr;
            }

            static const uint16_t* GxtHook(void* self, const char* key)
            {
                if (data().is_enabled && key)
                {
                    std::lock_guard<std::recursive_mutex> lock(data().mutex);
                    if (const char* v = FindFromKey(key)) return (const uint16_t*)v;
                    if (!data().keyed.empty())
                    {
                        // .gxt files keep only each key's hash: the game's own (CKeyGen::GetUppercaseKey) finds them
                        static auto hash = ml::sym<uint32_t(const char*)>("_ZN7CKeyGen15GetUppercaseKeyEPKc");
                        uint32_t h = hash ? hash(key) : 0;
                        for (auto& t : data().keyed)
                            if (auto it = t.second.find(h); hash && it != t.second.end()) return (const uint16_t*)it->second.data();
                    }
                }
                return data().orig(self, key);
            }

        public:
            // FXT is single-byte text; widen each byte to a 16-bit GXT character. Two extra nulls as upstream does.
            static string_container to_wchar(const char* value, size_t len)
            {
                string_container str; str.reserve((len + 2) * 2);
                for (size_t i = 0; i < len; ++i) { str.emplace_back(value[i]); str.emplace_back('\0'); }
                str.insert(str.end(), 4, '\0');
                return str;
            }

            static void add(const char* key, const char* value, size_t len, hash_type table = 0)
            {
                patch();
                std::lock_guard<std::recursive_mutex> lock(data().mutex);
                data().tmap[table][GetHash(key)] = to_wchar(value, len);
            }
            static void set(const char* key, const char* value, size_t len, hash_type table = 0) { add(key, value, len, table); }
            // A text by the game's hash of its key (what a .gxt file stores); `value` is 16-bit and ends in nulls
            static void add_keyed(uint32_t key, string_container value, hash_type table)
            {
                patch();
                std::lock_guard<std::recursive_mutex> lock(data().mutex);
                data().keyed[table][key] = std::move(value);
            }
            static void remove_table(hash_type table = 0)
            {
                std::lock_guard<std::recursive_mutex> lock(data().mutex);
                data().tmap.erase(table);
                data().keyed.erase(table);
            }
            static void enable(bool e = true) { if (e) patch(); data().is_enabled = e; }
            static void disable_patching(bool = true) {}
            static void make_samp_compatible() {}   // no SA-MP on Android

            static void patch()
            {
                if (data().patched) return;
                data().patched = true;
                data().is_enabled = true;
                ml::hook("_ZN5CText3GetEPKc", &GxtHook, &data().orig);
            }
    };
}
