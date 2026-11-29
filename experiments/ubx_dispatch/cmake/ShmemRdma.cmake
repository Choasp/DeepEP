# This opt-in probe uses SDK-owned resources and DeepEP-owned device queue operations.
find_library(UBX_SHMEM_LIBRARY shmem PATHS "${UBX_SHMEM_ROOT}/lib" NO_DEFAULT_PATH REQUIRED)
set(DEEPEP_HEADERS "${CMAKE_CURRENT_SOURCE_DIR}/../../deep_ep/include")
set(SHMEM_RDMA_FLAGS ${AIV_FLAGS}
    "-I${DEEPEP_HEADERS}" "-I${UBX_SHMEM_ROOT}/include" "-I${UBX_SHMEM_ROOT}/src"
    "-I${UBX_SHMEM_ROOT}/src/device" "-I${UBX_SHMEM_ROOT}/src/device_simt"
    -DACLSHMEMI_RDMA_K_BACKEND_HNS_1825=1 -DACLSHMEMI_HNS_1825_PI_ON_CHIP=1 -DACLSHMEM_SOC_950=1)
set(RDMA_PROBE "${CMAKE_CURRENT_BINARY_DIR}/deepep_rdma_probe")
add_custom_command(OUTPUT "${RDMA_PROBE}.o"
    BYPRODUCTS "${RDMA_PROBE}_rel.o"
    COMMAND "${BISHENG}" -O2 -xcce -std=gnu++17 --cce-aicore-only --cce-aicore-arch=dav-c310-vec
        -mllvm -cce-aicore-stack-size=0x8000 -mllvm -cce-aicore-function-stack-size=0x8000
        -mllvm -cce-aicore-dcci-insert-for-scalar=false ${SHMEM_RDMA_FLAGS}
        -c "${CMAKE_CURRENT_SOURCE_DIR}/tests/hardware/rdma_probe.cpp" -o "${RDMA_PROBE}_rel.o"
    COMMAND "${AICORE_LINKER}" -m aicorelinux -Ttext=0 "${RDMA_PROBE}_rel.o"
        --static --allow-multiple-definition -o "${RDMA_PROBE}.o"
    DEPENDS tests/hardware/rdma_probe.cpp include/ubx/rdma_probe.h
        "${DEEPEP_HEADERS}/deep_ep/comm/rdma.hpp" "${DEEPEP_HEADERS}/deep_ep/comm/rdma_wire.hpp"
    VERBATIM)
add_custom_target(deepep_rdma_probe_kernel DEPENDS "${RDMA_PROBE}.o")
add_executable(deepep_rdma_hardware tests/hardware/rdma_hardware.cpp)
target_include_directories(deepep_rdma_hardware PRIVATE
    ${UBX_INCLUDES} ${CANN_INCLUDES} "${DEEPEP_HEADERS}" "${UBX_SHMEM_ROOT}/include")
target_compile_options(deepep_rdma_hardware PRIVATE -Wall -Wextra -Werror -Wno-error=deprecated-declarations)
target_link_libraries(deepep_rdma_hardware PRIVATE "${UBX_SHMEM_LIBRARY}" "${CANN_ACL}" "${CANN_RUNTIME}" pthread dl)
add_dependencies(deepep_rdma_hardware deepep_rdma_probe_kernel)

# The metadata probe uses the real dispatch adapter but never submits NIC work.
if(UBX_BUILD_HARDWARE_TESTS)
    set(RDMA_VIEW_PROBE "${CMAKE_CURRENT_BINARY_DIR}/deepep_rdma_view_probe")
    add_custom_command(OUTPUT "${RDMA_VIEW_PROBE}.o"
        BYPRODUCTS "${RDMA_VIEW_PROBE}_rel.o"
        COMMAND "${BISHENG}" -O2 -xcce -std=gnu++17 --cce-aicore-only --cce-aicore-arch=dav-c310-vec
            -mllvm -cce-aicore-stack-size=0x8000 -mllvm -cce-aicore-function-stack-size=0x8000
            -mllvm -cce-aicore-record-overflow=true -mllvm -cce-aicore-addr-transform
            -mllvm -cce-aicore-dcci-insert-for-scalar=false ${SHMEM_RDMA_FLAGS}
            -DUBX_DEEPEP_RDMA=1 -DUBX_RDMA_CAPTURE_VIEW=1
            -c "${CMAKE_CURRENT_SOURCE_DIR}/tests/hardware/rdma_view_probe.cpp" -o "${RDMA_VIEW_PROBE}_rel.o"
        COMMAND "${AICORE_LINKER}" -m aicorelinux -Ttext=0 "${RDMA_VIEW_PROBE}_rel.o"
            --static --allow-multiple-definition -o "${RDMA_VIEW_PROBE}.o"
        DEPENDS tests/hardware/rdma_view_probe.cpp include/ubx/rdma_view_probe.h
            include/ubx/deepep_rdma.h include/ubx/rdma_binding.h include/ubx/vector_sender_plan.h
        include/ubx/compact_wqe.h include/ubx/vector_epoch.h
            "${DEEPEP_HEADERS}/deep_ep/comm/rdma.hpp" "${DEEPEP_HEADERS}/deep_ep/comm/rdma_wire.hpp"
        VERBATIM)
    add_custom_target(deepep_rdma_view_probe_kernel DEPENDS "${RDMA_VIEW_PROBE}.o")
    add_executable(deepep_rdma_view_hardware tests/hardware/rdma_view_hardware.cpp)
    target_include_directories(deepep_rdma_view_hardware PRIVATE ${UBX_INCLUDES} ${CANN_INCLUDES})
    target_compile_options(deepep_rdma_view_hardware PRIVATE -Wall -Wextra -Werror -Wno-error=deprecated-declarations)
    target_link_libraries(deepep_rdma_view_hardware PRIVATE "${CANN_ACL}" "${CANN_RUNTIME}")
    add_dependencies(deepep_rdma_view_hardware deepep_rdma_view_probe_kernel)
endif()
