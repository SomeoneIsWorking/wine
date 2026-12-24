/*
 * One swapchain image more than the client knows of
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

/* Android's compositor gives an image back about two refreshes after it was drawn. With the three images
 * of a Windows driver the GPU waits for that at the start of each frame. A fourth image ends the wait, but
 * there are games that keep room for as many images as they asked for.
 *
 * So the host's swapchain has one image more than the client is told. An index stands for the host's image
 * that was acquired with it, and what the client recorded for the index's image is recorded for that one:
 * a view or framebuffer of the client's is one for each of the host's images. Only swapchains whose images
 * are nothing but colour attachments get it, since these are all the ways to use one. Handles are the host's. */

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

#define MAX_IMAGES 8
#define MAX_ATTACHMENTS 16
#define MAX_BARRIERS 64

#define ALL_IMAGES_FUNCS \
    USE_VK_FUNC( vkCreateSwapchainKHR ) \
    USE_VK_FUNC( vkDestroySwapchainKHR ) \
    USE_VK_FUNC( vkGetSwapchainImagesKHR ) \
    USE_VK_FUNC( vkAcquireNextImageKHR ) \
    USE_VK_FUNC( vkAcquireNextImage2KHR ) \
    USE_VK_FUNC( vkQueuePresentKHR ) \
    USE_VK_FUNC( vkCreateImageView ) \
    USE_VK_FUNC( vkDestroyImageView ) \
    USE_VK_FUNC( vkCreateFramebuffer ) \
    USE_VK_FUNC( vkDestroyFramebuffer ) \
    USE_VK_FUNC( vkBeginCommandBuffer ) \
    USE_VK_FUNC( vkCmdBeginRenderPass ) \
    USE_VK_FUNC( vkCmdBeginRenderPass2 ) \
    USE_VK_FUNC( vkCmdBeginRenderPass2KHR ) \
    USE_VK_FUNC( vkCmdBeginRendering ) \
    USE_VK_FUNC( vkCmdBeginRenderingKHR ) \
    USE_VK_FUNC( vkCmdPipelineBarrier ) \
    USE_VK_FUNC( vkCmdPipelineBarrier2 ) \
    USE_VK_FUNC( vkCmdPipelineBarrier2KHR )

/* a swapchain whose client knows of all images but the last */
struct chain
{
    struct list    entry;
    VkSwapchainKHR handle;
    uint32_t       count;                 /* the host's images */
    VkImage        images[MAX_IMAGES];
    BOOL           used[MAX_IMAGES];      /* the host's image has left its first layout */
    uint32_t       last;                  /* the index given last */
    uint32_t       bound[MAX_IMAGES];     /* the host's image that an index stands for */
    BOOL           acquired[MAX_IMAGES];  /* the index is the client's now */
};

/* a view or framebuffer of an index's image, once for each of the host's */
struct copies
{
    struct list    entry;
    VkSwapchainKHR chain;
    uint32_t       index;
    uint32_t       count;
    UINT64         handles[MAX_IMAGES];   /* the client's own is that of the index */
};

struct images_device
{
    struct list entry;
    VkDevice    device;
    struct list chains;
    struct list views;
    struct list framebuffers;
    BOOL        disabled;  /* the client records commands before it acquires the image */
#define USE_VK_FUNC( name ) PFN_##name p_##name;
    ALL_IMAGES_FUNCS
#undef USE_VK_FUNC
};

static pthread_mutex_t images_lock = PTHREAD_MUTEX_INITIALIZER;
static struct list devices = LIST_INIT( devices );

/* a device's queues and command buffers begin with its dispatch pointer */
static struct images_device *get_device( const void *dispatchable )
{
    struct images_device *device, *found = NULL;

    pthread_mutex_lock( &images_lock );
    LIST_FOR_EACH_ENTRY( device, &devices, struct images_device, entry )
        if (*(void **)device->device == *(void *const *)dispatchable) found = device;
    pthread_mutex_unlock( &images_lock );
    return found;
}

static struct chain *find_chain( struct images_device *device, VkSwapchainKHR handle )
{
    struct chain *chain;

    LIST_FOR_EACH_ENTRY( chain, &device->chains, struct chain, entry ) if (chain->handle == handle) return chain;
    return NULL;
}

static struct chain *find_image( struct images_device *device, VkImage image, uint32_t *index )
{
    struct chain *chain;

    LIST_FOR_EACH_ENTRY( chain, &device->chains, struct chain, entry )
        for (*index = 0; *index < chain->count - 1; ++*index) if (chain->images[*index] == image) return chain;
    return NULL;
}

static struct copies *find_copies( struct list *list, UINT64 handle )
{
    struct copies *copies;

    LIST_FOR_EACH_ENTRY( copies, list, struct copies, entry ) if (copies->handles[copies->index] == handle) return copies;
    return NULL;
}

/* The host's image to record for an index. Commands recorded for an index the client does not hold cannot
 * follow it to another image: such a client is told that its swapchain is out of date, and gets a plain one. */
static uint32_t get_bound( struct images_device *device, struct chain *chain, uint32_t index )
{
    if (!chain->acquired[index] && !device->disabled)
    {
        WARN( "commands recorded for image %u before it was acquired\n", index );
        device->disabled = TRUE;
    }
    return chain->bound[index];
}

static UINT64 get_copy( struct images_device *device, struct list *list, UINT64 handle, struct chain **chain, uint32_t *image )
{
    struct copies *copies = find_copies( list, handle );

    if (!copies || !(*chain = find_chain( device, copies->chain ))) return handle;
    *image = get_bound( device, *chain, copies->index );
    return copies->handles[*image];
}

static VkImageView get_view( struct images_device *device, VkImageView view )
{
    struct chain *chain;
    uint32_t image;

    return (VkImageView)get_copy( device, &device->views, (UINT64)view, &chain, &image );
}

static BOOL wants_extra_image( const struct images_device *device, const VkSwapchainCreateInfoKHR *info )
{
    return !device->disabled && !info->flags && info->presentMode == VK_PRESENT_MODE_FIFO_KHR &&
           info->imageUsage == VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT && info->minImageCount < MAX_IMAGES;
}

static VkResult VKAPI_CALL images_vkCreateSwapchainKHR( VkDevice handle, const VkSwapchainCreateInfoKHR *info,
                                                        const VkAllocationCallbacks *allocator, VkSwapchainKHR *swapchain )
{
    struct images_device *device = get_device( handle );
    VkSwapchainCreateInfoKHR more = *info;
    struct chain *chain;
    VkResult res;
    uint32_t i;

    if (!wants_extra_image( device, info ) || !(chain = calloc( 1, sizeof(*chain) )))
        return device->p_vkCreateSwapchainKHR( handle, info, allocator, swapchain );

    more.minImageCount++;
    if ((res = device->p_vkCreateSwapchainKHR( handle, &more, allocator, swapchain )))
    {
        free( chain );
        return res;
    }
    chain->handle = *swapchain;
    chain->count = MAX_IMAGES;
    if (device->p_vkGetSwapchainImagesKHR( handle, *swapchain, &chain->count, chain->images ))
    {
        device->p_vkDestroySwapchainKHR( handle, *swapchain, allocator );
        free( chain );
        return device->p_vkCreateSwapchainKHR( handle, info, allocator, swapchain );
    }
    TRACE( "swapchain %s has %u images, the client knows of %u\n", wine_dbgstr_longlong( (UINT64)*swapchain ),
           chain->count, chain->count - 1 );
    for (i = 0; i < chain->count; i++) chain->bound[i] = i;
    pthread_mutex_lock( &images_lock );
    list_add_tail( &device->chains, &chain->entry );
    pthread_mutex_unlock( &images_lock );
    return VK_SUCCESS;
}

static void VKAPI_CALL images_vkDestroySwapchainKHR( VkDevice handle, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator )
{
    struct images_device *device = get_device( handle );
    struct chain *chain;

    pthread_mutex_lock( &images_lock );
    if ((chain = find_chain( device, swapchain ))) list_remove( &chain->entry );
    pthread_mutex_unlock( &images_lock );
    free( chain );
    device->p_vkDestroySwapchainKHR( handle, swapchain, allocator );
}

static VkResult VKAPI_CALL images_vkGetSwapchainImagesKHR( VkDevice handle, VkSwapchainKHR swapchain, uint32_t *count, VkImage *images )
{
    struct images_device *device = get_device( handle );
    VkResult res = VK_SUCCESS;
    struct chain *chain;

    pthread_mutex_lock( &images_lock );
    if ((chain = find_chain( device, swapchain )))
    {
        if (!images) *count = chain->count - 1;
        else
        {
            if (*count < chain->count - 1) res = VK_INCOMPLETE;
            else *count = chain->count - 1;
            memcpy( images, chain->images, *count * sizeof(*images) );
        }
    }
    pthread_mutex_unlock( &images_lock );
    return chain ? res : device->p_vkGetSwapchainImagesKHR( handle, swapchain, count, images );
}

static BOOL is_out_of_date( struct images_device *device, VkSwapchainKHR swapchain )
{
    BOOL ret;

    pthread_mutex_lock( &images_lock );
    ret = device->disabled && find_chain( device, swapchain );
    pthread_mutex_unlock( &images_lock );
    return ret;
}

/* gives the client an index it does not hold for the host's image */
static void bind_image( struct images_device *device, VkSwapchainKHR swapchain, uint32_t *image )
{
    struct chain *chain;
    uint32_t i, index;

    pthread_mutex_lock( &images_lock );
    if ((chain = find_chain( device, swapchain )))
    {
        for (i = 1; i < chain->count; i++)
        {
            index = (chain->last + i) % (chain->count - 1);
            if (!chain->acquired[index]) break;
        }
        if (i == chain->count) ERR( "the client holds all its images\n" );
        chain->last = index;
        chain->bound[index] = *image;
        chain->acquired[index] = TRUE;
        *image = index;
    }
    pthread_mutex_unlock( &images_lock );
}

static VkResult VKAPI_CALL images_vkAcquireNextImageKHR( VkDevice handle, VkSwapchainKHR swapchain, uint64_t timeout,
                                                         VkSemaphore semaphore, VkFence fence, uint32_t *image )
{
    struct images_device *device = get_device( handle );
    VkResult res;

    if (is_out_of_date( device, swapchain )) return VK_ERROR_OUT_OF_DATE_KHR;
    res = device->p_vkAcquireNextImageKHR( handle, swapchain, timeout, semaphore, fence, image );
    if (!res || res == VK_SUBOPTIMAL_KHR) bind_image( device, swapchain, image );
    return res;
}

static VkResult VKAPI_CALL images_vkAcquireNextImage2KHR( VkDevice handle, const VkAcquireNextImageInfoKHR *info, uint32_t *image )
{
    struct images_device *device = get_device( handle );
    VkResult res;

    if (is_out_of_date( device, info->swapchain )) return VK_ERROR_OUT_OF_DATE_KHR;
    res = device->p_vkAcquireNextImage2KHR( handle, info, image );
    if (!res || res == VK_SUBOPTIMAL_KHR) bind_image( device, info->swapchain, image );
    return res;
}

static VkResult VKAPI_CALL images_vkQueuePresentKHR( VkQueue queue, const VkPresentInfoKHR *info )
{
    struct images_device *device = get_device( queue );
    uint32_t indices[16], i;
    VkPresentInfoKHR bound = *info;
    struct chain *chain;

    if (info->swapchainCount > ARRAY_SIZE(indices))
    {
        ERR( "%u swapchains presented at once\n", info->swapchainCount );
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pthread_mutex_lock( &images_lock );
    for (i = 0; i < info->swapchainCount; i++)
    {
        indices[i] = info->pImageIndices[i];
        if (!(chain = find_chain( device, info->pSwapchains[i] ))) continue;
        chain->acquired[indices[i]] = FALSE;
        indices[i] = chain->bound[indices[i]];
    }
    pthread_mutex_unlock( &images_lock );
    bound.pImageIndices = indices;
    return device->p_vkQueuePresentKHR( queue, &bound );
}

static void add_copies( struct list *list, const struct copies *data )
{
    struct copies *copies;

    if (!(copies = malloc( sizeof(*copies) ))) return;
    *copies = *data;
    pthread_mutex_lock( &images_lock );
    list_add_head( list, &copies->entry );
    pthread_mutex_unlock( &images_lock );
}

static struct copies *remove_copies( struct list *list, UINT64 handle )
{
    struct copies *copies;

    pthread_mutex_lock( &images_lock );
    if ((copies = find_copies( list, handle ))) list_remove( &copies->entry );
    pthread_mutex_unlock( &images_lock );
    return copies;
}

static VkResult VKAPI_CALL images_vkCreateImageView( VkDevice handle, const VkImageViewCreateInfo *info,
                                                     const VkAllocationCallbacks *allocator, VkImageView *view )
{
    struct images_device *device = get_device( handle );
    VkImageViewCreateInfo copy_info = *info;
    VkImage images[MAX_IMAGES];
    struct copies copies = {0};
    VkImageView copy;
    struct chain *chain;
    VkResult res;
    uint32_t i;

    pthread_mutex_lock( &images_lock );
    if ((chain = find_image( device, info->image, &copies.index )))
    {
        copies.chain = chain->handle;
        copies.count = chain->count;
        memcpy( images, chain->images, sizeof(images) );
    }
    pthread_mutex_unlock( &images_lock );
    if (!chain) return device->p_vkCreateImageView( handle, info, allocator, view );

    for (i = 0; i < copies.count; i++)
    {
        copy_info.image = images[i];
        if ((res = device->p_vkCreateImageView( handle, &copy_info, allocator, &copy )))
        {
            while (i--) device->p_vkDestroyImageView( handle, (VkImageView)copies.handles[i], allocator );
            return res;
        }
        copies.handles[i] = (UINT64)copy;
    }
    add_copies( &device->views, &copies );
    *view = (VkImageView)copies.handles[copies.index];
    return VK_SUCCESS;
}

static void VKAPI_CALL images_vkDestroyImageView( VkDevice handle, VkImageView view, const VkAllocationCallbacks *allocator )
{
    struct images_device *device = get_device( handle );
    struct copies *copies = remove_copies( &device->views, (UINT64)view );
    uint32_t i;

    if (!copies) device->p_vkDestroyImageView( handle, view, allocator );
    else for (i = 0; i < copies->count; i++) device->p_vkDestroyImageView( handle, (VkImageView)copies->handles[i], allocator );
    free( copies );
}

static VkResult VKAPI_CALL images_vkCreateFramebuffer( VkDevice handle, const VkFramebufferCreateInfo *info,
                                                       const VkAllocationCallbacks *allocator, VkFramebuffer *framebuffer )
{
    struct images_device *device = get_device( handle );
    VkFramebufferCreateInfo copy_info = *info;
    VkImageView views[MAX_ATTACHMENTS];
    struct copies copies = {0}, view, *found;
    uint32_t i, attachment = 0;
    VkFramebuffer copy;
    VkResult res;

    if (!(info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && info->attachmentCount <= MAX_ATTACHMENTS)
    {
        pthread_mutex_lock( &images_lock );
        for (i = 0; i < info->attachmentCount; i++)
        {
            views[i] = info->pAttachments[i];
            if (copies.count || !(found = find_copies( &device->views, (UINT64)views[i] ))) continue;
            view = *found;
            attachment = i;
            copies.chain = view.chain;
            copies.index = view.index;
            copies.count = view.count;
        }
        pthread_mutex_unlock( &images_lock );
    }
    if (!copies.count) return device->p_vkCreateFramebuffer( handle, info, allocator, framebuffer );

    copy_info.pAttachments = views;
    for (i = 0; i < copies.count; i++)
    {
        views[attachment] = (VkImageView)view.handles[i];
        if ((res = device->p_vkCreateFramebuffer( handle, &copy_info, allocator, &copy )))
        {
            while (i--) device->p_vkDestroyFramebuffer( handle, (VkFramebuffer)copies.handles[i], allocator );
            return res;
        }
        copies.handles[i] = (UINT64)copy;
    }
    add_copies( &device->framebuffers, &copies );
    *framebuffer = (VkFramebuffer)copies.handles[copies.index];
    return VK_SUCCESS;
}

static void VKAPI_CALL images_vkDestroyFramebuffer( VkDevice handle, VkFramebuffer framebuffer, const VkAllocationCallbacks *allocator )
{
    struct images_device *device = get_device( handle );
    struct copies *copies = remove_copies( &device->framebuffers, (UINT64)framebuffer );
    uint32_t i;

    if (!copies) device->p_vkDestroyFramebuffer( handle, framebuffer, allocator );
    else for (i = 0; i < copies->count; i++) device->p_vkDestroyFramebuffer( handle, (VkFramebuffer)copies->handles[i], allocator );
    free( copies );
}

/* the client may take an image it never drew to for one it did, since it knows them by index */
static void leave_first_layout( struct images_device *device, VkCommandBuffer commands, VkImage image )
{
    VkImageMemoryBarrier barrier =
    {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };

    device->p_vkCmdPipelineBarrier( commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &barrier );
}

/* a render pass's begin with the framebuffer of the acquired image */
struct bound_begin
{
    VkRenderPassBeginInfo           info;
    VkRenderPassAttachmentBeginInfo attachments;
    VkImageView                     views[MAX_ATTACHMENTS];
};

static const VkRenderPassBeginInfo *bind_begin( struct images_device *device, VkCommandBuffer commands,
                                                const VkRenderPassBeginInfo *info, struct bound_begin *begin )
{
    const VkRenderPassAttachmentBeginInfo *attachments = info->pNext;
    struct chain *chain = NULL;
    VkImage fresh = 0;
    uint32_t i, image;

    begin->info = *info;
    pthread_mutex_lock( &images_lock );
    begin->info.framebuffer = (VkFramebuffer)get_copy( device, &device->framebuffers, (UINT64)info->framebuffer, &chain, &image );
    if (chain && !chain->used[image])
    {
        chain->used[image] = TRUE;
        fresh = chain->images[image];
    }
    if (attachments && attachments->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO &&
        attachments->attachmentCount <= MAX_ATTACHMENTS)
    {
        begin->attachments = *attachments;
        begin->attachments.pAttachments = begin->views;
        for (i = 0; i < attachments->attachmentCount; i++) begin->views[i] = get_view( device, attachments->pAttachments[i] );
        begin->info.pNext = &begin->attachments;
    }
    pthread_mutex_unlock( &images_lock );
    if (fresh) leave_first_layout( device, commands, fresh );
    return &begin->info;
}

static void VKAPI_CALL images_vkCmdBeginRenderPass( VkCommandBuffer commands, const VkRenderPassBeginInfo *info, VkSubpassContents contents )
{
    struct images_device *device = get_device( commands );
    struct bound_begin begin;

    device->p_vkCmdBeginRenderPass( commands, bind_begin( device, commands, info, &begin ), contents );
}

static void VKAPI_CALL images_vkCmdBeginRenderPass2( VkCommandBuffer commands, const VkRenderPassBeginInfo *info, const VkSubpassBeginInfo *subpass )
{
    struct images_device *device = get_device( commands );
    struct bound_begin begin;

    device->p_vkCmdBeginRenderPass2( commands, bind_begin( device, commands, info, &begin ), subpass );
}

static void VKAPI_CALL images_vkCmdBeginRenderPass2KHR( VkCommandBuffer commands, const VkRenderPassBeginInfo *info, const VkSubpassBeginInfo *subpass )
{
    struct images_device *device = get_device( commands );
    struct bound_begin begin;

    device->p_vkCmdBeginRenderPass2KHR( commands, bind_begin( device, commands, info, &begin ), subpass );
}

static VkResult VKAPI_CALL images_vkBeginCommandBuffer( VkCommandBuffer commands, const VkCommandBufferBeginInfo *info )
{
    struct images_device *device = get_device( commands );
    VkCommandBufferInheritanceInfo inheritance;
    VkCommandBufferBeginInfo bound = *info;
    struct copies *copies;
    struct chain *chain;

    /* only a secondary command buffer has one that counts; the framebuffer is a hint, so none is right too */
    if (info->pInheritanceInfo && (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT))
    {
        inheritance = *info->pInheritanceInfo;
        pthread_mutex_lock( &images_lock );
        if ((copies = find_copies( &device->framebuffers, (UINT64)inheritance.framebuffer )))
        {
            chain = find_chain( device, copies->chain );
            inheritance.framebuffer = chain && chain->acquired[copies->index] ? (VkFramebuffer)copies->handles[chain->bound[copies->index]] : 0;
        }
        pthread_mutex_unlock( &images_lock );
        bound.pInheritanceInfo = &inheritance;
    }
    return device->p_vkBeginCommandBuffer( commands, &bound );
}

static const VkRenderingInfo *bind_rendering( struct images_device *device, const VkRenderingInfo *info, VkRenderingInfo *bound,
                                              VkRenderingAttachmentInfo colors[MAX_ATTACHMENTS] )
{
    uint32_t i;

    if (info->colorAttachmentCount > MAX_ATTACHMENTS) return info;
    *bound = *info;
    pthread_mutex_lock( &images_lock );
    for (i = 0; i < info->colorAttachmentCount; i++)
    {
        colors[i] = info->pColorAttachments[i];
        colors[i].imageView = get_view( device, colors[i].imageView );
        if (colors[i].resolveMode) colors[i].resolveImageView = get_view( device, colors[i].resolveImageView );
    }
    pthread_mutex_unlock( &images_lock );
    if (info->colorAttachmentCount) bound->pColorAttachments = colors;
    return bound;
}

static void VKAPI_CALL images_vkCmdBeginRendering( VkCommandBuffer commands, const VkRenderingInfo *info )
{
    struct images_device *device = get_device( commands );
    VkRenderingAttachmentInfo colors[MAX_ATTACHMENTS];
    VkRenderingInfo bound;

    device->p_vkCmdBeginRendering( commands, bind_rendering( device, info, &bound, colors ) );
}

static void VKAPI_CALL images_vkCmdBeginRenderingKHR( VkCommandBuffer commands, const VkRenderingInfo *info )
{
    struct images_device *device = get_device( commands );
    VkRenderingAttachmentInfo colors[MAX_ATTACHMENTS];
    VkRenderingInfo bound;

    device->p_vkCmdBeginRenderingKHR( commands, bind_rendering( device, info, &bound, colors ) );
}

static void bind_transition( struct images_device *device, VkImage *image, VkImageLayout *layout )
{
    struct chain *chain;
    uint32_t index;

    if (!(chain = find_image( device, *image, &index ))) return;
    index = get_bound( device, chain, index );
    *image = chain->images[index];
    if (!chain->used[index]) *layout = VK_IMAGE_LAYOUT_UNDEFINED;
    chain->used[index] = TRUE;
}

static void VKAPI_CALL images_vkCmdPipelineBarrier( VkCommandBuffer commands, VkPipelineStageFlags src_stages,
                                                    VkPipelineStageFlags dst_stages, VkDependencyFlags dependencies,
                                                    uint32_t memory_count, const VkMemoryBarrier *memory,
                                                    uint32_t buffer_count, const VkBufferMemoryBarrier *buffers,
                                                    uint32_t image_count, const VkImageMemoryBarrier *images )
{
    struct images_device *device = get_device( commands );
    VkImageMemoryBarrier bound[MAX_BARRIERS];
    uint32_t i;

    if (image_count && image_count <= MAX_BARRIERS)
    {
        memcpy( bound, images, image_count * sizeof(*images) );
        pthread_mutex_lock( &images_lock );
        for (i = 0; i < image_count; i++) bind_transition( device, &bound[i].image, &bound[i].oldLayout );
        pthread_mutex_unlock( &images_lock );
        images = bound;
    }
    device->p_vkCmdPipelineBarrier( commands, src_stages, dst_stages, dependencies, memory_count, memory, buffer_count, buffers,
                                    image_count, images );
}

static const VkDependencyInfo *bind_dependency( struct images_device *device, const VkDependencyInfo *info, VkDependencyInfo *bound,
                                                VkImageMemoryBarrier2 images[MAX_BARRIERS] )
{
    uint32_t i;

    if (!info->imageMemoryBarrierCount || info->imageMemoryBarrierCount > MAX_BARRIERS) return info;
    *bound = *info;
    memcpy( images, info->pImageMemoryBarriers, info->imageMemoryBarrierCount * sizeof(*images) );
    pthread_mutex_lock( &images_lock );
    for (i = 0; i < info->imageMemoryBarrierCount; i++) bind_transition( device, &images[i].image, &images[i].oldLayout );
    pthread_mutex_unlock( &images_lock );
    bound->pImageMemoryBarriers = images;
    return bound;
}

static void VKAPI_CALL images_vkCmdPipelineBarrier2( VkCommandBuffer commands, const VkDependencyInfo *info )
{
    struct images_device *device = get_device( commands );
    VkImageMemoryBarrier2 images[MAX_BARRIERS];
    VkDependencyInfo bound;

    device->p_vkCmdPipelineBarrier2( commands, bind_dependency( device, info, &bound, images ) );
}

static void VKAPI_CALL images_vkCmdPipelineBarrier2KHR( VkCommandBuffer commands, const VkDependencyInfo *info )
{
    struct images_device *device = get_device( commands );
    VkImageMemoryBarrier2 images[MAX_BARRIERS];
    VkDependencyInfo bound;

    device->p_vkCmdPipelineBarrier2KHR( commands, bind_dependency( device, info, &bound, images ) );
}

/* puts itself between the device's client and what the device calls now */
void vulkan_add_swapchain_image( struct vulkan_device *device )
{
    struct images_device *images;

    if (!device->p_vkCreateSwapchainKHR || !(images = calloc( 1, sizeof(*images) ))) return;
    images->device = device->host.device;
    list_init( &images->chains );
    list_init( &images->views );
    list_init( &images->framebuffers );
#define USE_VK_FUNC( name ) \
    images->p_##name = device->p_##name; \
    if (device->p_##name) device->p_##name = images_##name;
    ALL_IMAGES_FUNCS
#undef USE_VK_FUNC

    pthread_mutex_lock( &images_lock );
    list_add_tail( &devices, &images->entry );
    pthread_mutex_unlock( &images_lock );
}

static void free_copies( struct list *list )
{
    struct copies *copies, *next;

    LIST_FOR_EACH_ENTRY_SAFE( copies, next, list, struct copies, entry ) free( copies );
}

/* before the device is destroyed */
void vulkan_forget_swapchain_images( struct vulkan_device *device )
{
    struct images_device *images = get_device( device->host.device );
    struct chain *chain, *next;

    if (!images) return;
    pthread_mutex_lock( &images_lock );
    list_remove( &images->entry );
    pthread_mutex_unlock( &images_lock );
    LIST_FOR_EACH_ENTRY_SAFE( chain, next, &images->chains, struct chain, entry ) free( chain );
    free_copies( &images->views );
    free_copies( &images->framebuffers );
    free( images );
}
