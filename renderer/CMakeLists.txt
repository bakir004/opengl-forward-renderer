cmake_minimum_required(VERSION 3.26.0)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
project(ForwardRendererProject)

set(CMAKE_CXX_STANDARD 20)

if(WIN32)
    add_compile_definitions(NOMINMAX)
endif()

# XPBD - koristi lokalni projekat iz zajednickog repozitorija
add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../Soft-body-simulation"
    "${CMAKE_CURRENT_BINARY_DIR}/xpbd-build"
)

set(FETCHCONTENT_BASE_DIR "${CMAKE_BINARY_DIR}/_deps")
include(FetchContent)



# Bullet3 - automatsko preuzimanje i izgradnja
set(BUILD_BULLET2_DEMOS OFF CACHE BOOL "" FORCE)
set(BUILD_CPU_DEMOS OFF CACHE BOOL "" FORCE)
set(BUILD_OPENGL3_DEMOS OFF CACHE BOOL "" FORCE)
set(BUILD_EXTRAS OFF CACHE BOOL "" FORCE)
set(BUILD_UNIT_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_PYBULLET OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    bullet3
    GIT_REPOSITORY https://github.com/bulletphysics/bullet3.git
    GIT_TAG 3.25
    GIT_SHALLOW TRUE
)

FetchContent_MakeAvailable(bullet3)



FetchContent_Declare(glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG        3.4
        GIT_SHALLOW    TRUE
)
FetchContent_Declare(spdlog
        GIT_REPOSITORY https://github.com/gabime/spdlog.git
        GIT_TAG        v1.15.3
        GIT_SHALLOW    TRUE
)
FetchContent_Declare(json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG        v3.11.3
        GIT_SHALLOW    TRUE
)
FetchContent_Declare(glm
        GIT_REPOSITORY https://github.com/g-truc/glm.git
        GIT_TAG        1.0.1
        GIT_SHALLOW    TRUE
)

# stb has no releases; pin a commit and fetch the tarball so a moving
# 'master' shallow clone can't diverge and break the update step.
FetchContent_Declare(stb
        URL https://github.com/nothings/stb/archive/6b5799bae8a1fe3792691ef4b72ae26434c3e799.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_Declare(imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG        v1.90.8
        GIT_SHALLOW    TRUE
)

FetchContent_Declare(assimp
        GIT_REPOSITORY https://github.com/assimp/assimp.git
        GIT_TAG        v5.4.3
        GIT_SHALLOW    TRUE
)

FetchContent_Declare(tinyddsloader
        GIT_REPOSITORY https://github.com/benikabocha/tinyddsloader.git
        GIT_TAG        master
        GIT_SHALLOW    TRUE
        SOURCE_SUBDIR  "non_existent_subdir"
)

set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # CI optimization: avoid building Wayland backend/protocol generation when X11 is enough.
        set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "" FORCE)
endif()

# Trim the Assimp build down to what we actually need.
set(ASSIMP_BUILD_TESTS        OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ASSIMP_TOOLS OFF CACHE BOOL "" FORCE)
set(ASSIMP_NO_EXPORT          ON  CACHE BOOL "" FORCE)
set(ASSIMP_INSTALL            OFF CACHE BOOL "" FORCE)
set(ASSIMP_INJECT_DEBUG_POSTFIX OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS         OFF CACHE BOOL "" FORCE)
set(ASSIMP_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE) 
# CI optimization: build only importers used by this project (OBJ + glTF + FBX).
set(ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_OBJ_IMPORTER  ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_GLTF_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_FBX_IMPORTER  ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(glfw spdlog json glm stb assimp tinyddsloader)

FetchContent_GetProperties(imgui)
if(NOT imgui_POPULATED)
        if(POLICY CMP0169)
                cmake_policy(SET CMP0169 OLD)
        endif()
        FetchContent_Populate(imgui)
endif()

add_library(glad STATIC
        external/glad/src/glad.c
)
target_include_directories(glad PUBLIC
        external/glad/include
)

if(NOT TARGET stb)
    add_library(stb INTERFACE)
    target_include_directories(stb INTERFACE ${stb_SOURCE_DIR})
endif()

if(NOT TARGET tinyddsloader)
    add_library(tinyddsloader INTERFACE)
    target_include_directories(tinyddsloader INTERFACE ${tinyddsloader_SOURCE_DIR})
endif()

add_subdirectory(src)
add_subdirectory(test-app)
add_subdirectory(bullet-smoke)
add_subdirectory(xpbd-smoke)
add_subdirectory(softbody-compare)
add_subdirectory(accuracy-test)