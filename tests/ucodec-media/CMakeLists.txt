# SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.10)

find_package(Qt6 QUIET COMPONENTS Core Gui Test)
if(NOT Qt6_FOUND)
    return()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SAMPLERATE REQUIRED samplerate)

set(UCODEC_MEDIA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src/backends/ucodec/media)

add_executable(ucodec-media-test
    test_ucodec_media.cpp
    ${UCODEC_MEDIA_DIR}/audiodecoder.cpp
    ${UCODEC_MEDIA_DIR}/audiomixer.cpp
    ${UCODEC_MEDIA_DIR}/audiodemuxer.cpp
    ${UCODEC_MEDIA_DIR}/mediasource.cpp
    ${UCODEC_MEDIA_DIR}/mp4demuxer.cpp
    ${UCODEC_MEDIA_DIR}/mkvdemuxer.cpp
    ${UCODEC_MEDIA_DIR}/rawvideodemuxer.cpp
    ${UCODEC_MEDIA_DIR}/avidemuxer.cpp
    ${UCODEC_MEDIA_DIR}/flvdemuxer.cpp
    ${UCODEC_MEDIA_DIR}/tsdemuxer.cpp
    ${UCODEC_MEDIA_DIR}/subtitle.cpp
    ${UCODEC_MEDIA_DIR}/dvbsubdecoder.cpp
    ${UCODEC_MEDIA_DIR}/pgsdecoder.cpp
    ${UCODEC_MEDIA_DIR}/suptrack.cpp
    ${UCODEC_MEDIA_DIR}/videoframe.cpp
)

target_include_directories(ucodec-media-test PRIVATE
    ${UCODEC_MEDIA_DIR}
    ${UCODEC_MEDIA_DIR}/../third_party/include
    ${SAMPLERATE_INCLUDE_DIRS}
)
target_link_libraries(ucodec-media-test PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Test
    ${SAMPLERATE_LIBRARIES}
)
set_target_properties(ucodec-media-test PROPERTIES AUTOMOC ON)

add_test(NAME ucodec-media COMMAND ucodec-media-test)
