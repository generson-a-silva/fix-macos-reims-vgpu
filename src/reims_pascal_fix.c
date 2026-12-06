// reims-pascal-fix: a minimal Vulkan implicit layer for running macOS guests through
// reims-vgpu (QEMU apple-gfx-pci + metal2vulkan) on NVIDIA Pascal GPUs.
// Tested on a GTX 1050 Ti with driver 580.
//
// By default it only acts inside processes named "qemu-system*", where it:
//   1. hides VK_NV_linear_color_attachment, so metal2vulkan uses shadowed textures
//      instead of rendering in place into linear images (black screen on Pascal);
//   2. optionally reports a single queue per queue family (fixes the flicker caused by
//      work running on several parallel NVIDIA queues);
//   3. optionally removes MAILBOX from the present modes, so the window uses FIFO.
//
// Environment variables (take precedence over the files below, in any process):
//   REIMS_PASCAL_FIX_HIDE_EXTENSIONS="VK_ext_a,VK_ext_b"  extensions to hide
//   REIMS_PASCAL_FIX_SINGLE_QUEUE=1                       single queue per family (0 = off)
//   REIMS_PASCAL_FIX_PRESENT_MODE=fifo                    hide MAILBOX
//   REIMS_PASCAL_FIX_DISABLE=1                            disable the layer (handled by the manifest)
// Config files (only read inside qemu-system* processes):
//   ~/.config/reims-pascal-fix/single-queue   or /etc/reims-pascal-fix/single-queue  (empty file)
//   ~/.config/reims-pascal-fix/present-mode   or /etc/reims-pascal-fix/present-mode  (content: fifo)
//
// No Vulkan headers needed: only the few types the dispatch chain uses are declared here.
// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef void *Handle;
typedef int32_t VkResult;
typedef void (*PFN_void)(void);
typedef PFN_void (*PFN_getProcAddr)(Handle, const char *);
typedef struct { int32_t sType; const void *pNext; } BaseStruct;
typedef struct InstanceLink { struct InstanceLink *pNext; PFN_getProcAddr getInstanceProcAddr; void *getPhysicalDeviceProcAddr; } InstanceLink;
typedef struct DeviceLink { struct DeviceLink *pNext; PFN_getProcAddr getInstanceProcAddr; PFN_getProcAddr getDeviceProcAddr; } DeviceLink;
typedef struct { int32_t sType; const void *pNext; int32_t function; void *link; } LayerCreateInfo;
typedef struct { char extensionName[256]; uint32_t specVersion; } ExtensionProperties;
typedef VkResult (*PFN_createInstance)(const void *, const void *, Handle *);
typedef VkResult (*PFN_createDevice)(Handle, const void *, const void *, Handle *);
typedef VkResult (*PFN_enumerateExtensions)(Handle, const char *, uint32_t *, ExtensionProperties *);
typedef VkResult (*PFN_getPresentModes)(Handle, uint64_t, uint32_t *, int32_t *);
typedef void (*PFN_getQueueFamilies)(Handle, uint32_t *, void *);

#define EXPORT __attribute__((visibility("default")))
#define VK_SUCCESS 0
#define VK_INCOMPLETE 5
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_PRESENT_MODE_MAILBOX_KHR 1
#define LOADER_INSTANCE_CREATE_INFO 47
#define LOADER_DEVICE_CREATE_INFO 48
#define LAYER_LINK_INFO 0
#define LOG_PREFIX "reims-pascal-fix: "

static PFN_getProcAddr next_get_instance_proc_addr;
static PFN_getProcAddr next_get_device_proc_addr;
static Handle current_instance;

// 1 when the current process is QEMU (qemu-system-x86_64, qemu-system-aarch64, ...).
static int is_qemu(void) {
    static int cached = -1;
    if (cached < 0) {
        char name[64] = {0};
        FILE *f = fopen("/proc/self/comm", "r");
        if (f) { if (!fgets(name, sizeof name, f)) name[0] = 0; fclose(f); }
        cached = !strncmp(name, "qemu-system", 11);
    }
    return cached;
}

// Opens ~/.config/reims-pascal-fix/<name>, falling back to /etc/reims-pascal-fix/<name>.
static FILE *open_config(const char *name) {
    char path[512];
    const char *home = getenv("HOME");
    FILE *f = 0;
    if (home) { snprintf(path, sizeof path, "%s/.config/reims-pascal-fix/%s", home, name); f = fopen(path, "r"); }
    if (!f) { snprintf(path, sizeof path, "/etc/reims-pascal-fix/%s", name); f = fopen(path, "r"); }
    return f;
}

// Comma-separated list of extensions to hide. Default: the linear color attachment
// extension, only inside QEMU.
static const char *hidden_extensions(void) {
    const char *env = getenv("REIMS_PASCAL_FIX_HIDE_EXTENSIONS");
    if (env) return env;
    return is_qemu() ? "VK_NV_linear_color_attachment" : 0;
}

static int is_hidden(const char *extension) {
    const char *list = hidden_extensions();
    if (!list) return 0;
    size_t len = strlen(extension);
    for (const char *p = list; *p;) {
        const char *comma = strchr(p, ',');
        size_t item_len = comma ? (size_t)(comma - p) : strlen(p);
        if (item_len == len && !strncmp(p, extension, len)) return 1;
        if (!comma) break;
        p = comma + 1;
    }
    return 0;
}

// 2. Single queue per family, as RADV and lavapipe expose. The guest's rendering and the
// host's read of the same memory end up serialized on one queue.
static int single_queue_enabled(void) {
    static int enabled = -1;
    if (enabled >= 0) return enabled;
    const char *env = getenv("REIMS_PASCAL_FIX_SINGLE_QUEUE");
    if (env) enabled = env[0] == '1';
    else if (is_qemu()) { FILE *f = open_config("single-queue"); enabled = f != 0; if (f) fclose(f); }
    else enabled = 0;
    if (enabled) fprintf(stderr, LOG_PREFIX "single queue per family\n");
    return enabled;
}

// 3. Hide MAILBOX, so the swapchain falls back to FIFO.
static int fifo_enabled(void) {
    static int enabled = -1;
    if (enabled >= 0) return enabled;
    char value[32] = {0};
    const char *env = getenv("REIMS_PASCAL_FIX_PRESENT_MODE");
    if (env) strncpy(value, env, sizeof value - 1);
    else if (is_qemu()) {
        FILE *f = open_config("present-mode");
        if (f) { if (!fgets(value, sizeof value, f)) value[0] = 0; fclose(f); }
    }
    enabled = !strncmp(value, "fifo", 4);
    if (enabled) fprintf(stderr, LOG_PREFIX "MAILBOX hidden, presenting with FIFO\n");
    return enabled;
}

// Finds the loader's link info in the pNext chain of a create info structure.
static LayerCreateInfo *find_link_info(const void *create_info, int32_t type) {
    for (BaseStruct *s = (BaseStruct *)((const BaseStruct *)create_info)->pNext; s; s = (BaseStruct *)s->pNext)
        if (s->sType == type && ((LayerCreateInfo *)s)->function == LAYER_LINK_INFO) return (LayerCreateInfo *)s;
    return 0;
}

static VkResult create_instance(const void *create_info, const void *allocator, Handle *instance) {
    LayerCreateInfo *info = find_link_info(create_info, LOADER_INSTANCE_CREATE_INFO);
    if (!info) return VK_ERROR_INITIALIZATION_FAILED;
    InstanceLink *link = info->link;
    next_get_instance_proc_addr = link->getInstanceProcAddr;
    info->link = link->pNext;
    PFN_createInstance next = (PFN_createInstance)next_get_instance_proc_addr(0, "vkCreateInstance");
    VkResult result = next(create_info, allocator, instance);
    if (result == VK_SUCCESS) current_instance = *instance;
    return result;
}

static VkResult create_device(Handle physical_device, const void *create_info, const void *allocator, Handle *device) {
    LayerCreateInfo *info = find_link_info(create_info, LOADER_DEVICE_CREATE_INFO);
    if (!info) return VK_ERROR_INITIALIZATION_FAILED;
    DeviceLink *link = info->link;
    PFN_getProcAddr get_instance_proc_addr = link->getInstanceProcAddr;
    next_get_device_proc_addr = link->getDeviceProcAddr;
    info->link = link->pNext;
    PFN_createDevice next = (PFN_createDevice)get_instance_proc_addr(current_instance, "vkCreateDevice");
    return next(physical_device, create_info, allocator, device);
}

// 1. Hide device extensions.
static VkResult enumerate_device_extensions(Handle physical_device, const char *layer_name, uint32_t *count, ExtensionProperties *properties) {
    PFN_enumerateExtensions next = (PFN_enumerateExtensions)next_get_instance_proc_addr(current_instance, "vkEnumerateDeviceExtensionProperties");
    if (layer_name) return next(physical_device, layer_name, count, properties);

    uint32_t total = 0;
    VkResult result = next(physical_device, 0, &total, 0);
    if (result != VK_SUCCESS) return result;
    ExtensionProperties *all = calloc(total ? total : 1, sizeof *all);
    if (!all) return next(physical_device, 0, count, properties);
    result = next(physical_device, 0, &total, all);
    if (result < 0) { free(all); return result; }

    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; i++) {
        if (is_hidden(all[i].extensionName)) {
            static int logged;
            if (!logged++) fprintf(stderr, LOG_PREFIX "hiding %s\n", all[i].extensionName);
            continue;
        }
        all[kept++] = all[i];
    }
    if (!properties) { *count = kept; free(all); return VK_SUCCESS; }
    uint32_t copied = *count < kept ? *count : kept;
    memcpy(properties, all, copied * sizeof *all);
    *count = copied;
    free(all);
    return copied < kept ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult get_present_modes(Handle physical_device, uint64_t surface, uint32_t *count, int32_t *modes) {
    PFN_getPresentModes next = (PFN_getPresentModes)next_get_instance_proc_addr(current_instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    if (!fifo_enabled()) return next(physical_device, surface, count, modes);

    uint32_t total = 0;
    VkResult result = next(physical_device, surface, &total, 0);
    if (result != VK_SUCCESS) return result;
    int32_t all[16];
    if (total > 16) total = 16;
    result = next(physical_device, surface, &total, all);
    if (result < 0) return result;

    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; i++)
        if (all[i] != VK_PRESENT_MODE_MAILBOX_KHR) all[kept++] = all[i];
    if (!modes) { *count = kept; return VK_SUCCESS; }
    uint32_t copied = *count < kept ? *count : kept;
    memcpy(modes, all, copied * sizeof *all);
    *count = copied;
    return copied < kept ? VK_INCOMPLETE : VK_SUCCESS;
}

// Clamps queueCount to 1. `stride` is the size of each array element and `offset` is
// where queueCount sits inside it.
static void clamp_queue_counts(void *families, uint32_t count, size_t stride, size_t offset) {
    if (!families || !single_queue_enabled()) return;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t *queue_count = (uint32_t *)((char *)families + stride * i + offset);
        if (*queue_count > 1) *queue_count = 1;
    }
}

// VkQueueFamilyProperties is 24 bytes, with queueCount at offset 4.
static void get_queue_families(Handle physical_device, uint32_t *count, void *families) {
    PFN_getQueueFamilies next = (PFN_getQueueFamilies)next_get_instance_proc_addr(current_instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    next(physical_device, count, families);
    clamp_queue_counts(families, *count, 24, 4);
}

// VkQueueFamilyProperties2 is 40 bytes: sType, pNext, then VkQueueFamilyProperties at offset 16.
static void get_queue_families2_named(const char *name, Handle physical_device, uint32_t *count, void *families) {
    PFN_getQueueFamilies next = (PFN_getQueueFamilies)next_get_instance_proc_addr(current_instance, name);
    next(physical_device, count, families);
    clamp_queue_counts(families, *count, 40, 16 + 4);
}
static void get_queue_families2(Handle physical_device, uint32_t *count, void *families) {
    get_queue_families2_named("vkGetPhysicalDeviceQueueFamilyProperties2", physical_device, count, families);
}
static void get_queue_families2_khr(Handle physical_device, uint32_t *count, void *families) {
    get_queue_families2_named("vkGetPhysicalDeviceQueueFamilyProperties2KHR", physical_device, count, families);
}

EXPORT PFN_void vkGetDeviceProcAddr(Handle device, const char *name);

EXPORT PFN_void vkGetInstanceProcAddr(Handle instance, const char *name) {
    static const struct { const char *name; PFN_void function; } hooks[] = {
        { "vkGetInstanceProcAddr", (PFN_void)vkGetInstanceProcAddr },
        { "vkGetDeviceProcAddr", (PFN_void)vkGetDeviceProcAddr },
        { "vkCreateInstance", (PFN_void)create_instance },
        { "vkCreateDevice", (PFN_void)create_device },
        { "vkEnumerateDeviceExtensionProperties", (PFN_void)enumerate_device_extensions },
        { "vkGetPhysicalDeviceSurfacePresentModesKHR", (PFN_void)get_present_modes },
        { "vkGetPhysicalDeviceQueueFamilyProperties", (PFN_void)get_queue_families },
        { "vkGetPhysicalDeviceQueueFamilyProperties2", (PFN_void)get_queue_families2 },
        { "vkGetPhysicalDeviceQueueFamilyProperties2KHR", (PFN_void)get_queue_families2_khr },
    };
    for (size_t i = 0; i < sizeof hooks / sizeof hooks[0]; i++)
        if (!strcmp(name, hooks[i].name)) return hooks[i].function;
    return next_get_instance_proc_addr ? next_get_instance_proc_addr(instance, name) : 0;
}

EXPORT PFN_void vkGetDeviceProcAddr(Handle device, const char *name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_void)vkGetDeviceProcAddr;
    return next_get_device_proc_addr ? next_get_device_proc_addr(device, name) : 0;
}
