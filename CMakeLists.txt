cmake_minimum_required(VERSION 3.16)
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "15.0" CACHE STRING "macOS deployment target" FORCE)
endif()
project(lune_blood_bridge LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(LUNE_BLOOD_NATIVE_OPT "Enable -mcpu=native / -march=native optimizations" ON)

if(LUNE_BLOOD_NATIVE_OPT)
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        add_compile_options(-O3 -mcpu=native)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        add_compile_options(-O3 -march=native)
    endif()
endif()

# Match upstream Luau/Roblox separate float multiply-add rounding across both the
# C++ interpreter/compiler constant-folding paths and native codegen.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-ffp-contract=off)
elseif(MSVC)
    add_compile_options(/fp:precise)
endif()

if(WIN32)
    add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

# Disable Luau CLI/tests to build only the VM, Compiler, and CodeGen libraries
set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_WEB OFF CACHE BOOL "" FORCE)
set(LUAU_WERROR OFF CACHE BOOL "" FORCE)

add_subdirectory(third_party/luau EXCLUDE_FROM_ALL)

add_library(luau_bridge_core STATIC
    csrc/luau_bridge.cpp
    csrc/roblox_types.cpp
)

target_include_directories(luau_bridge_core PRIVATE
    csrc
    third_party/luau/VM/include
    third_party/luau/Compiler/include
    third_party/luau/CodeGen/include
    third_party/luau/Common/include
    third_party/luau/Ast/include
)

target_link_libraries(luau_bridge_core PRIVATE
    Luau.VM
    Luau.Compiler
    Luau.CodeGen
    Luau.Ast
    Luau.Bytecode
    Luau.Common
)

if(MSVC)
    set(BUNDLE_OUT "${CMAKE_CURRENT_BINARY_DIR}/lib/luau_bridge.lib")
else()
    set(BUNDLE_OUT "${CMAKE_CURRENT_BINARY_DIR}/lib/libluau_bridge.a")
endif()
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib")

if(APPLE)
    add_custom_command(
        OUTPUT "${BUNDLE_OUT}"
        COMMAND /usr/bin/libtool -static -o "${BUNDLE_OUT}"
            $<TARGET_FILE:luau_bridge_core>
            $<TARGET_FILE:Luau.CodeGen>
            $<TARGET_FILE:Luau.VM>
            $<TARGET_FILE:Luau.Compiler>
            $<TARGET_FILE:Luau.Bytecode>
            $<TARGET_FILE:Luau.Ast>
            $<TARGET_FILE:Luau.Common>
        DEPENDS
            luau_bridge_core
            Luau.CodeGen
            Luau.VM
            Luau.Compiler
            Luau.Bytecode
            Luau.Ast
            Luau.Common
        COMMENT "Bundling libluau_bridge.a (Luau VM + Compiler + CodeGen + bridge)"
        VERBATIM
    )
elseif(MSVC)
    add_custom_command(
        OUTPUT "${BUNDLE_OUT}"
        COMMAND lib.exe /NOLOGO "/OUT:${BUNDLE_OUT}"
            $<TARGET_FILE:luau_bridge_core>
            $<TARGET_FILE:Luau.CodeGen>
            $<TARGET_FILE:Luau.VM>
            $<TARGET_FILE:Luau.Compiler>
            $<TARGET_FILE:Luau.Bytecode>
            $<TARGET_FILE:Luau.Ast>
            $<TARGET_FILE:Luau.Common>
        DEPENDS
            luau_bridge_core
            Luau.CodeGen
            Luau.VM
            Luau.Compiler
            Luau.Bytecode
            Luau.Ast
            Luau.Common
        COMMENT "Bundling luau_bridge.lib (Luau VM + Compiler + CodeGen + bridge)"
        VERBATIM
    )
else()
    set(MRI_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/bundle.mri")
    add_custom_command(
        OUTPUT "${BUNDLE_OUT}"
        COMMAND ${CMAKE_COMMAND} -E echo "CREATE ${BUNDLE_OUT}" > "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "ADDLIB $<TARGET_FILE:luau_bridge_core>" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "ADDLIB $<TARGET_FILE:Luau.CodeGen>" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "ADDLIB $<TARGET_FILE:Luau.VM>" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "ADDLIB $<TARGET_FILE:Luau.Compiler>" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "ADDLIB $<TARGET_FILE:Luau.Bytecode>" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "ADDLIB $<TARGET_FILE:Luau.Ast>" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "ADDLIB $<TARGET_FILE:Luau.Common>" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "SAVE" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_COMMAND} -E echo "END" >> "${MRI_SCRIPT}"
        COMMAND ${CMAKE_AR} -M < "${MRI_SCRIPT}"
        DEPENDS
            luau_bridge_core
            Luau.CodeGen
            Luau.VM
            Luau.Compiler
            Luau.Bytecode
            Luau.Ast
            Luau.Common
        COMMENT "Bundling libluau_bridge.a (Luau VM + Compiler + CodeGen + bridge)"
        VERBATIM
    )
endif()

add_custom_target(luau_bridge ALL DEPENDS "${BUNDLE_OUT}")
