// Android counterpart of upstream extras/gta3/menu.cpp (the PC "Mod Loader" options page), built natively from the
// game's own menu classes, so it looks and handles input (touch, pad, keyboard) like every other options page:
//   Options -> "Mod Loader" tile (FlowScreen::AddItem in the hooked SettingsScreen constructor)
//     -> Mod Loader page (CharSelectScreen): Mods, Load mods, Plugins, Log, Log file opens, Debug
//        -> Mods page: one row per mod (state and priority) -> mod page: Enabled, Priority, Raise/Lower priority,
//           Settings <ini> (ini editor)
//        -> Debug page: time, freeze time, weather, freeze weather, the game's cheats, spawn a car
// SelectScreen shrinks every row to fit the screen. Our screens instead keep the game's row size and scroll: they get
// their own copy of the CharSelectScreen vtable whose scroll methods (as KeyboardControlsScreen's) clip the list and
// move it with a drag; a drag's release doesn't run the row under the finger.
// Rows are ActionSelections (tap/select runs a callback) with their own vtable copy whose Render draws a title on the
// left and a value on the right, the same two MenuScreen::DrawTextDirect calls SettingSelection::Render makes.
// Changes go through the loader's profile and Save*Config, as on PC, and apply at the next game start
// (the plugins can't reinstall most files in a running game).
// Everything is reached through exported libGame.so symbols; object layouts are from 2.11.311's code:
//   ActionSelection: { vptr, const char* key, void(*cb)(SelectScreen*, int), int arg } (32 bytes)
//   MenuSelection vtable: D2, D0, Render, GetTextPercent, GetColor, GetTitle, HandleInput, SetDefault, Deselected
//   CharSelectScreen: 0x60 bytes, ctor (title key, bool)
//   MobileMenu: +0x24 screen count, +0x28 screen stack, +0x30 pending screen (SettingsScreen::OnDisplayOptions)
#include <stdinc.hpp>
#include "../src/core/loader.hpp"
#include <ml_hook.hpp>
#include <functional>
#include <unordered_map>
#include <dirent.h>
#include <cmath>
#include <memory>
#include <algorithm>
#include <mutex>
#include <jni.h>
#include <ml_android.h>

// android/java/input.dex (ml.Input: the keyboard dialog and the restart), built by tools/build_input_dex.sh
asm(".section .rodata\n.balign 8\n.global ml_input_dex\nml_input_dex:\n.incbin \"" ML_INPUT_DEX "\"\n"
    ".global ml_input_dex_end\nml_input_dex_end:\n.previous");
extern "C" const char ml_input_dex[], ml_input_dex_end[];

// Upstream's friend of Loader (the PC menu class); here only the access the pages need
class TheMenu
{
    public:
        static Loader::FolderInformation& mods() { return loader.mods; }
        static bool& plugins() { return loader.bEnablePlugins; }
        static bool& log()     { return loader.bEnableLog; }
};

namespace
{
    struct CRGBA { uint8_t r, g, b, a; };     // passed by address, as the game does (non-trivial class there)
    using text = std::u16string;

    void* (*game_new)(size_t);
    void (*game_delete)(void*, size_t);
    void (*SettingsScreen_ctor)(void*);
    void (*FlowScreen_AddItem)(void* self, const char* texture, const char* key, void (*cb)());
    void (*CharSelectScreen_ctor)(void* self, const char* key, bool);
    void (*SelectScreen_AddItem)(void* self, void* item);
    void (*MobileMenu_ProcessPending)(void* menu);
    void (*DrawTextDirect)(void* screen, const char16_t* s, int align, int style, const CRGBA* color, bool,
                           float x, float y, float w, float h, bool, int*);
    const char16_t* (*CText_Get)(void* self, const char* key);
    uint8_t* gMobileMenu;
    int* lastDevice;                  // gMobileMenu's touch state of this device: +0xb0 + 4n state, +0x90 + 8n x, y
    uint32_t (*OS_ScreenGetWidth)();
    uint32_t (*OS_ScreenGetHeight)();

    constexpr size_t kScreenSize = 0x60;
    std::unordered_map<std::string, text> g_text;     // our GXT keys

    text upper(const std::string& s)
    {
        text t;
        for (unsigned char c : s) t.push_back(char16_t(c < 0x80 ? toupper(c) : c));
        return t;
    }
    text u16(const std::string& s) { return text(s.begin(), s.end()); }

    const char16_t* GetText(void* self, const char* key)
    {
        if (key && !strncmp(key, "ML_", 3))
            if (auto it = g_text.find(key); it != g_text.end()) return it->second.c_str();
        return CText_Get(self, key);
    }

    // ---- Java: Android's keyboard in a dialog, and restarting the game (ml.Input) ----
    JNIEnv* (*GetJNIEnv)();
    jclass g_input;
    jmethodID g_input_show, g_input_restart;
    std::mutex g_results_lock;
    std::vector<std::pair<int, std::string>> g_results;              // entered on the UI thread
    std::unordered_map<int, std::function<void(const std::string&)>> g_prompts;   // applied on the game thread
    int g_next_prompt;

    void JNICALL OnInputResult(JNIEnv* env, jclass, jint id, jstring text)
    {
        const char* c = env->GetStringUTFChars(text, nullptr);
        std::lock_guard<std::mutex> l(g_results_lock);
        g_results.emplace_back(id, c ? c : "");
        if (c) env->ReleaseStringUTFChars(text, c);
    }

    bool JavaFailed(JNIEnv* env, const char* what)
    {
        if (!env->ExceptionCheck()) return false;
        env->ExceptionDescribe(); env->ExceptionClear();
        loader.Log("Warning: menu: %s failed (Java exception, see logcat).", what);
        return true;
    }

    JNIEnv* InputClass()
    {
        JNIEnv* env = GetJNIEnv ? GetJNIEnv() : nullptr;
        if (!env || g_input) return g_input ? env : nullptr;
        jobject buf = env->NewDirectByteBuffer((void*)ml_input_dex, ml_input_dex_end - ml_input_dex);
        jclass cl = env->FindClass("java/lang/ClassLoader");
        jobject parent = env->CallStaticObjectMethod(cl, env->GetStaticMethodID(cl, "getSystemClassLoader", "()Ljava/lang/ClassLoader;"));
        jclass mem = env->FindClass("dalvik/system/InMemoryDexClassLoader");
        jobject loader_ = JavaFailed(env, "dex") ? nullptr :
            env->NewObject(mem, env->GetMethodID(mem, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V"), buf, parent);
        jstring name = env->NewStringUTF("ml.Input");
        jobject c = loader_ && !JavaFailed(env, "dex loader") ?
            env->CallObjectMethod(loader_, env->GetMethodID(cl, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"), name) : nullptr;
        if (!c || JavaFailed(env, "ml.Input")) return nullptr;
        JNINativeMethod m{ (char*)"onResult", (char*)"(ILjava/lang/String;)V", (void*)&OnInputResult };
        g_input_show = env->GetStaticMethodID((jclass)c, "show", "(Ljava/lang/String;Ljava/lang/String;II)V");
        g_input_restart = env->GetStaticMethodID((jclass)c, "restart", "()V");
        if (env->RegisterNatives((jclass)c, &m, 1) != 0 || JavaFailed(env, "ml.Input natives")) return nullptr;
        g_input = (jclass)env->NewGlobalRef(c);
        return env;
    }

    // kind: 0 text, 1 integer, 2 decimal. done runs on the game thread with what was entered
    void Prompt(const std::string& title, const std::string& value, int kind, std::function<void(const std::string&)> done)
    {
        JNIEnv* env = InputClass();
        if (!env) return;
        const int id = ++g_next_prompt;
        g_prompts[id] = std::move(done);
        jstring t = env->NewStringUTF(title.c_str()), v = env->NewStringUTF(value.c_str());
        env->CallStaticVoidMethod(g_input, g_input_show, t, v, id, kind);
        JavaFailed(env, "keyboard");
        env->DeleteLocalRef(t); env->DeleteLocalRef(v);
    }

    void RunPromptResults()
    {
        std::vector<std::pair<int, std::string>> done;
        { std::lock_guard<std::mutex> l(g_results_lock); done.swap(g_results); }
        for (auto& [id, text] : done)
            if (auto it = g_prompts.find(id); it != g_prompts.end()) { it->second(text); g_prompts.erase(it); }
    }

    void RestartGame()
    {
        if (JNIEnv* env = InputClass()) { env->CallStaticVoidMethod(g_input, g_input_restart); JavaFailed(env, "restart"); }
    }

    struct Row
    {
        void* const* vptr;                  // ActionSelection layout, read by its HandleInput
        const char* key;
        void (*cb)(void* screen, int arg);
        int arg;
        // ours
        text title;
        std::function<std::string()> value;
        std::function<void()> action;
    };

    std::unordered_map<int, Row*> g_rows;   // callback arg -> row
    int g_next_id;
    void* g_vtable[11];                     // copy of the ActionSelection vtable (offset-to-top, typeinfo, 9 methods)

    // ---- Scrolling ----
    constexpr int kVisibleRows = 9;   // as many rows as SelectScreen fits before it starts shrinking them
    struct Scroll { float y = 0, pressY = 0, lastY = 0; bool pressed = false, dragged = false; int selected = -1; };
    std::unordered_map<void*, Scroll> g_scroll;   // screen -> its scroll state
    void* g_screen_vtable[24];                    // CharSelectScreen's (offset-to-top, typeinfo, 22 methods)
    void* g_screen_orig[24];
    struct ScissorRect { float left, bottom, right, top; };   // as SelectScreen::GetScissorRect returns it, in pixels

    template<class F> F Orig(int slot) { return (F)g_screen_orig[2 + slot / 8]; }
    float StartY(void* s) { return Orig<float (*)(void*)>(0x88)(s); }
    float EndY(void* s)   { return Orig<float (*)(void*)>(0x98)(s); }
    uint32_t Count(void* s) { return *(uint32_t*)((uint8_t*)s + 0x24); }
    int& Selected(void* s)  { return *(int*)((uint8_t*)s + 0x40); }
    bool Scrolls(void* s)   { return Count(s) > kVisibleRows; }

    float ScreenYSize(void* s, int) { return (EndY(s) - StartY(s)) / kVisibleRows; }
    float ScreenScrollY(void* s)    { return g_scroll[s].y; }
    bool ScreenIsScrolling(void* s) { return g_scroll[s].dragged; }
    ScissorRect ScreenScissor(void* s)
    {
        if (!Scrolls(s)) return {};   // no clipping, as SelectScreen
        const float h = OS_ScreenGetHeight() / 480.0f, top = StartY(s) * h;
        return { 0, top + (EndY(s) - StartY(s)) * h, float(OS_ScreenGetWidth()), top };
    }

    void ScreenUpdate(void* s, float dt)
    {
        Orig<void (*)(void*, float)>(0x10)(s, dt);
        RunPromptResults();
        Scroll& sc = g_scroll[s];
        const int dev = *lastDevice, state = *(int*)(gMobileMenu + 0xb0 + 4 * dev);
        const float y = *(float*)(gMobileMenu + 0x94 + 8 * dev), row = ScreenYSize(s, 0);
        if (state == 2)   // pressed: a drag may start, if it's on the list
        {
            sc.pressed = y >= StartY(s) && y <= EndY(s);
            sc.pressY = sc.lastY = y; sc.dragged = false;
        }
        else if (state == 3 && sc.pressed)   // held
        {
            if (std::fabs(y - sc.pressY) > row * 0.5f) sc.dragged = true;
            if (sc.dragged) sc.y += y - sc.lastY;
            sc.lastY = y;
        }
        else if (state != 3) sc.pressed = sc.dragged = false;   // the release was handled in Update above
        // a pad or keyboard selection that left the view brings it back
        const int sel = Selected(s);
        if (sel != sc.selected && sel >= 0 && !sc.pressed)
        {
            const float top = sel * row + sc.y, view = EndY(s) - StartY(s);
            if (top < 0) sc.y -= top;
            else if (top + row > view) sc.y -= top + row - view;
        }
        sc.selected = sel;
        sc.y = std::max(std::min(sc.y, 0.0f), std::min(0.0f, (EndY(s) - StartY(s)) - row * Count(s)));
    }

    void ScreenDestroy(void* s) { g_scroll.erase(s); Orig<void (*)(void*)>(0x0)(s); }
    void ScreenDelete(void* s)  { g_scroll.erase(s); Orig<void (*)(void*)>(0x8)(s); }

    void OnRow(void*, int id)
    {
        auto it = g_rows.find(id);
        if (it != g_rows.end() && it->second->action) it->second->action();
    }

    void (*Row_HandleInput)(Row*, void*, float);
    void RowHandleInput(Row* r, void* screen, float dt)
    {
        if (auto it = g_scroll.find(screen); it != g_scroll.end() && it->second.dragged) return;
        Row_HandleInput(r, screen, dt);
    }

    void RowDestroy(Row* r)  { g_rows.erase(r->arg); r->~Row(); }
    void RowDelete(Row* r)   { RowDestroy(r); game_delete(r, sizeof(Row)); }
    const char16_t* RowTitle(Row* r) { return r->title.c_str(); }

    // As SettingSelection::Render: title left in the first 60%, value right-aligned in the rest (no value: full width)
    void RowRender(Row* r, void* screen, float x, float y, float w, float h, float f)
    {
        float ty = y + h * 0.5f - 8.0f - f, th = f * 2.0f + 16.0f, split = r->value ? w * 0.6f : w;   // DrawTextDirect shrinks text to fit
        CRGBA white { 255, 255, 255, 255 };
        DrawTextDirect(screen, r->title.c_str(), 0, 2, &white, true, x, ty, split, th, false, nullptr);
        if (r->value)
        {
            text v = upper(r->value());
            CRGBA c { 240, 240, 240, 255 };
            DrawTextDirect(screen, v.c_str(), 2, 2, &c, true, x + split, ty, w - split, th, false, nullptr);
        }
    }

    void AddRow(void* screen, const std::string& title, std::function<std::string()> value, std::function<void()> action)
    {
        auto* r = new (game_new(sizeof(Row))) Row{ &g_vtable[2], "ML_ROW", &OnRow, ++g_next_id, upper(title),
                                                   std::move(value), std::move(action) };
        g_rows[r->arg] = r;
        SelectScreen_AddItem(screen, r);
    }

    void* NewPage(const char* key, const std::string& title)
    {
        g_text[key] = u16(title);
        void* s = game_new(kScreenSize);
        CharSelectScreen_ctor(s, key, true);
        *(void**)s = &g_screen_vtable[2];
        return s;
    }

    // Pushes a screen as the game does (SettingsScreen::OnDisplayOptions)
    void Open(void* screen)
    {
        uint32_t n = *(uint32_t*)(gMobileMenu + 0x24);
        if (n)
        {
            void* prev = (*(void***)(gMobileMenu + 0x28))[n - 1];
            auto set_previous = (void (*)(void*, void*))(*(void***)screen)[5];
            set_previous(screen, prev);
        }
        if (*(void**)(gMobileMenu + 0x30)) MobileMenu_ProcessPending(gMobileMenu);
        *(void**)(gMobileMenu + 0x30) = screen;
    }

    const char* on_off(bool b) { return b ? "On" : "Off"; }

    // ---- ini editor: the mod's own .ini files, edited in place ----
    // Values change by tapping: 0/1 and true/false toggle; a "{a|b|c}" or "{0=Off|1=On}" in the key's comment
    // (on its line or the comment lines just above) cycles through those; "{min..max}" steps through the range.
    // That is the comment convention Proper Shaders uses for its in-game editor. Anything else is shown only.
    struct IniKey
    {
        size_t line;                        // index in Ini::lines
        size_t vpos, vlen;                  // the value's position in that line
        std::string section, key;
        std::vector<std::pair<std::string, std::string>> options;   // value, label
        double lo = 0, hi = 0; bool range = false, real = false;
        bool number = false;                // a 0/1 that the comments show takes other numbers too (a corner 0-3)
    };
    struct Ini
    {
        std::string path;
        std::vector<std::string> lines;
        std::vector<IniKey> keys;

        std::string value(const IniKey& k) const { return lines[k.line].substr(k.vpos, k.vlen); }
        bool save() const
        {
            FILE* f = fopen(path.c_str(), "w");
            if (!f) return false;
            for (auto& l : lines) { fputs(l.c_str(), f); fputc('\n', f); }
            return fclose(f) == 0;
        }
    };

    std::string trim(std::string s)
    {
        size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    // The "{...}" spec of a comment into options or a range; dependency marks like {+Base.X} and {file} are ignored
    void ParseSpec(IniKey& k, const std::string& comment)
    {
        for (size_t p = comment.find('{'); p != std::string::npos; p = comment.find('{', p + 1))
        {
            size_t e = comment.find('}', p);
            if (e == std::string::npos) return;
            std::string spec = comment.substr(p + 1, e - p - 1);
            if (spec.empty() || spec[0] == '+' || spec == "file") continue;
            if (size_t d = spec.find(".."); d != std::string::npos && spec.find('|') == std::string::npos)
            {
                char* end;
                double a = strtod(spec.c_str(), &end), b = strtod(spec.c_str() + d + 2, nullptr);
                if (end == spec.c_str() + d && b > a) { k.lo = a; k.hi = b; k.range = true; k.real = spec.find('.') < d; return; }
                continue;
            }
            if (spec.find('|') == std::string::npos) continue;
            size_t s = 0;
            while (s <= spec.size())
            {
                size_t bar = spec.find('|', s); if (bar == std::string::npos) bar = spec.size();
                std::string o = trim(spec.substr(s, bar - s));
                size_t eq = o.find('=');
                if (!o.empty()) k.options.emplace_back(trim(o.substr(0, eq)), eq == std::string::npos ? o : trim(o.substr(eq + 1)));
                s = bar + 1;
            }
            return;
        }
    }

    std::shared_ptr<Ini> LoadIni(const std::string& path)
    {
        FILE* f = fopen(path.c_str(), "r");
        if (!f) return nullptr;
        auto ini = std::make_shared<Ini>();
        ini->path = path;
        char buf[1024];
        while (fgets(buf, sizeof(buf), f))
        {
            std::string l = buf;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            ini->lines.push_back(l);
        }
        fclose(f);
        std::string section, above;   // above: the comment lines just before a key
        for (size_t i = 0; i < ini->lines.size(); i++)
        {
            const std::string& l = ini->lines[i];
            std::string t = trim(l);
            if (t.empty()) { above.clear(); continue; }
            if (t[0] == ';' || t[0] == '#') { above += t; continue; }
            if (t[0] == '[') { section = t.substr(1, t.find(']') - 1); above.clear(); continue; }
            size_t eq = l.find('=');
            if (eq == std::string::npos) { above.clear(); continue; }
            IniKey k;
            k.line = i; k.section = section; k.key = trim(l.substr(0, eq));
            size_t cm = l.find(';', eq);
            size_t vs = l.find_first_not_of(" \t", eq + 1), ve = cm == std::string::npos ? l.size() : cm;
            if (vs == std::string::npos || vs > ve) vs = ve;
            while (ve > vs && isspace((unsigned char)l[ve - 1])) ve--;
            k.vpos = vs; k.vlen = ve - vs;
            ParseSpec(k, cm == std::string::npos ? "" : l.substr(cm));
            if (k.options.empty() && !k.range) ParseSpec(k, above);
            // shortcut: a lone digit 2-9 in the comments ("2 bottom left") marks a number; misses "0 to 10"
            const std::string notes = above + (cm == std::string::npos ? "" : l.substr(cm));
            for (size_t c = 0; c < notes.size() && !k.number; c++)
                k.number = notes[c] >= '2' && notes[c] <= '9' && (c == 0 || !isalnum((unsigned char)notes[c - 1]) && notes[c - 1] != '.') &&
                           (c + 1 == notes.size() || !isalnum((unsigned char)notes[c + 1]) && notes[c + 1] != '.' && notes[c + 1] != '%');
            above.clear();
            ini->keys.push_back(std::move(k));
        }
        return ini;
    }

    // The next value of a key on a tap, or "" if it can't be edited here
    std::string NextValue(const IniKey& k, const std::string& v)
    {
        if (!k.options.empty())
        {
            for (size_t i = 0; i < k.options.size(); i++)
                if (!strcasecmp(k.options[i].first.c_str(), v.c_str())) return k.options[(i + 1) % k.options.size()].first;
            return k.options[0].first;
        }
        if (k.range || k.number) return "";   // typed on the keyboard
        if (k.range)
        {
            double step = k.real ? (k.hi - k.lo) / 10 : std::max(1.0, std::floor((k.hi - k.lo) / 16));
            double x = strtod(v.c_str(), nullptr) + step;
            if (x > k.hi + step * 0.01) x = k.lo;
            char b[32];
            if (k.real) snprintf(b, sizeof(b), "%.2f", x); else snprintf(b, sizeof(b), "%d", (int)std::lround(x));
            return b;
        }
        if (v == "0") return "1";
        if (v == "1") return "0";
        if (!strcasecmp(v.c_str(), "true")) return "false";
        if (!strcasecmp(v.c_str(), "false")) return "true";
        return "";
    }

    std::string Label(const IniKey& k, const std::string& v)
    {
        for (auto& o : k.options) if (!strcasecmp(o.first.c_str(), v.c_str())) return o.second;
        if (k.options.empty() && !k.range && !k.number && (v == "0" || v == "1")) return v == "1" ? "On" : "Off";
        return v.size() > 14 ? v.substr(0, 13) + "~" : v;
    }

    // "FastRenderQueue" -> "Fast Render Queue", "OffsetX" -> "Offset X": the rows are shown in capitals
    std::string Words(const std::string& key)
    {
        std::string out;
        for (size_t i = 0; i < key.size(); i++)
        {
            const unsigned char c = key[i], p = i ? key[i - 1] : 0, n = i + 1 < key.size() ? key[i + 1] : 0;
            const bool upper = isupper(c), split = (upper && (islower(p) || (isupper(p) && islower(n)))) ||
                                                   (isdigit(c) && isalpha(p));
            if (split) out += ' ';
            out += c == '_' ? ' ' : char(c);
        }
        return out;
    }

    // The restart row: whether a change made since the start needs one (for `dir`'s plugin, or any if empty)
    void AddRestartRow(void* page, const std::string& dir = "")
    {
        AddRow(page, "Restart game", [dir] { return ml_restart_needed(dir.empty() ? nullptr : dir.c_str()) ? "Needed" : "Not needed"; },
               RestartGame);
    }

    void OpenIniPage(const std::string& path, const std::string& name)
    {
        auto ini = LoadIni(path);
        std::string title = name.size() > 20 ? name.substr(0, 17) + "..." : name;
        void* page = NewPage("ML_INI", title);
        if (!ini) { AddRow(page, "Cannot read this file", nullptr, nullptr); Open(page); return; }
        bool sections = false;
        for (auto& k : ini->keys) if (k.section != ini->keys[0].section) sections = true;
        std::string section = "\x01";
        for (size_t i = 0; i < ini->keys.size(); i++)
        {
            const IniKey& k = ini->keys[i];
            if (sections && k.section != section) AddRow(page, "- " + (section = k.section) + " -", nullptr, nullptr);
            auto value = [ini, i] { return Label(ini->keys[i], ini->value(ini->keys[i])); };
            auto set = [ini, i](const std::string& n) {
                IniKey& k = ini->keys[i];
                ini->lines[k.line].replace(k.vpos, k.vlen, n);
                k.vlen = n.size();
                if (!ini->save()) loader.Log("Warning: menu: could not write \"%s\".", ini->path.c_str());
                else ml_config_written(ini->path.c_str());   // applied now if its plugin takes live settings
            };
            std::function<void()> act;
            if (!NextValue(k, ini->value(k)).empty())
                act = [ini, i, set] { set(NextValue(ini->keys[i], ini->value(ini->keys[i]))); };
            else   // numbers and text: Android's keyboard
                act = [ini, i, set] {
                    const IniKey& k = ini->keys[i];
                    const std::string v = ini->value(k);
                    char* end;
                    strtod(v.c_str(), &end);
                    const bool num = !v.empty() && *end == 0 && v.find_first_of("xX") == std::string::npos &&
                                     !(v.size() > 1 && v[0] == '0' && v[1] != '.');   // "00000078" is a colour
                    const int kind = !num && !k.range ? 0 : (k.real || v.find('.') != std::string::npos) ? 2 : 1;
                    Prompt(Words(k.key), v, kind, [ini, i, set, kind](const std::string& in) {
                        std::string n = trim(in);
                        n = n.substr(0, n.find_first_of(";\r\n"));   // one value, no comment
                        const IniKey& k = ini->keys[i];
                        if (kind)
                        {
                            char* end;
                            double x = strtod(n.c_str(), &end);
                            if (n.empty() || *end) return;   // not a number: keep the old value
                            if (k.range) { x = std::clamp(x, k.lo, k.hi); char b[32];
                                snprintf(b, sizeof b, kind == 2 ? "%g" : "%.0f", x); n = b; }
                        }
                        set(n);
                    });
                };
            AddRow(page, Words(k.key), value, act);
        }
        AddRestartRow(page, path);
        Open(page);
    }

    // The mod's .ini files, in its folder and one folder down (Proper Shaders keeps its in settings/)
    std::vector<std::pair<std::string, std::string>> ModInis(Loader::ModInformation* mod)
    {
        std::vector<std::pair<std::string, std::string>> out;   // path, shown name
        std::string root = ml_path((std::string(loader.gamepath) + mod->GetPath()).c_str());
        if (!root.empty() && root.back() != '/') root += '/';
        std::function<void(const std::string&, const std::string&, int)> scan = [&](const std::string& dir, const std::string& rel, int depth) {
            DIR* d = opendir(dir.c_str());
            if (!d) return;
            while (dirent* e = readdir(d))
            {
                std::string n = e->d_name;
                if (n[0] == '.') continue;
                if (e->d_type == DT_DIR) { if (depth < 1) scan(dir + n + "/", rel + n + "/", depth + 1); continue; }
                if (n.size() > 4 && !strcasecmp(n.c_str() + n.size() - 4, ".ini")) out.emplace_back(dir + n, rel + n);
            }
            closedir(d);
        };
        scan(root, "", 0);
        std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return strcasecmp(a.second.c_str(), b.second.c_str()) < 0; });
        return out;
    }

    void OpenModPage(Loader::ModInformation* mod)
    {
        auto& prof = mod->Parent().Profile();
        std::string name = mod->GetName();
        // The core keeps names lowercased; the PC menu shows them in capitals, truncated
        std::string title = name.size() > 20 ? name.substr(0, 17) + "..." : name;
        for (auto& c : title) c = (char)toupper((unsigned char)c);
        void* page = NewPage("ML_MOD", title);
        AddRow(page, "Enabled", [&prof, name] { return on_off(!prof.IsOnIgnoringList(name)); }, [&prof, name] {
            if (prof.IsOnIgnoringList(name)) prof.UnignoreMod(name); else prof.IgnoreMod(name);
            loader.SaveFolderConfig(); ml_need_restart();
        });
        AddRow(page, "Priority", [&prof, name] { return std::to_string(prof.GetPriority(name)); }, nullptr);
        auto step = [&prof, name, mod](int d) {
            int limit = mod->Parent().GetPriorityLimit();
            prof.SetPriority(name, std::max(1, std::min(limit, prof.GetPriority(name) + d)));
            loader.SaveFolderConfig(); ml_need_restart();
        };
        AddRow(page, "Raise priority +5", nullptr, [step] { step(5); });
        AddRow(page, "Lower priority -5", nullptr, [step] { step(-5); });
        for (auto& ini : ModInis(mod))
        {
            std::string shown = ini.second;
            for (auto& c : shown) c = (char)toupper((unsigned char)c);
            AddRow(page, "Settings " + ini.second, nullptr, [ini, shown] { OpenIniPage(ini.first, shown); });
        }
        AddRestartRow(page);
        Open(page);
    }

    void OpenModsPage()
    {
        void* page = NewPage("ML_MDS", "Mods");
        auto mods = TheMenu::mods().GetModsByName();
        for (auto& ref : mods)
        {
            auto* mod = &ref.get();
            auto& prof = mod->Parent().Profile();
            std::string name = mod->GetName();
            AddRow(page, name, [&prof, name] {
                return prof.IsOnIgnoringList(name) ? std::string("Off") : "On " + std::to_string(prof.GetPriority(name));
            }, [mod] { OpenModPage(mod); });
        }
        if (mods.empty())
            AddRow(page, TheMenu::mods().Profile().IsIgnoringAll() ? "Load mods is off" : "No mods in the modloader folder",
                   nullptr, nullptr);
        Open(page);
    }

    // Debug page: time, weather and the game's own cheats, all through exported CClock/CWeather/CCheat symbols
    void (*Clock_Update)();
    bool g_freeze_time;
    void ClockUpdate() { if (!g_freeze_time) Clock_Update(); }

    const char* kWeather[] = { "Extrasunny LA", "Sunny LA", "Extrasunny smog LA", "Sunny smog LA", "Cloudy LA",
        "Sunny SF", "Extrasunny SF", "Cloudy SF", "Rainy SF", "Foggy SF", "Sunny Vegas", "Extrasunny Vegas",
        "Cloudy Vegas", "Extrasunny country", "Sunny country", "Cloudy country", "Rainy country",
        "Extrasunny desert", "Sunny desert", "Sandstorm desert", "Underwater", "Extra colours 1", "Extra colours 2" };
    constexpr int kWeatherCount = sizeof(kWeather) / sizeof(*kWeather);

    void OpenDebugPage()
    {
        void* page = NewPage("ML_DBG", "Debug");
        auto* hours = ml::sym<uint8_t>("_ZN6CClock18ms_nGameClockHoursE");
        auto* minutes = ml::sym<uint8_t>("_ZN6CClock20ms_nGameClockMinutesE");
        auto* day = ml::sym<uint8_t>("_ZN6CClock10CurrentDayE");
        auto SetClock = (void (*)(uint8_t, uint8_t, uint8_t))ml::sym("_ZN6CClock12SetGameClockEhhh");
        if (hours && minutes && day && SetClock)
        {
            auto add = [=](int m) { int t = (*hours * 60 + *minutes + m) % 1440; SetClock(t / 60, t % 60, *day); };
            AddRow(page, "Time", [=] { char b[8]; snprintf(b, sizeof b, "%02d:%02d", *hours, *minutes); return std::string(b); },
                   [add] { add(60); });
            AddRow(page, "Time +10 minutes", nullptr, [add] { add(10); });
            AddRow(page, "Freeze time", [] { return on_off(g_freeze_time); }, [] {
                if (!Clock_Update && !ml::hook("_ZN6CClock6UpdateEv", &ClockUpdate, &Clock_Update)) return;
                g_freeze_time = !g_freeze_time;
            });
        }
        auto* oldw = ml::sym<int16_t>("_ZN8CWeather14OldWeatherTypeE");
        auto* forced = ml::sym<int16_t>("_ZN8CWeather17ForcedWeatherTypeE");
        auto ForceNow = (void (*)(int16_t))ml::sym("_ZN8CWeather15ForceWeatherNowEs");
        auto Release = (void (*)())ml::sym("_ZN8CWeather14ReleaseWeatherEv");
        if (oldw && forced && ForceNow && Release)
        {
            AddRow(page, "Weather", [=] { return *oldw >= 0 && *oldw < kWeatherCount ? std::string(kWeather[*oldw]) : std::to_string(*oldw); },
                   [=] { ForceNow(int16_t((*oldw + 1) % kWeatherCount)); });
            AddRow(page, "Freeze weather", [=] { return on_off(*forced >= 0); },
                   [=] { if (*forced >= 0) Release(); else ForceNow(*oldw); });
        }
        struct { const char* title; const char* name; } cheats[] = {
            { "Health, armour, money", "_ZN6CCheat22MoneyArmourHealthCheatEv" },
            { "Weapons", "_ZN6CCheat12WeaponCheat1Ev" },
            { "Wanted level down", "_ZN6CCheat20WantedLevelDownCheatEv" },
            { "Wanted level up", "_ZN6CCheat18WantedLevelUpCheatEv" },
            { "Toggle invincibility", "_ZN6CCheat25TogglePlayerInvincibilityEv" },
            { "Toggle never wanted", "_ZN6CCheat14NotWantedCheatEv" },
            { "Toggle jetpack", "_ZN6CCheat12JetpackCheatEv" },
        };
        for (auto& c : cheats)
            if (auto f = (void (*)())ml::sym(c.name)) AddRow(page, c.title, nullptr, f);
        // the same car in front of the player every time, for checking vehicle rendering
        if (auto Spawn = (void (*)(int))ml::sym("_ZN6CCheat12VehicleCheatEi"))
            AddRow(page, "Spawn car (Admiral)", nullptr, [=] { Spawn(445); });
        Open(page);
    }

    void OpenMainPage()
    {
        void* page = NewPage("ML_TTL", "Mod Loader");
        AddRow(page, "Mods", [] { return std::to_string(TheMenu::mods().GetModsByName().size()); }, OpenModsPage);
        AddRow(page, "Load mods", [] { return on_off(!TheMenu::mods().Profile().IsIgnoringAll()); }, [] {
            auto& p = TheMenu::mods().Profile();
            p.SetIgnoreAll(!p.IsIgnoringAll());
            loader.SaveFolderConfig(); ml_need_restart();
        });
        AddRow(page, "Plugins", [] { return on_off(TheMenu::plugins()); },
               [] { TheMenu::plugins() = !TheMenu::plugins(); loader.SaveBasicConfig(); ml_need_restart(); });
        AddRow(page, "Log", [] { return on_off(TheMenu::log()); },
               [] { TheMenu::log() = !TheMenu::log(); loader.SaveBasicConfig(); });
        AddRow(page, "Log file opens", [] { return on_off(ml_get_fileopen_trace()); },
               [] { ml_set_fileopen_trace(!ml_get_fileopen_trace()); loader.SaveBasicConfig(); });
        AddRow(page, "Debug", nullptr, OpenDebugPage);
        AddRestartRow(page);
        Open(page);
    }

    void SettingsScreenHook(void* self)
    {
        SettingsScreen_ctor(self);
        FlowScreen_AddItem(self, "menu_mainsettings", "ML_FEO", OpenMainPage);
    }

    template<class F> bool sym(F*& f, const char* name) { return (f = (F*)ml::sym(name)) != nullptr; }
}

void Loader::StartupMenu()
{
    if (!this->bEnableMenu) return;
    void* vt = nullptr, *svt = nullptr;
    bool ok = sym(game_new, "_Znwm") && sym(game_delete, "_ZdlPvm")
        && sym(FlowScreen_AddItem, "_ZN10FlowScreen7AddItemEPKcS1_PFvvE")
        && sym(CharSelectScreen_ctor, "_ZN16CharSelectScreenC2EPKcb")
        && sym(SelectScreen_AddItem, "_ZN12SelectScreen7AddItemEPNS_13MenuSelectionE")
        && sym(MobileMenu_ProcessPending, "_ZN10MobileMenu14ProcessPendingEv")
        && sym(GetJNIEnv, "_Z24NVThreadGetCurrentJNIEnvv")
        && sym(DrawTextDirect, "_ZN10MenuScreen14DrawTextDirectEPs9TextAligni5CRGBAb9CVector2DS3_bPi")
        && sym(OS_ScreenGetWidth, "_Z17OS_ScreenGetWidthv") && sym(OS_ScreenGetHeight, "_Z18OS_ScreenGetHeightv")
        && (lastDevice = ml::sym<int>("lastDevice")) && (svt = ml::sym("_ZTV16CharSelectScreen"))
        && (gMobileMenu = ml::sym<uint8_t>("gMobileMenu"))
        && (vt = ml::sym("_ZTVN12SelectScreen15ActionSelectionE"));
    if (!ok) { Log("Warning: menu: game symbols not found; the Mod Loader menu is disabled."); return; }

    memcpy(g_vtable, vt, sizeof(g_vtable));
    g_vtable[2 + 0] = (void*)&RowDestroy;
    g_vtable[2 + 1] = (void*)&RowDelete;
    g_vtable[2 + 2] = (void*)&RowRender;
    g_vtable[2 + 5] = (void*)&RowTitle;
    Row_HandleInput = (decltype(Row_HandleInput))g_vtable[2 + 6];
    g_vtable[2 + 6] = (void*)&RowHandleInput;

    memcpy(g_screen_orig, svt, sizeof(g_screen_orig));
    memcpy(g_screen_vtable, svt, sizeof(g_screen_vtable));
    auto slot = [](int offset, auto fn) { g_screen_vtable[2 + offset / 8] = (void*)fn; };
    slot(0x00, &ScreenDestroy); slot(0x08, &ScreenDelete); slot(0x10, &ScreenUpdate);
    slot(0x80, &ScreenScrollY); slot(0x90, &ScreenYSize); slot(0xa0, &ScreenScissor); slot(0xa8, &ScreenIsScrolling);
    g_text["ML_FEO"] = u16("Mod Loader");

    if (!ml::hook("_ZN5CText3GetEPKc", &GetText, &CText_Get)
     || !ml::hook("_ZN14SettingsScreenC2Ev", &SettingsScreenHook, &SettingsScreen_ctor))
        Log("Warning: menu: hooks failed (%s); the Mod Loader menu is disabled.", shadowhook_to_errmsg(shadowhook_get_errno()));
}

void Loader::ShutdownMenu() {}
