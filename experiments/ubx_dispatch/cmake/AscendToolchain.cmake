# 发布目录独立查找CANN编译器、头文件和runtime，不读取其他目录构建配置。
set(CANN "$ENV{ASCEND_HOME_PATH}")
if(NOT CANN)
    message(FATAL_ERROR "Source the matching CANN set_env.sh before enabling UBX_BUILD_ASCEND")
endif()
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" HOST_ARCH)
if(HOST_ARCH MATCHES "^(amd64|x86_64)$")
    set(HOST_ARCH x86_64)
elseif(HOST_ARCH MATCHES "^(arm64|aarch64)$")
    set(HOST_ARCH aarch64)
else()
    message(FATAL_ERROR "Unsupported CANN host architecture: ${CMAKE_SYSTEM_PROCESSOR}")
endif()
set(PLATFORM "${CANN}/${HOST_ARCH}-linux")
find_program(BISHENG bisheng HINTS "${CANN}/tools/bisheng_compiler/bin" "${CANN}/compiler/ccec_compiler/bin" NO_DEFAULT_PATH REQUIRED)
get_filename_component(COMPILER_BIN "${BISHENG}" DIRECTORY)
find_program(AICORE_LINKER ld.lld HINTS "${COMPILER_BIN}" NO_DEFAULT_PATH REQUIRED)
set(CANN_INCLUDES "${CANN}/compiler/tikcpp" "${CANN}/compiler/tikcpp/tikcfw"
    "${CANN}/compiler/tikcpp/tikcfw/impl" "${CANN}/compiler/tikcpp/tikcfw/interface"
    "${PLATFORM}/tikcpp" "${PLATFORM}/tikcpp/tikcfw" "${PLATFORM}/tikcpp/tikcfw/impl"
    "${PLATFORM}/tikcpp/tikcfw/interface" "${PLATFORM}/asc/include" "${PLATFORM}/ascendc/include"
    "${CANN}/include" "${CANN}/pkg_inc" "${CANN}/pkg_inc/runtime"
    "${PLATFORM}/include" "${PLATFORM}/pkg_inc" "${PLATFORM}/pkg_inc/runtime")
find_library(CANN_RUNTIME runtime PATHS "${CANN}/lib64" "${PLATFORM}/lib64" NO_DEFAULT_PATH REQUIRED)
