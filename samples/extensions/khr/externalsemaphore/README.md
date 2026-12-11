# External Semaphore Sample

## Sample Purpose

This sample shows how OpenCL and Vulkan can work on the same buffers and order their work with semaphores, with the `cl_khr_external_memory` and `cl_khr_external_semaphore` extensions. Vulkan creates two buffers and two semaphores and exports them; OpenCL imports them. The work then runs as a chain on the device:

1. Vulkan copies the input into the shared buffers `x` and `y` and signals the semaphore `upload_done`.
2. OpenCL waits for `upload_done`, runs a saxpy kernel (`y = a * x + y`) on the shared buffers, and signals the semaphore `saxpy_done`.
3. Vulkan waits for `saxpy_done` and copies `y` back to a host-visible buffer.

The host waits only for the end of the chain, with a Vulkan fence (Vulkan's object for waiting on the host), and then checks the result. Without the semaphores, the host would have to wait for each API to finish before starting the next one.

The [externalmemory](../externalmemory/) sample shares buffers only: the host fills them through Vulkan's mapped memory, and only OpenCL runs work on the device. For a sample that renders with Vulkan and computes with OpenCL every frame, see [open_cl_interop](https://github.com/KhronosGroup/Vulkan-Samples/tree/main/samples/extensions/open_cl_interop) in Vulkan-Samples.

## Key APIs and Concepts

- The sample needs a device that both OpenCL and Vulkan can use, with the same UUID (`cl_khr_device_uuid`). On Windows, OpenCL must support `cl_khr_external_memory_win32` and `cl_khr_external_semaphore_win32`, and Vulkan `VK_KHR_external_memory_win32` and `VK_KHR_external_semaphore_win32`. On Linux, the extensions are `cl_khr_external_memory_opaque_fd`, `cl_khr_external_semaphore_opaque_fd`, `VK_KHR_external_memory_fd` and `VK_KHR_external_semaphore_fd`. The sample looks for such a device on every platform. If there is none, or no Vulkan driver, it prints a message and exits with code 0.
- The device is matched by its device UUID only. Vulkan also has a driver UUID, but the OpenCL and Vulkan drivers of the same device can report different ones.
- OpenCL must be able to import the handle types, listed for the platform or the device (`CL_PLATFORM_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR`, `CL_DEVICE_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR` and the matching semaphore queries), and Vulkan to export them (`vkGetPhysicalDeviceExternalBufferProperties`, `vkGetPhysicalDeviceExternalSemaphoreProperties`).
- The SDK's OpenCL headers list `cl_khr_external_semaphore_win32` as a beta extension, so the sample defines `CL_ENABLE_BETA_EXTENSIONS` on Windows.
- External memory and semaphores are core in Vulkan 1.1, so the sample asks for Vulkan 1.1 and enables only the extensions for the handle types.
- Vulkan creates the semaphores with `VkExportSemaphoreCreateInfo` and the memory with `VkExportMemoryAllocateInfo`, as a dedicated allocation, which holds only that buffer (`VkMemoryDedicatedAllocateInfo`), because some drivers require one for exported memory. It exports them with `vkGetSemaphoreWin32HandleKHR` and `vkGetMemoryWin32HandleKHR`, or `vkGetSemaphoreFdKHR` and `vkGetMemoryFdKHR` on Linux.
- OpenCL imports the semaphores with `clCreateSemaphoreWithPropertiesKHR` (`cl::Semaphore`), as binary semaphores, which are signalled once and then waited on once, and the memory with `clCreateBufferWithProperties` (`cl::Buffer`).
- OpenCL waits for and signals semaphores with `clEnqueueWaitSemaphoresKHR` and `clEnqueueSignalSemaphoresKHR`. They are enqueued like other commands and run in queue order. The queue is flushed after the signal: OpenCL may hold enqueued commands until a flush, and Vulkan's wait would then never complete.
- Only one API may use a shared buffer at a time. OpenCL acquires the shared buffers before the kernel and releases them after it (`clEnqueueAcquireExternalMemObjectsKHR`, `clEnqueueReleaseExternalMemObjectsKHR`). On the Vulkan side, buffer memory barriers hand the buffers to the external queue family (`VK_QUEUE_FAMILY_EXTERNAL`), which stands for OpenCL, and take `y` back.
- Vulkan and OpenCL don't take ownership of Windows handles, so the sample closes them at the end. On Linux, OpenCL takes ownership of the imported file descriptors, so the sample doesn't close them.

## Application flow

1. Create a Vulkan instance and select a device that OpenCL and Vulkan can share.
2. Create a Vulkan device, the shared buffers `x` and `y`, a host-visible staging buffer, and two exportable semaphores.
3. Fill the staging buffer with random input, and record the Vulkan upload and readback commands.
4. Export the buffers and semaphores, and import them into OpenCL.
5. Submit the upload to Vulkan; in OpenCL, enqueue the wait, the acquire, the kernel, the release and the signal, and flush; submit the readback to Vulkan.
6. Wait for the readback fence and check the result on the host.

## Command Line Options

| Option | Default Value | Description |
|:--|:-:|:--|
| `-l <length>` | 1048576 | Specify the length of the buffers.
| `-q` | | Don't print the selected platform and device.

## Used API surface

```c++
cl::util::supports_extension(cl::Device, cl::string)
cl::util::read_exe_relative_text_file(const char*)
cl::sdk::fill_with_random(...)
cl::Platform::get(vector<cl::Platform>*)
cl::Platform::getDevices(cl_device_type, vector<cl::Device>*)
clGetDeviceInfo(...)
clGetPlatformInfo(...)
cl::Device::getInfo<cl_device_info>()
cl::Platform::getInfo<cl_platform_info>()
cl::Context(cl::Device)
cl::Buffer(cl::Context, vector<cl_mem_properties>, cl_mem_flags, size_type)
cl::Semaphore(cl::Context, vector<cl_semaphore_properties_khr>)
cl::Program(cl::Context, cl::string)
cl::Program::build(cl::Device)
cl::KernelFunctor<...>(cl::Program, const char*)
cl::CommandQueue(cl::Context, cl::Device)
cl::CommandQueue::enqueueWaitSemaphores(vector<cl::Semaphore>)
cl::CommandQueue::enqueueAcquireExternalMemObjects(vector<cl::Memory>, vector<cl::Event>*, cl::Event*)
cl::CommandQueue::enqueueReleaseExternalMemObjects(vector<cl::Memory>, vector<cl::Event>*, cl::Event*)
cl::CommandQueue::enqueueSignalSemaphores(vector<cl::Semaphore>)
cl::CommandQueue::flush()
cl::CommandQueue::finish()
```
