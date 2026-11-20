# SPDX-FileCopyrightText: 2022 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: GPL-3.0-or-later

project(libdmr VERSION 0.1.0)

set(CMAKE_AUTOMOC ON)
set(CMD_NAME dmr)

add_definitions(-D_LIBDMR_)
remove_definitions(-D_MOVIE_USE_)

pkg_check_modules(Samplerate REQUIRED IMPORTED_TARGET samplerate)
pkg_check_modules(PulseSimple REQUIRED IMPORTED_TARGET libpulse-simple)
find_package(ucodec REQUIRED)

include_directories(${CMAKE_INCLUDE_CURRENT_DIR})

file(GLOB_RECURSE SRCS LIST_DIRECTORIES false *.cpp)
file(GLOB_RECURSE UCODEC_SRCS LIST_DIRECTORIES false ../backends/ucodec/*.cpp)
file(GLOB_RECURSE HWDEC_SRCS ../common/hwdec_probe.cpp)
file(GLOB_RECURSE SYS_UTILS_SRCS ../common/sysutils.cpp)
list(APPEND SRCS player_widget.cpp ${UCODEC_SRCS} ${HWDEC_SRCS} ${SYS_UTILS_SRCS})
# 日志分类定义（ddlog.cpp 同时编入主程序与本库，供两侧共享分类）
list(APPEND SRCS ../common/ddlog.cpp)

add_library(${CMD_NAME} SHARED ${SRCS})
set_target_properties(${CMD_NAME} PROPERTIES VERSION 0.1.0 SOVERSION 0.1)

target_include_directories(${CMD_NAME} PUBLIC
    ${PROJECT_SOURCE_DIR}/../common
    ${PROJECT_SOURCE_DIR}/../backends/ucodec
    ${PROJECT_SOURCE_DIR}/../backends/ucodec/media
    ${PROJECT_SOURCE_DIR}/../backends/ucodec/third_party/include
    drm)

find_package(Qt6 QUIET)

if (Qt6_FOUND)
    # Qt6 environment
    find_package(Qt6 REQUIRED COMPONENTS OpenGL OpenGLWidgets)
    message(STATUS "Qt6_FOUND---------------- = ${Qt6_FOUND}")
    target_link_libraries(${CMD_NAME} Dtk6::Core Dtk6::Widget Dtk6::Gui Qt6::Widgets Qt6::Concurrent
        Qt6::Network Qt6::Sql Qt6::Svg Qt6::SvgWidgets Qt6::DBus PkgConfig::DRM GL Qt6::SvgWidgets Qt6::OpenGL
        Qt6::GuiPrivate Qt6::OpenGLWidgets ucodec::ucodec PkgConfig::Samplerate PkgConfig::PulseSimple)
else()
    # Qt5 environment
    target_link_libraries(${CMD_NAME} Dtk::Core Dtk::Widget Qt5::Widgets Qt5::Concurrent
        Qt5::Network Qt5::X11Extras Qt5::Sql Qt5::Svg Qt5::DBus PkgConfig::DRM GL
        ucodec::ucodec PkgConfig::Samplerate PkgConfig::PulseSimple)
endif()

configure_file(libdmr.pc.in ${PROJECT_BINARY_DIR}/libdmr.pc @ONLY)

install(TARGETS ${CMD_NAME} DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES
    player_widget.h
    player_backend.h
    player_engine.h
    playlist_model.h
    movie_configuration.h
    compositing_manager.h
    utils.h
    online_sub.h
    DESTINATION include/libdmr)

install(FILES ${PROJECT_BINARY_DIR}/libdmr.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
