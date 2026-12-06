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
// The layer logs one line to stderr when an instance is created inside QEMU (or when one
// of the variables above is set), and one line the first time an extension is hidden.
// Elsewhere it is silent.
//
// State is kept per instance and per device, keyed by the dispatch pointer stored at the
// start of every dispatchable handle; a physical device shares its instance's key.
//
// No Vulkan headers needed: only the few types the dispatch chain uses are declared here.
// SPDX-License-Identifier: MIT
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LAYER_VERSION "1.1.0"

typedef void *Handle;
typedef int32_t VkResult;
typedef void (*PFN_void)(void);
typedef PFN_void (*PFN_getProcAddr)(Handle, const char *);
typedef struct BaseStruct { int32_t sType; struct BaseStruct *pNext; } BaseStruct;
typedef struct InstanceLink { struct InstanceLink *pNext; PFN_getProcAddr getInstanceProcAddr; void *getPhysicalDeviceProcAddr; } InstanceLink;
typedef struct DeviceLink { struct DeviceLink *pNext; PFN_getProcAddr getInstanceProcAddr; PFN_getProcAddr getDeviceProcAddr; } DeviceLink;
typedef struct { int32_t sType; const void *pNext; int32_t function; void *link; } LayerCreateInfo;
typedef struct { char extensionName[256]; uint32_t specVersion; } ExtensionProperties;
// Same layout as VkDeviceCreateInfo.
typedef struct {
    int32_t sType; const void *pNext; uint32_t flags;
    uint32_t queueCreateInfoCount; const void *pQueueCreateInfos;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} DeviceCreateInfo;
// Same layout as VkSurfacePresentModeCompatibilityKHR.
typedef struct { int32_t sType; void *pNext; uint32_t presentModeCount; int32_t *pPresentModes; } PresentModeCompatibility;

typedef VkResult (*PFN_createInstance)(const void *, const void *, Handle *);
typedef void (*PFN_destroyInstance)(Handle, const void *);
typedef VkResult (*PFN_createDevice)(Handle, const DeviceCreateInfo *, const void *, Handle *);
typedef void (*PFN_destroyDevice)(Handle, const void *);
typedef VkResult (*PFN_enumerateExtensions)(Handle, const char *, uint32_t *, ExtensionProperties *);
typedef VkResult (*PFN_getPresentModes)(Handle, uint64_t, uint32_t *, int32_t *);
typedef VkResult (*PFN_getPresentModes2)(Handle, const void *, uint32_t *, int32_t *);
typedef VkResult (*PFN_getSurfaceCapabilities2)(Handle, const void *, BaseStruct *);
typedef void (*PFN_getQueueFamilies)(Handle, uint32_t *, void *);

#define EXPORT __attribute__((visibility("default")))
#define VK_SUCCESS 0
#define VK_INCOMPLETE 5
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_PRESENT_MODE_MAILBOX_KHR 1
#define LOADER_INSTANCE_CREATE_INFO 47
#define LOADER_DEVICE_CREATE_INFO 48
#define SURFACE_PRESENT_MODE_COMPATIBILITY 1000274002
#define LAYER_LINK_INFO 0
#define LOG_PREFIX "reims-pascal-fix: "

// ---------------------------------------------------------------------------------------
// Settings, read once per process.

static struct {
    int qemu;                 // the process is qemu-system*
    int verbose;              // log: inside QEMU, or when a variable asks for a fix
    char hidden[1024];        // comma-separated extensions to hide (empty: none)
    int single_queue;
    int fifo;
} settings;
static pthread_once_t settings_once = PTHREAD_ONCE_INIT;

// Opens ~/.config/reims-pascal-fix/<name>, falling back to /etc/reims-pascal-fix/<name>.
static FILE *open_config(const char *name) {
    char path[512];
    const char *home = getenv("HOME");
    FILE *f = 0;
    if (home) { snprintf(path, sizeof path, "%s/.config/reims-pascal-fix/%s", home, name); f = fopen(path, "r"); }
    if (!f) { snprintf(path, sizeof path, "/etc/reims-pascal-fix/%s", name); f = fopen(path, "r"); }
    return f;
}

static void load_settings(void) {
    char name[64] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (f) { if (!fgets(name, sizeof name, f)) name[0] = 0; fclose(f); }
    settings.qemu = !strncmp(name, "qemu-system", 11);

    // 1. Extensions to hide. Default: the linear color attachment extension, only in QEMU.
    const char *hide = getenv("REIMS_PASCAL_FIX_HIDE_EXTENSIONS");
    if (!hide && settings.qemu) hide = "VK_NV_linear_color_attachment";
    if (hide) snprintf(settings.hidden, sizeof settings.hidden, "%s", hide);

    // 2. Single queue per family, as RADV and lavapipe expose. The guest's rendering and
    // the host's read of the same memory end up serialized on one queue.
    const char *single = getenv("REIMS_PASCAL_FIX_SINGLE_QUEUE");
    if (single) settings.single_queue = single[0] == '1';
    else if (settings.qemu && (f = open_config("single-queue"))) { settings.single_queue = 1; fclose(f); }

    // 3. Hide MAILBOX, so the swapchain falls back to FIFO.
    char mode[32] = {0};
    const char *present = getenv("REIMS_PASCAL_FIX_PRESENT_MODE");
    if (present) snprintf(mode, sizeof mode, "%s", present);
    else if (settings.qemu && (f = open_config("present-mode"))) { if (!fgets(mode, sizeof mode, f)) mode[0] = 0; fclose(f); }
    settings.fifo = !strncmp(mode, "fifo", 4);

    settings.verbose = settings.qemu || hide || single || present;
}

static void init_settings(void) { pthread_once(&settings_once, load_settings); }

static int is_hidden(const char *extension) {
    size_t len = strlen(extension);
    for (const char *p = settings.hidden; *p;) {
        const char *comma = strchr(p, ',');
        size_t item_len = comma ? (size_t)(comma - p) : strlen(p);
        if (item_len == len && !strncmp(p, extension, len)) return 1;
        if (!comma) break;
        p = comma + 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------
// Per-instance and per-device state.

typedef struct InstanceData {
    struct InstanceData *next;
    void *key;
    Handle instance;
    PFN_getProcAddr get_proc_addr;
    PFN_destroyInstance destroy;
} InstanceData;

typedef struct DeviceData {
    struct DeviceData *next;
    void *key;
    PFN_getProcAddr get_proc_addr;
    PFN_destroyDevice destroy;
} DeviceData;

static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static InstanceData *instances;
static DeviceData *devices;

static void *dispatch_key(Handle handle) { return handle ? *(void **)handle : 0; }

// Entries are only freed by vkDestroyInstance / vkDestroyDevice, which the application
// must not call while it uses the object, so a found entry stays valid for the call.
static InstanceData *find_instance(Handle instance_or_physical_device) {
    void *key = dispatch_key(instance_or_physical_device);
    pthread_mutex_lock(&table_lock);
    InstanceData *d = instances;
    while (d && d->key != key) d = d->next;
    pthread_mutex_unlock(&table_lock);
    return d;
}

static DeviceData *find_device(Handle device) {
    void *key = dispatch_key(device);
    pthread_mutex_lock(&table_lock);
    DeviceData *d = devices;
    while (d && d->key != key) d = d->next;
    pthread_mutex_unlock(&table_lock);
    return d;
}

// Looks up the next layer's (or the driver's) entry point for a physical device function.
static PFN_void next_instance_proc(Handle physical_device, const char *name) {
    InstanceData *d = find_instance(physical_device);
    return d ? d->get_proc_addr(d->instance, name) : 0;
}

// Finds the loader's link info in the pNext chain of a create info structure.
static LayerCreateInfo *find_link_info(const void *create_info, int32_t type) {
    for (const BaseStruct *s = ((const BaseStruct *)create_info)->pNext; s; s = s->pNext)
        if (s->sType == type && ((const LayerCreateInfo *)s)->function == LAYER_LINK_INFO) return (LayerCreateInfo *)s;
    return 0;
}

// ---------------------------------------------------------------------------------------
// Instance and device lifetime.

static VkResult create_instance(const void *create_info, const void *allocator, Handle *instance) {
    LayerCreateInfo *info = find_link_info(create_info, LOADER_INSTANCE_CREATE_INFO);
    if (!info) return VK_ERROR_INITIALIZATION_FAILED;
    InstanceLink *link = info->link;
    PFN_getProcAddr get_proc_addr = link->getInstanceProcAddr;
    PFN_createInstance next = (PFN_createInstance)get_proc_addr(0, "vkCreateInstance");
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    InstanceData *d = calloc(1, sizeof *d);
    if (!d) return VK_ERROR_OUT_OF_HOST_MEMORY;

    info->link = link->pNext;
    VkResult result = next(create_info, allocator, instance);
    if (result != VK_SUCCESS) { free(d); return result; }

    d->key = dispatch_key(*instance);
    d->instance = *instance;
    d->get_proc_addr = get_proc_addr;
    d->destroy = (PFN_destroyInstance)get_proc_addr(*instance, "vkDestroyInstance");
    pthread_mutex_lock(&table_lock);
    d->next = instances;
    instances = d;
    pthread_mutex_unlock(&table_lock);

    init_settings();
    static int logged;
    if (settings.verbose && !__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "reims-pascal-fix " LAYER_VERSION ": hide=%s single-queue=%s fifo=%s\n",
                settings.hidden[0] ? settings.hidden : "none",
                settings.single_queue ? "on" : "off", settings.fifo ? "on" : "off");
    return VK_SUCCESS;
}

static void destroy_instance(Handle instance, const void *allocator) {
    void *key = dispatch_key(instance);
    pthread_mutex_lock(&table_lock);
    InstanceData *d = 0;
    for (InstanceData **p = &instances; *p; p = &(*p)->next)
        if ((*p)->key == key) { d = *p; *p = d->next; break; }
    pthread_mutex_unlock(&table_lock);
    if (!d) return;
    if (d->destroy) d->destroy(instance, allocator);
    free(d);
}

static VkResult create_device(Handle physical_device, const DeviceCreateInfo *create_info, const void *allocator, Handle *device) {
    LayerCreateInfo *info = find_link_info(create_info, LOADER_DEVICE_CREATE_INFO);
    InstanceData *inst = find_instance(physical_device);
    if (!info || !inst) return VK_ERROR_INITIALIZATION_FAILED;
    DeviceLink *link = info->link;
    PFN_getProcAddr get_device_proc_addr = link->getDeviceProcAddr;
    PFN_createDevice next = (PFN_createDevice)link->getInstanceProcAddr(inst->instance, "vkCreateDevice");
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    DeviceData *d = calloc(1, sizeof *d);
    if (!d) return VK_ERROR_OUT_OF_HOST_MEMORY;

    // Defense: drop hidden extensions the application enables anyway, in a copy of the
    // create info (the original is const). The Khronos loader already rejects them with
    // VK_ERROR_EXTENSION_NOT_PRESENT, since it checks against the filtered list; this
    // covers callers that reach the layer some other way.
    init_settings();
    DeviceCreateInfo copy = *create_info;
    const char **names = 0;
    uint32_t hidden = 0;
    for (uint32_t i = 0; i < create_info->enabledExtensionCount; i++)
        hidden += is_hidden(create_info->ppEnabledExtensionNames[i]);
    if (hidden) {
        names = malloc(create_info->enabledExtensionCount * sizeof *names);
        if (!names) { free(d); return VK_ERROR_OUT_OF_HOST_MEMORY; }
        copy.enabledExtensionCount = 0;
        copy.ppEnabledExtensionNames = names;
        for (uint32_t i = 0; i < create_info->enabledExtensionCount; i++) {
            const char *name = create_info->ppEnabledExtensionNames[i];
            if (!is_hidden(name)) names[copy.enabledExtensionCount++] = name;
            else if (settings.verbose) fprintf(stderr, LOG_PREFIX "not enabling %s on the device\n", name);
        }
    }

    info->link = link->pNext;
    VkResult result = next(physical_device, names ? &copy : create_info, allocator, device);
    free(names);
    if (result != VK_SUCCESS) { free(d); return result; }

    d->key = dispatch_key(*device);
    d->get_proc_addr = get_device_proc_addr;
    d->destroy = (PFN_destroyDevice)get_device_proc_addr(*device, "vkDestroyDevice");
    pthread_mutex_lock(&table_lock);
    d->next = devices;
    devices = d;
    pthread_mutex_unlock(&table_lock);
    return VK_SUCCESS;
}

static void destroy_device(Handle device, const void *allocator) {
    void *key = dispatch_key(device);
    pthread_mutex_lock(&table_lock);
    DeviceData *d = 0;
    for (DeviceData **p = &devices; *p; p = &(*p)->next)
        if ((*p)->key == key) { d = *p; *p = d->next; break; }
    pthread_mutex_unlock(&table_lock);
    if (!d) return;
    if (d->destroy) d->destroy(device, allocator);
    free(d);
}

// ---------------------------------------------------------------------------------------
// 1. Hide device extensions.

static VkResult enumerate_device_extensions(Handle physical_device, const char *layer_name, uint32_t *count, ExtensionProperties *properties) {
    PFN_enumerateExtensions next = (PFN_enumerateExtensions)next_instance_proc(physical_device, "vkEnumerateDeviceExtensionProperties");
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    init_settings();
    if (layer_name || !settings.hidden[0]) return next(physical_device, layer_name, count, properties);

    uint32_t total = 0;
    VkResult result = next(physical_device, 0, &total, 0);
    if (result != VK_SUCCESS) return result;
    ExtensionProperties *all = calloc(total ? total : 1, sizeof *all);
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = next(physical_device, 0, &total, all);
    if (result < 0) { free(all); return result; }

    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; i++) {
        if (is_hidden(all[i].extensionName)) {
            static int logged;
            if (settings.verbose && !__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
                fprintf(stderr, LOG_PREFIX "hiding %s\n", all[i].extensionName);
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

// ---------------------------------------------------------------------------------------
// 2. Single queue per family.

// Clamps queueCount to 1. `stride` is the size of each array element and `offset` is
// where queueCount sits inside it.
static void clamp_queue_counts(void *families, uint32_t count, size_t stride, size_t offset) {
    init_settings();
    if (!families || !settings.single_queue) return;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t *queue_count = (uint32_t *)((char *)families + stride * i + offset);
        if (*queue_count > 1) *queue_count = 1;
    }
}

// VkQueueFamilyProperties is 24 bytes, with queueCount at offset 4.
static void get_queue_families(Handle physical_device, uint32_t *count, void *families) {
    PFN_getQueueFamilies next = (PFN_getQueueFamilies)next_instance_proc(physical_device, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (!next) { *count = 0; return; }
    next(physical_device, count, families);
    clamp_queue_counts(families, *count, 24, 4);
}

// VkQueueFamilyProperties2 is 40 bytes: sType, pNext, then VkQueueFamilyProperties at offset 16.
static void get_queue_families2_named(const char *name, Handle physical_device, uint32_t *count, void *families) {
    PFN_getQueueFamilies next = (PFN_getQueueFamilies)next_instance_proc(physical_device, name);
    if (!next) { *count = 0; return; }
    next(physical_device, count, families);
    clamp_queue_counts(families, *count, 40, 16 + 4);
}
static void get_queue_families2(Handle physical_device, uint32_t *count, void *families) {
    get_queue_families2_named("vkGetPhysicalDeviceQueueFamilyProperties2", physical_device, count, families);
}
static void get_queue_families2_khr(Handle physical_device, uint32_t *count, void *families) {
    get_queue_families2_named("vkGetPhysicalDeviceQueueFamilyProperties2KHR", physical_device, count, families);
}

// ---------------------------------------------------------------------------------------
// 3. Hide MAILBOX.

// Removes MAILBOX from `modes` in place and returns the new count.
static uint32_t drop_mailbox(int32_t *modes, uint32_t count) {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; i++)
        if (modes[i] != VK_PRESENT_MODE_MAILBOX_KHR) modes[kept++] = modes[i];
    return kept;
}

// Shared by vkGetPhysicalDeviceSurfacePresentModesKHR and ...2EXT: `query` calls the next
// implementation with the given count and array.
typedef VkResult (*PresentModeQuery)(const void *context, uint32_t *count, int32_t *modes);

static VkResult filter_present_modes(PresentModeQuery query, const void *context, uint32_t *count, int32_t *modes) {
    uint32_t total = 0;
    VkResult result = query(context, &total, 0);
    if (result != VK_SUCCESS) return result;
    int32_t *all = calloc(total ? total : 1, sizeof *all);
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = query(context, &total, all);
    if (result < 0) { free(all); return result; }
    uint32_t kept = drop_mailbox(all, total);
    if (!modes) { *count = kept; free(all); return VK_SUCCESS; }
    uint32_t copied = *count < kept ? *count : kept;
    memcpy(modes, all, copied * sizeof *all);
    *count = copied;
    free(all);
    return copied < kept ? VK_INCOMPLETE : VK_SUCCESS;
}

struct PresentModesCall { PFN_getPresentModes next; Handle physical_device; uint64_t surface; };
static VkResult query_present_modes(const void *context, uint32_t *count, int32_t *modes) {
    const struct PresentModesCall *c = context;
    return c->next(c->physical_device, c->surface, count, modes);
}

static VkResult get_present_modes(Handle physical_device, uint64_t surface, uint32_t *count, int32_t *modes) {
    PFN_getPresentModes next = (PFN_getPresentModes)next_instance_proc(physical_device, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    init_settings();
    if (!settings.fifo) return next(physical_device, surface, count, modes);
    struct PresentModesCall c = { next, physical_device, surface };
    return filter_present_modes(query_present_modes, &c, count, modes);
}

struct PresentModes2Call { PFN_getPresentModes2 next; Handle physical_device; const void *surface_info; };
static VkResult query_present_modes2(const void *context, uint32_t *count, int32_t *modes) {
    const struct PresentModes2Call *c = context;
    return c->next(c->physical_device, c->surface_info, count, modes);
}

// VK_EXT_full_screen_exclusive.
static VkResult get_present_modes2(Handle physical_device, const void *surface_info, uint32_t *count, int32_t *modes) {
    PFN_getPresentModes2 next = (PFN_getPresentModes2)next_instance_proc(physical_device, "vkGetPhysicalDeviceSurfacePresentModes2EXT");
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    init_settings();
    if (!settings.fifo) return next(physical_device, surface_info, count, modes);
    struct PresentModes2Call c = { next, physical_device, surface_info };
    return filter_present_modes(query_present_modes2, &c, count, modes);
}

// VK_KHR/EXT_surface_maintenance1: the list of present modes compatible with the one in
// VkSurfacePresentModeKHR may include MAILBOX. Remove it from the filled array. When only
// the count is queried it may be one too high, which the application handles as a
// shorter list on the second call.
static VkResult get_surface_capabilities2(Handle physical_device, const void *surface_info, BaseStruct *capabilities) {
    PFN_getSurfaceCapabilities2 next = (PFN_getSurfaceCapabilities2)next_instance_proc(physical_device, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult result = next(physical_device, surface_info, capabilities);
    init_settings();
    if (result != VK_SUCCESS || !settings.fifo) return result;
    for (BaseStruct *s = capabilities->pNext; s; s = s->pNext)
        if (s->sType == SURFACE_PRESENT_MODE_COMPATIBILITY) {
            PresentModeCompatibility *c = (PresentModeCompatibility *)s;
            if (c->pPresentModes) c->presentModeCount = drop_mailbox(c->pPresentModes, c->presentModeCount);
        }
    return result;
}

// ---------------------------------------------------------------------------------------
// Entry points.

EXPORT PFN_void vkGetDeviceProcAddr(Handle device, const char *name);

static const struct { const char *name; PFN_void function; } instance_hooks[] = {
    { "vkCreateInstance", (PFN_void)create_instance },
    { "vkDestroyInstance", (PFN_void)destroy_instance },
    { "vkCreateDevice", (PFN_void)create_device },
    { "vkEnumerateDeviceExtensionProperties", (PFN_void)enumerate_device_extensions },
    { "vkGetPhysicalDeviceQueueFamilyProperties", (PFN_void)get_queue_families },
    { "vkGetPhysicalDeviceQueueFamilyProperties2", (PFN_void)get_queue_families2 },
    { "vkGetPhysicalDeviceQueueFamilyProperties2KHR", (PFN_void)get_queue_families2_khr },
    { "vkGetPhysicalDeviceSurfacePresentModesKHR", (PFN_void)get_present_modes },
    { "vkGetPhysicalDeviceSurfacePresentModes2EXT", (PFN_void)get_present_modes2 },
    { "vkGetPhysicalDeviceSurfaceCapabilities2KHR", (PFN_void)get_surface_capabilities2 },
    { "vkDestroyDevice", (PFN_void)destroy_device },
};

EXPORT PFN_void vkGetInstanceProcAddr(Handle instance, const char *name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_void)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_void)vkGetDeviceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_void)create_instance;
    InstanceData *d = find_instance(instance);
    if (!d) return 0;
    PFN_void next = d->get_proc_addr(instance, name);
    // Only hook what the next layer or the driver provides, so the application still
    // sees NULL for functions of extensions it did not enable.
    if (!next) return 0;
    for (size_t i = 0; i < sizeof instance_hooks / sizeof instance_hooks[0]; i++)
        if (!strcmp(name, instance_hooks[i].name)) return instance_hooks[i].function;
    return next;
}

EXPORT PFN_void vkGetDeviceProcAddr(Handle device, const char *name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_void)vkGetDeviceProcAddr;
    DeviceData *d = find_device(device);
    if (!d) return 0;
    PFN_void next = d->get_proc_addr(device, name);
    if (next && !strcmp(name, "vkDestroyDevice")) return (PFN_void)destroy_device;
    return next;
}
