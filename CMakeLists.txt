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
project(deskpetv1)
