"""Prepare SDL 3.4.22 with Vulkan descriptor reuse and a larger submission ring."""
import argparse
from pathlib import Path
import re
import shutil


def replace_once(text, original, updated):
    if text.count(original) != 1:
        raise ValueError(f"Unexpected SDL source near {original!r}")
    return text.replace(original, updated)


def reuse_graphics_descriptors(vk):
    # The layout cache keys each set independently by shader stage and
    # resource counts. Keep dirty flags raised by intervening resource
    # changes, including when a push rolls over to a new uniform buffer.
    anchor = "    vulkanCommandBuffer->currentGraphicsPipeline = pipeline;"
    vk = replace_once(vk, anchor, """    // CKRE modification for the extended Vulkan runtime.
    VulkanGraphicsPipelineResourceLayout *previous = vulkanCommandBuffer->currentGraphicsPipeline
        ? vulkanCommandBuffer->currentGraphicsPipeline->resourceLayout : NULL;
""" + anchor)
    old = """    // Mark bindings as needed
    vulkanCommandBuffer->needNewVertexResourceDescriptorSet = true;
    vulkanCommandBuffer->needNewFragmentResourceDescriptorSet = true;
    vulkanCommandBuffer->needNewVertexUniformDescriptorSet = true;
    vulkanCommandBuffer->needNewFragmentUniformDescriptorSet = true;"""
    new = """    // The next draw still binds all four sets and current dynamic offsets.
    // A pipeline switch alone only requires rebuilding incompatible sets."""
    for index, kind in enumerate(("VertexResource", "VertexUniform", "FragmentResource", "FragmentUniform")):
        new += f"""
    if (!previous || previous->descriptorSetLayouts[{index}] != pipeline->resourceLayout->descriptorSetLayouts[{index}]) {{
        vulkanCommandBuffer->needNew{kind}DescriptorSet = true;
    }}"""
    vk = replace_once(vk, old, new)

    start = vk.index("static void VULKAN_INTERNAL_BindGraphicsDescriptorSets(")
    end = vk.index("static void VULKAN_DrawIndexedPrimitives(", start)
    bind = vk[start:end]
    # A vertex buffer rebind by itself does not change descriptor sets.
    check = bind.index("    if (\n        !commandBuffer->needVertexBufferBind &&")
    buffers = bind.index("    if (commandBuffer->needVertexBufferBind &&", check)
    sets = bind.index("    resourceLayout = commandBuffer->currentGraphicsPipeline->resourceLayout;", buffers)
    early_out = replace_once(bind[check:buffers], "        !commandBuffer->needVertexBufferBind &&\n", "")
    bind = bind[:check] + bind[buffers:sets] + early_out + bind[sets:]
    update = """    renderer->vkUpdateDescriptorSets(
        renderer->logicalDevice,
        writeCount,
        writeDescriptorSets,
        0,
        NULL);"""
    bind = replace_once(bind, update, """    if (writeCount) {
        renderer->vkUpdateDescriptorSets(renderer->logicalDevice, writeCount, writeDescriptorSets, 0, NULL);
    }""")
    return vk[:start] + bind + vk[end:]


def prepare(source, output):
    source, output = source.resolve(), output.resolve()
    if source == output or source in output.parents or output.exists():
        raise ValueError("Choose a new output directory outside the SDL checkout")
    version = (source / "include/SDL3/SDL_version.h").read_text(encoding="utf-8")
    for field, value in (("MAJOR", 3), ("MINOR", 4), ("MICRO", 22)):
        if not re.search(rf"^#define SDL_{field}_VERSION\s+{value}$", version, re.MULTILINE):
            raise ValueError("Expected SDL 3.4.22")

    common = Path("src/gpu/SDL_gpu.c")
    driver = Path("src/gpu/vulkan/SDL_gpu_vulkan.c")
    gpu = (source / common).read_text(encoding="utf-8")
    vk = (source / driver).read_text(encoding="utf-8")
    # Keep the normal API clamp and debug checks for all other backends.
    anchor = "    if (device->debug_mode) {\n        if (allowed_frames_in_flight < 1 || allowed_frames_in_flight > 3)"
    gpu = replace_once(gpu, anchor, """    // CKRE modification for the extended Vulkan runtime.
    if (allowed_frames_in_flight > 3 && allowed_frames_in_flight <= 8 &&
        SDL_strcmp(device->backend, "vulkan") == 0) {
        return device->SetAllowedFramesInFlight(device->driverData, allowed_frames_in_flight);
    }

""" + anchor)
    # The two arrays and all four creation, retirement and destruction loops
    # must use the same limit. Render-finished semaphores remain per image.
    if (vk.count("MAX_FRAMES_IN_FLIGHT") != 6 or
            vk.count("imageAvailableSemaphore[MAX_FRAMES_IN_FLIGHT]") != 1 or
            vk.count("inFlightFences[MAX_FRAMES_IN_FLIGHT]") != 1 or
            vk.count("for (i = 0; i < MAX_FRAMES_IN_FLIGHT; i += 1)") != 4):
        raise ValueError("Unexpected Vulkan ring layout")
    vk = vk.replace("MAX_FRAMES_IN_FLIGHT", "CKRE_VULKAN_MAX_FRAMES")
    anchor = "typedef struct WindowData"
    vk = replace_once(vk, anchor, """// CKRE modification for the extended Vulkan runtime.
#define CKRE_VULKAN_MAX_FRAMES 8

""" + anchor)
    anchor = "    renderer->props = SDL_CreateProperties();"
    vk = replace_once(vk, anchor, anchor + """
    SDL_SetNumberProperty(renderer->props, "CKRE.vulkan.max_frames", CKRE_VULKAN_MAX_FRAMES);""")
    vk = reuse_graphics_descriptors(vk)

    shutil.copytree(source, output, ignore=shutil.ignore_patterns(".git"))
    (output / common).write_text(gpu, encoding="utf-8")
    (output / driver).write_text(vk, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
