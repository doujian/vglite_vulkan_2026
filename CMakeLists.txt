cmake_minimum_required(VERSION 3.16)
project(vglite_by_vulkan C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Compiler flags
if(MSVC)
    add_compile_options(/W3)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
    add_compile_options(-Wall -Wextra -Wno-unused-parameter -fPIC)
endif()

# NOTE: the former feature axes VGLITE_TARGET_OPTIMAL / VGLITE_BLIT_OBB
# are no longer CMake options — one build covers all 4 configurations.
# They are runtime switches now (env vars of the same names for the
# initial value at vg_lite_init, public APIs for in-test switching):
#   vg_lite_set_target_tiling() / vg_lite_set_blit_obb_mode()
# (The blit-MSAA axis was removed: vg_lite_blit is fixed 1x.)

# Vulkan headers: prefer vendored copy, fallback to find_package(Vulkan)
# volk handles runtime function loading via dlopen/LoadLibrary,
# so we only need headers at compile time, not a linked .so/.lib
set(VULKAN_HEADERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan-headers/include")
if(EXISTS "${VULKAN_HEADERS_DIR}/vulkan/vulkan_core.h")
    message(STATUS "Using vendored Vulkan headers: ${VULKAN_HEADERS_DIR}")
    add_library(Vulkan::Headers INTERFACE IMPORTED)
    set_target_properties(Vulkan::Headers PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${VULKAN_HEADERS_DIR}"
    )
else()
    find_package(Vulkan REQUIRED)
    message(STATUS "Using system Vulkan SDK headers")
endif()

# Find glslangValidator: check project-local paths first, then system PATH
find_program(GLSLANG_VALIDATOR glslangValidator
    HINTS
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools
        ${CMAKE_CURRENT_SOURCE_DIR}/bin
)
if(NOT GLSLANG_VALIDATOR)
    message(WARNING "glslangValidator not found - SPIR-V compilation will be skipped.\n"
                    "Place glslangValidator in project root, tools/, or bin/ - or install system-wide.")
endif()

# SPIR-V compilation for shaders
if(GLSLANG_VALIDATOR AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/shaders)
    file(GLOB VERT_SHADERS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.vert")
    file(GLOB FRAG_SHADERS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.frag")
    file(GLOB COMP_SHADERS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.comp")

    set(SPV_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/spv")
    file(MAKE_DIRECTORY "${SPV_OUTPUT_DIR}")
    get_filename_component(SPV_OUTPUT_ABS "${SPV_OUTPUT_DIR}" ABSOLUTE)

    message(STATUS "Shader compiler: ${GLSLANG_VALIDATOR}")
    message(STATUS "Shader source dir: ${CMAKE_CURRENT_SOURCE_DIR}/shaders")
    message(STATUS "SPIR-V output dir: ${SPV_OUTPUT_ABS}")

    foreach(VERT ${VERT_SHADERS})
        get_filename_component(NAME ${VERT} NAME_WE)
        set(SPV_OUT "${SPV_OUTPUT_ABS}/${NAME}_vert.spv")
        add_custom_command(
            OUTPUT ${SPV_OUT}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${SPV_OUTPUT_ABS}"
            COMMAND ${GLSLANG_VALIDATOR} -V ${VERT} -o ${SPV_OUT}
            DEPENDS ${VERT}
            COMMENT "Vert SPIR-V: ${NAME}"
            VERBATIM
        )
        list(APPEND SPV_OUTPUTS ${SPV_OUT})
    endforeach()

    foreach(FRAG ${FRAG_SHADERS})
        get_filename_component(NAME ${FRAG} NAME_WE)
        set(SPV_OUT "${SPV_OUTPUT_ABS}/${NAME}_frag.spv")
        add_custom_command(
            OUTPUT ${SPV_OUT}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${SPV_OUTPUT_ABS}"
            COMMAND ${GLSLANG_VALIDATOR} -V ${FRAG} -o ${SPV_OUT}
            DEPENDS ${FRAG}
            COMMENT "Frag SPIR-V: ${NAME}"
            VERBATIM
        )
        list(APPEND SPV_OUTPUTS ${SPV_OUT})
    endforeach()

    foreach(COMP ${COMP_SHADERS})
        get_filename_component(NAME ${COMP} NAME_WE)
        set(SPV_OUT "${SPV_OUTPUT_ABS}/${NAME}_comp.spv")
        add_custom_command(
            OUTPUT ${SPV_OUT}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${SPV_OUTPUT_ABS}"
            COMMAND ${GLSLANG_VALIDATOR} -V ${COMP} -o ${SPV_OUT}
            DEPENDS ${COMP}
            COMMENT "Comp SPIR-V: ${NAME}"
            VERBATIM
        )
        list(APPEND SPV_OUTPUTS ${SPV_OUT})
    endforeach()

    if(SPV_OUTPUTS)
        add_custom_target(spirv_compilation ALL DEPENDS ${SPV_OUTPUTS})
        list(LENGTH SPV_OUTPUTS SPV_COUNT)
        message(STATUS "Shaders to compile: ${SPV_COUNT} files")
    endif()
endif()

# Subdirectories
add_subdirectory(third_party/stb)
add_subdirectory(src)
add_subdirectory(util)
add_subdirectory(tests)
