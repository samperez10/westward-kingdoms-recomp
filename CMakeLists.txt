cmake_minimum_required(VERSION 3.22)
project(westward_kingdoms_recomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(WW_GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH
    "Directory produced by tools/wwk_lift.py")
set(WW_ASSETS "" CACHE PATH "Retail Westward Kingdoms directory (host tests only)")

file(GLOB WW_LIFTED_SRCS "${WW_GEN_DIR}/exe/recomp_*.c")
list(SORT WW_LIFTED_SRCS)

if(NOT WW_LIFTED_SRCS)
    message(FATAL_ERROR
        "No lifted code in ${WW_GEN_DIR}/exe.\n"
        "Generate it first:\n"
        "  python3 tools/verify_assets.py --dir \"<retail dir>\"\n"
        "  python3 tools/wwk_lift.py \"<retail dir>/Westward_Kingdoms.exe\" -o generated --retail-dir \"<retail dir>\"")
endif()

set(WW_RUNTIME_SRCS
    runtime/wwk_dispatch.c
    runtime/wwk_modules.c
    runtime/wwk_vfs.c
    runtime/wwk_win32_core.c
    runtime/wwk_win32_ext.c
    runtime/wwk_gdi.c
    runtime/wwk_gl.c
    runtime/wwk_al.c
    runtime/wwk_simd.c
    runtime/wwk_hooks.c
)

# Lifted x86 is aliasing-hostile by construction; never relax -fno-strict-aliasing.
set(WW_OPT_LEVEL "-O3" CACHE STRING "Compiler optimization level for wwk_lifted and wwk_runtime")

set(WW_COMMON_CFLAGS
    ${WW_OPT_LEVEL}
    -fno-strict-aliasing
    -fomit-frame-pointer
    -fno-math-errno
    -fno-trapping-math
    -Wno-unused-variable
    -Wno-unused-label
    -Wno-unused-function
    -Wno-unused-but-set-variable
)

# Separate lifted translation units from runtime shims so runtime edits relink in seconds
add_library(wwk_runtime STATIC ${WW_RUNTIME_SRCS})
target_include_directories(wwk_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${WW_GEN_DIR}"
    "${WW_GEN_DIR}/exe")
target_compile_options(wwk_runtime PRIVATE ${WW_COMMON_CFLAGS})

add_library(wwk_lifted STATIC ${WW_LIFTED_SRCS})
target_include_directories(wwk_lifted PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${WW_GEN_DIR}"
    "${WW_GEN_DIR}/exe")
target_compile_options(wwk_lifted PRIVATE ${WW_COMMON_CFLAGS})
set_target_properties(wwk_lifted PROPERTIES LINK_INTERFACE_MULTIPLICITY 2)

add_library(wwk_core INTERFACE)
target_link_libraries(wwk_core INTERFACE "-Wl,--start-group" wwk_lifted wwk_runtime "-Wl,--end-group")

option(WW_BUILD_ANDROID_APK "Build Android JNI shared library" OFF)

if(WW_BUILD_ANDROID_APK OR CMAKE_ANDROID_NDK)
    target_compile_definitions(wwk_runtime PUBLIC WW_ANDROID_APP=1)
    target_compile_definitions(wwk_lifted  PUBLIC WW_ANDROID_APP=1)

    set(NOX11 ON CACHE BOOL "" FORCE)
    set(NOEGL ON CACHE BOOL "" FORCE)
    set(STATICLIB ON CACHE BOOL "" FORCE)
    set(NO_INIT_CONSTRUCTOR ON CACHE BOOL "" FORCE)
    set(GL4ES_COMPILE_FOR_USE_IN_SHARED_LIBRARY ON CACHE BOOL "" FORCE)
    set(USE_CLOCK ON CACHE BOOL "" FORCE)

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/gl4es/CMakeLists.txt")
        set(WWK_GL4ES_SRC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/gl4es")
        add_subdirectory("${WWK_GL4ES_SRC}" "${CMAKE_BINARY_DIR}/gl4es")
    else()
        include(FetchContent)
        FetchContent_Declare(gl4es
            GIT_REPOSITORY https://github.com/ptitSeb/gl4es.git
            GIT_TAG        v1.1.6
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(gl4es)
        set(WWK_GL4ES_SRC "${gl4es_SOURCE_DIR}")
    endif()

    target_include_directories(wwk_runtime PUBLIC "${WWK_GL4ES_SRC}/include")
    target_compile_options(GL PRIVATE -O3 -ffast-math -fno-math-errno -flto=thin)
    target_compile_options(wwk_runtime PRIVATE -flto=thin)
    target_compile_options(wwk_lifted  PRIVATE -flto=thin)

    add_library(westwardkingdoms SHARED android/app/src/main/cpp/android_main.c)
    target_include_directories(westwardkingdoms PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${WWK_GL4ES_SRC}/include"
        "${WW_GEN_DIR}"
        "${WW_GEN_DIR}/exe")
    target_compile_options(westwardkingdoms PRIVATE ${WW_COMMON_CFLAGS} -flto=thin)
    target_link_options(westwardkingdoms PRIVATE -flto=thin)
    target_link_libraries(westwardkingdoms PRIVATE wwk_core GL EGL android log z m dl)
else()
    enable_testing()

    add_executable(wwk_shim_tests tests/shim_tests.c)
    target_link_libraries(wwk_shim_tests PRIVATE wwk_runtime z m dl pthread EGL GL)
    add_test(NAME wwk_shim_tests COMMAND wwk_shim_tests)

    add_executable(wwk_host tests/wwk_host.c)
    target_link_libraries(wwk_host PRIVATE wwk_core z m dl pthread EGL GL)
    target_link_options(wwk_host PRIVATE -rdynamic)

    if(WW_ASSETS)
        add_test(NAME wwk_boot_and_render
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_boot"
                             --verify-audio
                             --alarm 180
                             --frames 1100)

        add_test(NAME wwk_clean_exit
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_exit"
                             --clean-exit
                             --alarm 180
                             --frames 1800)

        add_test(NAME wwk_profile_and_gameplay
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_gameplay"
                             --profile-gameplay
                             --alarm 240
                             --frames 3000)

        add_test(NAME wwk_widescreen_toggle
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_wide"
                             --wide 1366
                             --alarm 240
                             --frames 3000)

        add_test(NAME wwk_post_gameplay_exit
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_post_exit"
                             --post-gameplay-exit
                             --alarm 360
                             --frames 3600)

        add_test(NAME wwk_sandbox_launch
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_sandbox"
                             --sandbox
                             --alarm 360
                             --frames 3000)

        add_test(NAME wwk_save_and_load
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_saveload"
                             --save-load
                             --alarm 420
                             --frames 4500)

        add_test(NAME wwk_quests_and_menus
            COMMAND wwk_host --assets "${WW_ASSETS}"
                             --image "${WW_GEN_DIR}/exe/image.bin"
                             --save "${CMAKE_BINARY_DIR}/test_saves_quests"
                             --quests-menus
                             --alarm 360
                             --frames 4000)
    endif()
endif()
