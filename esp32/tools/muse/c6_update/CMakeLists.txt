# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# One-shot updater for the Waveshare ESP32-P4 panels' ESP32-C6 co-processor
# (README.md). It embeds the C6's ESP-Hosted image, which isn't in the
# repository: pass it with idf.py -DC6_IMAGE=/path/to/network_adapter.bin.
cmake_minimum_required(VERSION 3.16)

if(NOT C6_IMAGE)
    message(FATAL_ERROR "No C6 image: build with idf.py -DC6_IMAGE=/path/to/network_adapter.bin build "
                        "(ESP-Hosted 2.13.0's co-processor image for the ESP32-C6; README.md)")
endif()
get_filename_component(C6_IMAGE "${C6_IMAGE}" ABSOLUTE)
if(NOT EXISTS "${C6_IMAGE}")
    message(FATAL_ERROR "C6 image not found: ${C6_IMAGE}")
endif()
# main/ embeds it under this name, whatever the file was called.
configure_file("${C6_IMAGE}" "${CMAKE_BINARY_DIR}/c6_image.bin" COPYONLY)
message(STATUS "C6 image: ${C6_IMAGE}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(c6_update)
