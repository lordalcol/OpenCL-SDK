/*
 * Copyright (c) 2026 The Khronos Group Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// OpenCL SDK includes
#include <CL/Utils/Device.hpp>
#include <CL/Utils/File.hpp>
#include <CL/SDK/CLI.hpp>
#include <CL/SDK/Options.hpp>
#include <CL/SDK/Random.hpp>

// Vulkan includes
#include <vulkan/vulkan.h>

// STL includes
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <tuple> // std::make_tuple
#include <vector>

// VK_CHECK, check_device_extensions and find_vk_memory_type, shared with the
// externalmemory sample
#include "vulkan_utils.hpp"

// TCLAP includes
#include <tclap/CmdLine.h>

// Sample-specific options
struct SaxpyOptions
{
    size_t length;
};

// Add options to CLI parsing SDK utility
template <> auto cl::sdk::parse<SaxpyOptions>()
{
    return std::make_tuple(std::make_shared<TCLAP::ValueArg<size_t>>(
        "l", "length", "Length of input", false, 1'048'576,
        "positive integral"));
}
template <>
SaxpyOptions cl::sdk::comprehend<SaxpyOptions>(
    std::shared_ptr<TCLAP::ValueArg<size_t>> length_arg)
{
    return SaxpyOptions{ length_arg->getValue() };
}

// Handle types used to share memory and semaphores between Vulkan and OpenCL
#ifdef _WIN32
using external_handle = HANDLE;
const char* vk_memory_extension = VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME;
const char* vk_semaphore_extension =
    VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME;
const VkExternalMemoryHandleTypeFlagBits vk_memory_handle_type =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
const VkExternalSemaphoreHandleTypeFlagBits vk_semaphore_handle_type =
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
const char* cl_memory_extension = "cl_khr_external_memory_win32";
const char* cl_semaphore_extension = "cl_khr_external_semaphore_win32";
const cl_external_memory_handle_type_khr cl_memory_handle_type =
    CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KHR;
const cl_external_semaphore_handle_type_khr cl_semaphore_handle_type =
    CL_SEMAPHORE_HANDLE_OPAQUE_WIN32_KHR;
#else
using external_handle = int;
const char* vk_memory_extension = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
const char* vk_semaphore_extension =
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
const VkExternalMemoryHandleTypeFlagBits vk_memory_handle_type =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
const VkExternalSemaphoreHandleTypeFlagBits vk_semaphore_handle_type =
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
const char* cl_memory_extension = "cl_khr_external_memory_opaque_fd";
const char* cl_semaphore_extension = "cl_khr_external_semaphore_opaque_fd";
const cl_external_memory_handle_type_khr cl_memory_handle_type =
    CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_FD_KHR;
const cl_external_semaphore_handle_type_khr cl_semaphore_handle_type =
    CL_SEMAPHORE_HANDLE_OPAQUE_FD_KHR;
#endif

// Return true if an OpenCL query returns a list of handle types that contains
// type. Memory and semaphore handle types are both cl_uint. A query that fails
// counts as false, so that the next device can be tried.
template <typename Query> bool handle_list_contains(Query query, cl_uint type)
{
    size_t size = 0;
    if (query(0, nullptr, &size) != CL_SUCCESS || size % sizeof(cl_uint) != 0)
        return false;
    std::vector<cl_uint> types(size / sizeof(cl_uint));
    if (size > 0 && query(size, types.data(), nullptr) != CL_SUCCESS)
        return false;
    return std::find(types.begin(), types.end(), type) != types.end();
}

// OpenCL can import a handle type if the platform lists it for all of its
// devices, or the device lists it
bool cl_can_import(const cl::Device& device, cl_platform_info platform_info,
                   cl_device_info device_info, cl_uint type)
{
    cl_platform_id platform;
    if (clGetDeviceInfo(device(), CL_DEVICE_PLATFORM, sizeof(platform),
                        &platform, nullptr)
        != CL_SUCCESS)
        return false;
    return handle_list_contains(
               [&](size_t size, void* value, size_t* size_ret) {
                   return clGetPlatformInfo(platform, platform_info, size,
                                            value, size_ret);
               },
               type)
        || handle_list_contains(
               [&](size_t size, void* value, size_t* size_ret) {
                   return clGetDeviceInfo(device(), device_info, size, value,
                                          size_ret);
               },
               type);
}

// Check that an OpenCL device and a Vulkan device are the same device, and
// that both can share memory and semaphores with the handle types above
bool devices_match(const cl::Device& cl_device, VkPhysicalDevice vk_device,
                   const std::vector<const char*>& vk_extensions)
{
    if (!cl::util::supports_extension(cl_device, "cl_khr_device_uuid")
        || !cl::util::supports_extension(cl_device, cl_memory_extension)
        || !cl::util::supports_extension(cl_device, cl_semaphore_extension))
        return false;

    cl_uchar cl_uuid[CL_UUID_SIZE_KHR];
    if (clGetDeviceInfo(cl_device(), CL_DEVICE_UUID_KHR, sizeof(cl_uuid),
                        cl_uuid, nullptr)
        != CL_SUCCESS)
        return false;

    // The device must support Vulkan 1.1 before its 1.1 functions are called
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(vk_device, &props);
    if (props.apiVersion < VK_API_VERSION_1_1) return false;

    // Only the device UUIDs are compared. The OpenCL and Vulkan drivers of the
    // same device can report different driver UUIDs.
    VkPhysicalDeviceIDProperties id_props{};
    id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &id_props;
    vkGetPhysicalDeviceProperties2(vk_device, &props2);

    if (std::memcmp(cl_uuid, id_props.deviceUUID, VK_UUID_SIZE) != 0
        || !check_device_extensions(vk_device, vk_extensions))
        return false;

    // Vulkan must be able to export the handles, and OpenCL to import them
    VkPhysicalDeviceExternalBufferInfo buffer_info{};
    buffer_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
    buffer_info.usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buffer_info.handleType = vk_memory_handle_type;
    VkExternalBufferProperties buffer_props{};
    buffer_props.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
    vkGetPhysicalDeviceExternalBufferProperties(vk_device, &buffer_info,
                                                &buffer_props);

    VkPhysicalDeviceExternalSemaphoreInfo semaphore_info{};
    semaphore_info.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
    semaphore_info.handleType = vk_semaphore_handle_type;
    VkExternalSemaphoreProperties semaphore_props{};
    semaphore_props.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
    vkGetPhysicalDeviceExternalSemaphoreProperties(vk_device, &semaphore_info,
                                                   &semaphore_props);

    return (buffer_props.externalMemoryProperties.externalMemoryFeatures
            & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)
        && (semaphore_props.externalSemaphoreFeatures
            & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT)
        && cl_can_import(cl_device,
                         CL_PLATFORM_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR,
                         CL_DEVICE_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR,
                         cl_memory_handle_type)
        && cl_can_import(cl_device,
                         CL_PLATFORM_SEMAPHORE_IMPORT_HANDLE_TYPES_KHR,
                         CL_DEVICE_SEMAPHORE_IMPORT_HANDLE_TYPES_KHR,
                         cl_semaphore_handle_type);
}

// Find a device that both OpenCL and Vulkan can use for the sample
bool find_devices(VkInstance instance,
                  const std::vector<const char*>& vk_extensions,
                  cl::Device& cl_device, VkPhysicalDevice& vk_device)
{
    uint32_t count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> vk_devices(count);
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, vk_devices.data()));

    // cl::Platform::get and getDevices throw when there are no platforms or
    // devices
    std::vector<cl::Platform> platforms;
    try
    {
        cl::Platform::get(&platforms);
    } catch (cl::Error&)
    {
        return false;
    }
    for (const auto& platform : platforms)
    {
        std::vector<cl::Device> devices;
        try
        {
            platform.getDevices(CL_DEVICE_TYPE_ALL, &devices);
        } catch (cl::Error&)
        {
            continue;
        }
        for (const auto& device : devices)
            for (const auto candidate : vk_devices)
                if (devices_match(device, candidate, vk_extensions))
                {
                    cl_device = device;
                    vk_device = candidate;
                    return true;
                }
    }
    return false;
}

// Create a Vulkan buffer with its own memory. Exportable memory can be
// imported by OpenCL. Some drivers require exported memory to be a dedicated
// allocation, which is always allowed, so exported buffers always use one.
void create_vk_buffer(VkPhysicalDevice physical_device, VkDevice device,
                      VkDeviceSize size, VkMemoryPropertyFlags properties,
                      bool exportable, VkBuffer& buffer, VkDeviceMemory& memory)
{
    VkExternalMemoryBufferCreateInfo external_info{};
    external_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    external_info.handleTypes = vk_memory_handle_type;

    VkBufferCreateInfo buffer_info{};
    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_info.pNext = exportable ? &external_info : nullptr;
    buffer_info.size = size;
    buffer_info.usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(device, &buffer_info, nullptr, &buffer));

    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, buffer, &requirements);

    VkMemoryDedicatedAllocateInfo dedicated_info{};
    dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated_info.buffer = buffer;

    VkExportMemoryAllocateInfo export_info{};
    export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    export_info.pNext = &dedicated_info;
    export_info.handleTypes = vk_memory_handle_type;

    VkMemoryAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.pNext = exportable ? &export_info : nullptr;
    alloc_info.allocationSize = requirements.size;
    alloc_info.memoryTypeIndex = find_vk_memory_type(
        physical_device, requirements.memoryTypeBits, properties);
    VK_CHECK(vkAllocateMemory(device, &alloc_info, nullptr, &memory));
    VK_CHECK(vkBindBufferMemory(device, buffer, memory, 0));
}

// Create a binary Vulkan semaphore that can be exported to OpenCL
VkSemaphore create_exportable_semaphore(VkDevice device)
{
    VkExportSemaphoreCreateInfo export_info{};
    export_info.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
    export_info.handleTypes = vk_semaphore_handle_type;

    VkSemaphoreCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.pNext = &export_info;

    VkSemaphore semaphore;
    VK_CHECK(vkCreateSemaphore(device, &info, nullptr, &semaphore));
    return semaphore;
}

// Export Vulkan memory and semaphores as handles that OpenCL can import.
// The functions come from extensions, so they are loaded at run time.
external_handle export_memory(VkDevice device, VkDeviceMemory memory)
{
    external_handle handle;
#ifdef _WIN32
    auto get_handle = (PFN_vkGetMemoryWin32HandleKHR)vkGetDeviceProcAddr(
        device, "vkGetMemoryWin32HandleKHR");
    VkMemoryGetWin32HandleInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR;
#else
    auto get_handle =
        (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR");
    VkMemoryGetFdInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
#endif
    info.memory = memory;
    info.handleType = vk_memory_handle_type;
    VK_CHECK(get_handle(device, &info, &handle));
    return handle;
}

external_handle export_semaphore(VkDevice device, VkSemaphore semaphore)
{
    external_handle handle;
#ifdef _WIN32
    auto get_handle = (PFN_vkGetSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(
        device, "vkGetSemaphoreWin32HandleKHR");
    VkSemaphoreGetWin32HandleInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR;
#else
    auto get_handle = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(
        device, "vkGetSemaphoreFdKHR");
    VkSemaphoreGetFdInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
#endif
    info.semaphore = semaphore;
    info.handleType = vk_semaphore_handle_type;
    VK_CHECK(get_handle(device, &info, &handle));
    return handle;
}

// Pass a handle in an OpenCL property list
cl_properties handle_property(external_handle handle)
{
#ifdef _WIN32
    return static_cast<cl_properties>(reinterpret_cast<uintptr_t>(handle));
#else
    return static_cast<cl_properties>(handle);
#endif
}

// Move buffers between the Vulkan queue family and OpenCL, which Vulkan sees
// as the external queue family
void transfer_ownership(VkCommandBuffer command_buffer,
                        const std::vector<VkBuffer>& buffers,
                        uint32_t src_family, uint32_t dst_family,
                        VkAccessFlags src_access, VkAccessFlags dst_access)
{
    std::vector<VkBufferMemoryBarrier> barriers;
    for (const auto buffer : buffers)
    {
        VkBufferMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.srcAccessMask = src_access;
        barrier.dstAccessMask = dst_access;
        barrier.srcQueueFamilyIndex = src_family;
        barrier.dstQueueFamilyIndex = dst_family;
        barrier.buffer = buffer;
        barrier.size = VK_WHOLE_SIZE;
        barriers.push_back(barrier);
    }
    vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         static_cast<uint32_t>(barriers.size()),
                         barriers.data(), 0, nullptr);
}

int main(int argc, char* argv[])
{
    try
    {
        // Parse command-line options
        auto opts =
            cl::sdk::parse_cli<cl::sdk::options::Diagnostic, SaxpyOptions>(
                argc, argv);
        const auto& diag_opts = std::get<0>(opts);
        const size_t length = std::get<1>(opts).length;
        if (length == 0)
        {
            std::cerr << "Error: the length must be at least 1." << std::endl;
            return EXIT_FAILURE;
        }
        const size_t bytes = length * sizeof(cl_float);

        // External memory and semaphores are core in Vulkan 1.1. Only the
        // handle types need extensions.
        VkApplicationInfo app_info{};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = "OpenCL external semaphore sample";
        app_info.apiVersion = VK_API_VERSION_1_1;

        VkInstanceCreateInfo instance_info{};
        instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instance_info.pApplicationInfo = &app_info;

        VkInstance instance;
        if (vkCreateInstance(&instance_info, nullptr, &instance) != VK_SUCCESS)
        {
            std::cout << "No Vulkan 1.1 driver available." << std::endl;
            return 0;
        }

        // Select a device that OpenCL and Vulkan can share
        const std::vector<const char*> vk_extensions{ vk_memory_extension,
                                                      vk_semaphore_extension };
        cl::Device cl_device;
        VkPhysicalDevice physical_device = VK_NULL_HANDLE;
        if (!find_devices(instance, vk_extensions, cl_device, physical_device))
        {
            std::cout << "No device supports " << cl_memory_extension << " and "
                      << cl_semaphore_extension
                      << " in OpenCL, with the matching Vulkan extensions."
                      << std::endl;
            vkDestroyInstance(instance, nullptr);
            return 0;
        }
        cl::Platform cl_platform{ cl_device.getInfo<CL_DEVICE_PLATFORM>() };

        if (!diag_opts.quiet)
        {
            std::cout << "Selected platform: "
                      << cl_platform.getInfo<CL_PLATFORM_VENDOR>() << "\n"
                      << "Selected device: "
                      << cl_device.getInfo<CL_DEVICE_NAME>() << "\n"
                      << std::endl;
        }

        // Create a Vulkan device with one queue that can copy buffers. Any
        // queue family that supports graphics or compute can.
        uint32_t family_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count,
                                                 nullptr);
        std::vector<VkQueueFamilyProperties> families(family_count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count,
                                                 families.data());
        uint32_t family = 0;
        while (family < family_count
               && !(families[family].queueFlags
                    & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
            ++family;
        if (family == family_count)
            throw std::runtime_error{ "No Vulkan queue can copy buffers." };

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queue_info{};
        queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;

        VkDeviceCreateInfo device_info{};
        device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        device_info.queueCreateInfoCount = 1;
        device_info.pQueueCreateInfos = &queue_info;
        device_info.enabledExtensionCount =
            static_cast<uint32_t>(vk_extensions.size());
        device_info.ppEnabledExtensionNames = vk_extensions.data();

        VkDevice device;
        VK_CHECK(
            vkCreateDevice(physical_device, &device_info, nullptr, &device));
        VkQueue vk_queue;
        vkGetDeviceQueue(device, family, 0, &vk_queue);

        // Shared buffers x and y in device memory, and a host-visible staging
        // buffer that holds x followed by y
        VkBuffer buf_x, buf_y, staging;
        VkDeviceMemory mem_x, mem_y, staging_mem;
        create_vk_buffer(physical_device, device, bytes,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, buf_x,
                         mem_x);
        create_vk_buffer(physical_device, device, bytes,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, buf_y,
                         mem_y);
        create_vk_buffer(physical_device, device, 2 * bytes,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                             | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         false, staging, staging_mem);

        // Semaphores: Vulkan signals upload_done for OpenCL, and OpenCL
        // signals saxpy_done for Vulkan
        VkSemaphore upload_done = create_exportable_semaphore(device);
        VkSemaphore saxpy_done = create_exportable_semaphore(device);

        // Fill the staging buffer with random input
        auto prng = [engine = std::default_random_engine{},
                     dist = std::uniform_real_distribution<cl_float>{
                         -1.0, 1.0 }]() mutable { return dist(engine); };
        const cl_float a = prng();
        std::vector<cl_float> arr_x(length), arr_y(length);
        cl::sdk::fill_with_random(prng, arr_x, arr_y);

        cl_float* staging_data;
        VK_CHECK(vkMapMemory(device, staging_mem, 0, VK_WHOLE_SIZE, 0,
                             reinterpret_cast<void**>(&staging_data)));
        std::copy(arr_x.begin(), arr_x.end(), staging_data);
        std::copy(arr_y.begin(), arr_y.end(), staging_data + length);

        // Record the Vulkan work: upload copies the input to x and y, and
        // readback copies the result in y over the start of the staging buffer
        VkCommandPoolCreateInfo pool_info{};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_info.queueFamilyIndex = family;
        VkCommandPool pool;
        VK_CHECK(vkCreateCommandPool(device, &pool_info, nullptr, &pool));

        VkCommandBufferAllocateInfo alloc_info{};
        alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        alloc_info.commandPool = pool;
        alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc_info.commandBufferCount = 2;
        VkCommandBuffer command_buffers[2];
        VK_CHECK(
            vkAllocateCommandBuffers(device, &alloc_info, command_buffers));
        VkCommandBuffer upload = command_buffers[0];
        VkCommandBuffer readback = command_buffers[1];

        VkCommandBufferBeginInfo begin_info{};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;

        VK_CHECK(vkBeginCommandBuffer(upload, &begin_info));
        const VkBufferCopy to_x{ 0, 0, bytes }, to_y{ bytes, 0, bytes };
        vkCmdCopyBuffer(upload, staging, buf_x, 1, &to_x);
        vkCmdCopyBuffer(upload, staging, buf_y, 1, &to_y);
        // Vulkan can't describe OpenCL's accesses, so the access mask on the
        // external side of these barriers is 0
        transfer_ownership(upload, { buf_x, buf_y }, family,
                           VK_QUEUE_FAMILY_EXTERNAL,
                           VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        VK_CHECK(vkEndCommandBuffer(upload));

        VK_CHECK(vkBeginCommandBuffer(readback, &begin_info));
        transfer_ownership(readback, { buf_y }, VK_QUEUE_FAMILY_EXTERNAL,
                           family, 0, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy from_y{ 0, 0, bytes };
        vkCmdCopyBuffer(readback, buf_y, staging, 1, &from_y);
        VkMemoryBarrier to_host{};
        to_host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        to_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(readback, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0,
                             nullptr, 0, nullptr);
        VK_CHECK(vkEndCommandBuffer(readback));

        VkFenceCreateInfo fence_info{};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence readback_done;
        VK_CHECK(vkCreateFence(device, &fence_info, nullptr, &readback_done));

        // Export the shared memory and semaphores
        const external_handle handle_x = export_memory(device, mem_x);
        const external_handle handle_y = export_memory(device, mem_y);
        const external_handle handle_upload_done =
            export_semaphore(device, upload_done);
        const external_handle handle_saxpy_done =
            export_semaphore(device, saxpy_done);

        // The OpenCL objects live in this block, so that they are released
        // before the Vulkan objects they import are destroyed
        {
            // Import the memory and semaphores into OpenCL
            cl::Context context{ cl_device };
            auto import_buffer = [&](external_handle handle,
                                     cl_mem_flags flags) {
                const std::vector<cl_mem_properties> props{
                    cl_memory_handle_type, handle_property(handle), 0
                };
                return cl::Buffer{ context, props, flags, bytes };
            };
            auto import_semaphore = [&](external_handle handle) {
                const std::vector<cl_semaphore_properties_khr> props{
                    CL_SEMAPHORE_TYPE_KHR, CL_SEMAPHORE_TYPE_BINARY_KHR,
                    cl_semaphore_handle_type, handle_property(handle), 0
                };
                return cl::Semaphore{ context, props };
            };
            cl::Buffer cl_x = import_buffer(handle_x, CL_MEM_READ_ONLY);
            cl::Buffer cl_y = import_buffer(handle_y, CL_MEM_READ_WRITE);
            cl::Semaphore cl_upload_done = import_semaphore(handle_upload_done);
            cl::Semaphore cl_saxpy_done = import_semaphore(handle_saxpy_done);

            cl::Program program{ context,
                                 cl::util::read_exe_relative_text_file(
                                     "externalsemaphore.cl") };
            program.build(cl_device);
            auto saxpy = cl::KernelFunctor<cl_float, cl::Buffer, cl::Buffer>(
                program, "saxpy");
            cl::CommandQueue queue{ context, cl_device };

            // 1. Vulkan uploads the input and signals upload_done
            VkSubmitInfo upload_submit{};
            upload_submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            upload_submit.commandBufferCount = 1;
            upload_submit.pCommandBuffers = &upload;
            upload_submit.signalSemaphoreCount = 1;
            upload_submit.pSignalSemaphores = &upload_done;
            VK_CHECK(
                vkQueueSubmit(vk_queue, 1, &upload_submit, VK_NULL_HANDLE));

            // 2. OpenCL waits for upload_done, runs saxpy and signals
            // saxpy_done. The host doesn't wait for any of it.
            queue.enqueueWaitSemaphores({ cl_upload_done });
            // The C++ bindings create an event for the acquire and the release,
            // and release it only if it is returned, so the sample takes both
            cl::Event acquired, released;
            queue.enqueueAcquireExternalMemObjects({ cl_x, cl_y }, nullptr,
                                                   &acquired);
            saxpy(cl::EnqueueArgs{ queue, cl::NDRange{ length } }, a, cl_x,
                  cl_y);
            queue.enqueueReleaseExternalMemObjects({ cl_x, cl_y }, nullptr,
                                                   &released);
            queue.enqueueSignalSemaphores({ cl_saxpy_done });
            queue.flush();

            // 3. Vulkan waits for saxpy_done and copies the result back
            const VkPipelineStageFlags wait_stage =
                VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkSubmitInfo readback_submit{};
            readback_submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            readback_submit.waitSemaphoreCount = 1;
            readback_submit.pWaitSemaphores = &saxpy_done;
            readback_submit.pWaitDstStageMask = &wait_stage;
            readback_submit.commandBufferCount = 1;
            readback_submit.pCommandBuffers = &readback;
            VK_CHECK(
                vkQueueSubmit(vk_queue, 1, &readback_submit, readback_done));

            // The host waits only for the end of the chain
            VK_CHECK(vkWaitForFences(device, 1, &readback_done, VK_TRUE,
                                     UINT64_MAX));
            // The fence means the OpenCL work has run. finish() makes sure the
            // queue is empty before the OpenCL objects are released.
            queue.finish();
        }

        // Check the result
        for (size_t i = 0; i < length; ++i)
            if (staging_data[i] != std::fma(a, arr_x[i], arr_y[i]))
                throw std::runtime_error{ "Verification FAILED!" };
        std::cout << "Verification passed." << std::endl;

        // Release resources. Vulkan and OpenCL don't take ownership of
        // Windows handles, so they are closed here. On Linux, the OpenCL
        // implementation owns the imported file descriptors.
#ifdef _WIN32
        CloseHandle(handle_x);
        CloseHandle(handle_y);
        CloseHandle(handle_upload_done);
        CloseHandle(handle_saxpy_done);
#endif
        vkDestroyFence(device, readback_done, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroySemaphore(device, saxpy_done, nullptr);
        vkDestroySemaphore(device, upload_done, nullptr);
        vkUnmapMemory(device, staging_mem);
        vkDestroyBuffer(device, staging, nullptr);
        vkDestroyBuffer(device, buf_y, nullptr);
        vkDestroyBuffer(device, buf_x, nullptr);
        vkFreeMemory(device, staging_mem, nullptr);
        vkFreeMemory(device, mem_y, nullptr);
        vkFreeMemory(device, mem_x, nullptr);
        vkDestroyDevice(device, nullptr);
        vkDestroyInstance(instance, nullptr);

        return 0;
    } catch (cl::util::Error& e)
    {
        std::cerr << "OpenCL Utils error: " << e.what() << std::endl;
        std::exit(e.err());
    } catch (cl::BuildError& e)
    {
        std::cerr << "OpenCL runtime error: " << e.what() << std::endl;
        for (auto& build_log : e.getBuildLog())
        {
            std::cerr << "\tBuild log for device: "
                      << build_log.first.getInfo<CL_DEVICE_NAME>() << "\n"
                      << std::endl;
            std::cerr << build_log.second << "\n" << std::endl;
        }
        std::exit(e.err());
    } catch (cl::Error& e)
    {
        std::cerr << "OpenCL runtime error: " << e.what() << std::endl;
        std::exit(e.err());
    } catch (std::exception& e)
    {
        std::cerr << "Error: " << e.what() << std::endl;
        std::exit(EXIT_FAILURE);
    }

    return 0;
}
