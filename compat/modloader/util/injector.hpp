// Android replacement for upstream's x86 injector wrapper (include/modloader/util/injector.hpp + deps/injector).
// PC addresses are translated by ml_sites.hpp into exported libGame.so symbols:
//  - cstd/thiscall<Sig>::call<addr>(...)  calls the export;
//  - function_hooker<addr, Sig> hooks the whole exported function (ShadowHook). On PC it replaced one call site;
//    hooking the callee affects every caller, which is what the plugins here want.
// Raw memory access (mem_ptr, ReadMemory, WriteMemory, scoped_nop, ...) is deliberately absent: those plugin sites
// are rewritten by hand under __ANDROID__, so the compiler finds every one of them.
#pragma once
#include <modloader/modloader.hpp>
#include "../../ml_hook.hpp"
#include "../../ml_sites.hpp"
#include <shadowhook.h>
#include <android/log.h>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <vector>

#define xVc(addr)  ((addr) + 0x04000000)
#define xIII(addr) ((addr) + 0x06000000)
#define xSa(addr)  (addr)

namespace injector
{
    inline void* site_symbol(uintptr_t addr)
    {
        auto* s = ml_find_site(addr);
        void* p = (s && s->sym) ? ml::sym<void>(s->sym) : nullptr;
        if (!p) __android_log_print(ANDROID_LOG_WARN, "modloader", "no Android symbol for PC site 0x%lX", (unsigned long)addr);
        return p;
    }

    // Pointer to an exported game global named by the site table (never to code: no byte patching on Android)
    struct mem_ptr
    {
        void* p;
        explicit mem_ptr(uintptr_t addr) : p(site_symbol(addr)) {}
        template<class T = void> T* get() const { return (T*)p; }
    };

    template<class Prototype> struct cstd;
    template<class Ret, class... Args> struct cstd<Ret(Args...)>
    {
        template<uintptr_t addr> static Ret call(Args... args)
        {
            static auto fn = (Ret(*)(Args...)) site_symbol(addr);
            if (!fn) return Ret();
            return fn(args...);
        }
        static Ret call(uintptr_t addr, Args... args)
        {
            auto fn = (Ret(*)(Args...)) site_symbol(addr);
            if (!fn) return Ret();
            return fn(args...);
        }
    };
    // arm64 passes 'this' as the first argument, like a plain function
    template<class Prototype> struct thiscall : cstd<Prototype> {};

    class scoped_base
    {
        public:
            virtual ~scoped_base() {}
            virtual void restore() = 0;
    };

    // Same chaining as upstream's function_hooker_manager: several hookers of one site run in order,
    // each receiving the next one as its "original".
    template<class ToManage, class Ret, class... Args>
    class function_hooker_manager
    {
            using func_type    = typename ToManage::func_type;
            using functor_type = typename ToManage::functor_type;
            using assoc_type   = std::list<std::pair<const ToManage*, functor_type>>;

            Ret (*original)(Args...) = nullptr;
            void* stub = nullptr;
            assoc_type assoc;

            typename assoc_type::iterator find_assoc(const ToManage& owner)
            {
                for (auto it = assoc.begin(); it != assoc.end(); ++it) if (it->first == &owner) return it;
                return assoc.end();
            }

            static Ret thunk(Args... args) { return call_hooks(args...); }

        public:
            static Ret call_hooks(Args&... args)
            {
                auto& m = *instance();
                func_type next = [&m](Args... a) -> Ret { return m.original(a...); };
                for (auto& pair : m.assoc)
                {
                    auto functor = pair.second;
                    next = [functor, next](Args... a) -> Ret { return functor(next, a...); };
                }
                return next(args...);
            }

            void make_call(const ToManage& hooker, functor_type functor)
            {
                auto it = find_assoc(hooker);
                if (it != assoc.end()) it->second = std::move(functor);
                else assoc.emplace_back(&hooker, std::move(functor));
                if (!stub)
                {
                    auto* s = ml_find_site(ToManage::addr);
                    if (s && s->sym)
                        stub = shadowhook_hook_sym_name(ml::game_lib, s->sym, (void*)&thunk, (void**)&original);
                    if (!stub)
                        __android_log_print(ANDROID_LOG_WARN, "modloader", "could not hook PC site 0x%lX", (unsigned long)ToManage::addr);
                }
            }
            void restore()
            {
                if (stub) { shadowhook_unhook(stub); stub = nullptr; }
                assoc.clear();
            }
            void replace(const ToManage& from, const ToManage& to)
            {
                auto it = find_assoc(from);
                if (it != assoc.end()) { auto f = std::move(it->second); assoc.erase(it); make_call(to, std::move(f)); }
            }
            void remove(const ToManage& hooker)
            {
                auto it = find_assoc(hooker);
                if (it != assoc.end()) { assoc.erase(it); if (assoc.empty()) restore(); }
            }
            static std::shared_ptr<function_hooker_manager> instance()
            {
                static auto p = std::shared_ptr<function_hooker_manager>(new function_hooker_manager());
                return p;
            }
    };

    template<uintptr_t addr1, class Prototype> class function_hooker;
    template<uintptr_t addr1, class Ret, class... Args>
    class function_hooker<addr1, Ret(Args...)> : public scoped_base
    {
        public:
            static const uintptr_t addr = addr1;
            using func_type    = std::function<Ret(Args...)>;
            using functor_type = std::function<Ret(func_type, Args&...)>;
            using manager_type = function_hooker_manager<function_hooker, Ret, Args...>;

        private:
            bool has_call = false;
            std::shared_ptr<manager_type> manager;

        public:
            function_hooker() : manager(manager_type::instance()) {}
            function_hooker(const function_hooker&) = delete;
            function_hooker& operator=(const function_hooker&) = delete;
            function_hooker(function_hooker&& rhs) : has_call(rhs.has_call), manager(rhs.manager) { manager->replace(rhs, *this); rhs.has_call = false; }
            function_hooker& operator=(function_hooker&& rhs)
            {
                manager->replace(rhs, *this); has_call = rhs.has_call; rhs.has_call = false; return *this;
            }
            virtual ~function_hooker() { this->restore(); }

            void make_call(functor_type functor) { has_call = true; manager->make_call(*this, std::move(functor)); }
            void restore() override { if (has_call) { has_call = false; manager->remove(*this); } }
            bool has_hooked() { return has_call; }
    };
    template<uintptr_t addr, class Prototype> using function_hooker_thiscall = function_hooker<addr, Prototype>;
    template<uintptr_t addr, class Prototype> using function_hooker_stdcall  = function_hooker<addr, Prototype>;

    template<class T, class F> inline T make_function_hook(F functor)
    {
        T a; a.make_call(std::move(functor)); return a;
    }
    template<class T> inline T& add_static_hook(T&& hooker)
    {
        static std::list<T> a;
        return *a.emplace(a.end(), std::move(hooker));
    }
    template<class T, class F> inline T& make_static_hook(F functor)
    {
        return add_static_hook(make_function_hook<T>(std::move(functor)));
    }
}

namespace modloader
{
    using namespace injector;

    // Upstream asks "which game is this?"; this port only runs GTA SA Android.
    struct game_version_manager
    {
        bool IsSA() const  { return true; }
        bool IsVC() const  { return false; }
        bool IsIII() const { return false; }
        bool IsSteam() const { return false; }
    };
    static game_version_manager gvm;
}
