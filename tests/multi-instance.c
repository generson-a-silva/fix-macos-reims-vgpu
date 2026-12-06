// Exercises the layer with several instances and devices alive at once, destroyed in an
// order that would break a layer keeping a single global "current instance", and from two
// threads at the same time.
//
// Usage: multi-instance fix|none <extension>
//   fix   the layer must hide <extension> and report one queue per family;
//   none  <extension> must be listed and enabling it must work (layer inactive).
// The extension must be one every device supports; tests/check.sh uses VK_KHR_swapchain.
// SPDX-License-Identifier: MIT
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static int expect_fix;
static const char *extension;
static int failures;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

#define CHECK(cond, ...) do { if (!(cond)) { \
    pthread_mutex_lock(&lock); failures++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); \
    pthread_mutex_unlock(&lock); } } while (0)

typedef struct { VkInstance instance; VkPhysicalDevice physical_device; VkDevice device; } Context;

static int has_extension(VkPhysicalDevice pd) {
    uint32_t n = 0;
    VkResult r = vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    CHECK(r == VK_SUCCESS, "count extensions: %d", r);
    VkExtensionProperties *all = calloc(n ? n : 1, sizeof *all);
    r = vkEnumerateDeviceExtensionProperties(pd, NULL, &n, all);
    CHECK(r == VK_SUCCESS, "list extensions: %d", r);
    int found = 0;
    for (uint32_t i = 0; i < n; i++) found |= !strcmp(all[i].extensionName, extension);
    // A short array must give VK_INCOMPLETE, not overflow.
    if (n > 1) {
        uint32_t short_count = n - 1;
        r = vkEnumerateDeviceExtensionProperties(pd, NULL, &short_count, all);
        CHECK(r == VK_INCOMPLETE && short_count == n - 1, "short list: %d, %u", r, short_count);
    }
    free(all);
    return found;
}

// Largest queueCount, through both the 1.0 and the 1.1 queries (they must agree).
static uint32_t max_queue_count(VkPhysicalDevice pd) {
    uint32_t n = 0, n2 = 0, max = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    VkQueueFamilyProperties *f = calloc(n ? n : 1, sizeof *f);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, f);
    vkGetPhysicalDeviceQueueFamilyProperties2(pd, &n2, NULL);
    CHECK(n == n2, "family counts differ: %u vs %u", n, n2);
    VkQueueFamilyProperties2 *f2 = calloc(n2 ? n2 : 1, sizeof *f2);
    for (uint32_t i = 0; i < n2; i++) f2[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
    vkGetPhysicalDeviceQueueFamilyProperties2(pd, &n2, f2);
    for (uint32_t i = 0; i < n && i < n2; i++) {
        CHECK(f[i].queueCount == f2[i].queueFamilyProperties.queueCount, "family %u: %u vs %u",
              i, f[i].queueCount, f2[i].queueFamilyProperties.queueCount);
        if (f[i].queueCount > max) max = f[i].queueCount;
    }
    free(f); free(f2);
    return max;
}

// Checks every physical device of the instance; returns the largest queueCount seen.
static uint32_t check_instance(VkInstance instance) {
    uint32_t n = 0, max = 0;
    vkEnumeratePhysicalDevices(instance, &n, NULL);
    VkPhysicalDevice *pds = calloc(n ? n : 1, sizeof *pds);
    vkEnumeratePhysicalDevices(instance, &n, pds);
    CHECK(n > 0, "no physical device");
    for (uint32_t i = 0; i < n; i++) {
        int found = has_extension(pds[i]);
        if (expect_fix) CHECK(!found, "%s still listed on device %u", extension, i);
        else CHECK(found, "%s missing on device %u", extension, i);
        uint32_t q = max_queue_count(pds[i]);
        if (expect_fix) CHECK(q == 1, "device %u reports %u queues", i, q);
        if (q > max) max = q;
    }
    free(pds);
    return max;
}

static void create(Context *c) {
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkResult r = vkCreateInstance(&ici, NULL, &c->instance);
    CHECK(r == VK_SUCCESS, "vkCreateInstance: %d", r);
    if (r != VK_SUCCESS) exit(1);
    uint32_t n = 1;
    r = vkEnumeratePhysicalDevices(c->instance, &n, &c->physical_device);
    CHECK(r >= 0 && n == 1, "vkEnumeratePhysicalDevices: %d", r);

    float priority = 1;
    VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0,
                                  .queueCount = 1, .pQueuePriorities = &priority };
    const char *names[] = { extension };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                               .pQueueCreateInfos = &q, .enabledExtensionCount = 1, .ppEnabledExtensionNames = names };
    if (expect_fix) {
        // Enabling a hidden extension must fail cleanly (the loader rejects it) or have it
        // dropped by the layer; never crash, and never touch the caller's create info.
        VkDevice device = VK_NULL_HANDLE;
        r = vkCreateDevice(c->physical_device, &dci, NULL, &device);
        CHECK(r == VK_SUCCESS || r == VK_ERROR_EXTENSION_NOT_PRESENT, "vkCreateDevice with %s: %d", extension, r);
        CHECK(dci.enabledExtensionCount == 1 && names[0] == extension, "the caller's create info changed");
        if (r == VK_SUCCESS) vkDestroyDevice(device, NULL);
        dci.enabledExtensionCount = 0;
    }
    r = vkCreateDevice(c->physical_device, &dci, NULL, &c->device);
    CHECK(r == VK_SUCCESS, "vkCreateDevice: %d", r);
    if (r == VK_SUCCESS) {
        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(c->device, 0, 0, &queue);
        CHECK(queue != VK_NULL_HANDLE, "no queue");
        CHECK(vkDeviceWaitIdle(c->device) == VK_SUCCESS, "vkDeviceWaitIdle");
    }
}

static void destroy(Context *c) {
    if (c->device) vkDestroyDevice(c->device, NULL);
    vkDestroyInstance(c->instance, NULL);
}

static void *lifecycle(void *arg) {
    (void)arg;
    for (int i = 0; i < 5; i++) {
        Context c = {0};
        create(&c);
        check_instance(c.instance);
        destroy(&c);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 3 || (strcmp(argv[1], "fix") && strcmp(argv[1], "none"))) {
        fprintf(stderr, "usage: %s fix|none <extension>\n", argv[0]);
        return 2;
    }
    expect_fix = !strcmp(argv[1], "fix");
    extension = argv[2];

    // Two instances and two devices alive at once; destroy the newest first, then keep
    // using the oldest.
    Context a = {0}, b = {0};
    create(&a);
    create(&b);
    uint32_t qa = check_instance(a.instance), qb = check_instance(b.instance);
    CHECK(qa == qb, "instances disagree on queue count: %u vs %u", qa, qb);
    destroy(&b);
    CHECK(check_instance(a.instance) == qa, "queue count changed after destroying the other instance");
    Context c = {0};
    create(&c);
    check_instance(c.instance);
    destroy(&a);
    check_instance(c.instance);
    destroy(&c);

    // Two threads creating and destroying instances and devices concurrently.
    pthread_t t1, t2;
    pthread_create(&t1, NULL, lifecycle, NULL);
    pthread_create(&t2, NULL, lifecycle, NULL);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

    printf("multi-instance %s %s: max queueCount %u, %s\n", argv[1], extension, qa, failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
