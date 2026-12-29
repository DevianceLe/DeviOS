/* dvvk_wsi.h: Vulkan's window-system and loader-layer interface, as far as dvwsi (the present layer) uses it.
 * From the Vulkan specification and the loader's vk_layer.h; layouts as Khronos' headers on x86-64. */
#ifndef DVVK_WSI_H
#define DVVK_WSI_H
#include "dvvk.h"

typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (*PFN_vkGetDeviceProcAddr)(VkDevice, const char *);
typedef VkResult (*PFN_vkSetDeviceLoaderData)(VkDevice, void *);

enum {
    VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO = 47, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO = 48,
    VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR = 1000001000, VK_STRUCTURE_TYPE_PRESENT_INFO_KHR = 1000001001,
    VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR = 1000006000,
    VK_STRUCTURE_TYPE_DEVICE_GROUP_PRESENT_CAPABILITIES_KHR = 1000060007,
    VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR = 1000060010,
    VK_STRUCTURE_TYPE_SHARED_PRESENT_SURFACE_CAPABILITIES_KHR = 1000111000,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR = 1000119000, VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR = 1000119001,
    VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR = 1000119002, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO = 1000147000,
    VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR = 1000239000,
    VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT = 1000274001,
    VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT = 1000274002,
    VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT = 1000274000,
};
enum { VK_LAYER_LINK_INFO = 0, VK_LOADER_DATA_CALLBACK = 1 };
enum { LAYER_NEGOTIATE_INTERFACE_STRUCT = 1 };
enum { VK_IMAGE_LAYOUT_PRESENT_SRC_KHR = 1000001002 };
enum { VK_PRESENT_MODE_IMMEDIATE_KHR = 0, VK_PRESENT_MODE_MAILBOX_KHR = 1, VK_PRESENT_MODE_FIFO_KHR = 2, VK_PRESENT_MODE_FIFO_RELAXED_KHR = 3 };
enum { VK_COLOR_SPACE_SRGB_NONLINEAR_KHR = 0 };
enum { VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR = 1, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR = 2, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR = 8 };
enum { VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR = 1 };
enum { VK_FORMAT_B8G8R8A8_SRGB = 50 };
enum { VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR = 4 };
enum { VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT = 8, VK_IMAGE_CREATE_EXTENDED_USAGE_BIT = 0x100 };
enum { VK_IMAGE_USAGE_SAMPLED_BIT = 4, VK_IMAGE_USAGE_STORAGE_BIT = 8, VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT = 0x80 };
enum { VK_SHARING_MODE_CONCURRENT = 1 };
enum { VK_ERROR_SURFACE_LOST_KHR = -1000000000, VK_ERROR_OUT_OF_HOST_MEMORY = -1, VK_ERROR_INITIALIZATION_FAILED = -3,
       VK_ERROR_DEVICE_LOST = -4, VK_ERROR_EXTENSION_NOT_PRESENT = -7 };
enum { VK_ACCESS_MEMORY_READ_BIT = 0x8000 };
enum { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 0x10000 };

typedef struct { VkStructureType sType; const void *pNext; } VkBaseInStructure;
typedef struct { VkStructureType sType; void *pNext; } VkBaseOutStructure;

typedef struct VkLayerInstanceLink_ { struct VkLayerInstanceLink_ *pNext; PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
                                      void *pfnNextGetPhysicalDeviceProcAddr; } VkLayerInstanceLink;
typedef struct { VkStructureType sType; const void *pNext; int32_t function;
                 union { VkLayerInstanceLink *pLayerInfo; void *pfnSetInstanceLoaderData; struct { void *a, *b; } layerDevice; } u; } VkLayerInstanceCreateInfo;
typedef struct VkLayerDeviceLink_ { struct VkLayerDeviceLink_ *pNext; PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
                                    PFN_vkGetDeviceProcAddr pfnNextGetDeviceProcAddr; } VkLayerDeviceLink;
typedef struct { VkStructureType sType; const void *pNext; int32_t function;
                 union { VkLayerDeviceLink *pLayerInfo; PFN_vkSetDeviceLoaderData pfnSetDeviceLoaderData; } u; } VkLayerDeviceCreateInfo;
typedef struct { int32_t sType; void *pNext; uint32_t loaderLayerInterfaceVersion; PFN_vkGetInstanceProcAddr pfnGetInstanceProcAddr;
                 PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr; void *pfnGetPhysicalDeviceProcAddr; } VkNegotiateLayerInterface;

typedef struct { char extensionName[256]; uint32_t specVersion; } VkExtensionProperties;
struct wl_display;
struct wl_surface;
typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; struct wl_display *display; struct wl_surface *surface; } VkWaylandSurfaceCreateInfoKHR;
typedef struct { uint32_t minImageCount, maxImageCount; VkExtent2D currentExtent, minImageExtent, maxImageExtent; uint32_t maxImageArrayLayers;
                 VkFlags supportedTransforms, currentTransform, supportedCompositeAlpha, supportedUsageFlags; } VkSurfaceCapabilitiesKHR;
typedef struct { VkStructureType sType; void *pNext; VkSurfaceCapabilitiesKHR surfaceCapabilities; } VkSurfaceCapabilities2KHR;
typedef struct { VkStructureType sType; const void *pNext; VkSurfaceKHR surface; } VkPhysicalDeviceSurfaceInfo2KHR;
typedef struct { int32_t format; int32_t colorSpace; } VkSurfaceFormatKHR;
typedef struct { VkStructureType sType; void *pNext; VkSurfaceFormatKHR surfaceFormat; } VkSurfaceFormat2KHR;
typedef struct { VkStructureType sType; void *pNext; VkBool32 supportsProtected; } VkSurfaceProtectedCapabilitiesKHR;
typedef struct { VkStructureType sType; void *pNext; VkFlags sharedPresentSupportedUsageFlags; } VkSharedPresentSurfaceCapabilitiesKHR;
typedef struct { VkStructureType sType; void *pNext; int32_t presentMode; } VkSurfacePresentModeEXT;
typedef struct { VkStructureType sType; void *pNext; uint32_t presentModeCount; int32_t *pPresentModes; } VkSurfacePresentModeCompatibilityEXT;
typedef struct { VkStructureType sType; void *pNext; VkFlags supportedPresentScaling, supportedPresentGravityX, supportedPresentGravityY;
                 VkExtent2D minScaledImageExtent, maxScaledImageExtent; } VkSurfacePresentScalingCapabilitiesEXT;
typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; VkSurfaceKHR surface; uint32_t minImageCount; int32_t imageFormat;
                 int32_t imageColorSpace; VkExtent2D imageExtent; uint32_t imageArrayLayers; VkFlags imageUsage; int32_t imageSharingMode;
                 uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; VkFlags preTransform, compositeAlpha;
                 int32_t presentMode; VkBool32 clipped; VkSwapchainKHR oldSwapchain; } VkSwapchainCreateInfoKHR;
typedef struct { VkStructureType sType; const void *pNext; uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores;
                 uint32_t swapchainCount; const VkSwapchainKHR *pSwapchains; const uint32_t *pImageIndices; VkResult *pResults; } VkPresentInfoKHR;
typedef struct { VkStructureType sType; const void *pNext; VkSwapchainKHR swapchain; uint64_t timeout; VkSemaphore semaphore; VkFence fence;
                 uint32_t deviceMask; } VkAcquireNextImageInfoKHR;
typedef struct { VkStructureType sType; void *pNext; uint32_t presentMask[32]; VkFlags modes; } VkDeviceGroupPresentCapabilitiesKHR;
typedef struct { VkStructureType sType; const void *pNext; uint32_t viewFormatCount; const int32_t *pViewFormats; } VkImageFormatListCreateInfo;
typedef struct { VkStructureType sType; const void *pNext; VkFlags srcAccessMask, dstAccessMask; uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
                 VkBuffer buffer; VkDeviceSize offset, size; } VkBufferMemoryBarrier;

_Static_assert(sizeof(VkSurfaceCapabilitiesKHR) == 52, "VkSurfaceCapabilitiesKHR");
_Static_assert(sizeof(VkSwapchainCreateInfoKHR) == 104, "VkSwapchainCreateInfoKHR");
_Static_assert(sizeof(VkPresentInfoKHR) == 64, "VkPresentInfoKHR");
_Static_assert(sizeof(VkAcquireNextImageInfoKHR) == 56, "VkAcquireNextImageInfoKHR");
_Static_assert(sizeof(VkLayerDeviceCreateInfo) == 32, "VkLayerDeviceCreateInfo");
_Static_assert(sizeof(VkBufferMemoryBarrier) == 56, "VkBufferMemoryBarrier");
#endif
