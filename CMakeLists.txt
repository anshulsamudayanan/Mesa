cmake_minimum_required(VERSION 3.16)
project(Mesa VERSION 1.0.0 LANGUAGES CXX RC)

if(NOT WIN32)
    message(FATAL_ERROR "Mesa targets Windows. Use MSVC, or MinGW-w64 (native or a cross toolchain file).")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(MESA_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)

# --- Built-in shaders ---------------------------------------------------------
# Add a file to shaders/ and list it here to get a new tray-menu entry.
set(MESA_BUILTIN_SHADERS
    gradient_flow.hlsl
    starfield.hlsl
    waves.hlsl
)

set(SHADER_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/builtin_shaders.h)
set(SHADER_DEPS "")
foreach(s IN LISTS MESA_BUILTIN_SHADERS)
    list(APPEND SHADER_DEPS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${s})
endforeach()
string(REPLACE ";" "|" SHADER_LIST_ESCAPED "${MESA_BUILTIN_SHADERS}")
add_custom_command(
    OUTPUT ${SHADER_HEADER}
    COMMAND ${CMAKE_COMMAND}
            -DOUTPUT=${SHADER_HEADER}
            -DSHADER_DIR=${CMAKE_CURRENT_SOURCE_DIR}/shaders
            "-DSHADERS=${SHADER_LIST_ESCAPED}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedShaders.cmake
    DEPENDS ${SHADER_DEPS} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedShaders.cmake
    COMMENT "Embedding built-in shaders"
    VERBATIM)

# --- Executable ---------------------------------------------------------------
set(SOURCES
    src/main.cpp
    src/app.cpp
    src/common.cpp
    src/desktop.cpp
    src/renderer.cpp
    src/shaders.cpp
    src/settings.cpp
    src/pause_monitor.cpp
    src/video.cpp
    src/tray.cpp
    src/flyout.cpp
    src/flyout_uia.cpp
    src/migration.cpp  # TEMPORARY: settings migration from the old name
    src/selftest.cpp
    src/resource.rc
    ${SHADER_HEADER}
)

add_executable(Mesa WIN32 ${SOURCES})
target_include_directories(Mesa PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(Mesa PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
    _WIN32_WINNT=0x0A00 WINVER=0x0A00
    MESA_VIDEO
    MESA_VERSION_STRING="${PROJECT_VERSION}"
    $<$<CONFIG:Debug>:MESA_LOGGING>)

# Only "core" system DLLs are linked. Media Foundation and d3dcompiler_47 are
# loaded on demand at runtime (LoadLibrary) so they cost nothing when unused.
target_link_libraries(Mesa PRIVATE
    d3d11 dxgi dxguid dwmapi shcore psapi wtsapi32 comdlg32 shell32 ole32 oleaut32 user32 gdi32 advapi32 mfuuid uuid)

if(MSVC)
    # Static CRT -> no VC++ redistributable needed.
    set_property(TARGET Mesa PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(Mesa PRIVATE /W4 /permissive- /utf-8 /GR- /Gy /Gw
        $<$<NOT:$<CONFIG:Debug>>:/O1 /GS->)
    if(MESA_WARNINGS_AS_ERRORS)
        target_compile_options(Mesa PRIVATE /WX)
    endif()
    target_link_options(Mesa PRIVATE /MANIFEST:NO
        $<$<NOT:$<CONFIG:Debug>>:/OPT:REF /OPT:ICF /INCREMENTAL:NO>)
else()
    # MinGW-w64: fully static so the .exe has no libstdc++/libgcc/winpthread DLLs.
    target_compile_options(Mesa PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
        -Wno-sign-conversion -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections
        $<$<NOT:$<CONFIG:Debug>>:-Os>)
    if(MESA_WARNINGS_AS_ERRORS)
        target_compile_options(Mesa PRIVATE -Werror)
    endif()
    target_link_options(Mesa PRIVATE -static -municode -Wl,--gc-sections
        $<$<NOT:$<CONFIG:Debug>>:-s>)
endif()

install(TARGETS Mesa RUNTIME DESTINATION .)
