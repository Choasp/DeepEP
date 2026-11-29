# 发布目录独立编译Host和EP32设备ELF及屏障ELF；CPU替身仅在显式开启回归时使用。
cmake_minimum_required(VERSION 3.20)
project(deepep_ubx_dispatch LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(UBX_BUILD_ASCEND "Build Ascend950 kernels and the direct-launch Host library" ON)
option(UBX_RDMA_DEBUG "Enable RDMA caller validation in the AIV kernel" OFF)
option(UBX_BUILD_HARDWARE_TESTS "Build the EP32 two-server hardware verifier" OFF)
option(UBX_USE_DEEPEP_RDMA "Use DeepEP-owned device RDMA operations for EP32 dispatch" ON)
option(UBX_RDMA_CAPTURE_VIEW "Capture pre-encoding MR fields for failed-run diagnostics" OFF)
option(UBX_ASCEND_ADDR_TRANSFORM "Enable the CANN AICore address-transform compiler pass" ON)
option(BUILD_TESTING "Build CPU contract and algorithm tests" OFF)
set(UBX_SHMEM_ROOT "" CACHE PATH "Pinned HNS-1825 SHMEM SDK for DeepEP RDMA API hardware tests")
if(UBX_BUILD_HARDWARE_TESTS AND NOT UBX_BUILD_ASCEND)
    message(FATAL_ERROR "Hardware tests require UBX_BUILD_ASCEND=ON")
endif()
include(CTest)
include(GNUInstallDirs)
set(TILEXR_HEADERS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/TileXR/include")
set(UBX_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/include" "${TILEXR_HEADERS_ROOT}")

if(UBX_BUILD_ASCEND)
    include(cmake/AscendToolchain.cmake)
    foreach(directory IN LISTS UBX_INCLUDES CANN_INCLUDES)
        list(APPEND AIV_FLAGS "-I${directory}")
    endforeach()
    if(UBX_RDMA_DEBUG)
        list(APPEND AIV_FLAGS "-DTILEXR_RDMA_DEBUG=1")
    else()
        list(APPEND AIV_FLAGS "-DTILEXR_RDMA_DEBUG=0")
    endif()
    find_library(CANN_ACL ascendcl PATHS "${CANN}/lib64" "${PLATFORM}/lib64" NO_DEFAULT_PATH REQUIRED)
    if(UBX_SHMEM_ROOT)
        include(cmake/ShmemRdma.cmake)
    endif()
    if(UBX_USE_DEEPEP_RDMA)
        if(NOT UBX_SHMEM_ROOT)
            message(FATAL_ERROR "UBX_USE_DEEPEP_RDMA requires the pinned UBX_SHMEM_ROOT headers")
        endif()
        set(AIV_FLAGS ${SHMEM_RDMA_FLAGS} -DUBX_DEEPEP_RDMA=1)
        if(UBX_RDMA_CAPTURE_VIEW)
            list(APPEND AIV_FLAGS -DUBX_RDMA_CAPTURE_VIEW=1)
        endif()
    endif()
    file(GLOB_RECURSE KERNEL_HEADERS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../deep_ep/include/deep_ep/comm/rdma*.hpp"
        "${TILEXR_HEADERS_ROOT}/*.h")

    # 仅编译EP32设备实现；设备符号统一，文件名保留部署入口ubx_dispatch_ep32.o。
    set(DISPATCH_KERNEL "${CMAKE_CURRENT_BINARY_DIR}/ubx_dispatch_ep32")
    set(UBX_ADDR_TRANSFORM_FLAGS)
    if(UBX_ASCEND_ADDR_TRANSFORM)
        set(UBX_ADDR_TRANSFORM_FLAGS -mllvm -cce-aicore-addr-transform)
    endif()
    add_custom_command(OUTPUT "${DISPATCH_KERNEL}.o"
        BYPRODUCTS "${DISPATCH_KERNEL}_rel.o"
        COMMAND "${BISHENG}" -O2 -xcce -std=gnu++17 --cce-aicore-only --cce-aicore-arch=dav-c310-vec
            -mllvm -cce-aicore-stack-size=0x8000 -mllvm -cce-aicore-function-stack-size=0x8000
            -mllvm -cce-aicore-record-overflow=true ${UBX_ADDR_TRANSFORM_FLAGS}
            -mllvm -cce-aicore-dcci-insert-for-scalar=false ${AIV_FLAGS}
            -c "${CMAKE_CURRENT_SOURCE_DIR}/kernel/dispatch.cpp" -o "${DISPATCH_KERNEL}_rel.o"
        COMMAND "${AICORE_LINKER}" -m aicorelinux -Ttext=0 "${DISPATCH_KERNEL}_rel.o"
            --static --allow-multiple-definition -o "${DISPATCH_KERNEL}.o"
        DEPENDS kernel/dispatch.cpp ${KERNEL_HEADERS} VERBATIM)
    set(DISPATCH_KERNELS "${DISPATCH_KERNEL}.o")
    add_custom_target(ubx_dispatch_kernel ALL DEPENDS ${DISPATCH_KERNELS})

    set(BARRIER_KERNEL "${CMAKE_CURRENT_BINARY_DIR}/ubx_dispatch_round_barrier")
    add_custom_command(OUTPUT "${BARRIER_KERNEL}.o"
        BYPRODUCTS "${BARRIER_KERNEL}_rel.o"
        COMMAND "${BISHENG}" -O2 -xcce -std=gnu++17 --cce-aicore-only --cce-aicore-arch=dav-c310-vec
            ${AIV_FLAGS} -c "${CMAKE_CURRENT_SOURCE_DIR}/kernel/round_barrier.cpp" -o "${BARRIER_KERNEL}_rel.o"
        COMMAND "${AICORE_LINKER}" -m aicorelinux -Ttext=0 "${BARRIER_KERNEL}_rel.o"
            --static --allow-multiple-definition -o "${BARRIER_KERNEL}.o"
        DEPENDS kernel/round_barrier.cpp ${KERNEL_HEADERS} VERBATIM)
    add_custom_target(ubx_dispatch_barrier_kernel ALL DEPENDS "${BARRIER_KERNEL}.o")

    include(cmake/NativeTransport.cmake)
    add_library(ubx_dispatch_host SHARED host/local_sender_launcher.cpp host/round_barrier.cpp)
    target_include_directories(ubx_dispatch_host PRIVATE ${UBX_INCLUDES} ${CANN_INCLUDES})
    target_compile_options(ubx_dispatch_host PRIVATE -Wall -Wextra -Werror -Wno-error=deprecated-declarations)
    target_link_libraries(ubx_dispatch_host PRIVATE "${CANN_RUNTIME}" deepep_ep32_transport "${CANN_ACL}")
    add_dependencies(ubx_dispatch_host ubx_dispatch_kernel ubx_dispatch_barrier_kernel)
    # 测试worker使用EP32的容量与12专家元数据；2×2和16×2都由真实rank独立拥有通信资源。
    if(UBX_BUILD_HARDWARE_TESTS)
        add_executable(ubx_dispatch_hardware_ep32 tests/hardware/dispatch_hardware.cpp)
        target_include_directories(ubx_dispatch_hardware_ep32 PRIVATE ${UBX_INCLUDES} ${CANN_INCLUDES})
        if(UBX_USE_DEEPEP_RDMA)
            target_compile_definitions(ubx_dispatch_hardware_ep32 PRIVATE UBX_DEEPEP_RDMA=1)
            if(UBX_RDMA_CAPTURE_VIEW)
                target_compile_definitions(ubx_dispatch_hardware_ep32 PRIVATE UBX_RDMA_CAPTURE_VIEW=1)
            endif()
            target_include_directories(ubx_dispatch_hardware_ep32 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../deep_ep/include")
        endif()
        target_compile_options(ubx_dispatch_hardware_ep32 PRIVATE -Wall -Wextra -Werror -Wno-error=deprecated-declarations)
        target_link_libraries(ubx_dispatch_hardware_ep32 PRIVATE ubx_dispatch_host deepep_ep32_transport "${CANN_ACL}" pthread)
        target_link_libraries(ubx_dispatch_hardware_ep32 PRIVATE "${CANN_RUNTIME}")
    endif()
    set_target_properties(ubx_dispatch_host PROPERTIES INSTALL_RPATH "$ORIGIN")
    install(TARGETS ubx_dispatch_host deepep_ep32_transport LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
    if(UBX_BUILD_HARDWARE_TESTS)
        install(TARGETS ubx_dispatch_hardware_ep32 RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        set_target_properties(ubx_dispatch_hardware_ep32 PROPERTIES INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
    endif()
    install(FILES ${DISPATCH_KERNELS} "${BARRIER_KERNEL}.o" DESTINATION ${CMAKE_INSTALL_LIBDIR}/ubx/kernels)
    install(DIRECTORY include/ "${TILEXR_HEADERS_ROOT}/" DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(FILES third_party/TileXR/NOTICE.md third_party/TileXR/LICENSE.profiling
        DESTINATION ${CMAKE_INSTALL_DATADIR}/ubx-dispatch/TileXR)
endif()

if(BUILD_TESTING)
    add_executable(test_shmem_rdma tests/test_shmem_rdma.cpp)
    target_include_directories(test_shmem_rdma PRIVATE ${UBX_INCLUDES} "${CMAKE_CURRENT_SOURCE_DIR}/../../deep_ep/include")
    target_compile_options(test_shmem_rdma PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME test_shmem_rdma COMMAND test_shmem_rdma)
    set(EP32_NATIVE_COMM "${CMAKE_CURRENT_SOURCE_DIR}/third_party/TileXR/runtime/src/comm")
    add_executable(test_native_transport tests/test_native_transport.cpp host/transport.cpp
        "${EP32_NATIVE_COMM}/rdma/tilexr_rdma_transport.cpp"
        "${EP32_NATIVE_COMM}/rdma/tilexr_rdma_config.cpp"
        "${EP32_NATIVE_COMM}/rdma/tilexr_rdma_verbs.cpp"
        "${EP32_NATIVE_COMM}/tools/socket/tilexr_sock_exchange.cpp")
    target_include_directories(test_native_transport PRIVATE
        tests/transport_stubs ${UBX_INCLUDES} "${EP32_NATIVE_COMM}"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/TileXR/runtime/src/include")
    target_compile_definitions(test_native_transport PRIVATE
        TILEXR_HAVE_IBVERBS=0 TILEXR_LOG_DISABLE_SPDLOG=1)
    target_compile_options(test_native_transport PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME test_native_transport COMMAND test_native_transport)
    set_tests_properties(test_native_transport PROPERTIES TIMEOUT 15)
    find_package(Threads REQUIRED)
    add_executable(test_clock_model tests/test_clock_model.cpp)
    target_compile_options(test_clock_model PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME test_clock_model COMMAND test_clock_model)
    add_executable(test_hardware_fixture_ep32 tests/test_hardware_fixture.cpp)
    target_include_directories(test_hardware_fixture_ep32 PRIVATE ${UBX_INCLUDES})
    target_compile_options(test_hardware_fixture_ep32 PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME test_hardware_fixture_ep32 COMMAND test_hardware_fixture_ep32 "${CMAKE_CURRENT_SOURCE_DIR}/testcase/ep32-2x2")
    add_test(NAME test_hardware_fixture_ep32_full COMMAND test_hardware_fixture_ep32 "${CMAKE_CURRENT_SOURCE_DIR}/testcase/ep32-full" 16)
    add_test(NAME test_hardware_fixture_ep32_balanced COMMAND test_hardware_fixture_ep32 "${CMAKE_CURRENT_SOURCE_DIR}/testcase/ep32-full-balanced" 16 32)
    # 这些原有回归直接编译本目录实现，不读取其他阶段或上游测试源文件。
    foreach(name sender_plan rdma_tasks local_sender relay receiver receiver_kernel
            receiver_launcher round_launcher round_barrier)
        add_executable(test_${name} tests/test_${name}.cpp)
        target_include_directories(test_${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs" ${UBX_INCLUDES})
        target_compile_options(test_${name} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
        target_compile_definitions(test_${name} PRIVATE TILEXR_RDMA_DEBUG=0)
        target_link_libraries(test_${name} PRIVATE Threads::Threads)
        add_test(NAME test_${name} COMMAND test_${name})
    endforeach()
    target_sources(test_receiver_launcher PRIVATE host/local_sender_launcher.cpp)
    target_sources(test_round_launcher PRIVATE host/local_sender_launcher.cpp host/round_barrier.cpp)
    set_tests_properties(test_receiver test_receiver_kernel test_round_barrier PROPERTIES TIMEOUT 90)
    add_executable(test_rdma_tasks_debug tests/test_rdma_tasks.cpp)
    target_include_directories(test_rdma_tasks_debug PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs" ${UBX_INCLUDES})
    target_compile_options(test_rdma_tasks_debug PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_compile_definitions(test_rdma_tasks_debug PRIVATE TILEXR_RDMA_DEBUG=1)
    add_test(NAME test_rdma_tasks_debug COMMAND test_rdma_tasks_debug)
endif()
