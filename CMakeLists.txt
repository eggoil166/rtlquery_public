cmake_minimum_required(VERSION 3.20)

project(rtlquery LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_executable(rtlq
    src/main.cpp
    src/fnameval.cpp
    src/process.cpp
    src/netlist.cpp
    src/simdir.cpp
    src/toolchecks.cpp
    src/qual.cpp
    src/qualmatch.cpp
    src/arena_match.cpp
)

target_include_directories(rtlq PRIVATE
    ${PROJECT_SOURCE_DIR}/include
)

target_compile_options(rtlq PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

target_link_libraries(rtlq PRIVATE
    Threads::Threads
)

# If you provide your own sim/ directory implementing the contract in
# src/simdir.cpp (qualification_dut.sv, qual_sim_main.cpp, exchange.cpp, and the
# arena_* sources), the block below wires it up as the development sim path and
# installs it alongside the binary. See the README for the interface.
if(EXISTS "${PROJECT_SOURCE_DIR}/sim")
    target_compile_definitions(rtlq PRIVATE
        RTLQUERY_SIM_DIR="${PROJECT_SOURCE_DIR}/sim"
    )
endif()

include(GNUInstallDirs)

install(TARGETS rtlq RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# rtlq resolves the simulator sources at <exe>/../share/rtlquery/sim (see
# src/simdir.cpp), overridable via RTLQUERY_SIM_DIR. Only install them if a
# local sim/ tree is present.
if(EXISTS "${PROJECT_SOURCE_DIR}/sim")
    install(DIRECTORY ${PROJECT_SOURCE_DIR}/sim/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/rtlquery/sim
    )
endif()
