# Copyright (c) 2026 The Khronos Group Inc.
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

add_sample(
    TEST
    TARGET externalsemaphorecpp
    VERSION 300
    SOURCES main.cpp
    KERNELS externalsemaphore.cl
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../externalmemory # vulkan_utils.hpp
    LIBS Vulkan::Vulkan
    DEFINITIONS
        $<$<PLATFORM_ID:Windows>:CL_ENABLE_BETA_EXTENSIONS>
        $<$<PLATFORM_ID:Windows>:VK_USE_PLATFORM_WIN32_KHR>)
