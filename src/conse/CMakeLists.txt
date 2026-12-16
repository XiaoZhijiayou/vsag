# Optional SDK adapter. The SDK itself remains an external dependency.
if (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64")
    message(FATAL_ERROR "CoNSESDK requires Linux x86-64")
endif ()
if (ENABLE_CXX11_ABI)
    message(FATAL_ERROR "CoNSESDK requires ENABLE_CXX11_ABI=OFF")
endif ()
if (NOT EXISTS "${VSAG_CONSE_SDK_ROOT}/include/conse_client_c.h" OR
    NOT EXISTS "${VSAG_CONSE_SDK_ROOT}/lib/libconsesdk.a")
    message(FATAL_ERROR "VSAG_CONSE_SDK_ROOT must point to a CoNSESDK distribution")
endif ()

add_library(vsag_conse STATIC conse_sdk.cpp)
target_compile_features(vsag_conse PRIVATE cxx_std_17)
target_compile_definitions(vsag_conse PUBLIC _GLIBCXX_USE_CXX11_ABI=0)
target_include_directories(vsag_conse PRIVATE "${VSAG_CONSE_SDK_ROOT}/include")
target_link_libraries(vsag_conse PUBLIC vsag PRIVATE
    -Wl,--whole-archive "${VSAG_CONSE_SDK_ROOT}/lib/libconsesdk.a" -Wl,--no-whole-archive
    pthread rt uuid ssl crypto numa dl z)

if (ENABLE_TESTS)
    # Compile against the real SDK declarations but resolve C calls to an in-process test double.
    add_executable(vsag_conse_test conse_sdk.cpp tests/conse_sdk_test.cpp)
    target_compile_features(vsag_conse_test PRIVATE cxx_std_17)
    target_compile_definitions(vsag_conse_test PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
    target_include_directories(vsag_conse_test PRIVATE "${VSAG_CONSE_SDK_ROOT}/include")
    target_link_libraries(vsag_conse_test PRIVATE vsag Catch2::Catch2WithMain)
endif ()
