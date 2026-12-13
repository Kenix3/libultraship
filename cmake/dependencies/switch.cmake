include(FetchContent)

# devkitPro's Switch SDL3 driver needs an input-only window for deko3d.
# Offline builds can supply the patched tree with FETCHCONTENT_SOURCE_DIR_SDL3.
set(SDL_SHARED OFF)
set(SDL_STATIC ON)
set(SDL_TEST_LIBRARY OFF)
set(SDL_TESTS OFF)
set(SDL_EXAMPLES OFF)
set(sdl_switch_patch "${CMAKE_CURRENT_LIST_DIR}/patches/SDL-switch-external-window.patch")
FetchContent_Declare(
    SDL3
    URL https://codeload.github.com/devkitPro/SDL/tar.gz/c329016c0e338ab4397ad930f83330c9fe058348
    URL_HASH SHA256=6047e4787f105ab4a0c6293ee3090ce5d1ebad112fcbe2a3e5a8874b0cc6f709
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    PATCH_COMMAND ${CMAKE_COMMAND} "-Dsource_dir=<SOURCE_DIR>" "-Dpatch_file=${sdl_switch_patch}"
                  -P "${CMAKE_CURRENT_LIST_DIR}/apply-source-patch.cmake"
)
FetchContent_MakeAvailable(SDL3)
target_link_libraries(ImGui PUBLIC SDL3::SDL3)
target_link_libraries(ImGui PRIVATE glad)
# imgui_impl_opengl3's bundled loader uses dlopen, which the Switch lacks; use switch-glad instead
target_include_directories(ImGui PRIVATE ${DEVKITPRO}/portlibs/switch/include)
target_compile_definitions(ImGui PRIVATE IMGUI_IMPL_OPENGL_LOADER_CUSTOM)
# No fork/exec on Switch for ImGui's "open in shell" helper
target_compile_definitions(ImGui PRIVATE IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS)
set_source_files_properties(${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
    PROPERTIES COMPILE_OPTIONS "-include;glad/glad.h")

#=================== uam (deko3d shader compiler, as a library) ===================
# The SwitchWakerHD compiler provides in-memory DKSH output and the scheduling fixes
# documented in the donor's extern/uam/PATCHES.md. Only that subdirectory is built.
# For offline builds, FETCHCONTENT_SOURCE_DIR_DEKO3D_UAM points to the donor source root.
FetchContent_Declare(
    deko3d_uam
    URL https://codeload.github.com/MintCarasique/libultraship-nx/tar.gz/90af8e5d52e0999048d5a24256c2d242e5a3a4bc
    URL_HASH SHA256=c6f7e8628035142f90d96214cd078c736097d304b58d6f620288f22bc025d56f
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    SOURCE_SUBDIR extern/uam
)
FetchContent_MakeAvailable(deko3d_uam)

# uam embeds Mesa's GLSL compiler, and so does switch-mesa's libEGL (pulled in by SDL for the
# OpenGL fallback): the same symbols twice, from two different Mesa versions. Partially link uam
# into one object and rename everything it defines except its API (uam::*). Renaming (rather than
# localizing) also renames COMDAT group signatures, so the linker never merges uam's inline
# functions/vtables with libEGL's.
set(UAM_BUILD_DIR ${CMAKE_CURRENT_BINARY_DIR}/uam-private)
set(UAM_LOCAL_OBJ ${UAM_BUILD_DIR}/uam_local.o)
add_custom_command(
    OUTPUT ${UAM_LOCAL_OBJ}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${UAM_BUILD_DIR}
    COMMAND ${CMAKE_LINKER} -r --whole-archive $<TARGET_FILE:uamlib> -o ${UAM_BUILD_DIR}/uam_all.o
    # GCC emits local COMDAT signatures for constructor and destructor variants.
    # Renaming only global definitions permits Mesa to discard those uam bodies.
    COMMAND sh ${CMAKE_CURRENT_LIST_DIR}/rename-uam-symbols.sh
            ${CMAKE_NM} ${CMAKE_READELF} ${UAM_BUILD_DIR}/uam_all.o ${UAM_BUILD_DIR}/uam_rename.txt
    COMMAND ${CMAKE_OBJCOPY} --redefine-syms=${UAM_BUILD_DIR}/uam_rename.txt
            ${UAM_BUILD_DIR}/uam_all.o ${UAM_LOCAL_OBJ}
    DEPENDS uamlib ${CMAKE_CURRENT_LIST_DIR}/rename-uam-symbols.sh
    COMMENT "Renaming uam's private Mesa symbols"
    VERBATIM
)
add_custom_target(uam_local_obj DEPENDS ${UAM_LOCAL_OBJ})
add_library(uam_private STATIC ${UAM_LOCAL_OBJ})
set_source_files_properties(${UAM_LOCAL_OBJ} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
set_target_properties(uam_private PROPERTIES LINKER_LANGUAGE CXX)
add_dependencies(uam_private uam_local_obj)
target_include_directories(uam_private INTERFACE ${deko3d_uam_SOURCE_DIR}/extern/uam)

#=================== nlohmann-json ===================
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.12.0
    OVERRIDE_FIND_PACKAGE
)
FetchContent_MakeAvailable(nlohmann_json)

#=================== tinyxml2 ===================
# portlibs ships tinyxml2 6.0.0, which is too old; always build our own
set(tinyxml2_BUILD_TESTING OFF)
FetchContent_Declare(
    tinyxml2
    GIT_REPOSITORY https://github.com/leethomason/tinyxml2.git
    GIT_TAG 11.0.0
    OVERRIDE_FIND_PACKAGE
)
FetchContent_MakeAvailable(tinyxml2)

#=================== spdlog ===================
set(SPDLOG_NO_TLS ON CACHE BOOL "" FORCE)
set(SPDLOG_NO_THREAD_ID ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG v1.16.0
    OVERRIDE_FIND_PACKAGE
)
FetchContent_MakeAvailable(spdlog)
# newlib hides POSIX and unlocked stdio declarations in strict C++ mode.
target_compile_definitions(spdlog PRIVATE _DEFAULT_SOURCE)

#=================== libzip ===================
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_TOOLS OFF)
set(BUILD_REGRESS OFF)
set(BUILD_EXAMPLES OFF)
set(BUILD_DOC OFF)
set(BUILD_OSSFUZZ OFF)
set(BUILD_SHARED_LIBS OFF)
set(ENABLE_COMMONCRYPTO OFF)
set(ENABLE_GNUTLS OFF)
set(ENABLE_MBEDTLS OFF)
set(ENABLE_OPENSSL OFF)
set(ENABLE_WINDOWS_CRYPTO OFF)
set(ENABLE_LZMA OFF)
set(ENABLE_ZSTD OFF)
FetchContent_Declare(
    libzip
    GIT_REPOSITORY https://github.com/nih-at/libzip.git
    GIT_TAG v1.11.4
    OVERRIDE_FIND_PACKAGE
)
FetchContent_MakeAvailable(libzip)
list(APPEND ADDITIONAL_LIB_INCLUDES ${libzip_SOURCE_DIR}/lib ${libzip_BINARY_DIR})
