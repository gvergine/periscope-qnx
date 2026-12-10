cmake_minimum_required(VERSION 3.16)
project(periscope-qnx VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

include(GNUInstallDirs)

option(PERISCOPE_BUILD_TESTS "Build the host test suite" ON)

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    add_compile_definitions(_QNX_SOURCE)
    set(PERISCOPE_SOCKET_LIBS socket)
    set(PERISCOPE_DL_LIBS "")
    set(PERISCOPE_RT_LIBS "")
    set(PERISCOPE_BUILD_TESTS OFF)
else()
    add_compile_definitions(_GNU_SOURCE)
    set(PERISCOPE_SOCKET_LIBS "")
    set(PERISCOPE_DL_LIBS ${CMAKE_DL_LIBS})
    set(PERISCOPE_RT_LIBS rt)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# Shared code: ring buffer. Position-independent so the lens can link it.
add_library(periscope_ring STATIC src/common/ring.c)
target_include_directories(periscope_ring PUBLIC include src/common)
set_target_properties(periscope_ring PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The lens: LD_PRELOAD library loaded into traced processes.
add_library(periscope SHARED src/lens/lens.c)
target_link_libraries(periscope PRIVATE periscope_ring ${PERISCOPE_DL_LIBS} ${PERISCOPE_RT_LIBS})
target_compile_options(periscope PRIVATE -fvisibility=hidden)
set_target_properties(periscope PROPERTIES OUTPUT_NAME periscope)

# The daemon.
add_executable(periscoped src/daemon/periscoped.c src/daemon/util.c)
target_link_libraries(periscoped PRIVATE periscope_ring ${PERISCOPE_SOCKET_LIBS} ${PERISCOPE_RT_LIBS})

# Command-line PWP client.
add_executable(pwpdump tools/pwpdump.c)
target_include_directories(pwpdump PRIVATE include)
target_link_libraries(pwpdump PRIVATE ${PERISCOPE_SOCKET_LIBS})

# QNX: embed the __USAGE text of each source so that `use <binary>` works.
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    find_program(USEMSG usemsg HINTS $ENV{QNX_HOST}/usr/bin REQUIRED)
    foreach(t_src periscope:src/lens/lens.c periscoped:src/daemon/periscoped.c
                  pwpdump:tools/pwpdump.c)
        string(REPLACE ":" ";" t_src ${t_src})
        list(GET t_src 0 t)
        list(GET t_src 1 src)
        add_custom_command(TARGET ${t} POST_BUILD
            COMMAND ${USEMSG} $<TARGET_FILE:${t}> ${CMAKE_CURRENT_SOURCE_DIR}/${src}
            VERBATIM)
    endforeach()
endif()

install(TARGETS periscope LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(TARGETS periscoped pwpdump RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})
install(FILES include/pwp/pwp.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pwp)
install(FILES docs/pwp.md README.md secpol/periscoped.policy
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/periscope)

# Test programs. On QNX they are built to run on the target (tools/vm/vm.sh
# test pushes them); ctest runs them on the host.
add_executable(opener tests/opener.c)
target_compile_options(opener PRIVATE -O0 -U_FORTIFY_SOURCE)

find_package(Threads REQUIRED)
add_executable(test_ring tests/test_ring.c)
target_link_libraries(test_ring PRIVATE periscope_ring Threads::Threads)

add_executable(bench_open tests/bench_open.c)

add_executable(test_util tests/test_util.c src/daemon/util.c)
target_include_directories(test_util PRIVATE include src/daemon)

if(PERISCOPE_BUILD_TESTS)
    enable_testing()
    add_test(NAME ring COMMAND test_ring)
    add_test(NAME util COMMAND test_util)
    add_test(NAME end_to_end
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.sh $<TARGET_FILE_DIR:periscoped>)
    set_tests_properties(end_to_end PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()
