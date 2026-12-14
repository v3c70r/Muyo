# Out-of-tree subdirectory-embed probe for `muyo_rg` (#338).
#
# The `package` job in .github/workflows/ci.yml configures this project with `MUYO_SOURCE_DIR` naming
# the Muyo checkout and the Vulkan SDK on `CMAKE_PREFIX_PATH`, and nothing else. It links `muyo_rg` and
# includes only Muyo's public headers; no Vulkan include directory is added here. That is the point - the
# Vulkan headers `find_package(Vulkan)` resolved inside Muyo must be a PUBLIC usage requirement of the
# library, or a consumer's translation units resolve an older system `<vulkan/vulkan.h>` and fail on the
# descriptor-heap types (#338).
cmake_minimum_required(VERSION 3.16)
project(muyo_rg_embed_probe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MUYO_SOURCE_DIR)
    message(FATAL_ERROR "Set MUYO_SOURCE_DIR to the Muyo source tree to embed.")
endif()

# The only Muyo input: the source tree. The consumer links `muyo_rg` and names no Vulkan include path.
add_subdirectory("${MUYO_SOURCE_DIR}" muyo EXCLUDE_FROM_ALL)

add_executable(embed_probe main.cpp)
target_link_libraries(embed_probe PRIVATE muyo_rg)
