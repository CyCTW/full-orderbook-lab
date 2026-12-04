cmake_minimum_required(VERSION 3.20)
project(full_orderbook_lab LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(OBL_NATIVE "Compile with -march=native" ON)
option(OBL_SANITIZE "Build with address/undefined sanitizers" OFF)
option(OBL_WITH_ABSEIL "Fetch abseil for absl::btree_map / absl::flat_hash_map variants" ON)
option(OBL_WITH_UNORDERED_DENSE "Fetch ankerl::unordered_dense index variant" ON)
option(OBL_WITH_MIMALLOC "Fetch and build libmimalloc.so (used via LD_PRELOAD)" ON)

include(FetchContent)
set(FETCHCONTENT_QUIET ON)

if(OBL_WITH_UNORDERED_DENSE)
  FetchContent_Declare(unordered_dense
    GIT_REPOSITORY https://github.com/martinus/unordered_dense.git
    GIT_TAG v5.2.0
    GIT_SHALLOW TRUE
    SYSTEM)
  FetchContent_MakeAvailable(unordered_dense)
endif()

if(OBL_WITH_ABSEIL)
  set(ABSL_PROPAGATE_CXX_STD ON)
  set(ABSL_BUILD_TESTING OFF)
  set(ABSL_ENABLE_INSTALL OFF)
  FetchContent_Declare(abseil
    GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
    GIT_TAG 20260526.0
    GIT_SHALLOW TRUE
    SYSTEM)
  FetchContent_MakeAvailable(abseil)
endif()

if(OBL_WITH_MIMALLOC)
  set(MI_BUILD_TESTS OFF)
  set(MI_BUILD_STATIC OFF)
  set(MI_BUILD_OBJECT OFF)
  FetchContent_Declare(mimalloc
    GIT_REPOSITORY https://github.com/microsoft/mimalloc.git
    GIT_TAG v3.5.4
    GIT_SHALLOW TRUE
    SYSTEM)
  FetchContent_MakeAvailable(mimalloc)
  set_target_properties(mimalloc PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
endif()

find_package(ZLIB)

add_library(obl INTERFACE)
target_include_directories(obl INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(obl INTERFACE -Wall -Wextra -Wpedantic)
if(OBL_NATIVE)
  target_compile_options(obl INTERFACE -march=native)
endif()
if(OBL_SANITIZE)
  target_compile_options(obl INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(obl INTERFACE -fsanitize=address,undefined)
endif()
if(OBL_WITH_UNORDERED_DENSE)
  target_compile_definitions(obl INTERFACE OBL_HAVE_UNORDERED_DENSE=1)
  target_link_libraries(obl INTERFACE unordered_dense::unordered_dense)
endif()
if(OBL_WITH_ABSEIL)
  target_compile_definitions(obl INTERFACE OBL_HAVE_ABSEIL=1)
  target_link_libraries(obl INTERFACE absl::btree absl::flat_hash_map)
endif()
if(ZLIB_FOUND)
  target_compile_definitions(obl INTERFACE OBL_HAVE_ZLIB=1)
  target_link_libraries(obl INTERFACE ZLIB::ZLIB)
endif()

add_executable(obl_gen tools/gen.cpp)
target_link_libraries(obl_gen PRIVATE obl)

add_executable(obl_dump tools/dump.cpp)
target_link_libraries(obl_dump PRIVATE obl)

add_executable(obl_itch tools/itch.cpp)
target_link_libraries(obl_itch PRIVATE obl)

add_executable(obl_burst bench/burst.cpp)
target_link_libraries(obl_burst PRIVATE obl)

add_executable(obl_bench bench/bench.cpp)
target_include_directories(obl_bench PRIVATE tools)
target_link_libraries(obl_bench PRIVATE obl)

enable_testing()
foreach(t test_xdp test_book test_itch test_view test_omdc test_hwmodel)
  add_executable(${t} tests/${t}.cpp)
  target_link_libraries(${t} PRIVATE obl)
  add_test(NAME ${t} COMMAND ${t})
endforeach()

# RTL (hw/): Verilator testbenches against the C++ reference models.
option(OBL_WITH_RTL "Build the Verilator RTL testbenches (needs verilator)" ON)
if(OBL_WITH_RTL)
  find_package(verilator QUIET HINTS $ENV{VERILATOR_ROOT} /usr/share/verilator)
  if(verilator_FOUND)
    set(OBL_OMDC_RTL
      ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_pkg.sv
      ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/pkt_fifo.sv
      ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/eth_udp_rx.sv
      ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_arbiter.sv
      ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_split.sv
      ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_decode.sv
      ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_frontend.sv)
    add_executable(tb_omdc_frontend hw/tb/tb_omdc_frontend.cpp)
    # Headers only: the repo's warning flags would also apply to Verilator's generated code.
    target_include_directories(tb_omdc_frontend PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    verilate(tb_omdc_frontend SOURCES ${OBL_OMDC_RTL} TOP_MODULE omdc_frontend PREFIX Vomdc_frontend
             VERILATOR_ARGS -Wall -Wno-UNUSEDPARAM -O3)
    add_test(NAME tb_omdc_frontend COMMAND tb_omdc_frontend --quick)

    add_executable(tb_book_engine hw/tb/tb_book_engine.cpp)
    target_include_directories(tb_book_engine PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    verilate(tb_book_engine SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_pkg.sv
             ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/book_engine.sv TOP_MODULE book_engine PREFIX Vbook_engine
             VERILATOR_ARGS -Wall -Wno-UNUSEDPARAM -O3)
    add_test(NAME tb_book_engine COMMAND tb_book_engine --quick)

    add_executable(tb_omdc_recovery hw/tb/tb_omdc_recovery.cpp)
    target_include_directories(tb_omdc_recovery PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    verilate(tb_omdc_recovery SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_pkg.sv
             ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_recovery.sv TOP_MODULE omdc_recovery PREFIX Vomdc_recovery
             VERILATOR_ARGS -Wall -Wno-UNUSEDPARAM -O3 -GBUF_AW=4)
    add_test(NAME tb_omdc_recovery COMMAND tb_omdc_recovery --quick)

    add_executable(tb_omdc_top hw/tb/tb_omdc_top.cpp)
    target_include_directories(tb_omdc_top PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    verilate(tb_omdc_top SOURCES ${OBL_OMDC_RTL} ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/book_engine.sv
             ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_recovery.sv ${CMAKE_CURRENT_SOURCE_DIR}/hw/rtl/omdc_top.sv TOP_MODULE omdc_top PREFIX Vomdc_top
             VERILATOR_ARGS -Wall -Wno-UNUSEDPARAM -O3)
    add_test(NAME tb_omdc_top COMMAND tb_omdc_top --quick)
  else()
    message(STATUS "verilator not found: RTL testbenches skipped")
  endif()
endif()
