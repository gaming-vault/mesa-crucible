// Copyright 2026 Intel Corporation
// SPDX-License-Identifier: MIT

#include "tapi/t.h"

#include "src/tests/bug/gitlab-17145-spirv.h"

/* This is a test for https://gitlab.freedesktop.org/mesa/mesa/-/issues/17145
 *
 * Anv implements indirect draws above a certain draw count by
 * generating the 3DPRIMITIVE commands with a shader, consecutives
 * indirect draws are batched. That generation batch must be flushed
 * whenever a barrier makes new indirect data visible.
 *
 * This test records:
 *
 *    - an indirect draw with indirect buffer A (starts the generation batch)
 *    - a vkCmdCopyBuffer writing indirect buffer B
 *    - a TRANSFER_WRITE -> MEMORY_READ @ DRAW_INDIRECT barrier
 *    - an indirect draw with indirect buffer B
 *
 * VK_ACCESS_MEMORY_READ_BIT covers indirect command reads, so the
 * barrier must flush the generated draws just like
 * VK_ACCESS_INDIRECT_COMMAND_READ_BIT would. Otherwise the draws for
 * B are generated before the copy and read the zeros B was previously
 * cleared to, leaving half of the image black.
 */

/* The screen is split into GRID x GRID quads, one indirect draw per
 * quad. Each half of the screen is drawn by one indirect buffer, with
 * a draw count above anv's default generated_indirect_threshold (4)
 * and below generated_indirect_ring_threshold (100).
 */
#define GRID 4
#define DRAW_COUNT (GRID * GRID)
#define HALF_DRAW_COUNT (DRAW_COUNT / 2)

static VkBuffer
create_host_buffer(VkBufferUsageFlags usage,
                   VkDeviceSize size,
                   const void *data)
{
    VkBuffer buffer =
        qoCreateBuffer(t_device, .size = size, .usage = usage);

    VkDeviceMemory mem = qoAllocBufferMemory(
        t_device, buffer,
        .properties = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    qoBindBufferMemory(t_device, buffer, mem, 0);

    void *map = qoMapMemory(t_device, mem, 0, size, 0);
    memcpy(map, data, size);

    return buffer;
}

static void
test(void)
{
    /* Each quadrant of the screen gets one color, matching
     * func.draw-indirect-aligned.ref.png.
     */
    static const float quadrant_colors[2][2][4] = {
        { { 1.0f, 0.0f, 0.0f, 1.0f },     /* red */
          { 0.0f, 1.0f, 0.0f, 1.0f } },   /* green */
        { { 0.0f, 0.0f, 1.0f, 1.0f },     /* blue */
          { 1.0f, 1.0f, 0.0f, 1.0f } },   /* yellow */
    };

    float vertices_data[DRAW_COUNT * 4 * 2];
    float colors_data[DRAW_COUNT * 4 * 4];
    VkDrawIndirectCommand indirect_data[DRAW_COUNT];

    for (uint32_t cy = 0; cy < GRID; cy++) {
        for (uint32_t cx = 0; cx < GRID; cx++) {
            const uint32_t d = cy * GRID + cx;
            const float x0 = -1.0f + 2.0f * cx / GRID;
            const float x1 = -1.0f + 2.0f * (cx + 1) / GRID;
            const float y0 = -1.0f + 2.0f * cy / GRID;
            const float y1 = -1.0f + 2.0f * (cy + 1) / GRID;
            const float *color =
                quadrant_colors[cy >= GRID / 2][cx >= GRID / 2];

            /* Triangle strip */
            const float quad[4][2] = {
                { x1, y0 }, { x0, y0 }, { x1, y1 }, { x0, y1 },
            };
            memcpy(&vertices_data[d * 4 * 2], quad, sizeof(quad));
            for (uint32_t v = 0; v < 4; v++)
                memcpy(&colors_data[(d * 4 + v) * 4], color, 4 * sizeof(float));

            indirect_data[d] = (VkDrawIndirectCommand) {
                .vertexCount = 4,
                .instanceCount = 1,
                .firstVertex = d * 4,
                .firstInstance = 0,
            };
        }
    }

    const VkDeviceSize half_size = HALF_DRAW_COUNT * sizeof(VkDrawIndirectCommand);

    VkBuffer vertices = create_host_buffer(VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                           sizeof(vertices_data),
                                           vertices_data);
    VkBuffer colors = create_host_buffer(VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                         sizeof(colors_data),
                                         colors_data);

    /* Indirect buffer A: first half of the draws, written by the host. */
    VkBuffer indirect_a = create_host_buffer(VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                                             half_size, &indirect_data[0]);

    /* Staging data for indirect buffer B: second half of the draws. */
    VkBuffer staging_b = create_host_buffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                            half_size,
                                            &indirect_data[HALF_DRAW_COUNT]);

    /* Indirect buffer B, device local, written by vkCmdCopyBuffer. */
    VkBuffer indirect_b = qoCreateBuffer(t_device, .size = half_size,
        .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkDeviceMemory indirect_b_mem = qoAllocBufferMemory(t_device, indirect_b,
        .properties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    qoBindBufferMemory(t_device, indirect_b, indirect_b_mem, 0);

    /* Clear indirect buffer B to 0 in a separate submission, so that
     * reading it before the copy results in empty draws.
     */
    vkCmdFillBuffer(t_cmd_buffer, indirect_b, 0, VK_WHOLE_SIZE, 0);
    qoEndCommandBuffer(t_cmd_buffer);
    qoQueueSubmit(t_queue, 1, &t_cmd_buffer, VK_NULL_HANDLE);
    qoQueueWaitIdle(t_queue);
    vkResetCommandBuffer(t_cmd_buffer, 0);
    qoBeginCommandBuffer(t_cmd_buffer);

    VkShaderModule vs = qoCreateShaderModuleGLSL(t_device, VERTEX,
        QO_VERSION 460

        layout(location = 0) in vec4 a_position;
        layout(location = 1) in vec4 a_color;
        layout(location = 0) out vec4 v_color;

        void main()
        {
            gl_Position = a_position;
            v_color = a_color;
            /* Never true, but using gl_DrawID prevents anv from using
             * EXECUTE_INDIRECT_DRAW on Gfx12.5+, forcing generated
             * draws.
             */
            if (gl_DrawID >= 1000)
                v_color = vec4(1.0, 0.0, 1.0, 1.0);
        }
    );

    VkPipelineLayout pipeline_layout = qoCreatePipelineLayout(t_device);

    VkPipeline pipeline = qoCreateGraphicsPipeline(t_device, t_pipeline_cache,
        &(QoExtraGraphicsPipelineCreateInfo) {
            QO_EXTRA_GRAPHICS_PIPELINE_CREATE_INFO_DEFAULTS,
            .vertexShader = vs,
            .pNext =
        &(VkGraphicsPipelineCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo) {
                QO_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO_DEFAULTS,
                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
            },
            .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo) {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                .vertexBindingDescriptionCount = 2,
                .pVertexBindingDescriptions = (VkVertexInputBindingDescription[]) {
                    {
                        .binding = 0,
                        .stride = 8,
                        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX
                    },
                    {
                        .binding = 1,
                        .stride = 16,
                        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX
                    }
                },
                .vertexAttributeDescriptionCount = 2,
                .pVertexAttributeDescriptions = (VkVertexInputAttributeDescription[]) {
                    {
                        .location = 0,
                        .binding = 0,
                        .format = VK_FORMAT_R32G32_SFLOAT,
                        .offset = 0
                    },
                    {
                        .location = 1,
                        .binding = 1,
                        .format = VK_FORMAT_R32G32B32A32_SFLOAT,
                        .offset = 0
                    }
                },
            },
            .layout = pipeline_layout,
            .renderPass = t_render_pass,
            .subpass = 0,
        }});

    /* Same as t_render_pass, but loading the attachment content. */
    VkRenderPass load_pass = qoCreateRenderPass(t_device,
        .attachmentCount = 1,
        .pAttachments = (VkAttachmentDescription[]) {
            {
                QO_ATTACHMENT_DESCRIPTION_DEFAULTS,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
                .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
            },
        },
        .subpassCount = 1,
        .pSubpasses = (VkSubpassDescription[]) {
            {
                QO_SUBPASS_DESCRIPTION_DEFAULTS,
                .colorAttachmentCount = 1,
                .pColorAttachments = (VkAttachmentReference[]) {
                    {
                        .attachment = 0,
                        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    },
                },
            }
        },
        .dependencyCount = 1,
        .pDependencies = (VkSubpassDependency[]) {
            {
                .srcSubpass = VK_SUBPASS_EXTERNAL,
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            },
        });

    /* Order the copy after the fill of the previous submission. */
    vkCmdPipelineBarrier(t_cmd_buffer,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1,
                         &(VkMemoryBarrier) {
                             .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                             .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                         }, 0, NULL, 0, NULL);

    /* First half of the draws, this starts the generation batch. */
    vkCmdBeginRenderPass(t_cmd_buffer,
        &(VkRenderPassBeginInfo) {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = t_render_pass,
            .framebuffer = t_framebuffer,
            .renderArea = { { 0, 0 }, { t_width, t_height } },
            .clearValueCount = 1,
            .pClearValues = (VkClearValue[]) {
                { .color = { .float32 = {0.0f, 0.0f, 0.0f, 0.0f} } },
            }
        }, VK_SUBPASS_CONTENTS_INLINE);

    vkCmdBindPipeline(t_cmd_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindVertexBuffers(t_cmd_buffer, 0, 2,
                           (VkBuffer[]) { vertices, colors },
                           (VkDeviceSize[]) { 0, 0 });

    vkCmdDrawIndirect(t_cmd_buffer, indirect_a, 0, HALF_DRAW_COUNT,
                      sizeof(VkDrawIndirectCommand));

    vkCmdEndRenderPass(t_cmd_buffer);

    /* Write the second half of the draws. */
    vkCmdCopyBuffer(t_cmd_buffer, staging_b, indirect_b, 1,
                    &(VkBufferCopy) {
                        .srcOffset = 0,
                        .dstOffset = 0,
                        .size = half_size,
                    });

    /* The interesting bit: MEMORY_READ instead of
     * INDIRECT_COMMAND_READ.
     */
    vkCmdPipelineBarrier(t_cmd_buffer,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         0, 1,
                         &(VkMemoryBarrier) {
                             .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                             .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
                         }, 0, NULL, 0, NULL);

    /* Second half of the draws. */
    vkCmdBeginRenderPass(t_cmd_buffer,
        &(VkRenderPassBeginInfo) {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = load_pass,
            .framebuffer = t_framebuffer,
            .renderArea = { { 0, 0 }, { t_width, t_height } },
        }, VK_SUBPASS_CONTENTS_INLINE);

    vkCmdBindPipeline(t_cmd_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindVertexBuffers(t_cmd_buffer, 0, 2,
                           (VkBuffer[]) { vertices, colors },
                           (VkDeviceSize[]) { 0, 0 });

    vkCmdDrawIndirect(t_cmd_buffer, indirect_b, 0, HALF_DRAW_COUNT,
                      sizeof(VkDrawIndirectCommand));

    vkCmdEndRenderPass(t_cmd_buffer);
    qoEndCommandBuffer(t_cmd_buffer);
    qoQueueSubmit(t_queue, 1, &t_cmd_buffer, VK_NULL_HANDLE);
}

test_define {
    .name = "bug.gitlab-17145",
    .start = test,
    .image_filename = "func.draw-indirect-aligned.ref.png",
};
