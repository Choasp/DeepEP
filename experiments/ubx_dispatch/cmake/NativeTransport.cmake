# Build the pinned native RDMA/socket components and the EP32-only Host facade.
# The experiment requires AIV verbs extensions; there is no Host-copy fallback.
set(EP32_NATIVE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/TileXR/runtime")
set(EP32_NATIVE_COMM "${EP32_NATIVE_ROOT}/src/comm")
set(ASCEND_DRIVER_PATH "$ENV{ASCEND_DRIVER_PATH}" CACHE PATH "Ascend driver root")
if(NOT ASCEND_DRIVER_PATH)
    set(ASCEND_DRIVER_PATH /usr/local/Ascend/driver)
endif()
find_path(EP32_VERBS_INCLUDE infiniband/verbs.h REQUIRED)
find_path(EP32_IBV_EXTEND_INCLUDE ibv_extend.h
    HINTS "${ASCEND_DRIVER_PATH}/include" REQUIRED)
find_package(Threads REQUIRED)
add_library(deepep_ep32_transport SHARED
    host/transport.cpp
    "${EP32_NATIVE_COMM}/rdma/tilexr_rdma_config.cpp"
    "${EP32_NATIVE_COMM}/rdma/tilexr_rdma_transport.cpp"
    "${EP32_NATIVE_COMM}/rdma/tilexr_rdma_verbs.cpp"
    "${EP32_NATIVE_COMM}/rdma/tilexr_rdma_nda.cpp"
    "${EP32_NATIVE_COMM}/tools/socket/tilexr_sock_exchange.cpp")
target_include_directories(deepep_ep32_transport PRIVATE
    ${UBX_INCLUDES} ${CANN_INCLUDES}
    "${PLATFORM}/include/experiment" "${PLATFORM}/include/experiment/runtime"
    "${EP32_NATIVE_COMM}" "${EP32_NATIVE_ROOT}/src/include"
    "${EP32_VERBS_INCLUDE}" "${EP32_IBV_EXTEND_INCLUDE}")
target_compile_definitions(deepep_ep32_transport PRIVATE
    TILEXR_HAVE_IBVERBS=1 TILEXR_HAVE_IBV_EXTEND=1 TILEXR_LOG_DISABLE_SPDLOG=1)
target_compile_options(deepep_ep32_transport PRIVATE -Wall -Wextra -Werror -Wno-error=deprecated-declarations)
target_link_libraries(deepep_ep32_transport PRIVATE
    "${CANN_RUNTIME}" "${CANN_ACL}" ${CMAKE_DL_LIBS} Threads::Threads)
# Only the facade is public; copied TileXR class names must not interpose on
# another runtime loaded into the same process.
set_target_properties(deepep_ep32_transport PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON INSTALL_RPATH "$ORIGIN")
