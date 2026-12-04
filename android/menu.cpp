// Android counterpart of upstream extras/gta3/menu.cpp (the PC "Mod Loader" options page), built natively from the
// game's own menu classes, so it looks and handles input (touch, pad, keyboard) like every other options page:
//   Options -> "Mod Loader" tile (FlowScreen::AddItem in the hooked SettingsScreen constructor)
//     -> Mod Loader page (CharSelectScreen): Mods, Load mods, Plugins, Log, Log file opens
//        -> Mods page: one row per mod (state and priority) -> mod page: Enabled, Priority, Raise/Lower priority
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

    void OnRow(void*, int id)
    {
        auto it = g_rows.find(id);
        if (it != g_rows.end() && it->second->action) it->second->action();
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
            loader.SaveFolderConfig();
        });
        AddRow(page, "Priority", [&prof, name] { return std::to_string(prof.GetPriority(name)); }, nullptr);
        auto step = [&prof, name, mod](int d) {
            int limit = mod->Parent().GetPriorityLimit();
            prof.SetPriority(name, std::max(1, std::min(limit, prof.GetPriority(name) + d)));
            loader.SaveFolderConfig();
        };
        AddRow(page, "Raise priority +5", nullptr, [step] { step(5); });
        AddRow(page, "Lower priority -5", nullptr, [step] { step(-5); });
        AddRow(page, "Applies when the game starts", nullptr, nullptr);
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

    void OpenMainPage()
    {
        void* page = NewPage("ML_TTL", "Mod Loader");
        AddRow(page, "Mods", [] { return std::to_string(TheMenu::mods().GetModsByName().size()); }, OpenModsPage);
        AddRow(page, "Load mods", [] { return on_off(!TheMenu::mods().Profile().IsIgnoringAll()); }, [] {
            auto& p = TheMenu::mods().Profile();
            p.SetIgnoreAll(!p.IsIgnoringAll());
            loader.SaveFolderConfig();
        });
        AddRow(page, "Plugins", [] { return on_off(TheMenu::plugins()); },
               [] { TheMenu::plugins() = !TheMenu::plugins(); loader.SaveBasicConfig(); });
        AddRow(page, "Log", [] { return on_off(TheMenu::log()); },
               [] { TheMenu::log() = !TheMenu::log(); loader.SaveBasicConfig(); });
        AddRow(page, "Log file opens", [] { return on_off(ml_get_fileopen_trace()); },
               [] { ml_set_fileopen_trace(!ml_get_fileopen_trace()); loader.SaveBasicConfig(); });
        AddRow(page, "Changes apply when the game starts", nullptr, nullptr);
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
    void* vt = nullptr;
    bool ok = sym(game_new, "_Znwm") && sym(game_delete, "_ZdlPvm")
        && sym(FlowScreen_AddItem, "_ZN10FlowScreen7AddItemEPKcS1_PFvvE")
        && sym(CharSelectScreen_ctor, "_ZN16CharSelectScreenC2EPKcb")
        && sym(SelectScreen_AddItem, "_ZN12SelectScreen7AddItemEPNS_13MenuSelectionE")
        && sym(MobileMenu_ProcessPending, "_ZN10MobileMenu14ProcessPendingEv")
        && sym(DrawTextDirect, "_ZN10MenuScreen14DrawTextDirectEPs9TextAligni5CRGBAb9CVector2DS3_bPi")
        && (gMobileMenu = ml::sym<uint8_t>("gMobileMenu"))
        && (vt = ml::sym("_ZTVN12SelectScreen15ActionSelectionE"));
    if (!ok) { Log("Warning: menu: game symbols not found; the Mod Loader menu is disabled."); return; }

    memcpy(g_vtable, vt, sizeof(g_vtable));
    g_vtable[2 + 0] = (void*)&RowDestroy;
    g_vtable[2 + 1] = (void*)&RowDelete;
    g_vtable[2 + 2] = (void*)&RowRender;
    g_vtable[2 + 5] = (void*)&RowTitle;
    g_text["ML_FEO"] = u16("Mod Loader");

    if (!ml::hook("_ZN5CText3GetEPKc", &GetText, &CText_Get)
     || !ml::hook("_ZN14SettingsScreenC2Ev", &SettingsScreenHook, &SettingsScreen_ctor))
        Log("Warning: menu: hooks failed (%s); the Mod Loader menu is disabled.", shadowhook_to_errmsg(shadowhook_get_errno()));
}

void Loader::ShutdownMenu() {}
