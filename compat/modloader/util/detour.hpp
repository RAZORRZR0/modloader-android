// Android replacement for upstream include/modloader/util/detour.hpp.
// On PC a file detour hooked one call site of the game and swapped the path argument there.
// On Android every game read goes through NvFOpen, which the core hooks once (android/fileopen.cpp); a detour
// registers a transformer there instead. ml_sites.hpp says which game paths the PC call site opened, so a
// detour only answers for those. file_overrider below is upstream's, unchanged.
#pragma once
#include <modloader/modloader.hpp>
#include <modloader/util/injector.hpp>
#include <modloader/util/path.hpp>
#include <ml_android.h>
#include <fnmatch.h>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace modloader
{
    struct tag_detour_t {};
    static const tag_detour_t tag_detour;

    struct tag_many_detour_t {};
    static const tag_many_detour_t tag_many_detour;

    // Does 'path' match one of the '|'-separated patterns (case-insensitive)?
    inline bool ml_path_matches(const char* patterns, const char* path)
    {
        std::string p(patterns);
        for (size_t i = 0; i <= p.size();)
        {
            size_t j = p.find('|', i); if (j == p.npos) j = p.size();
            if (!fnmatch(p.substr(i, j - i).c_str(), path, FNM_CASEFOLD)) return true;
            i = j + 1;
        }
        return false;
    }

    template<uintptr_t addr, class Traits>
    struct basic_file_detour : public scoped_base
    {
        protected:
            std::string path;                                        // setfile() override, used without a transform
            std::function<std::string(std::string)> transform, postransform;
            bool registered = false;

            // Runs on whichever game thread opens a file
            static const char* thunk(void* ctx, const char* game_path)
            {
                auto* self = (basic_file_detour*)ctx;
                static const ml_site* site = ml_find_site(addr);
                if (!site || !site->paths || !ml_path_matches(site->paths, game_path)) return nullptr;

                std::string arg = game_path;
                if (site->basename) arg = arg.substr(GetLastPathComponent(arg));

                thread_local std::string result;
                result = self->transform ? self->transform(arg) : self->path;
                if (!result.empty() && self->postransform) result = self->postransform(std::move(result));
                if (!result.empty() && plugin_ptr && Traits::what()[0])
                    plugin_ptr->Log("Loading custom %s \"%s\"", Traits::what(), result.c_str());
                return result.c_str();
            }

        public:
            basic_file_detour() = default;
            explicit basic_file_detour(std::function<std::string(std::string)> on_transform) { OnTransform(std::move(on_transform)); }
            basic_file_detour(const basic_file_detour&) = delete;
            basic_file_detour& operator=(const basic_file_detour&) = delete;
            basic_file_detour(basic_file_detour&& rhs)
                : path(std::move(rhs.path)), transform(std::move(rhs.transform)), postransform(std::move(rhs.postransform))
            {
                if (rhs.registered) { rhs.restore(); make_call(); }   // the funnel holds 'this', so re-register
            }
            basic_file_detour& operator=(basic_file_detour&& rhs)
            {
                bool was = rhs.registered; rhs.restore();
                path = std::move(rhs.path); transform = std::move(rhs.transform); postransform = std::move(rhs.postransform);
                if (was) make_call();
                return *this;
            }
            ~basic_file_detour() { restore(); }

            void make_call()
            {
                if (registered) return;
                if (!ml_find_site(addr) && plugin_ptr)
                    plugin_ptr->Log("Warning: file detour for PC site 0x%X has no Android mapping; it will not apply", (unsigned)addr);
                ml_add_open_transform(&thunk, this);
                registered = true;
            }
            void restore() override
            {
                if (registered) { ml_remove_open_transform(&thunk, this); registered = false; }
            }
            bool has_hooked() { return registered; }

            void setfile(std::string p) { make_call(); path = std::move(p); }
            void OnTransform(std::function<std::string(std::string)> f) { transform = std::move(f); }
            void OnPosTransform(std::function<std::string(std::string)> f) { postransform = std::move(f); }
    };

    /*
        file overrider
            Made to easily override some game file
            Works better in conjunction with a file detour (basic_file_detour)
    */
    struct file_overrider
    {
        protected:
            using injection_list_t = std::vector<std::unique_ptr<scoped_base>>;

            injection_list_t injections;                    // List of injections attached to this overrider
            const modloader::file* file = nullptr;          // The file being used as overrider
            bool bCanReinstall = false;                     // Can this overrider get reinstalled?
            bool bCanUninstall = false;                     // Can this overrider get uninstalled?

            // Reinitialization time
            bool bReinitAfterStart = false;                 // Should call Reinit after game startup? (The game screen is there)
            bool bReinitAfterLoad = false;                  // Should call Reinit after game load? (After loading screen)

            // Events
            std::function<void(const modloader::file*)> mOnChange;      // Called when the file changes
            std::function<void(const modloader::file*)> mInstallHook;   // Install (or reinstall, or uninstall if file is null) hook for file
            std::function<void()>                       mReload;        // Reload the file on the game

        public:
            file_overrider() = default;                 
            file_overrider(const file_overrider&) = delete;     // cba to implement those
            file_overrider(file_overrider&&) = delete;          // ^^

            // Injections accessors
            size_t NumInjections() { return injections.size(); }
            scoped_base& GetInjection(size_t i) { return *injections.at(i); }
            
            // Checks if at this point of the game execution we can install stuff
            bool CanInstall()
            {
                return (!plugin_ptr->loader->has_game_started || bCanReinstall);
            }

            // Checks if at this point of the game execution we can uninstall stuff
            bool CanUninstall()
            {
                return (!plugin_ptr->loader->has_game_started || bCanUninstall);
            }

            // Call to install/reinstall/uninstall the file (no file should be installed)
            bool InstallFile(const modloader::file& file)
            {
                if(this->CanInstall())
                    return PerformInstall(&file);
                return false;
            }

            //
            bool Refresh()
            {
                return ReinstallFile();
            }

            // Reinstall the currently installed file
            bool ReinstallFile()
            {
                // Can reinstall if the game hasn't started or if we can reinstall this kind
                if(this->CanInstall())
                    return PerformInstall(this->file);
                return false;
            }

            // Uninstall the currently installed file
            bool UninstallFile()
            {
                // Can uninstall if the game hasn't started or if we can uninstall this kind
                if(this->CanUninstall())
                    return PerformInstall(nullptr);
                return false;
            }

            // Set functor to call when it's necessary to install a hook for a file
            void OnHook(std::function<void(const modloader::file*)> fun)
            {
                this->mInstallHook = std::move(fun);
            }

            // Set functor to call when it's necessary to reload the file
            void OnReload(std::function<void()> fun)
            {
                this->mReload = std::move(fun);
            }

            // Set functor to call whenevr the file changes
            void OnChange(std::function<void(const modloader::file*)> fun)
            {
                this->mOnChange = std::move(fun);
            }

            // Set the file detourer (important to call, otherwise no effect will happen)
            // This overrides OnHook
            template<class ...Args> void SetFileDetourTuple(const std::tuple<Args...>& ddtuple)
            {
                using tuple_type = std::tuple<Args...>;
                static const size_t tuple_size = std::tuple_size<tuple_type>::value;

                this->injections.resize(tuple_size);
                HlpSetFileDetour<tuple_type>(std::integral_constant<size_t, 0>(), ddtuple);

                OnHook([this](const modloader::file* f)
                {
                    Hlp_SetFile<tuple_type>(std::integral_constant<size_t, 0>(), f);
                });
            }

            template<class ...Args> void SetFileDetour(Args&&... args)
            {
                return SetFileDetourTuple(std::forward_as_tuple(std::forward<Args>(args)...));
            }

            // Optionally set up the calls for all detours even if no file has been received to override
            template<class... Detours>
            void MakeCallForAllDetours()
            {
                using tuple_type = std::tuple<Detours...>;
                Hlp_MakeCall<tuple_type>(std::integral_constant<size_t, 0>());
            }

        public: // Helpers for construction
            // Pack of basic boolean states to help the initialization of this object
            struct params
            {
                bool bCanReinstall, bCanUninstall, bReinitAfterStart, bReinitAfterLoad;
                
                params(bool bCanReinstall, bool bCanUninstall, bool bReinitAfterStart, bool bReinitAfterLoad) :
                    bCanReinstall(bCanReinstall), bCanUninstall(bCanUninstall), bReinitAfterStart(bReinitAfterStart), bReinitAfterLoad(bReinitAfterLoad)
                {}

                params(std::nullptr_t) : params(false, false, false, false)
                {}
            };

            file_overrider& SetParams(const params& p)
            {
                this->bCanReinstall     = p.bCanReinstall;
                this->bCanUninstall     = p.bCanUninstall;
                this->bReinitAfterStart = p.bReinitAfterStart;
                this->bReinitAfterLoad  = p.bReinitAfterLoad;
                return *this;
            }


            // Constructor - only params, more liberty
            file_overrider(const params& p) :
                bCanReinstall(p.bCanReinstall), bCanUninstall(p.bCanUninstall), bReinitAfterStart(p.bReinitAfterStart), bReinitAfterLoad(p.bReinitAfterLoad)
            {}

            // Constructor - Quickly setup the entire file overrider based on a detourer
            template<class DetourType>
            file_overrider(tag_detour_t, const params& p, DetourType detour, std::function<void()> reload) :
                file_overrider(tag_detour, p, std::move(detour))
            {
                this->OnReload(std::move(reload));
            }

            // Constructor - Quickly setup the entire file overrider based on many detourers
            template<class... Detours>
            file_overrider(tag_detour_t, const params& p, const std::tuple<Detours...>& detours,  std::function<void()> reload) :
                file_overrider(tag_detour, p, detours)
            {
                this->OnReload(std::move(reload));
            }

            // Constructor - Quickly setup the entire file overrider based on a detourer
            template<class DetourType>
            file_overrider(tag_detour_t, const params& p, DetourType detour) :
                file_overrider(p)
            {
                this->SetFileDetour(std::move(detour));
            }

            // Constructor - Quickly setup the entire file overrider based on many detourers
            template<class... Detours>
            file_overrider(tag_detour_t, const params& p, const std::tuple<Detours...>& detours) :
                file_overrider(p)
            {
                this->SetFileDetourTuple(detours);
            }

            // Installs the necessary hooking to load the specified file
            // (done automatically but you can call it manually if you want to always have the hook in place)
            void InstallHook()
            {
                if(mInstallHook) mInstallHook(this->file);
            }

        protected:
            // Perform a install for the specified file, if null, it will uninstall the currently installed file
            bool PerformInstall(const modloader::file* file)
            {
                this->file = file;
                if(mOnChange) mOnChange(this->file);
                InstallHook(); TryReload();
                return true;
            }

            // Tries to reload (if necessary) the current file
            void TryReload()
            {
                // Go ahead only if we have a reload functor and the game has booted up
                if(mReload && plugin_ptr->loader->has_game_started)
                {
                    if(plugin_ptr->loader->has_game_loaded)
                    {
                        // Can reload after game load?
                        if(bReinitAfterLoad) mReload();
                    }
                    else
                    {
                        // Can reload after game startup?
                        if(bReinitAfterStart) mReload();
                    }
                }
            }

        protected:

            // android: upstream's overload pairs are ambiguous to clang; same recursion with if constexpr
            template<class Tuple, size_t I>
            void Hlp_SetFile(std::integral_constant<size_t, I>, const modloader::file* f)
            {
                if constexpr (I < std::tuple_size<Tuple>::value)
                {
                    using T = std::decay_t<typename std::tuple_element<I, Tuple>::type>;
                    T& detourer = static_cast<T&>(GetInjection(I));
                    detourer.setfile(f? f->filepath() : "");
                    Hlp_SetFile<Tuple>(std::integral_constant<size_t, I+1>(), f);
                }
            }

            template<class Tuple, size_t I>
            void Hlp_MakeCall(std::integral_constant<size_t, I>)
            {
                if constexpr (I < std::tuple_size<Tuple>::value)
                {
                    using T = std::decay_t<typename std::tuple_element<I, Tuple>::type>;
                    T& detourer = static_cast<T&>(GetInjection(I));
                    detourer.make_call();
                    Hlp_MakeCall<Tuple>(std::integral_constant<size_t, I+1>());
                }
            }

            template<class Tuple, size_t I>
            void HlpSetFileDetour(std::integral_constant<size_t, I>, const Tuple& tuple)
            {
                if constexpr (I < std::tuple_size<Tuple>::value)
                {
                    using Arg = typename std::tuple_element<I, Tuple>::type;
                    injections.at(I).reset(new std::decay_t<Arg>(std::forward<Arg>(std::get<I>(tuple))));
                    HlpSetFileDetour<Tuple>(std::integral_constant<size_t, I+1>(), tuple);
                }
            }

    };

}
