"""Instrument a private copy of SDL 3.4.22 for Windows Vulkan diagnostics."""
import argparse
from pathlib import Path
import shutil


def instrument(source, output):
    if source == output or source in output.parents:
        raise ValueError("Use a separate output directory")
    directory = Path("src/gpu/vulkan")
    filename = directory / "SDL_gpu_vulkan.c"
    functions = directory / "SDL_gpu_vulkan_vkfuncs.h"
    text = (source / filename).read_text(encoding="utf-8")

    def insert(anchor, code, *, before=False):
        nonlocal text
        if text.count(anchor) != 1:
            raise ValueError(f"Unexpected SDL source near {anchor!r}")
        text = text.replace(anchor, code + "\n" + anchor if before else anchor + "\n" + code)

    insert("typedef struct VulkanFenceHandle\n{", "    unsigned traceId;")
    insert("struct VulkanRenderer\n{", "    struct CKTrace *trace;")
    insert("typedef struct VulkanCommandBuffer\n{\n    CommandBufferCommonHeader common;",
           "    VkQueryPool timestamps;\n    struct CKTraceRecord *record;")
    insert("// Forward declarations\n\nstatic bool VULKAN_INTERNAL_DefragmentMemory",
           '#include "CKVulkanTrace.h"', before=True)
    insert("    commandBuffer = SDL_malloc(sizeof(VulkanCommandBuffer));",
           "    commandBuffer->timestamps = VK_NULL_HANDLE;\n    commandBuffer->record = NULL;")
    insert("        commandBuffer = commandPool->inactiveCommandBuffers[i];",
           """        if (commandBuffer->timestamps)
            renderer->vkDestroyQueryPool(renderer->logicalDevice, commandBuffer->timestamps, NULL);""")
    insert("    CHECK_VULKAN_ERROR_AND_RETURN(result, vkBeginCommandBuffer, false);",
           "    CKTraceBegin(renderer, commandBuffer);")
    insert("    VkResult result = renderer->vkEndCommandBuffer(",
           """    if (commandBuffer->record)
        renderer->vkCmdWriteTimestamp(commandBuffer->commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      commandBuffer->timestamps, 1);""", before=True)
    insert("    VulkanCommandBuffer *commandBuffer,\n    bool cancel)\n{",
           "    if (!cancel) CKTraceCollect(renderer, commandBuffer);")
    insert("    vulkanCommandBuffer->swapchainRequested = true;",
           """    CKTraceRecord *rec = vulkanCommandBuffer->record;
    // A busy nonblocking attempt can be followed by a blocking retry.
    // Keep the original fence observation and the complete CPU interval.
    if (rec && !rec->acquire.ticks) {
        CKTraceMark(renderer, &rec->acquire);
        SDL_GPUFence *slot = windowData->inFlightFences[windowData->frameCounter];
        if (slot) {
            rec->prior = ((VulkanFenceHandle *)slot)->traceId;
            rec->signaled = VULKAN_QueryFence((SDL_GPURenderer *)renderer, slot);
        }
    }""")
    insert("    // Finally, try to acquire!", "    if (rec) CKTraceMark(renderer, &rec->ready);")
    insert("        if (acquireResult == VK_SUCCESS || acquireResult == VK_SUBOPTIMAL_KHR) {",
           "            if (rec) CKTraceMark(renderer, &rec->acquired);")
    insert("    vulkanResult = renderer->vkQueueSubmit(",
           """    CKTraceRecord *record = vulkanCommandBuffer->record;
    vulkanCommandBuffer->inFlightFence->traceId = record ? record->id : 0;
    if (record) {
        record->pending = renderer->submittedCommandBufferCount;
        record->present = vulkanCommandBuffer->presentDataCount;
        CKTraceMark(renderer, &record->submit);
    }""", before=True)
    insert("        &submitInfo,\n        vulkanCommandBuffer->inFlightFence->fence);",
           "    if (record) CKTraceMark(renderer, &record->submitted);")
    insert("        presentResult = renderer->vkQueuePresentKHR(\n            renderer->unifiedQueue,\n            &presentInfo);",
           "        if (record) CKTraceMark(renderer, &record->presented);")
    insert("    renderer->vkDestroyDevice(renderer->logicalDevice, NULL);",
           "    CKTraceFinish(renderer);", before=True)
    insert("    deviceCreateInfo.enabledExtensionCount = extensionCount;",
           """    if (SDL_getenv("CKRE_VK_TRACE"))
        deviceExtensions[extensionCount++] = VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;""", before=True)
    insert("    deviceExtensions = SDL_stack_alloc(\n        const char *,", "        1 +")
    insert("        &renderer->unifiedQueue);", "    CKTraceInit(renderer);")

    vk = (source / functions).read_text(encoding="utf-8")
    extra = ["CreateQueryPool", "DestroyQueryPool", "CmdResetQueryPool", "CmdWriteTimestamp",
             "GetQueryPoolResults", "GetCalibratedTimestampsEXT"]
    names = ["VULKAN_DEVICE_FUNCTION(vk" + name + ")" for name in extra]
    if "VULKAN_DEVICE_FUNCTION(vkQueueSubmit)" not in vk or any(name in vk for name in names):
        raise ValueError("Unexpected Vulkan dispatch table")
    vk = vk.replace("VULKAN_DEVICE_FUNCTION(vkQueueSubmit)", "\n".join(names + ["VULKAN_DEVICE_FUNCTION(vkQueueSubmit)"]))
    shutil.copytree(source, output, ignore=shutil.ignore_patterns(".git"))
    (output / filename).write_text(text, encoding="utf-8")
    (output / functions).write_text(vk, encoding="utf-8")
    shutil.copyfile(Path(__file__).with_name("CKVulkanTrace.h"), output / directory / "CKVulkanTrace.h")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    instrument(args.source.resolve(), args.output.resolve())
