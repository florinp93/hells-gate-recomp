
cmake_minimum_required(VERSION 3.25)
project(dantes_inferno LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT MSVC AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    add_compile_options(-mssse3 -msse4.1)
endif()

option(DANTESINFERNO_NATIVE_RENDERER "Build native DiligentCore/Vulkan renderer" ON)
option(DANTESINFERNO_FIDELITYFX "Enable AMD FidelityFX present effects (CAS/FSR)" ON)
option(DANTESINFERNO_DLSS "NVIDIA DLSS in the native renderer (Windows x64, thirdparty/dlss)" ON)
# God mode / one-hit kills for recording playthroughs; never in releases
# (package-release.ps1 refuses an exe that has them).
option(DANTESINFERNO_DEV_CHEATS "Build the development cheats (src/damage_hooks.cpp)" OFF)

if(DANTESINFERNO_FIDELITYFX)
    set(REXGLUE_ENABLE_FIDELITYFX ON CACHE BOOL "Enable AMD FidelityFX integration" FORCE)
endif()

if(DANTESINFERNO_NATIVE_RENDERER)
    # dante_gpu compiles the SDK's Vulkan backend in-process; the Vulkan UI
    # objects (provider/presenter/device) must exist inside rexruntime.
    set(REXGLUE_USE_VULKAN ON CACHE BOOL "Enable Vulkan graphics backend" FORCE)
endif()

include(generated/rexglue.cmake)

if(REXSDK_DIR)
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/generated/default/codegen.build.stamp"
        APPEND
        DEPENDS
            "${REXSDK_DIR}/src/codegen/builders/vector.cpp"
            "${REXSDK_DIR}/include/rex/ppc/intrinsics.h"
    )
endif()

set(DANTESINFERNO_SOURCES
    src/main.cpp
    src/animation_hooks.cpp
    src/asset_hooks.cpp
    src/audio_hooks.cpp
    src/damage_hooks.cpp
    src/fence_wait_hooks.cpp
    src/frame_rate_hooks.cpp
    src/memory_hooks.cpp
    src/menu_hooks.cpp
    src/movie_hooks.cpp
    src/video_menu.cpp
    src/timer_resolution.cpp
    src/user_paths.cpp
    src/overlay/achievement_sound.cpp
    src/overlay/achievement_ui.cpp
    src/overlay/fps_overlay.cpp
    src/overlay/overlay_style.cpp
    src/overlay/shader_progress.cpp
    # D3D hooks: strong overrides of the generated weak aliases, so in the exe.
    src/renderer/d3d_hooks.cpp
    src/renderer/renderdoc_capture.cpp
    src/renderer/state_verifier.cpp
    src/renderer/guest_gpu_state.cpp
)

if(NOT DANTESINFERNO_NATIVE_RENDERER)
    # The D3D hook layer only exists to feed the native renderer (draw hooks,
    # state verifier, RenderDoc capture); without it the SDK's Xenos backend
    # (rexgpu-xenos) renders and nothing calls into these.
    list(REMOVE_ITEM DANTESINFERNO_SOURCES
        src/renderer/d3d_hooks.cpp
        src/renderer/renderdoc_capture.cpp
        src/renderer/state_verifier.cpp
        src/renderer/guest_gpu_state.cpp
    )
    list(APPEND DANTESINFERNO_SOURCES src/renderer/renderer_stub.cpp)
    if(ANDROID)
        list(APPEND DANTESINFERNO_SOURCES src/android_hook_stubs.cpp)
    endif()
endif()

if(ANDROID)
    list(APPEND DANTESINFERNO_SOURCES src/android_vulkan_driver.cpp)
endif()

if(WIN32)
    list(APPEND DANTESINFERNO_SOURCES src/dantes_inferno.rc)
    add_executable(dantes_inferno WIN32 ${DANTESINFERNO_SOURCES})
    # A PDB in every build, so crash reports' addresses map to function names
    # (archived per release, not shipped).
    target_link_options(dantes_inferno PRIVATE "LINKER:/DEBUG")
elseif(ANDROID)
    # SDLActivity loads libmain.so and calls its exported SDL_main.
    add_library(dantes_inferno SHARED ${DANTESINFERNO_SOURCES})
    set_target_properties(dantes_inferno PROPERTIES OUTPUT_NAME main)
else()
    add_executable(dantes_inferno ${DANTESINFERNO_SOURCES})
endif()

rexglue_setup_target(dantes_inferno)
if(ANDROID)
    # Custom Vulkan drivers (Turnip). Builds libadrenotools statically into
    # libmain.so plus its hook libraries (libhook_impl.so, libmain_hook.so,
    # libfile_redirect_hook.so), which must ship next to libmain.so.
    set(CMAKE_ANDROID_ARCH_ABI arm64-v8a)
    add_subdirectory(thirdparty/libadrenotools EXCLUDE_FROM_ALL)
    target_link_libraries(dantes_inferno PRIVATE adrenotools)
    add_dependencies(dantes_inferno main_hook file_redirect_hook hook_impl)
endif()
if(DANTESINFERNO_DEV_CHEATS)
    target_compile_definitions(dantes_inferno PRIVATE DANTESINFERNO_DEV_CHEATS)
endif()

target_include_directories(dantes_inferno PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/rexglue-sdk/thirdparty/imgui"
)

# Headers only: ImGui is compiled into rexruntime.dll (all symbols exported),
# and a second static copy here would have its own, never-created context.

if(DANTESINFERNO_NATIVE_RENDERER)
    # Resolve relative/stale cache values against the source tree so a bad
    # cached path can never break configure.
    if(NOT DILIGENT_CORE_DIR OR NOT IS_ABSOLUTE "${DILIGENT_CORE_DIR}")
        set(DILIGENT_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/diligent-core"
            CACHE PATH "Path to DiligentCore source tree" FORCE)
    endif()

    if(NOT EXISTS "${DILIGENT_CORE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "DANTESINFERNO_NATIVE_RENDERER=ON but DiligentCore not found at:\n"
            "  ${DILIGENT_CORE_DIR}\n"
            "Clone it with:\n"
            "  git clone --depth 1 --recurse-submodules "
            "https://github.com/DiligentGraphics/DiligentCore.git "
            "thirdparty/diligent-core")
    endif()

    set(DILIGENT_NO_HLSL ON CACHE BOOL "Disable HLSL support in DiligentCore" FORCE)
    set(DILIGENT_INSTALL_CORE OFF CACHE BOOL "Don't install DiligentCore" FORCE)
    set(DILIGENT_BUILD_TESTS OFF CACHE BOOL "Don't build DiligentCore tests" FORCE)

    # The SDK's Vulkan stack (REXGLUE_USE_VULKAN) brings its own glslang /
    # SPIRV-Headers targets whose names collide with DiligentCore's vendored
    # copies (target names are global). DiligentCore is therefore built without
    # glslang/SPIRV-Tools; GLSL is compiled to SPIR-V at runtime with the SDK's
    # glslang in vulkan_device.cpp instead.
    set(DILIGENT_NO_GLSLANG ON CACHE BOOL "Disable glslang in DiligentCore" FORCE)

    add_subdirectory("${DILIGENT_CORE_DIR}" "${CMAKE_BINARY_DIR}/diligent-core" EXCLUDE_FROM_ALL)

    add_library(dante_renderer STATIC
        src/renderer/renderer.cpp
        src/renderer/draw_renderer.cpp
        src/renderer/dlss.cpp
        src/renderer/hdr_shader.cpp
        src/renderer/motion_pass.cpp
        src/renderer/scene_pass.cpp
        src/renderer/pipeline_storage.cpp
        src/renderer/png_dump.cpp
        src/renderer/button_glyphs.cpp
        src/renderer/shader_cache.cpp
        src/renderer/smaa_pass.cpp
        src/renderer/texture_cache.cpp
        src/renderer/mod_loader.cpp
        src/renderer/thread_cpu.cpp
        src/renderer/renderer_config.cpp
        src/renderer/ui_overlay.cpp
        src/renderer/vulkan_device.cpp
    )

    file(GLOB GLYPH_ICON_FILES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/glyphs/kenney/*.png")
    list(SORT GLYPH_ICON_FILES)
    set(GLYPH_ICON_ARRAYS "")
    set(GLYPH_ICON_TABLE "")
    set(glyph_index 0)
    foreach(glyph_icon IN LISTS GLYPH_ICON_FILES)
        get_filename_component(glyph_name "${glyph_icon}" NAME_WE)
        file(READ "${glyph_icon}" glyph_hex HEX)
        file(SIZE "${glyph_icon}" glyph_size)
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," glyph_hex "${glyph_hex}")
        string(APPEND GLYPH_ICON_ARRAYS "const unsigned char kIcon${glyph_index}[] = {${glyph_hex}};\n")
        string(APPEND GLYPH_ICON_TABLE "    {\"${glyph_name}\", kIcon${glyph_index}, ${glyph_size}},\n")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${glyph_icon}")
        math(EXPR glyph_index "${glyph_index} + 1")
    endforeach()
    set(GLYPH_ICON_SOURCE "${CMAKE_BINARY_DIR}/generated_glyphs/glyph_icons.cpp")
    file(CONFIGURE OUTPUT "${GLYPH_ICON_SOURCE}" @ONLY CONTENT
"#include <cstddef>

namespace renderer {

struct GlyphIconFile {
  const char* name;
  const unsigned char* data;
  size_t size;
};

namespace {
@GLYPH_ICON_ARRAYS@}

extern const GlyphIconFile kGlyphIconFiles[] = {
@GLYPH_ICON_TABLE@};
extern const size_t kGlyphIconFileCount = sizeof(kGlyphIconFiles) / sizeof(kGlyphIconFiles[0]);

}
")
    target_sources(dante_renderer PRIVATE "${GLYPH_ICON_SOURCE}")

    target_include_directories(dante_renderer PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_include_directories(dante_renderer PRIVATE
        "${DILIGENT_CORE_DIR}"
        "${DILIGENT_CORE_DIR}/Graphics"
        "${DILIGENT_CORE_DIR}/Graphics/GraphicsEngine/interface"
        "${DILIGENT_CORE_DIR}/Graphics/GraphicsEngineVulkan/interface"
        "${DILIGENT_CORE_DIR}/Platforms/interface"
        "${DILIGENT_CORE_DIR}/Platforms/Win32/interface"
        "${DILIGENT_CORE_DIR}/Primitives/interface"
        "${DILIGENT_CORE_DIR}/Common/interface"
    )
    target_link_libraries(dante_renderer PRIVATE
        Diligent-GraphicsEngineVk-static
        Diligent-GraphicsTools
        Diligent-Common
        rex::runtime
        volk::volk
        Vulkan::Headers
    )

    # NVIDIA DLSS (https://github.com/NVIDIA/DLSS): NGX import library, and
    # nvngx_dlss.dll next to the exe. DLSS 5's nvngx_dlssnr.dll is never shipped;
    # the user puts their own copy there.
    set(DLSS_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/dlss")
    if(DANTESINFERNO_DLSS AND WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        if(EXISTS "${DLSS_SDK_DIR}/include/nvsdk_ngx_vk.h")
            target_compile_definitions(dante_renderer PRIVATE DANTESINFERNO_DLSS)
            target_include_directories(dante_renderer SYSTEM PRIVATE "${DLSS_SDK_DIR}/include")
            target_link_libraries(dante_renderer PRIVATE
                "${DLSS_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib")
            add_custom_command(TARGET dantes_inferno POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${DLSS_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll"
                    "$<TARGET_FILE_DIR:dantes_inferno>")
        else()
            message(WARNING "DLSS is off: ${DLSS_SDK_DIR} is missing. Clone it with:\n"
                "  git clone --depth 1 --branch v310.9.16 https://github.com/NVIDIA/DLSS.git thirdparty/dlss")
        endif()
    endif()

    # dante_gpu: the SDK's Xenos graphics backend compiled in-process
    # (core + SPIR-V + Vulkan), replacing the runtime-loaded rexgpu-xenos.dll
    # when renderer=native. Source list mirrors src/graphics/CMakeLists.txt
    # minus plugin_main.cpp and the D3D12/DXBC backend.
    if(REXSDK_DIR)
        set(DANTE_GPU_SOURCES
            # Core GPU types
            ${REXSDK_DIR}/src/graphics/flags.cpp
            ${REXSDK_DIR}/src/graphics/register_file.cpp
            ${REXSDK_DIR}/src/graphics/registers.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/shader.cpp
            ${REXSDK_DIR}/src/graphics/format/ucode.cpp
            ${REXSDK_DIR}/src/graphics/sampler_info.cpp
            # GPU system
            ${REXSDK_DIR}/src/graphics/graphics_system.cpp
            ${REXSDK_DIR}/src/graphics/command_processor.cpp
            ${REXSDK_DIR}/src/graphics/util/draw_extent_estimator.cpp
            ${REXSDK_DIR}/src/graphics/util/draw.cpp
            ${REXSDK_DIR}/src/graphics/packet_disassembler.cpp
            ${REXSDK_DIR}/src/graphics/primitive_processor.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/render_target/cache.cpp
            ${REXSDK_DIR}/src/graphics/shared_memory.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/texture/cache.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/interpreter.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/translator.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/translator_disasm.cpp
            # SPIR-V shader translation
            ${REXSDK_DIR}/src/graphics/pipeline/shader/spirv_builder.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/spirv.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/spirv_translator.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/spirv_translator_alu.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/spirv_translator_fetch.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/spirv_translator_memexport.cpp
            ${REXSDK_DIR}/src/graphics/pipeline/shader/spirv_translator_rb.cpp
            # Vulkan backend
            ${REXSDK_DIR}/src/graphics/vulkan/graphics_system.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/deferred_command_buffer.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/command_processor.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/pipeline_cache.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/primitive_processor.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/render_target_cache.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/shader.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/shared_memory.cpp
            ${REXSDK_DIR}/src/graphics/vulkan/texture_cache.cpp
        )
        add_library(dante_gpu STATIC ${DANTE_GPU_SOURCES})
        target_include_directories(dante_gpu PRIVATE
            ${REXSDK_DIR}
            ${REXSDK_DIR}/thirdparty/renderdoc
        )
        target_compile_options(dante_gpu PRIVATE -Wno-unused-variable)
        target_link_libraries(dante_gpu PRIVATE
            rex::runtime
            xxHash::xxhash
            Vulkan::Headers
            glslang::SPIRV
            GPUOpen::VulkanMemoryAllocator
            glslang
            MachineIndependent
            GenericCodeGen
            OSDependent
            OGLCompiler
        )
        target_link_libraries(dante_renderer PRIVATE dante_gpu)
        # GDI renders the button glyph labels (button_glyphs.cpp); elsewhere
        # stb_truetype draws them from the font fontconfig picks.
        if(WIN32)
            target_link_libraries(dante_renderer PRIVATE gdi32)
        else()
            find_package(Fontconfig REQUIRED)
            target_link_libraries(dante_renderer PRIVATE Fontconfig::Fontconfig)
            target_include_directories(dante_renderer PRIVATE ${REXSDK_DIR}/thirdparty/imgui)
        endif()

        # glslang for runtime GLSL->SPIR-V compilation in vulkan_device.cpp
        # (DiligentCore is built with DILIGENT_NO_GLSLANG). ResourceLimits.cpp
        # provides glslang::DefaultTBuiltInResource, normally built by glslang's
        # StandAlone dir which ENABLE_GLSLANG_BINARIES=OFF skips.
        target_sources(dante_renderer PRIVATE
            ${REXSDK_DIR}/thirdparty/glslang/StandAlone/ResourceLimits.cpp
        )
        target_include_directories(dante_renderer PRIVATE
            ${REXSDK_DIR}/thirdparty/glslang
            ${REXSDK_DIR}/thirdparty/glslang/StandAlone
            ${REXSDK_DIR}/thirdparty/renderdoc
        )
        target_link_libraries(dante_renderer PRIVATE
            xxHash::xxhash
            glslang::SPIRV
            glslang
            MachineIndependent
            GenericCodeGen
            OSDependent
            OGLCompiler
        )
    else()
        message(WARNING "dante_gpu requires REXSDK_DIR (SDK source tree); "
                        "renderer=native will be unavailable")
    endif()

    target_link_libraries(dantes_inferno PRIVATE dante_renderer)
    target_compile_definitions(dantes_inferno PRIVATE DANTESINFERNO_NATIVE_RENDERER)

    set(DANTESINFERNO_NATIVE_SOURCES
        src/renderer/dantes_inferno_native_main.cpp
        src/renderer/d3d_hooks.cpp
        src/renderer/renderdoc_capture.cpp
        src/renderer/state_verifier.cpp
        src/renderer/guest_gpu_state.cpp
    )
    if(WIN32)
        list(APPEND DANTESINFERNO_NATIVE_SOURCES src/dantes_inferno.rc)
        add_executable(dantes_inferno_native WIN32 ${DANTESINFERNO_NATIVE_SOURCES})
    else()
        add_executable(dantes_inferno_native ${DANTESINFERNO_NATIVE_SOURCES})
    endif()
    rexglue_setup_target(dantes_inferno_native)
    target_include_directories(dantes_inferno_native PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/rexglue-sdk/thirdparty/imgui"
    )
    target_link_libraries(dantes_inferno_native PRIVATE dante_renderer)
    target_compile_definitions(dantes_inferno_native PRIVATE DANTESINFERNO_NATIVE_RENDERER)

endif()

# Qt launcher for the native Linux build (packaging/appimage).
option(DANTESINFERNO_BUILD_LAUNCHER "Build the Qt launcher (Linux)" ON)
option(DANTESINFERNO_LAUNCHER_BUILD_TESTS "Build the Qt launcher tests" ON)
if(DANTESINFERNO_BUILD_LAUNCHER AND UNIX AND NOT APPLE)
    find_package(Qt6 6.4 COMPONENTS Core Gui Widgets QUIET)
    if(Qt6_FOUND)
        if(DANTESINFERNO_LAUNCHER_BUILD_TESTS)
            enable_testing()
        endif()
        add_subdirectory(launcher-linux)
    else()
        message(WARNING "Qt 6.4+ not found; dantes_inferno_launcher will not be built")
    endif()
endif()
