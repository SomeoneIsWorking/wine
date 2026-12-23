/*
 * Merging of render passes for GPUs that draw in tiles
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

/* A tile GPU reads a render pass's attachments from memory at its start and writes them back at its
 * end. Games made for desktop GPUs end a pass and begin another on the same attachments dozens of
 * times a frame, which costs them nothing there and most of the frame here.
 *
 * The end of a pass is held back, with the attachments' layout transitions after it. When the next
 * pass begins on the same attachments, the end, the transitions and the new beginning are left out
 * and the drawing goes on in the open pass. Anything else that may not be inside a pass sends the
 * held commands first. Handles here are the host's. */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <pthread.h>

#include "win32u_private.h"
#include "wine/list.h"
#include "wine/rbtree.h"
#include "wine/vulkan.h"
#include "wine/vulkan_driver.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

#define MAX_ATTACHMENTS 9  /* eight colours and the depth buffer */
#define MAX_TRANSITIONS 16

/* commands that may not be in a render pass, or whose place relative to its end matters */
#define ALL_FLUSHED_FUNCS \
    USE_FLUSHED( vkCmdDispatch, \
             (VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ), \
             (commandBuffer, groupCountX, groupCountY, groupCountZ) ) \
    USE_FLUSHED( vkCmdDispatchBase, \
             (VkCommandBuffer commandBuffer, uint32_t baseGroupX, uint32_t baseGroupY, uint32_t baseGroupZ, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ), \
             (commandBuffer, baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ) ) \
    USE_FLUSHED( vkCmdDispatchBaseKHR, \
             (VkCommandBuffer commandBuffer, uint32_t baseGroupX, uint32_t baseGroupY, uint32_t baseGroupZ, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ), \
             (commandBuffer, baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ) ) \
    USE_FLUSHED( vkCmdDispatchIndirect, \
             (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset), \
             (commandBuffer, buffer, offset) ) \
    USE_FLUSHED( vkCmdCopyBuffer, \
             (VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferCopy *pRegions), \
             (commandBuffer, srcBuffer, dstBuffer, regionCount, pRegions) ) \
    USE_FLUSHED( vkCmdCopyBuffer2, \
             (VkCommandBuffer commandBuffer, const VkCopyBufferInfo2 *pCopyBufferInfo), \
             (commandBuffer, pCopyBufferInfo) ) \
    USE_FLUSHED( vkCmdCopyBuffer2KHR, \
             (VkCommandBuffer commandBuffer, const VkCopyBufferInfo2 *pCopyBufferInfo), \
             (commandBuffer, pCopyBufferInfo) ) \
    USE_FLUSHED( vkCmdCopyBufferToImage, \
             (VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkBufferImageCopy *pRegions), \
             (commandBuffer, srcBuffer, dstImage, dstImageLayout, regionCount, pRegions) ) \
    USE_FLUSHED( vkCmdCopyBufferToImage2, \
             (VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2 *pCopyBufferToImageInfo), \
             (commandBuffer, pCopyBufferToImageInfo) ) \
    USE_FLUSHED( vkCmdCopyBufferToImage2KHR, \
             (VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2 *pCopyBufferToImageInfo), \
             (commandBuffer, pCopyBufferToImageInfo) ) \
    USE_FLUSHED( vkCmdCopyImage, \
             (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageCopy *pRegions), \
             (commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions) ) \
    USE_FLUSHED( vkCmdCopyImage2, \
             (VkCommandBuffer commandBuffer, const VkCopyImageInfo2 *pCopyImageInfo), \
             (commandBuffer, pCopyImageInfo) ) \
    USE_FLUSHED( vkCmdCopyImage2KHR, \
             (VkCommandBuffer commandBuffer, const VkCopyImageInfo2 *pCopyImageInfo), \
             (commandBuffer, pCopyImageInfo) ) \
    USE_FLUSHED( vkCmdCopyImageToBuffer, \
             (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy *pRegions), \
             (commandBuffer, srcImage, srcImageLayout, dstBuffer, regionCount, pRegions) ) \
    USE_FLUSHED( vkCmdCopyImageToBuffer2, \
             (VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2 *pCopyImageToBufferInfo), \
             (commandBuffer, pCopyImageToBufferInfo) ) \
    USE_FLUSHED( vkCmdCopyImageToBuffer2KHR, \
             (VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2 *pCopyImageToBufferInfo), \
             (commandBuffer, pCopyImageToBufferInfo) ) \
    USE_FLUSHED( vkCmdBlitImage, \
             (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageBlit *pRegions, VkFilter filter), \
             (commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter) ) \
    USE_FLUSHED( vkCmdBlitImage2, \
             (VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *pBlitImageInfo), \
             (commandBuffer, pBlitImageInfo) ) \
    USE_FLUSHED( vkCmdBlitImage2KHR, \
             (VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *pBlitImageInfo), \
             (commandBuffer, pBlitImageInfo) ) \
    USE_FLUSHED( vkCmdResolveImage, \
             (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageResolve *pRegions), \
             (commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions) ) \
    USE_FLUSHED( vkCmdResolveImage2, \
             (VkCommandBuffer commandBuffer, const VkResolveImageInfo2 *pResolveImageInfo), \
             (commandBuffer, pResolveImageInfo) ) \
    USE_FLUSHED( vkCmdResolveImage2KHR, \
             (VkCommandBuffer commandBuffer, const VkResolveImageInfo2 *pResolveImageInfo), \
             (commandBuffer, pResolveImageInfo) ) \
    USE_FLUSHED( vkCmdClearColorImage, \
             (VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout, const VkClearColorValue *pColor, uint32_t rangeCount, const VkImageSubresourceRange *pRanges), \
             (commandBuffer, image, imageLayout, pColor, rangeCount, pRanges) ) \
    USE_FLUSHED( vkCmdClearDepthStencilImage, \
             (VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout, const VkClearDepthStencilValue *pDepthStencil, uint32_t rangeCount, const VkImageSubresourceRange *pRanges), \
             (commandBuffer, image, imageLayout, pDepthStencil, rangeCount, pRanges) ) \
    USE_FLUSHED( vkCmdFillBuffer, \
             (VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data), \
             (commandBuffer, dstBuffer, dstOffset, size, data) ) \
    USE_FLUSHED( vkCmdUpdateBuffer, \
             (VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize dataSize, const void *pData), \
             (commandBuffer, dstBuffer, dstOffset, dataSize, pData) ) \
    USE_FLUSHED( vkCmdCopyQueryPoolResults, \
             (VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize stride, VkQueryResultFlags flags), \
             (commandBuffer, queryPool, firstQuery, queryCount, dstBuffer, dstOffset, stride, flags) ) \
    USE_FLUSHED( vkCmdResetQueryPool, \
             (VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount), \
             (commandBuffer, queryPool, firstQuery, queryCount) ) \
    USE_FLUSHED( vkCmdBeginQuery, \
             (VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query, VkQueryControlFlags flags), \
             (commandBuffer, queryPool, query, flags) ) \
    USE_FLUSHED( vkCmdEndQuery, \
             (VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query), \
             (commandBuffer, queryPool, query) ) \
    USE_FLUSHED( vkCmdBeginQueryIndexedEXT, \
             (VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query, VkQueryControlFlags flags, uint32_t index), \
             (commandBuffer, queryPool, query, flags, index) ) \
    USE_FLUSHED( vkCmdEndQueryIndexedEXT, \
             (VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query, uint32_t index), \
             (commandBuffer, queryPool, query, index) ) \
    USE_FLUSHED( vkCmdWriteTimestamp, \
             (VkCommandBuffer commandBuffer, VkPipelineStageFlagBits pipelineStage, VkQueryPool queryPool, uint32_t query), \
             (commandBuffer, pipelineStage, queryPool, query) ) \
    USE_FLUSHED( vkCmdWriteTimestamp2, \
             (VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage, VkQueryPool queryPool, uint32_t query), \
             (commandBuffer, stage, queryPool, query) ) \
    USE_FLUSHED( vkCmdWriteTimestamp2KHR, \
             (VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage, VkQueryPool queryPool, uint32_t query), \
             (commandBuffer, stage, queryPool, query) ) \
    USE_FLUSHED( vkCmdSetEvent, \
             (VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask), \
             (commandBuffer, event, stageMask) ) \
    USE_FLUSHED( vkCmdSetEvent2, \
             (VkCommandBuffer commandBuffer, VkEvent event, const VkDependencyInfo *pDependencyInfo), \
             (commandBuffer, event, pDependencyInfo) ) \
    USE_FLUSHED( vkCmdSetEvent2KHR, \
             (VkCommandBuffer commandBuffer, VkEvent event, const VkDependencyInfo *pDependencyInfo), \
             (commandBuffer, event, pDependencyInfo) ) \
    USE_FLUSHED( vkCmdResetEvent, \
             (VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask), \
             (commandBuffer, event, stageMask) ) \
    USE_FLUSHED( vkCmdResetEvent2, \
             (VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags2 stageMask), \
             (commandBuffer, event, stageMask) ) \
    USE_FLUSHED( vkCmdResetEvent2KHR, \
             (VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags2 stageMask), \
             (commandBuffer, event, stageMask) ) \
    USE_FLUSHED( vkCmdWaitEvents, \
             (VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent *pEvents, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, uint32_t memoryBarrierCount, const VkMemoryBarrier *pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier *pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier *pImageMemoryBarriers), \
             (commandBuffer, eventCount, pEvents, srcStageMask, dstStageMask, memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers) ) \
    USE_FLUSHED( vkCmdWaitEvents2, \
             (VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent *pEvents, const VkDependencyInfo *pDependencyInfos), \
             (commandBuffer, eventCount, pEvents, pDependencyInfos) ) \
    USE_FLUSHED( vkCmdWaitEvents2KHR, \
             (VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent *pEvents, const VkDependencyInfo *pDependencyInfos), \
             (commandBuffer, eventCount, pEvents, pDependencyInfos) ) \
    USE_FLUSHED( vkCmdPipelineBarrier2, \
             (VkCommandBuffer commandBuffer, const VkDependencyInfo *pDependencyInfo), \
             (commandBuffer, pDependencyInfo) ) \
    USE_FLUSHED( vkCmdPipelineBarrier2KHR, \
             (VkCommandBuffer commandBuffer, const VkDependencyInfo *pDependencyInfo), \
             (commandBuffer, pDependencyInfo) ) \
    USE_FLUSHED( vkCmdBeginRenderPass2, \
             (VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo *pRenderPassBegin, const VkSubpassBeginInfo *pSubpassBeginInfo), \
             (commandBuffer, pRenderPassBegin, pSubpassBeginInfo) ) \
    USE_FLUSHED( vkCmdBeginRenderPass2KHR, \
             (VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo *pRenderPassBegin, const VkSubpassBeginInfo *pSubpassBeginInfo), \
             (commandBuffer, pRenderPassBegin, pSubpassBeginInfo) ) \
    USE_FLUSHED( vkCmdBeginRendering, \
             (VkCommandBuffer commandBuffer, const VkRenderingInfo *pRenderingInfo), \
             (commandBuffer, pRenderingInfo) ) \
    USE_FLUSHED( vkCmdBeginRenderingKHR, \
             (VkCommandBuffer commandBuffer, const VkRenderingInfo *pRenderingInfo), \
             (commandBuffer, pRenderingInfo) ) \
    USE_FLUSHED( vkCmdExecuteCommands, \
             (VkCommandBuffer commandBuffer, uint32_t commandBufferCount, const VkCommandBuffer *pCommandBuffers), \
             (commandBuffer, commandBufferCount, pCommandBuffers) ) \
    USE_FLUSHED( vkCmdBeginConditionalRenderingEXT, \
             (VkCommandBuffer commandBuffer, const VkConditionalRenderingBeginInfoEXT *pConditionalRenderingBegin), \
             (commandBuffer, pConditionalRenderingBegin) ) \
    USE_FLUSHED( vkCmdEndConditionalRenderingEXT, \
             (VkCommandBuffer commandBuffer), \
             (commandBuffer) ) \
    USE_FLUSHED( vkCmdBeginTransformFeedbackEXT, \
             (VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer, uint32_t counterBufferCount, const VkBuffer *pCounterBuffers, const VkDeviceSize *pCounterBufferOffsets), \
             (commandBuffer, firstCounterBuffer, counterBufferCount, pCounterBuffers, pCounterBufferOffsets) ) \
    USE_FLUSHED( vkCmdEndTransformFeedbackEXT, \
             (VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer, uint32_t counterBufferCount, const VkBuffer *pCounterBuffers, const VkDeviceSize *pCounterBufferOffsets), \
             (commandBuffer, firstCounterBuffer, counterBufferCount, pCounterBuffers, pCounterBufferOffsets) )

#define ALL_MERGER_FUNCS \
    USE_VK_FUNC( vkAllocateCommandBuffers ) \
    USE_VK_FUNC( vkFreeCommandBuffers ) \
    USE_VK_FUNC( vkBeginCommandBuffer ) \
    USE_VK_FUNC( vkEndCommandBuffer ) \
    USE_VK_FUNC( vkCreateImageView ) \
    USE_VK_FUNC( vkDestroyImageView ) \
    USE_VK_FUNC( vkCreateRenderPass ) \
    USE_VK_FUNC( vkDestroyRenderPass ) \
    USE_VK_FUNC( vkCreateFramebuffer ) \
    USE_VK_FUNC( vkDestroyFramebuffer ) \
    USE_VK_FUNC( vkCmdBeginRenderPass ) \
    USE_VK_FUNC( vkCmdEndRenderPass ) \
    USE_VK_FUNC( vkCmdPipelineBarrier )

struct pass_merger
{
    struct list entry;
    VkDevice    device;
    PFN_vkCmdClearAttachments p_vkCmdClearAttachments;
#define USE_VK_FUNC( name ) PFN_##name p_##name;
#define USE_FLUSHED( name, params, args ) PFN_##name p_##name;
    ALL_MERGER_FUNCS
    ALL_FLUSHED_FUNCS
#undef USE_FLUSHED
#undef USE_VK_FUNC
};

/* a render pass with one subpass and nothing but colour and depth attachments */
struct simple_pass
{
    uint32_t                attachment_count;
    uint32_t                color_count;
    VkAttachmentDescription attachments[MAX_ATTACHMENTS];
    VkAttachmentReference   colors[MAX_ATTACHMENTS];
    VkAttachmentReference   depth;
};

struct framebuffer
{
    uint32_t    count;
    uint32_t    layers;
    VkImageView views[MAX_ATTACHMENTS];
    VkImage     images[MAX_ATTACHMENTS];
};

struct object
{
    struct rb_entry     entry;
    UINT64              handle;
    struct pass_merger *merger;
    union
    {
        VkImage            image;        /* of a view */
        struct simple_pass pass;
        struct framebuffer framebuffer;
        struct
        {
            BOOL                 open;   /* in a pass that can be merged with the next */
            BOOL                 held;   /* its end and the transitions are held back */
            struct simple_pass   pass;
            struct framebuffer   framebuffer;
            VkRect2D             area;
            VkPipelineStageFlags src_stages;
            VkPipelineStageFlags dst_stages;
            VkDependencyFlags    dependencies;
            uint32_t             transition_count;
            VkImageMemoryBarrier transitions[MAX_TRANSITIONS];
        } commands;                      /* a command buffer */
    };
};

static int object_compare( const void *key, const struct rb_entry *entry )
{
    const struct object *object = RB_ENTRY_VALUE( entry, const struct object, entry );
    UINT64 handle = *(const UINT64 *)key;

    return handle < object->handle ? -1 : handle > object->handle;
}

static pthread_mutex_t merger_lock = PTHREAD_MUTEX_INITIALIZER;
static struct list mergers = LIST_INIT( mergers );
static struct rb_tree views = { object_compare };
static struct rb_tree passes = { object_compare };
static struct rb_tree framebuffers = { object_compare };
static struct rb_tree command_buffers = { object_compare };

static struct pass_merger *get_merger( VkDevice device )
{
    struct pass_merger *merger, *found = NULL;

    pthread_mutex_lock( &merger_lock );
    LIST_FOR_EACH_ENTRY( merger, &mergers, struct pass_merger, entry )
        if (merger->device == device) found = merger;
    pthread_mutex_unlock( &merger_lock );
    return found;
}

static struct object *find_object( struct rb_tree *tree, UINT64 handle )
{
    struct rb_entry *entry = rb_get( tree, &handle );
    return entry ? RB_ENTRY_VALUE( entry, struct object, entry ) : NULL;
}

static void remove_object( struct rb_tree *tree, UINT64 handle )
{
    struct object *object;

    pthread_mutex_lock( &merger_lock );
    if ((object = find_object( tree, handle ))) rb_remove( tree, &object->entry );
    pthread_mutex_unlock( &merger_lock );
    free( object );
}

static void add_object( struct rb_tree *tree, UINT64 handle, struct pass_merger *merger, const struct object *data )
{
    struct object *object;

    /* the driver may give a destroyed object's handle out again */
    remove_object( tree, handle );
    if (!(object = malloc( sizeof(*object) ))) return;
    *object = *data;
    object->handle = handle;
    object->merger = merger;
    pthread_mutex_lock( &merger_lock );
    rb_put( tree, &object->handle, &object->entry );
    pthread_mutex_unlock( &merger_lock );
}

/* only the thread that records a command buffer uses its state */
static struct object *get_commands( VkCommandBuffer handle )
{
    struct object *object;

    pthread_mutex_lock( &merger_lock );
    object = find_object( &command_buffers, (UINT_PTR)handle );
    pthread_mutex_unlock( &merger_lock );
    return object;
}

static void drop_held( struct object *object )
{
    object->commands.held = FALSE;
    object->commands.transition_count = 0;
    object->commands.src_stages = object->commands.dst_stages = 0;
    object->commands.dependencies = 0;
}

static struct pass_merger *flush( VkCommandBuffer handle )
{
    struct object *object = get_commands( handle );

    if (object->commands.held)
    {
        object->merger->p_vkCmdEndRenderPass( handle );
        if (object->commands.transition_count)
            object->merger->p_vkCmdPipelineBarrier( handle, object->commands.src_stages, object->commands.dst_stages,
                                                    object->commands.dependencies, 0, NULL, 0, NULL,
                                                    object->commands.transition_count, object->commands.transitions );
        drop_held( object );
        object->commands.open = FALSE;
    }
    return object->merger;
}

#define USE_FLUSHED( name, params, args ) \
    static void VKAPI_CALL merged_##name params { flush( commandBuffer )->p_##name args; }
ALL_FLUSHED_FUNCS
#undef USE_FLUSHED

static VkResult VKAPI_CALL merged_vkAllocateCommandBuffers( VkDevice device, const VkCommandBufferAllocateInfo *info,
                                                            VkCommandBuffer *buffers )
{
    struct pass_merger *merger = get_merger( device );
    VkResult res = merger->p_vkAllocateCommandBuffers( device, info, buffers );
    struct object object = {0};
    uint32_t i;

    if (!res) for (i = 0; i < info->commandBufferCount; i++) add_object( &command_buffers, (UINT_PTR)buffers[i], merger, &object );
    return res;
}

static void VKAPI_CALL merged_vkFreeCommandBuffers( VkDevice device, VkCommandPool pool, uint32_t count,
                                                    const VkCommandBuffer *buffers )
{
    uint32_t i;

    for (i = 0; i < count; i++) if (buffers[i]) remove_object( &command_buffers, (UINT_PTR)buffers[i] );
    get_merger( device )->p_vkFreeCommandBuffers( device, pool, count, buffers );
}

static VkResult VKAPI_CALL merged_vkBeginCommandBuffer( VkCommandBuffer handle, const VkCommandBufferBeginInfo *info )
{
    struct object *object = get_commands( handle );

    drop_held( object );
    object->commands.open = FALSE;
    return object->merger->p_vkBeginCommandBuffer( handle, info );
}

static VkResult VKAPI_CALL merged_vkEndCommandBuffer( VkCommandBuffer handle )
{
    return flush( handle )->p_vkEndCommandBuffer( handle );
}

static VkResult VKAPI_CALL merged_vkCreateImageView( VkDevice device, const VkImageViewCreateInfo *info,
                                                     const VkAllocationCallbacks *allocator, VkImageView *view )
{
    struct pass_merger *merger = get_merger( device );
    VkResult res = merger->p_vkCreateImageView( device, info, allocator, view );
    struct object object = { .image = info->image };

    if (!res) add_object( &views, (UINT64)*view, merger, &object );
    return res;
}

static void VKAPI_CALL merged_vkDestroyImageView( VkDevice device, VkImageView view, const VkAllocationCallbacks *allocator )
{
    if (view) remove_object( &views, (UINT64)view );
    get_merger( device )->p_vkDestroyImageView( device, view, allocator );
}

static BOOL get_simple_pass( const VkRenderPassCreateInfo *info, struct simple_pass *pass )
{
    const VkSubpassDescription *subpass = info->pSubpasses;
    uint32_t i;

    if (info->pNext || info->flags || info->subpassCount != 1 || info->attachmentCount > MAX_ATTACHMENTS) return FALSE;
    if (subpass->flags || subpass->inputAttachmentCount || subpass->preserveAttachmentCount ||
        subpass->colorAttachmentCount > MAX_ATTACHMENTS) return FALSE;
    if (subpass->pResolveAttachments)
        for (i = 0; i < subpass->colorAttachmentCount; i++)
            if (subpass->pResolveAttachments[i].attachment != VK_ATTACHMENT_UNUSED) return FALSE;
    /* a dependency on what shaders wrote is more than the attachments' own order */
    for (i = 0; i < info->dependencyCount; i++)
        if (info->pDependencies[i].srcAccessMask & (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT)) return FALSE;

    pass->attachment_count = info->attachmentCount;
    pass->color_count = subpass->colorAttachmentCount;
    if (info->attachmentCount) memcpy( pass->attachments, info->pAttachments, info->attachmentCount * sizeof(*pass->attachments) );
    if (pass->color_count) memcpy( pass->colors, subpass->pColorAttachments, pass->color_count * sizeof(*pass->colors) );
    pass->depth.attachment = VK_ATTACHMENT_UNUSED;
    if (subpass->pDepthStencilAttachment) pass->depth = *subpass->pDepthStencilAttachment;
    return TRUE;
}

static VkResult VKAPI_CALL merged_vkCreateRenderPass( VkDevice device, const VkRenderPassCreateInfo *info,
                                                      const VkAllocationCallbacks *allocator, VkRenderPass *pass )
{
    struct pass_merger *merger = get_merger( device );
    VkResult res = merger->p_vkCreateRenderPass( device, info, allocator, pass );
    struct object object = {0};

    if (res) return res;
    if (get_simple_pass( info, &object.pass )) add_object( &passes, (UINT64)*pass, merger, &object );
    else remove_object( &passes, (UINT64)*pass );
    return res;
}

static void VKAPI_CALL merged_vkDestroyRenderPass( VkDevice device, VkRenderPass pass, const VkAllocationCallbacks *allocator )
{
    if (pass) remove_object( &passes, (UINT64)pass );
    get_merger( device )->p_vkDestroyRenderPass( device, pass, allocator );
}

static BOOL get_framebuffer( const VkFramebufferCreateInfo *info, struct framebuffer *framebuffer )
{
    struct object *view;
    uint32_t i;

    if (info->pNext || info->flags || info->attachmentCount > MAX_ATTACHMENTS) return FALSE;
    framebuffer->count = info->attachmentCount;
    framebuffer->layers = info->layers;
    for (i = 0; i < info->attachmentCount; i++)
    {
        if (!(view = find_object( &views, (UINT64)info->pAttachments[i] ))) return FALSE;
        framebuffer->views[i] = info->pAttachments[i];
        framebuffer->images[i] = view->image;
    }
    return TRUE;
}

static VkResult VKAPI_CALL merged_vkCreateFramebuffer( VkDevice device, const VkFramebufferCreateInfo *info,
                                                       const VkAllocationCallbacks *allocator, VkFramebuffer *framebuffer )
{
    struct pass_merger *merger = get_merger( device );
    VkResult res = merger->p_vkCreateFramebuffer( device, info, allocator, framebuffer );
    struct object object = {0};
    BOOL known;

    if (res) return res;
    pthread_mutex_lock( &merger_lock );
    known = get_framebuffer( info, &object.framebuffer );
    pthread_mutex_unlock( &merger_lock );
    if (known) add_object( &framebuffers, (UINT64)*framebuffer, merger, &object );
    else remove_object( &framebuffers, (UINT64)*framebuffer );
    return res;
}

static void VKAPI_CALL merged_vkDestroyFramebuffer( VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks *allocator )
{
    if (framebuffer) remove_object( &framebuffers, (UINT64)framebuffer );
    get_merger( device )->p_vkDestroyFramebuffer( device, framebuffer, allocator );
}

static BOOL same_reference( const VkAttachmentReference *a, const VkAttachmentReference *b )
{
    return a->attachment == b->attachment && (a->attachment == VK_ATTACHMENT_UNUSED || a->layout == b->layout);
}

/* whether the open pass and the held transitions leave the image in this layout */
static BOOL is_left_in_layout( const struct object *object, uint32_t attachment, VkImageLayout wanted )
{
    VkImageLayout layout = object->commands.pass.attachments[attachment].finalLayout;
    uint32_t i;

    for (i = 0; i < object->commands.transition_count; i++)
    {
        const VkImageMemoryBarrier *transition = object->commands.transitions + i;

        if (transition->image != object->commands.framebuffer.images[attachment]) continue;
        return transition->oldLayout == layout && transition->newLayout == wanted;
    }
    return layout == wanted;
}

static BOOL can_merge( const struct object *object, const struct simple_pass *pass, const struct framebuffer *framebuffer,
                       const VkRect2D *area )
{
    const struct simple_pass *open = &object->commands.pass;
    uint32_t i;

    if (memcmp( area, &object->commands.area, sizeof(*area) )) return FALSE;
    if (pass->attachment_count != open->attachment_count || pass->color_count != open->color_count) return FALSE;
    if (framebuffer->layers != object->commands.framebuffer.layers) return FALSE;
    for (i = 0; i < pass->color_count; i++) if (!same_reference( pass->colors + i, open->colors + i )) return FALSE;
    if (!same_reference( &pass->depth, &open->depth )) return FALSE;

    for (i = 0; i < pass->attachment_count; i++)
    {
        const VkAttachmentDescription *next = pass->attachments + i, *last = open->attachments + i;

        if (framebuffer->views[i] != object->commands.framebuffer.views[i]) return FALSE;
        if (next->flags != last->flags || next->format != last->format || next->samples != last->samples) return FALSE;
        /* the open pass ends as it was begun */
        if (next->finalLayout != last->finalLayout || next->storeOp != last->storeOp ||
            next->stencilStoreOp != last->stencilStoreOp) return FALSE;
        if (next->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && last->storeOp != VK_ATTACHMENT_STORE_OP_STORE) return FALSE;
        if (next->initialLayout == VK_IMAGE_LAYOUT_UNDEFINED) continue;
        if (next->initialLayout != last->finalLayout || !is_left_in_layout( object, i, next->initialLayout )) return FALSE;
    }
    return TRUE;
}

/* the clears the next pass would have begun with */
static void clear_attachments( VkCommandBuffer handle, const struct object *object, const struct simple_pass *pass,
                               const VkRenderPassBeginInfo *info )
{
    VkClearRect rect = { .rect = info->renderArea, .layerCount = object->commands.framebuffer.layers };
    VkClearAttachment clears[MAX_ATTACHMENTS + 1];
    uint32_t i, index, count = 0;

    for (i = 0; i < pass->color_count; i++)
    {
        if ((index = pass->colors[i].attachment) == VK_ATTACHMENT_UNUSED) continue;
        if (pass->attachments[index].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR) continue;
        clears[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        clears[count].colorAttachment = i;
        clears[count++].clearValue = info->pClearValues[index];
    }
    if ((index = pass->depth.attachment) != VK_ATTACHMENT_UNUSED)
    {
        const VkAttachmentDescription *depth = pass->attachments + index;
        VkImageAspectFlags aspects = 0;

        if (depth->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && depth->format != VK_FORMAT_S8_UINT) aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (depth->stencilLoadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && depth->format >= VK_FORMAT_S8_UINT) aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (aspects)
        {
            clears[count].aspectMask = aspects;
            clears[count].colorAttachment = 0;
            clears[count++].clearValue = info->pClearValues[index];
        }
    }
    if (count) object->merger->p_vkCmdClearAttachments( handle, count, clears, 1, &rect );
}

static void VKAPI_CALL merged_vkCmdBeginRenderPass( VkCommandBuffer handle, const VkRenderPassBeginInfo *info,
                                                    VkSubpassContents contents )
{
    struct object *object = get_commands( handle ), *found;
    struct framebuffer framebuffer;
    struct simple_pass pass;
    BOOL known = !info->pNext && contents == VK_SUBPASS_CONTENTS_INLINE;

    pthread_mutex_lock( &merger_lock );
    if (known && (known = !!(found = find_object( &passes, (UINT64)info->renderPass )))) pass = found->pass;
    if (known && (known = !!(found = find_object( &framebuffers, (UINT64)info->framebuffer )))) framebuffer = found->framebuffer;
    pthread_mutex_unlock( &merger_lock );

    if (known && object->commands.held && can_merge( object, &pass, &framebuffer, &info->renderArea ))
    {
        TRACE( "command buffer %p goes on in its open pass\n", handle );
        drop_held( object );
        clear_attachments( handle, object, &pass, info );
        return;
    }

    flush( handle );
    object->merger->p_vkCmdBeginRenderPass( handle, info, contents );
    if ((object->commands.open = known))
    {
        object->commands.pass = pass;
        object->commands.framebuffer = framebuffer;
        object->commands.area = info->renderArea;
    }
}

static void VKAPI_CALL merged_vkCmdEndRenderPass( VkCommandBuffer handle )
{
    struct object *object = get_commands( handle );

    if (object->commands.open) object->commands.held = TRUE;
    else object->merger->p_vkCmdEndRenderPass( handle );
}

static BOOL is_attachment( const struct object *object, VkImage image )
{
    uint32_t i;

    for (i = 0; i < object->commands.framebuffer.count; i++) if (object->commands.framebuffer.images[i] == image) return TRUE;
    return FALSE;
}

static VkImageMemoryBarrier *find_transition( struct object *object, VkImage image )
{
    uint32_t i;

    for (i = 0; i < object->commands.transition_count; i++)
        if (object->commands.transitions[i].image == image) return object->commands.transitions + i;
    return NULL;
}

/* whether a transition goes on from the held one of the same image */
static BOOL follows( const VkImageMemoryBarrier *held, const VkImageMemoryBarrier *next )
{
    return held->newLayout == next->oldLayout && held->dstQueueFamilyIndex == next->srcQueueFamilyIndex &&
           !memcmp( &held->subresourceRange, &next->subresourceRange, sizeof(next->subresourceRange) );
}

static BOOL can_hold( struct object *object, uint32_t memory_count, uint32_t buffer_count, uint32_t image_count,
                      const VkImageMemoryBarrier *images )
{
    uint32_t i;

    if (!object->commands.held || memory_count || buffer_count) return FALSE;
    if (object->commands.transition_count + image_count > MAX_TRANSITIONS) return FALSE;
    for (i = 0; i < image_count; i++)
    {
        const VkImageMemoryBarrier *held = find_transition( object, images[i].image );

        if (images[i].pNext || !is_attachment( object, images[i].image )) return FALSE;
        if (held && !follows( held, images + i )) return FALSE;
    }
    return TRUE;
}

static void VKAPI_CALL merged_vkCmdPipelineBarrier( VkCommandBuffer handle, VkPipelineStageFlags src_stages,
                                                    VkPipelineStageFlags dst_stages, VkDependencyFlags dependencies,
                                                    uint32_t memory_count, const VkMemoryBarrier *memory,
                                                    uint32_t buffer_count, const VkBufferMemoryBarrier *buffers,
                                                    uint32_t image_count, const VkImageMemoryBarrier *images )
{
    struct object *object = get_commands( handle );
    uint32_t i;

    if (!can_hold( object, memory_count, buffer_count, image_count, images ))
    {
        flush( handle )->p_vkCmdPipelineBarrier( handle, src_stages, dst_stages, dependencies, memory_count, memory,
                                                 buffer_count, buffers, image_count, images );
        return;
    }
    for (i = 0; i < image_count; i++)
    {
        VkImageMemoryBarrier *held = find_transition( object, images[i].image );

        /* one barrier command has no order between two transitions of an image */
        if (held)
        {
            held->newLayout = images[i].newLayout;
            held->dstAccessMask = images[i].dstAccessMask;
            held->dstQueueFamilyIndex = images[i].dstQueueFamilyIndex;
        }
        else object->commands.transitions[object->commands.transition_count++] = images[i];
    }
    object->commands.src_stages |= src_stages;
    object->commands.dst_stages |= dst_stages;
    object->commands.dependencies |= dependencies;
}

/* puts the merger between the device's client and its driver */
void vulkan_merge_render_passes( struct vulkan_device *device )
{
    struct pass_merger *merger;

    /* their commands outside of passes are not among the flushed ones */
    if (device->p_vkCmdBuildAccelerationStructuresKHR || device->p_vkCmdTraceRaysKHR) return;
    if (!(merger = calloc( 1, sizeof(*merger) ))) return;
    merger->device = device->host.device;
    merger->p_vkCmdClearAttachments = device->p_vkCmdClearAttachments;
#define USE_VK_FUNC( name ) \
    merger->p_##name = device->p_##name; \
    if (device->p_##name) device->p_##name = merged_##name;
#define USE_FLUSHED( name, params, args ) USE_VK_FUNC( name )
    ALL_MERGER_FUNCS
    ALL_FLUSHED_FUNCS
#undef USE_FLUSHED
#undef USE_VK_FUNC

    pthread_mutex_lock( &merger_lock );
    list_add_tail( &mergers, &merger->entry );
    pthread_mutex_unlock( &merger_lock );
}

static void remove_device_objects( struct rb_tree *tree, const struct pass_merger *merger )
{
    struct object *object;
    struct rb_entry *entry, *next;

    for (entry = rb_head( tree->root ); entry; entry = next)
    {
        next = rb_next( entry );
        object = RB_ENTRY_VALUE( entry, struct object, entry );
        if (object->merger != merger) continue;
        rb_remove( tree, entry );
        free( object );
    }
}

void vulkan_forget_render_passes( struct vulkan_device *device )
{
    struct pass_merger *merger;

    if (!(merger = get_merger( device->host.device ))) return;
    pthread_mutex_lock( &merger_lock );
    list_remove( &merger->entry );
    remove_device_objects( &views, merger );
    remove_device_objects( &passes, merger );
    remove_device_objects( &framebuffers, merger );
    remove_device_objects( &command_buffers, merger );
    pthread_mutex_unlock( &merger_lock );
    free( merger );
}
