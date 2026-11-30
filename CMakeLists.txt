cmake_minimum_required(VERSION 3.20)
project(EosTunnel LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "eos-tunnel requires Windows and an x64 MSVC toolchain")
endif()

set(EOS_SDK_DIR "" CACHE PATH "Epic Online Services SDK directory containing Include, Lib, and Bin")
foreach(required IN ITEMS
    Include/eos_sdk.h
    Lib/EOSSDK-Win64-Shipping.lib
    Bin/EOSSDK-Win64-Shipping.dll)
    if(NOT EXISTS "${EOS_SDK_DIR}/${required}")
        message(FATAL_ERROR "Missing ${required}. Set EOS_SDK_DIR to the root of the Windows EOS SDK.")
    endif()
endforeach()

add_executable(seeded-tunnel src/Main.cpp)
target_compile_features(seeded-tunnel PRIVATE cxx_std_17)
target_include_directories(seeded-tunnel PRIVATE "${EOS_SDK_DIR}/Include")
target_link_libraries(seeded-tunnel PRIVATE "${EOS_SDK_DIR}/Lib/EOSSDK-Win64-Shipping.lib" ws2_32 winmm)
target_compile_options(seeded-tunnel PRIVATE /W4 /utf-8 /permissive- /external:anglebrackets /external:W0)
target_compile_definitions(seeded-tunnel PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

add_custom_command(TARGET seeded-tunnel POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EOS_SDK_DIR}/Bin/EOSSDK-Win64-Shipping.dll" "$<TARGET_FILE_DIR:seeded-tunnel>"
    VERBATIM)

enable_testing()
add_test(NAME seeded-tunnel-selftest COMMAND seeded-tunnel selftest)
