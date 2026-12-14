cmake_minimum_required(VERSION 3.22)
project(modloader C CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---- ShadowHook (inline hooks), linked statically ----
set(SH ${CMAKE_CURRENT_LIST_DIR}/third_party/shadowhook/shadowhook/src/main/cpp)
file(GLOB SH_SRC ${SH}/*.c ${SH}/arch/arm64/*.c ${SH}/arch/arm64/*.S ${SH}/common/*.c ${SH}/third_party/*/*.c)
add_library(shadowhook STATIC ${SH_SRC})
target_include_directories(shadowhook PRIVATE ${SH} ${SH}/arch/arm64 ${SH}/common ${SH}/third_party/xdl ${SH}/third_party/bsd ${SH}/third_party/lss
                                     PUBLIC ${SH}/include)
target_compile_options(shadowhook PRIVATE -Os -ffunction-sections -fdata-sections)
# ShadowHook dlopens this empty helper at init (linker ctor/dtor hooks); it must ship next to libmodloader.so.
add_library(shadowhook_nothing SHARED ${SH}/nothing/sh_nothing.c)
target_compile_options(shadowhook_nothing PRIVATE -Oz -fno-ident -fno-unwind-tables -fno-asynchronous-unwind-tables)
target_link_options(shadowhook_nothing PRIVATE -Wl,-z,max-page-size=16384 -Wl,--strip-all -Wl,--as-needed -Wl,--hash-style=sysv
                    -Wl,--build-id=none -nostdlib -nostartfiles -nodefaultlibs)

# ---- Mod Loader core (upstream, unchanged except __ANDROID__ branches) ----
set(UP ${CMAKE_CURRENT_LIST_DIR})
add_library(modloader SHARED
    ${UP}/src/core/config.cpp
    ${UP}/src/core/folder.cpp
    ${UP}/src/core/loader.cpp
    ${UP}/src/core/logging.cpp
    ${UP}/src/core/modinfo.cpp
    ${UP}/src/core/plugins.cpp
    ${UP}/src/core/profiles.cpp
    ${UP}/src/core/shared.cpp
    ${UP}/src/core/wildcard.cpp
    android/entry.cpp
    android/exception.cpp
    android/fileopen.cpp
    android/menu.cpp
    android/platform.cpp
    android/watcher.cpp
)
# compat/ first: it shadows windows.h and the x86 injector headers.
# Default configs that the PC release zip ships in modloader/.data/, embedded and written on startup (android/entry.cpp).
set(ML_INI_H "${CMAKE_CURRENT_BINARY_DIR}/gen/ml_default_ini.h")
set(_ini "")
foreach(f config.ini.0 modloader.ini.0 plugins.ini.0)
    file(READ ${UP}/doc/config/${f} _c)
    string(APPEND _ini "{ \"${f}\", R\"ML_INI(${_c})ML_INI\" },\n")
endforeach()
file(WRITE ${ML_INI_H} "${_ini}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${UP}/doc/config/config.ini.0 ${UP}/doc/config/modloader.ini.0 ${UP}/doc/config/plugins.ini.0)

target_include_directories(modloader PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/gen
    compat ${UP}/include ${UP}/src/core ${UP}/src/shared ${UP}/deps/utf8-cpp/source)
target_compile_definitions(modloader PRIVATE MODLOADER_ANDROID=1)
# ml.Input for the menu, embedded with .incbin (tools/build_input_dex.sh rebuilds it)
target_compile_definitions(modloader PRIVATE ML_INPUT_DEX="${CMAKE_CURRENT_SOURCE_DIR}/android/java/input.dex")
set_source_files_properties(android/menu.cpp PROPERTIES OBJECT_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/android/java/input.dex)
target_compile_options(modloader PRIVATE -include windows.h -fexceptions -frtti -Wno-everything)
target_link_libraries(modloader shadowhook log android)
add_dependencies(modloader shadowhook_nothing)
target_link_options(modloader PRIVATE -Wl,-z,max-page-size=16384)

# ---- Plugins: upstream sources, built as libstd.<name>.so and loaded from the APK's lib dir ----
function(ml_plugin name)
    add_library(${name} SHARED ${ARGN})
    set_target_properties(${name} PROPERTIES OUTPUT_NAME ${name} PREFIX "lib")
    target_include_directories(${name} PRIVATE
        compat ${UP}/include ${UP}/src/shared ${UP}/src/shared/stdinc/gta3 ${UP}/deps/utf8-cpp/source)
    target_compile_options(${name} PRIVATE -include windows.h -fexceptions -frtti -Wno-everything)
    target_link_libraries(${name} modloader shadowhook log)   # modloader: ml_add_open_transform
    target_link_options(${name} PRIVATE -Wl,-z,max-page-size=16384)
endfunction()

ml_plugin(std.scm  ${UP}/src/plugins/gta3/std.scm/scm.cpp)
ml_plugin(std.text ${UP}/src/plugins/gta3/std.text/text.cpp)
ml_plugin(std.stream android/std.stream.cpp)   # Android rewrite: mod files packed into a cache IMG read before the game's
target_link_libraries(std.stream z)   # PNG output of converted .txd textures
ml_plugin(std.fx android/std.fx.cpp)   # Android rewrite: models/ loose files by name; its .txd part is std.stream's
ml_plugin(std.asi android/std.asi.cpp)   # Android rewrite: dlopen .so mods (copied out of noexec storage)
# libAML.so: AML host for AML mods (std.asi loads it first); shadowhook/xdl come from libmodloader.so (one hook engine)
add_library(AML SHARED android/aml.cpp)
target_include_directories(AML PRIVATE third_party/aml ${SH}/include ${SH}/third_party/xdl)
target_compile_options(AML PRIVATE -fvisibility=hidden -Wno-everything)
target_link_libraries(AML modloader log z)
target_link_options(AML PRIVATE -Wl,-z,max-page-size=16384)
add_dependencies(std.asi AML)
ml_plugin(std.bank android/std.bank.cpp)   # Android rewrite: sfx + stream entries of the .osw archives (std.bank + std.tracks)
file(GLOB STD_DATA_SRC ${UP}/src/plugins/gta3/std.data/*.cpp ${UP}/src/plugins/gta3/std.data/data_traits/*.cpp)
ml_plugin(std.data ${STD_DATA_SRC})
# Boost 1.59 (vendored by upstream) still uses std::auto_ptr / unary_function, removed in C++17 libc++
target_compile_definitions(std.data PRIVATE _LIBCPP_ENABLE_CXX17_REMOVED_FEATURES _LIBCPP_ENABLE_CXX17_REMOVED_AUTO_PTR _LIBCPP_ENABLE_CXX17_REMOVED_UNARY_BINARY_FUNCTION)
# datalib is MSVC-flavoured C++ (missing typename/template keywords): let clang accept it as MSVC did
target_compile_options(std.data PRIVATE -fms-compatibility -fms-compatibility-version=19.40 -fdelayed-template-parsing)
target_include_directories(std.data BEFORE PRIVATE ${UP}/src/plugins/gta3/std.data ${UP}/deps/boost ${UP}/deps/cereal/include ${UP}/deps/tinympl ${UP}/src/shared/game/gta3)
