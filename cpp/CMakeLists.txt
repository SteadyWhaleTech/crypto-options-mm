cmake_minimum_required(VERSION 3.16)
project(crypto_options_mm_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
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
target_compile_options(options_net PRIVATE -Wall -Wextra -Wpedantic $<$<CONFIG:Release>:-O3>)

add_executable(options_core_test tests/options_core_test.cpp)
target_link_libraries(options_core_test PRIVATE options_net Threads::Threads)
target_compile_options(options_core_test PRIVATE -Wall -Wextra -Wpedantic -Werror $<$<CONFIG:Release>:-O3>)

add_executable(options_mm_bench apps/options_mm_bench.cpp)
target_link_libraries(options_mm_bench PRIVATE options_core OpenSSL::Crypto Threads::Threads)
target_compile_options(options_mm_bench PRIVATE -Wall -Wextra -Wpedantic -Werror $<$<CONFIG:Release>:-O3>)

add_executable(options_mm_backtest apps/options_mm_backtest.cpp)
target_link_libraries(options_mm_backtest PRIVATE options_core OpenSSL::Crypto Threads::Threads)
target_compile_options(options_mm_backtest PRIVATE -Wall -Wextra -Wpedantic -Werror $<$<CONFIG:Release>:-O3>)

add_executable(options_mm_hist_backtest apps/options_mm_hist_backtest.cpp)
target_link_libraries(options_mm_hist_backtest PRIVATE options_core Threads::Threads)
target_compile_options(options_mm_hist_backtest PRIVATE -Wall -Wextra -Wpedantic -Werror $<$<CONFIG:Release>:-O3>)

add_executable(options_mm_fee_backtest apps/options_mm_fee_backtest.cpp)
target_link_libraries(options_mm_fee_backtest PRIVATE options_core Threads::Threads)
target_compile_options(options_mm_fee_backtest PRIVATE -Wall -Wextra -Wpedantic -Werror $<$<CONFIG:Release>:-O3>)

add_executable(options_mm_live apps/options_mm_live.cpp)
target_link_libraries(options_mm_live PRIVATE options_net Threads::Threads)
target_compile_options(options_mm_live PRIVATE -Wall -Wextra -Wpedantic -Werror $<$<CONFIG:Release>:-O3>)

enable_testing()
add_test(NAME options_core_test COMMAND options_core_test)
