// Android replacement for upstream include/modloader/gta3/gta3.hpp: the same detour names, all routed through
// the NvFOpen funnel (see compat/modloader/util/detour.hpp). The PC function prototypes no longer matter.
#pragma once
#include <modloader/util/detour.hpp>

namespace modloader
{
    namespace dtraits
    {
        template<int Arg>
        struct base
        {
            static const char* what() { return ""; };
            static const int arg = Arg;
        };

        using LoadTxd = base<2>;
        using OpenFile = base<1>;
        using LoadFile = base<1>;
        using SaOpenOr3VcLoadFileDetour = base<1>;
        using RwStreamOpen = base<3>;
        using CreateVideoPlayer = base<2>;
        using ReadAndInterpretTrackFile = base<1>;
        using WinCreateFileA = base<1>;
        using LoadAtomic2Return = base<1>;
    };

    template<uintptr_t addr, class Traits = dtraits::LoadTxd>                   using LoadTxdDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::OpenFile>                  using OpenFileDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::LoadFile>                  using LoadFileDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::SaOpenOr3VcLoadFileDetour> using SaOpenOr3VcLoadFileDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::RwStreamOpen>              using RwStreamOpenDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::CreateVideoPlayer>         using CreateVideoPlayerDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::ReadAndInterpretTrackFile> using ReadAndInterpretTrackFileDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::WinCreateFileA>            using WinCreateFileA = basic_file_detour<addr, Traits>;
    template<uintptr_t addr, class Traits = dtraits::LoadAtomic2Return>         using LoadAtomic2ReturnDetour = basic_file_detour<addr, Traits>;
    template<uintptr_t addr> using Gta3LoadIfpDetour = LoadAtomic2ReturnDetour<addr>;
}
