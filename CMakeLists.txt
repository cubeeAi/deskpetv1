# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# 从同一身份头读取 SemVer，避免 OTA 报告版本与镜像描述不一致。
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/main/services/ota/deskbuddy_identity.h" VERSION_LINE REGEX "^#define DESKBUDDY_FIRMWARE_VERSION ")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/main/services/ota/deskbuddy_identity.h")
string(REGEX MATCH "\"([^\"]+)\"" VERSION_MATCH "${VERSION_LINE}")
set(PROJECT_VER "${CMAKE_MATCH_1}")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
project(deskpetv1)

# 固定 SDK 的原生 SIZE 档会移除任务返回检查，保留调试依赖并单独选择 -Os。
# 使用 SDK 构建属性，不修改上游 Kconfig；不再含 -Og 时拒绝静默失效。
if(CONFIG_DESKPET_SIZE_OPTIMIZATION)
    idf_build_get_property(DESKPET_COMPILE_OPTIONS COMPILE_OPTIONS)
    if(NOT "-Og" IN_LIST DESKPET_COMPILE_OPTIONS)
        message(FATAL_ERROR "当前 SDK 编译选项不含 -Og，请重新核对体积优化接入")
    endif()
    idf_build_replace_option_from_property(COMPILE_OPTIONS "-Og" "-Os")
endif()

# Record local project sources and configuration, including untracked additions.
execute_process(COMMAND git -C "${CMAKE_CURRENT_LIST_DIR}" rev-parse HEAD
    OUTPUT_VARIABLE DESKPET_GIT_REVISION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT DESKPET_GIT_REVISION)
    set(DESKPET_GIT_REVISION "unknown")
endif()
execute_process(COMMAND git -C "${CMAKE_CURRENT_LIST_DIR}" status --porcelain --untracked-files=normal
    -- main CMakeLists.txt sdkconfig.defaults
    OUTPUT_VARIABLE DESKPET_GIT_STATUS ERROR_QUIET RESULT_VARIABLE DESKPET_GIT_STATUS_RESULT)
if(NOT DESKPET_GIT_STATUS_RESULT EQUAL 0)
    set(DESKPET_GIT_STATE "unknown")
elseif(DESKPET_GIT_STATUS)
    set(DESKPET_GIT_STATE "dirty")
else()
    set(DESKPET_GIT_STATE "clean")
endif()
file(GLOB_RECURSE DESKPET_INPUTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/main/*")
list(APPEND DESKPET_INPUTS "${CMAKE_CURRENT_LIST_DIR}/CMakeLists.txt"
    "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    "${CMAKE_CURRENT_LIST_DIR}/partitions_ota.csv")
list(SORT DESKPET_INPUTS)
set(DESKPET_INPUT_HASHES "")
foreach(DESKPET_INPUT IN LISTS DESKPET_INPUTS)
    if(NOT IS_DIRECTORY "${DESKPET_INPUT}")
        file(SHA256 "${DESKPET_INPUT}" DESKPET_INPUT_SHA)
        file(RELATIVE_PATH DESKPET_RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "${DESKPET_INPUT}")
        string(APPEND DESKPET_INPUT_HASHES "${DESKPET_RELATIVE}:${DESKPET_INPUT_SHA}\n")
    endif()
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${DESKPET_INPUTS})
string(SHA256 DESKPET_SOURCE_SHA256 "${DESKPET_INPUT_HASHES}")
idf_build_get_property(DESKPET_SDKCONFIG SDKCONFIG)
if(EXISTS "${DESKPET_SDKCONFIG}")
    file(SHA256 "${DESKPET_SDKCONFIG}" DESKPET_CONFIG_SHA256)
else()
    set(DESKPET_CONFIG_SHA256 "unknown")
endif()
configure_file("${CMAKE_CURRENT_LIST_DIR}/main/services/network_build_info.h.in"
    "${CMAKE_BINARY_DIR}/generated/network_build_info.h" @ONLY)
