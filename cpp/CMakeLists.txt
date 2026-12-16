cmake_minimum_required(VERSION 3.16)
project(crypto_options_mm_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(OPTIONS_NATIVE_ARCH "Enable -march=native -mtune=native and safe IEEE-754 math opts" ON)
option(OPTIONS_ENABLE_LTO "Enable Release Interprocedural Optimization (LTO)" ON)

include(CheckCXXCompilerFlag)
set(OPT_RELEASE_FLAGS -O3 -fno-math-errno -fno-trapping-math)
if(OPTIONS_NATIVE_ARCH)
    check_cxx_compiler_flag("-march=native" COMPILER_SUPPORTS_MARCH_NATIVE)
    if(COMPILER_SUPPORTS_MARCH_NATIVE)
        list(APPEND OPT_RELEASE_FLAGS -march=native -mtune=native)
    endif()
endif()

if(OPTIONS_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
    if(ipo_supported)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    endif()
endif()

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

add_library(options_core INTERFACE)
target_include_directories(options_core INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

add_library(options_boost_headers INTERFACE)
if(DEFINED BOOST_INCLUDE_DIR AND EXISTS "${BOOST_INCLUDE_DIR}/boost/beast.hpp")
    target_include_directories(options_boost_headers INTERFACE "${BOOST_INCLUDE_DIR}")
else()
    find_package(Boost REQUIRED)
    if(TARGET Boost::headers)
        target_link_libraries(options_boost_headers INTERFACE Boost::headers)
    elseif(TARGET Boost::boost)
        target_link_libraries(options_boost_headers INTERFACE Boost::boost)
    endif()
endif()

add_library(options_net STATIC
    src/tls.cpp
    src/venues.cpp
    src/okx.cpp)
target_link_libraries(options_net PUBLIC options_core OpenSSL::SSL OpenSSL::Crypto
    PRIVATE options_boost_headers Threads::Threads)
target_compile_options(options_net PRIVATE -Wall -Wextra -Wpedantic $<$<CONFIG:Release>:${OPT_RELEASE_FLAGS}>)

macro(add_options_exe target_name src_file)
    add_executable(${target_name} ${src_file})
    target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic -Werror $<$<CONFIG:Release>:${OPT_RELEASE_FLAGS}>)
endmacro()

add_options_exe(options_core_test tests/options_core_test.cpp)
target_link_libraries(options_core_test PRIVATE options_net Threads::Threads)

add_options_exe(options_mm_bench apps/options_mm_bench.cpp)
target_link_libraries(options_mm_bench PRIVATE options_core OpenSSL::Crypto Threads::Threads)

add_options_exe(options_mm_backtest apps/options_mm_backtest.cpp)
target_link_libraries(options_mm_backtest PRIVATE options_core OpenSSL::Crypto Threads::Threads)

add_options_exe(options_mm_hist_backtest apps/options_mm_hist_backtest.cpp)
target_link_libraries(options_mm_hist_backtest PRIVATE options_core Threads::Threads)

add_options_exe(options_mm_fee_backtest apps/options_mm_fee_backtest.cpp)
target_link_libraries(options_mm_fee_backtest PRIVATE options_core Threads::Threads)

add_options_exe(options_mm_enhanced_backtest apps/options_mm_enhanced_backtest.cpp)
target_link_libraries(options_mm_enhanced_backtest PRIVATE options_core Threads::Threads)

add_options_exe(options_mm_optimize apps/options_mm_optimize.cpp)
target_link_libraries(options_mm_optimize PRIVATE options_core Threads::Threads)

add_options_exe(options_mm_recorder apps/options_mm_recorder.cpp)
target_link_libraries(options_mm_recorder PRIVATE options_net Threads::Threads)

add_options_exe(options_mm_tick_replay apps/options_mm_tick_replay.cpp)
target_link_libraries(options_mm_tick_replay PRIVATE options_core OpenSSL::Crypto Threads::Threads)

add_options_exe(options_mm_live apps/options_mm_live.cpp)
target_link_libraries(options_mm_live PRIVATE options_net Threads::Threads)

enable_testing()
add_test(NAME options_core_test COMMAND options_core_test)
