cmake_minimum_required(VERSION 3.18)
project(vsag_conse_scoring LANGUAGES CXX)

if (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64")
    message(FATAL_ERROR "This benchmark requires Linux x86-64 and a compatible CoNSESDK")
endif ()

set(VSAG_INCLUDE_DIR "" CACHE PATH "VSAG include directory")
set(VSAG_LIBRARY "" CACHE FILEPATH "VSAG shared library built with ENABLE_CXX11_ABI=OFF")
set(CONSE_SDK_ROOT "" CACHE PATH "External CoNSESDK distribution directory")
foreach(required "${VSAG_INCLUDE_DIR}/vsag/vsag.h" "${VSAG_LIBRARY}"
                 "${CONSE_SDK_ROOT}/include/conse_client_c.h"
                 "${CONSE_SDK_ROOT}/lib/libconsesdk.a")
    if (NOT EXISTS "${required}")
        message(FATAL_ERROR "Missing prerequisite: ${required}")
    endif ()
endforeach ()

add_executable(vsag_conse_scoring scoring_benchmark.cpp)
target_compile_features(vsag_conse_scoring PRIVATE cxx_std_17)
target_compile_definitions(vsag_conse_scoring PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
target_include_directories(vsag_conse_scoring PRIVATE
    "${VSAG_INCLUDE_DIR}" "${CONSE_SDK_ROOT}/include")
target_link_libraries(vsag_conse_scoring PRIVATE "${VSAG_LIBRARY}"
    -Wl,--whole-archive "${CONSE_SDK_ROOT}/lib/libconsesdk.a" -Wl,--no-whole-archive
    pthread rt uuid ssl crypto numa dl z)
