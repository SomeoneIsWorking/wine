/*
 * A queue family for copies where the host has none
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */


/* A Windows game that streams its data looks for a queue family that can do nothing but copy, records its
 * uploads for it and waits for them. Android's drivers have one family for everything. The game then puts the
 * uploads into the queue it draws with, where each waits for all the drawing before it, and so does the game.
 *
 * Where the host's drawing family has a queue to spare, the client is told of one more family, for copies alone,
 * with one queue: the host's last. What names that family is translated on the way down. A transfer of ownership
 * between the two families is none for the host: the releasing half keeps the layout transition, the acquiring
 * half loses it. */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <pthread.h>

#include "win32u_private.h"
#include "wine/list.h"
#include "wine/vulkan.h"
#include "wine/vulkan_driver.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

#define MAX_FAMILIES 8

#define ALL_QUEUES_FUNCS \
    USE_VK_FUNC( vkGetDeviceQueue ) \
    USE_VK_FUNC( vkGetDeviceQueue2 ) \
    USE_VK_FUNC( vkCreateCommandPool ) \
    USE_VK_FUNC( vkDestroyCommandPool ) \
    USE_VK_FUNC( vkAllocateCommandBuffers ) \
    USE_VK_FUNC( vkFreeCommandBuffers ) \
    USE_VK_FUNC( vkCreateBuffer ) \
    USE_VK_FUNC( vkCreateImage ) \
    USE_VK_FUNC( vkCreateSwapchainKHR ) \
    USE_VK_FUNC( vkGetDeviceBufferMemoryRequirements ) \
    USE_VK_FUNC( vkGetDeviceBufferMemoryRequirementsKHR ) \
    USE_VK_FUNC( vkGetDeviceImageMemoryRequirements ) \
    USE_VK_FUNC( vkGetDeviceImageMemoryRequirementsKHR ) \
    USE_VK_FUNC( vkCmdPipelineBarrier ) \
    USE_VK_FUNC( vkCmdPipelineBarrier2 ) \
    USE_VK_FUNC( vkCmdPipelineBarrier2KHR ) \
    USE_VK_FUNC( vkCmdSetEvent2 ) \
    USE_VK_FUNC( vkCmdSetEvent2KHR ) \
    USE_VK_FUNC( vkCmdWaitEvents ) \
    USE_VK_FUNC( vkCmdWaitEvents2 ) \
    USE_VK_FUNC( vkCmdWaitEvents2KHR )

/* the family the client is told of, and the queue it stands for */
struct copy_family
{
    uint32_t index;
    uint32_t host_family;
    uint32_t host_queue;
};

/* a command pool of the copy family, or a command buffer from one */
struct copy_object
{
    struct list entry;
    UINT64      handle;
    UINT64      pool;
};

struct queues_device
{
    struct list        entry;
    VkDevice           device;
    struct copy_family family;
    struct list        pools;
    struct list        buffers;
#define USE_VK_FUNC( name ) PFN_##name p_##name;
    ALL_QUEUES_FUNCS
#undef USE_VK_FUNC
};

static pthread_mutex_t queues_lock = PTHREAD_MUTEX_INITIALIZER;
static struct list devices = LIST_INIT( devices );

/* the loader's, the same for every instance */
static PFN_vkGetPhysicalDeviceQueueFamilyProperties p_get_families;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties2 p_get_families2, p_get_families2_khr;
static PFN_vkGetPhysicalDeviceSurfaceSupportKHR p_get_surface_support;

static BOOL get_copy_family( VkPhysicalDevice device, struct copy_family *family )
{
    VkQueueFamilyProperties hosts[MAX_FAMILIES];
    uint32_t i, count = 0;
    BOOL found = FALSE;

    p_get_families( device, &count, NULL );
    if (!count || count > MAX_FAMILIES) return FALSE;
    p_get_families( device, &count, hosts );
    for (i = 0; i < count; i++)
    {
        if (!(hosts[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) return FALSE;
        if (found || !(hosts[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || hosts[i].queueCount < 2) continue;
        family->host_family = i;
        family->host_queue = hosts[i].queueCount - 1;
        found = TRUE;
    }
    family->index = count;
    return found;
}

BOOL vulkan_is_copy_family( VkPhysicalDevice device, uint32_t index )
{
    struct copy_family family;

    return p_get_families && get_copy_family( device, &family ) && family.index == index;
}

static VkQueueFamilyProperties describe_copy_family( const VkQueueFamilyProperties *host )
{
    VkQueueFamilyProperties copy = *host;

    copy.queueFlags = VK_QUEUE_TRANSFER_BIT;
    copy.queueCount = 1;
    return copy;
}

static void VKAPI_CALL queues_vkGetPhysicalDeviceQueueFamilyProperties( VkPhysicalDevice device, uint32_t *count,
                                                                        VkQueueFamilyProperties *properties )
{
    VkQueueFamilyProperties all[MAX_FAMILIES + 1];
    struct copy_family family;
    uint32_t hosts;

    if (!get_copy_family( device, &family ))
    {
        p_get_families( device, count, properties );
        return;
    }
    if (!properties)
    {
        *count = family.index + 1;
        return;
    }
    hosts = family.index;
    p_get_families( device, &hosts, all );
    all[family.index] = describe_copy_family( &all[family.host_family] );
    all[family.host_family].queueCount--;
    *count = min( *count, family.index + 1 );
    memcpy( properties, all, *count * sizeof(*all) );
}

static void get_families2( PFN_vkGetPhysicalDeviceQueueFamilyProperties2 get, VkPhysicalDevice device, uint32_t *count,
                           VkQueueFamilyProperties2 *properties )
{
    VkQueueFamilyProperties2 host[MAX_FAMILIES] = {{0}};
    struct copy_family family;
    uint32_t i, hosts;

    if (!get_copy_family( device, &family ))
    {
        get( device, count, properties );
        return;
    }
    if (!properties)
    {
        *count = family.index + 1;
        return;
    }
    hosts = min( *count, family.index );
    get( device, &hosts, properties );
    if (family.host_family < hosts) properties[family.host_family].queueFamilyProperties.queueCount--;
    if (*count <= family.index) return;

    /* what the client asks for besides is the host family's answer too */
    for (i = 0; i < family.index; i++) host[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
    host[family.host_family].pNext = properties[family.index].pNext;
    get( device, &hosts, host );
    properties[family.index].queueFamilyProperties = describe_copy_family( &host[family.host_family].queueFamilyProperties );
    *count = family.index + 1;
}

static void VKAPI_CALL queues_vkGetPhysicalDeviceQueueFamilyProperties2( VkPhysicalDevice device, uint32_t *count,
                                                                         VkQueueFamilyProperties2 *properties )
{
    get_families2( p_get_families2, device, count, properties );
}

static void VKAPI_CALL queues_vkGetPhysicalDeviceQueueFamilyProperties2KHR( VkPhysicalDevice device, uint32_t *count,
                                                                            VkQueueFamilyProperties2 *properties )
{
    get_families2( p_get_families2_khr, device, count, properties );
}

static VkResult VKAPI_CALL queues_vkGetPhysicalDeviceSurfaceSupportKHR( VkPhysicalDevice device, uint32_t index,
                                                                        VkSurfaceKHR surface, VkBool32 *supported )
{
    if (!vulkan_is_copy_family( device, index )) return p_get_surface_support( device, index, surface, supported );
    *supported = VK_FALSE;
    return VK_SUCCESS;
}

/* puts itself between the instance's client and what the instance calls now */
void vulkan_offer_copy_family( struct vulkan_instance *instance )
{
    p_get_families = instance->p_vkGetPhysicalDeviceQueueFamilyProperties;
    p_get_families2 = instance->p_vkGetPhysicalDeviceQueueFamilyProperties2;
    p_get_families2_khr = instance->p_vkGetPhysicalDeviceQueueFamilyProperties2KHR;
    p_get_surface_support = instance->p_vkGetPhysicalDeviceSurfaceSupportKHR;

    instance->p_vkGetPhysicalDeviceQueueFamilyProperties = queues_vkGetPhysicalDeviceQueueFamilyProperties;
    if (p_get_families2) instance->p_vkGetPhysicalDeviceQueueFamilyProperties2 = queues_vkGetPhysicalDeviceQueueFamilyProperties2;
    if (p_get_families2_khr) instance->p_vkGetPhysicalDeviceQueueFamilyProperties2KHR = queues_vkGetPhysicalDeviceQueueFamilyProperties2KHR;
    if (p_get_surface_support) instance->p_vkGetPhysicalDeviceSurfaceSupportKHR = queues_vkGetPhysicalDeviceSurfaceSupportKHR;
}

/* The queues to ask the host for when the client wants the copy family's; NULL when it does not. The host's
 * family is then asked for all its queues. To be freed after the device was created. */
VkDeviceQueueCreateInfo *vulkan_get_host_queues( VkPhysicalDevice device, const VkDeviceCreateInfo *info, uint32_t *count )
{
    VkDeviceQueueCreateInfo *hosts, *all = NULL;
    struct copy_family family;
    float *priorities;
    BOOL wanted = FALSE;
    uint32_t i;

    if (!p_get_families || !get_copy_family( device, &family )) return NULL;
    for (i = 0; i < info->queueCreateInfoCount; i++) wanted |= info->pQueueCreateInfos[i].queueFamilyIndex == family.index;
    if (!wanted) return NULL;
    if (!(hosts = calloc( 1, (info->queueCreateInfoCount + 1) * sizeof(*hosts) + (family.host_queue + 1) * sizeof(*priorities) )))
        return NULL;
    priorities = (float *)(hosts + info->queueCreateInfoCount + 1);
    for (i = 0; i <= family.host_queue; i++) priorities[i] = 1.0f;

    for (*count = 0, i = 0; i < info->queueCreateInfoCount; i++)
    {
        const VkDeviceQueueCreateInfo *queues = info->pQueueCreateInfos + i;

        if (queues->queueFamilyIndex == family.index) continue;
        hosts[*count] = *queues;
        if (queues->queueFamilyIndex == family.host_family && !queues->flags)
        {
            memcpy( priorities, queues->pQueuePriorities, min( queues->queueCount, family.host_queue ) * sizeof(*priorities) );
            all = hosts + *count;
        }
        ++*count;
    }
    if (!all)
    {
        all = hosts + (*count)++;
        all->sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        all->queueFamilyIndex = family.host_family;
    }
    all->queueCount = family.host_queue + 1;
    all->pQueuePriorities = priorities;
    return hosts;
}

/* a device's command buffers begin with its dispatch pointer */
static struct queues_device *get_device( const void *dispatchable )
{
    struct queues_device *device, *found = NULL;

    pthread_mutex_lock( &queues_lock );
    LIST_FOR_EACH_ENTRY( device, &devices, struct queues_device, entry )
        if (*(void **)device->device == *(void *const *)dispatchable) found = device;
    pthread_mutex_unlock( &queues_lock );
    return found;
}

static struct copy_object *find_object( struct list *list, UINT64 handle )
{
    struct copy_object *object;

    LIST_FOR_EACH_ENTRY( object, list, struct copy_object, entry ) if (object->handle == handle) return object;
    return NULL;
}

static BOOL add_object( struct list *list, UINT64 handle, UINT64 pool )
{
    struct copy_object *object;

    if (!(object = malloc( sizeof(*object) ))) return FALSE;
    object->handle = handle;
    object->pool = pool;
    list_add_tail( list, &object->entry );
    return TRUE;
}

static void remove_object( struct copy_object *object )
{
    list_remove( &object->entry );
    free( object );
}

static uint32_t get_host_family( const struct queues_device *device, uint32_t index )
{
    return index == device->family.index ? device->family.host_family : index;
}

static void VKAPI_CALL queues_vkGetDeviceQueue( VkDevice handle, uint32_t index, uint32_t queue_index, VkQueue *queue )
{
    struct queues_device *device = get_device( handle );

    if (index == device->family.index) queue_index = device->family.host_queue;
    device->p_vkGetDeviceQueue( handle, get_host_family( device, index ), queue_index, queue );
}

static void VKAPI_CALL queues_vkGetDeviceQueue2( VkDevice handle, const VkDeviceQueueInfo2 *info, VkQueue *queue )
{
    struct queues_device *device = get_device( handle );
    VkDeviceQueueInfo2 host = *info;

    if (info->queueFamilyIndex == device->family.index) host.queueIndex = device->family.host_queue;
    host.queueFamilyIndex = get_host_family( device, info->queueFamilyIndex );
    device->p_vkGetDeviceQueue2( handle, &host, queue );
}

static VkResult VKAPI_CALL queues_vkCreateCommandPool( VkDevice handle, const VkCommandPoolCreateInfo *info,
                                                       const VkAllocationCallbacks *allocator, VkCommandPool *pool )
{
    struct queues_device *device = get_device( handle );
    VkCommandPoolCreateInfo host = *info;
    VkResult res;
    BOOL added;

    host.queueFamilyIndex = get_host_family( device, info->queueFamilyIndex );
    if ((res = device->p_vkCreateCommandPool( handle, &host, allocator, pool ))) return res;
    if (info->queueFamilyIndex != device->family.index) return VK_SUCCESS;

    pthread_mutex_lock( &queues_lock );
    added = add_object( &device->pools, (UINT64)*pool, 0 );
    pthread_mutex_unlock( &queues_lock );
    if (added) return VK_SUCCESS;
    device->p_vkDestroyCommandPool( handle, *pool, allocator );
    *pool = VK_NULL_HANDLE;
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static void VKAPI_CALL queues_vkDestroyCommandPool( VkDevice handle, VkCommandPool pool, const VkAllocationCallbacks *allocator )
{
    struct queues_device *device = get_device( handle );
    struct copy_object *object, *next;

    pthread_mutex_lock( &queues_lock );
    if ((object = find_object( &device->pools, (UINT64)pool )))
    {
        remove_object( object );
        LIST_FOR_EACH_ENTRY_SAFE( object, next, &device->buffers, struct copy_object, entry )
            if (object->pool == (UINT64)pool) remove_object( object );
    }
    pthread_mutex_unlock( &queues_lock );
    device->p_vkDestroyCommandPool( handle, pool, allocator );
}

static VkResult VKAPI_CALL queues_vkAllocateCommandBuffers( VkDevice handle, const VkCommandBufferAllocateInfo *info,
                                                            VkCommandBuffer *buffers )
{
    struct queues_device *device = get_device( handle );
    VkResult res;
    uint32_t i;

    if ((res = device->p_vkAllocateCommandBuffers( handle, info, buffers ))) return res;
    pthread_mutex_lock( &queues_lock );
    if (find_object( &device->pools, (UINT64)info->commandPool ))
    {
        for (i = 0; i < info->commandBufferCount && !res; i++)
            if (!add_object( &device->buffers, (UINT_PTR)buffers[i], (UINT64)info->commandPool )) res = VK_ERROR_OUT_OF_HOST_MEMORY;
        while (res && i--)
        {
            struct copy_object *object = find_object( &device->buffers, (UINT_PTR)buffers[i] );
            if (object) remove_object( object );
        }
    }
    pthread_mutex_unlock( &queues_lock );
    if (res)
    {
        device->p_vkFreeCommandBuffers( handle, info->commandPool, info->commandBufferCount, buffers );
        memset( buffers, 0, info->commandBufferCount * sizeof(*buffers) );
    }
    return res;
}

static void VKAPI_CALL queues_vkFreeCommandBuffers( VkDevice handle, VkCommandPool pool, uint32_t count, const VkCommandBuffer *buffers )
{
    struct queues_device *device = get_device( handle );
    struct copy_object *object;
    uint32_t i;

    pthread_mutex_lock( &queues_lock );
    for (i = 0; i < count; i++) if ((object = find_object( &device->buffers, (UINT_PTR)buffers[i] ))) remove_object( object );
    pthread_mutex_unlock( &queues_lock );
    device->p_vkFreeCommandBuffers( handle, pool, count, buffers );
}

/* Two families of the client's may be one of the host's, and one alone shares nothing. */
static void share_with_hosts( const struct queues_device *device, VkSharingMode *mode, uint32_t *count,
                              const uint32_t **families, uint32_t hosts[MAX_FAMILIES] )
{
    uint32_t i, j, used = 0;

    if (*mode != VK_SHARING_MODE_CONCURRENT || *count > MAX_FAMILIES) return;
    for (i = 0; i < *count; i++)
    {
        uint32_t family = get_host_family( device, (*families)[i] );

        for (j = 0; j < used && hosts[j] != family; j++) {}
        if (j == used) hosts[used++] = family;
    }
    *count = used;
    *families = hosts;
    if (used > 1) return;
    *mode = VK_SHARING_MODE_EXCLUSIVE;
    *count = 0;
    *families = NULL;
}

#define SHARE_WITH_HOSTS( device, info, hosts ) \
    share_with_hosts( device, (VkSharingMode *)&(info)->sharingMode, &(info)->queueFamilyIndexCount, &(info)->pQueueFamilyIndices, hosts )

static VkResult VKAPI_CALL queues_vkCreateBuffer( VkDevice handle, const VkBufferCreateInfo *info,
                                                  const VkAllocationCallbacks *allocator, VkBuffer *buffer )
{
    struct queues_device *device = get_device( handle );
    VkBufferCreateInfo host = *info;
    uint32_t families[MAX_FAMILIES];

    SHARE_WITH_HOSTS( device, &host, families );
    return device->p_vkCreateBuffer( handle, &host, allocator, buffer );
}

static VkResult VKAPI_CALL queues_vkCreateImage( VkDevice handle, const VkImageCreateInfo *info,
                                                 const VkAllocationCallbacks *allocator, VkImage *image )
{
    struct queues_device *device = get_device( handle );
    VkImageCreateInfo host = *info;
    uint32_t families[MAX_FAMILIES];

    SHARE_WITH_HOSTS( device, &host, families );
    return device->p_vkCreateImage( handle, &host, allocator, image );
}

static VkResult VKAPI_CALL queues_vkCreateSwapchainKHR( VkDevice handle, const VkSwapchainCreateInfoKHR *info,
                                                        const VkAllocationCallbacks *allocator, VkSwapchainKHR *swapchain )
{
    struct queues_device *device = get_device( handle );
    VkSwapchainCreateInfoKHR host = *info;
    uint32_t families[MAX_FAMILIES];

    share_with_hosts( device, &host.imageSharingMode, &host.queueFamilyIndexCount, &host.pQueueFamilyIndices, families );
    return device->p_vkCreateSwapchainKHR( handle, &host, allocator, swapchain );
}

#define DEFINE_BUFFER_REQUIREMENTS( name ) \
    static void VKAPI_CALL queues_##name( VkDevice handle, const VkDeviceBufferMemoryRequirements *info, VkMemoryRequirements2 *need ) \
    { \
        struct queues_device *device = get_device( handle ); \
        VkDeviceBufferMemoryRequirements host = *info; \
        VkBufferCreateInfo buffer = *info->pCreateInfo; \
        uint32_t families[MAX_FAMILIES]; \
        SHARE_WITH_HOSTS( device, &buffer, families ); \
        host.pCreateInfo = &buffer; \
        device->p_##name( handle, &host, need ); \
    }
DEFINE_BUFFER_REQUIREMENTS( vkGetDeviceBufferMemoryRequirements )
DEFINE_BUFFER_REQUIREMENTS( vkGetDeviceBufferMemoryRequirementsKHR )
#undef DEFINE_BUFFER_REQUIREMENTS

#define DEFINE_IMAGE_REQUIREMENTS( name ) \
    static void VKAPI_CALL queues_##name( VkDevice handle, const VkDeviceImageMemoryRequirements *info, VkMemoryRequirements2 *need ) \
    { \
        struct queues_device *device = get_device( handle ); \
        VkDeviceImageMemoryRequirements host = *info; \
        VkImageCreateInfo image = *info->pCreateInfo; \
        uint32_t families[MAX_FAMILIES]; \
        SHARE_WITH_HOSTS( device, &image, families ); \
        host.pCreateInfo = &image; \
        device->p_##name( handle, &host, need ); \
    }
DEFINE_IMAGE_REQUIREMENTS( vkGetDeviceImageMemoryRequirements )
DEFINE_IMAGE_REQUIREMENTS( vkGetDeviceImageMemoryRequirementsKHR )
#undef DEFINE_IMAGE_REQUIREMENTS

/* The host's families for a barrier; returns whether it is the acquiring half of a transfer that is none for the host. */
static BOOL transfer_in_host( struct queues_device *device, VkCommandBuffer commands, uint32_t *src, uint32_t *dst )
{
    uint32_t from = *src, to = *dst;
    BOOL copying;

    if (from != device->family.index && to != device->family.index) return FALSE;
    *src = get_host_family( device, from );
    *dst = get_host_family( device, to );
    if (*src != *dst || from == to) return FALSE;
    *src = *dst = VK_QUEUE_FAMILY_IGNORED;
    pthread_mutex_lock( &queues_lock );
    copying = !!find_object( &device->buffers, (UINT_PTR)commands );
    pthread_mutex_unlock( &queues_lock );
    return copying == (to == device->family.index);
}

/* the barriers of one command, for the host */
struct host_barriers
{
    void *buffers;
    void *images;
};

#define DEFINE_HOST_BARRIERS( name, buffer_type, image_type ) \
    static void name( struct queues_device *device, VkCommandBuffer commands, uint32_t buffer_count, const buffer_type **buffers, \
                      uint32_t image_count, const image_type **images, struct host_barriers *host ) \
    { \
        uint32_t i; \
        BOOL transfers = FALSE; \
        memset( host, 0, sizeof(*host) ); \
        for (i = 0; i < buffer_count; i++) \
            transfers |= (*buffers)[i].srcQueueFamilyIndex == device->family.index || (*buffers)[i].dstQueueFamilyIndex == device->family.index; \
        for (i = 0; i < image_count; i++) \
            transfers |= (*images)[i].srcQueueFamilyIndex == device->family.index || (*images)[i].dstQueueFamilyIndex == device->family.index; \
        if (!transfers) return; \
        if (!(host->buffers = malloc( buffer_count * sizeof(**buffers) + 1 )) || \
            !(host->images = malloc( image_count * sizeof(**images) + 1 ))) \
        { \
            ERR( "no memory for %u barriers\n", buffer_count + image_count ); \
            return; \
        } \
        if (buffer_count) *buffers = memcpy( host->buffers, *buffers, buffer_count * sizeof(**buffers) ); \
        if (image_count) *images = memcpy( host->images, *images, image_count * sizeof(**images) ); \
        for (i = 0; i < buffer_count; i++) \
        { \
            buffer_type *buffer = (buffer_type *)host->buffers + i; \
            transfer_in_host( device, commands, &buffer->srcQueueFamilyIndex, &buffer->dstQueueFamilyIndex ); \
        } \
        for (i = 0; i < image_count; i++) \
        { \
            image_type *image = (image_type *)host->images + i; \
            if (transfer_in_host( device, commands, &image->srcQueueFamilyIndex, &image->dstQueueFamilyIndex )) \
                image->oldLayout = image->newLayout; \
        } \
    }
DEFINE_HOST_BARRIERS( get_host_barriers, VkBufferMemoryBarrier, VkImageMemoryBarrier )
DEFINE_HOST_BARRIERS( get_host_barriers2, VkBufferMemoryBarrier2, VkImageMemoryBarrier2 )
#undef DEFINE_HOST_BARRIERS

static void free_host_barriers( struct host_barriers *host )
{
    free( host->buffers );
    free( host->images );
}

static void VKAPI_CALL queues_vkCmdPipelineBarrier( VkCommandBuffer commands, VkPipelineStageFlags src_stages,
                                                    VkPipelineStageFlags dst_stages, VkDependencyFlags dependencies,
                                                    uint32_t memory_count, const VkMemoryBarrier *memory,
                                                    uint32_t buffer_count, const VkBufferMemoryBarrier *buffers,
                                                    uint32_t image_count, const VkImageMemoryBarrier *images )
{
    struct queues_device *device = get_device( commands );
    struct host_barriers host;

    get_host_barriers( device, commands, buffer_count, &buffers, image_count, &images, &host );
    device->p_vkCmdPipelineBarrier( commands, src_stages, dst_stages, dependencies, memory_count, memory, buffer_count, buffers,
                                    image_count, images );
    free_host_barriers( &host );
}

static void VKAPI_CALL queues_vkCmdWaitEvents( VkCommandBuffer commands, uint32_t event_count, const VkEvent *events,
                                               VkPipelineStageFlags src_stages, VkPipelineStageFlags dst_stages,
                                               uint32_t memory_count, const VkMemoryBarrier *memory,
                                               uint32_t buffer_count, const VkBufferMemoryBarrier *buffers,
                                               uint32_t image_count, const VkImageMemoryBarrier *images )
{
    struct queues_device *device = get_device( commands );
    struct host_barriers host;

    get_host_barriers( device, commands, buffer_count, &buffers, image_count, &images, &host );
    device->p_vkCmdWaitEvents( commands, event_count, events, src_stages, dst_stages, memory_count, memory, buffer_count, buffers,
                               image_count, images );
    free_host_barriers( &host );
}

static VkDependencyInfo get_host_dependency( struct queues_device *device, VkCommandBuffer commands, const VkDependencyInfo *info,
                                             struct host_barriers *host )
{
    VkDependencyInfo dependency = *info;

    get_host_barriers2( device, commands, info->bufferMemoryBarrierCount, &dependency.pBufferMemoryBarriers,
                        info->imageMemoryBarrierCount, &dependency.pImageMemoryBarriers, host );
    return dependency;
}

#define DEFINE_BARRIER2( name ) \
    static void VKAPI_CALL queues_##name( VkCommandBuffer commands, const VkDependencyInfo *info ) \
    { \
        struct queues_device *device = get_device( commands ); \
        struct host_barriers host; \
        VkDependencyInfo dependency = get_host_dependency( device, commands, info, &host ); \
        device->p_##name( commands, &dependency ); \
        free_host_barriers( &host ); \
    }
DEFINE_BARRIER2( vkCmdPipelineBarrier2 )
DEFINE_BARRIER2( vkCmdPipelineBarrier2KHR )
#undef DEFINE_BARRIER2

#define DEFINE_SET_EVENT2( name ) \
    static void VKAPI_CALL queues_##name( VkCommandBuffer commands, VkEvent event, const VkDependencyInfo *info ) \
    { \
        struct queues_device *device = get_device( commands ); \
        struct host_barriers host; \
        VkDependencyInfo dependency = get_host_dependency( device, commands, info, &host ); \
        device->p_##name( commands, event, &dependency ); \
        free_host_barriers( &host ); \
    }
DEFINE_SET_EVENT2( vkCmdSetEvent2 )
DEFINE_SET_EVENT2( vkCmdSetEvent2KHR )
#undef DEFINE_SET_EVENT2

#define DEFINE_WAIT_EVENTS2( name ) \
    static void VKAPI_CALL queues_##name( VkCommandBuffer commands, uint32_t count, const VkEvent *events, const VkDependencyInfo *infos ) \
    { \
        struct queues_device *device = get_device( commands ); \
        VkDependencyInfo *dependencies = malloc( count * sizeof(*dependencies) ); \
        struct host_barriers *hosts = calloc( count, sizeof(*hosts) ); \
        uint32_t i; \
        for (i = 0; dependencies && hosts && i < count; i++) \
            dependencies[i] = get_host_dependency( device, commands, infos + i, hosts + i ); \
        device->p_##name( commands, count, events, dependencies && hosts ? dependencies : infos ); \
        for (i = 0; hosts && i < count; i++) free_host_barriers( hosts + i ); \
        free( dependencies ); \
        free( hosts ); \
    }
DEFINE_WAIT_EVENTS2( vkCmdWaitEvents2 )
DEFINE_WAIT_EVENTS2( vkCmdWaitEvents2KHR )
#undef DEFINE_WAIT_EVENTS2

/* For a device whose client uses the copy family: puts itself between it and what the device calls now. */
BOOL vulkan_translate_copy_family( struct vulkan_device *device )
{
    struct queues_device *queues;

    if (!(queues = calloc( 1, sizeof(*queues) ))) return FALSE;
    queues->device = device->host.device;
    get_copy_family( device->physical_device->host.physical_device, &queues->family );
    list_init( &queues->pools );
    list_init( &queues->buffers );
#define USE_VK_FUNC( name ) \
    queues->p_##name = device->p_##name; \
    if (device->p_##name) device->p_##name = queues_##name;
    ALL_QUEUES_FUNCS
#undef USE_VK_FUNC

    pthread_mutex_lock( &queues_lock );
    list_add_tail( &devices, &queues->entry );
    pthread_mutex_unlock( &queues_lock );
    TRACE( "queue family %u for copies is the host's queue %u of family %u\n", queues->family.index, queues->family.host_queue,
           queues->family.host_family );
    return TRUE;
}

/* before the device is destroyed */
void vulkan_forget_copy_family( struct vulkan_device *device )
{
    struct queues_device *queues = get_device( device->host.device );
    struct copy_object *object, *next;

    if (!queues) return;
    pthread_mutex_lock( &queues_lock );
    list_remove( &queues->entry );
    pthread_mutex_unlock( &queues_lock );
    LIST_FOR_EACH_ENTRY_SAFE( object, next, &queues->pools, struct copy_object, entry ) free( object );
    LIST_FOR_EACH_ENTRY_SAFE( object, next, &queues->buffers, struct copy_object, entry ) free( object );
    free( queues );
}
