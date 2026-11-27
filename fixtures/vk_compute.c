/*
 * vk_compute.c - Vulkan compute smoke for the Venus path (Linux guest, plain libvulkan, no window system).
 *   vk_compute SPIRV_FILE [ITERATIONS] [MIB]
 * Creates a device on the first physical device (its name is printed), two host-visible coherent buffers of MIB MiB (mapped host-visible memory: the shared-memory window of the
 * bridge), a staging copy to a device-local buffer and back, and runs ITERATIONS fenced dispatches of the shader (b[i] = a[i] * 3 + k, push constants n, k), verifying the
 * result of EVERY element after each.  One JSON line; exit status 0 iff ok.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define VK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s failed: %d (line %d)\n", #x, r_, __LINE__); printf("{\"fixture\":\"vk_compute\",\"ok\":false,\"failed\":\"%s\",\"result\":%d}\n", #x, r_); return 1; } } while (0)

static uint32_t find_type(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    uint32_t i;

    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

struct buf { VkBuffer b; VkDeviceMemory m; void *map; };

static int make_buf(VkDevice d, VkPhysicalDevice pd, struct buf *o, VkDeviceSize size, VkBufferUsageFlags use, VkMemoryPropertyFlags props, int map)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, use, VK_SHARING_MODE_EXCLUSIVE, 0, 0 };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkResult r;

    if ((r = vkCreateBuffer(d, &bi, 0, &o->b)) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateBuffer(props %x) = %d\n", props, r);
        return -1;
    }
    vkGetBufferMemoryRequirements(d, o->b, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_type(pd, mr.memoryTypeBits, props);
    if (ai.memoryTypeIndex == UINT32_MAX) {
        fprintf(stderr, "no memory type for props %x (bits %x)\n", props, mr.memoryTypeBits);
        return -1;
    }
    if ((r = vkAllocateMemory(d, &ai, 0, &o->m)) != VK_SUCCESS) {
        fprintf(stderr, "vkAllocateMemory(size %llu type %u props %x) = %d\n", (unsigned long long)ai.allocationSize, ai.memoryTypeIndex, props, r);
        return -1;
    }
    if ((r = vkBindBufferMemory(d, o->b, o->m, 0)) != VK_SUCCESS) {
        fprintf(stderr, "vkBindBufferMemory = %d\n", r);
        return -1;
    }
    o->map = 0;
    if (map && (r = vkMapMemory(d, o->m, 0, VK_WHOLE_SIZE, 0, &o->map)) != VK_SUCCESS) {
        fprintf(stderr, "vkMapMemory(size %llu) = %d\n", (unsigned long long)ai.allocationSize, r);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *spv = argc > 1 ? argv[1] : "/tmp/comp.spv";
    int iters = argc > 2 ? atoi(argv[2]) : 40;
    uint32_t mib = argc > 3 ? (uint32_t)atoi(argv[3]) : 16, n, i, qf = 0, nq, ndev = 1;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkPhysicalDeviceProperties props;
    VkDevice dev;
    VkQueue q;
    VkQueueFamilyProperties qp[16];
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vk_compute", 1, "none", 1, VK_API_VERSION_1_0 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app };
    float prio = 1.0f;
    struct buf a, b, dl, st;
    FILE *f;
    long len;
    uint32_t *code;
    VkShaderModule sm;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkDescriptorPool dp;
    VkDescriptorSet ds;
    VkCommandPool cp;
    VkCommandBuffer cb;
    VkFence fence;
    int it;
    uint64_t bad = 0;
    VkDeviceSize size;

    n = mib * 1024u * 1024u / 4u;
    size = (VkDeviceSize)n * 4;
    VK(vkCreateInstance(&ici, 0, &inst));
    VK(vkEnumeratePhysicalDevices(inst, &ndev, &pd));
    vkGetPhysicalDeviceProperties(pd, &props);
    nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (i = 0; i < nq; i++)
        if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            qf = i;
            break;
        }
    {
        VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, qf, 1, &prio };
        VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qci };

        VK(vkCreateDevice(pd, &dci, 0, &dev));
    }
    vkGetDeviceQueue(dev, qf, 0, &q);
    if (make_buf(dev, pd, &a, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1) ||
        make_buf(dev, pd, &b, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1) ||
        make_buf(dev, pd, &dl, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0) ||
        make_buf(dev, pd, &st, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1)) {
        printf("{\"fixture\":\"vk_compute\",\"ok\":false,\"failed\":\"buffers\"}\n");
        return 1;
    }
    for (i = 0; i < n; i++)
        ((uint32_t *)a.map)[i] = i;
    f = fopen(spv, "rb");
    if (!f) {
        printf("{\"fixture\":\"vk_compute\",\"ok\":false,\"failed\":\"spirv\"}\n");
        return 1;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    code = malloc(len);
    if (fread(code, 1, len, f) != (size_t)len)
        return 1;
    fclose(f);
    {
        VkShaderModuleCreateInfo si = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, (size_t)len, code };
        VkDescriptorSetLayoutBinding bind[2] = { { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0 }, { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0 } };
        VkDescriptorSetLayoutCreateInfo di = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 2, bind };
        VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 8 };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &dsl, 1, &pr };
        VkComputePipelineCreateInfo pci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
        VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, 0, 1, 1, &ps };
        VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        VkDescriptorBufferInfo bi[2] = { { a.b, 0, VK_WHOLE_SIZE }, { b.b, 0, VK_WHOLE_SIZE } };
        VkWriteDescriptorSet w[2] = { { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, 0, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, &bi[0] },
                                      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, 0, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, &bi[1] } };
        VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qf };
        VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

        VK(vkCreateShaderModule(dev, &si, 0, &sm));
        VK(vkCreateDescriptorSetLayout(dev, &di, 0, &dsl));
        VK(vkCreatePipelineLayout(dev, &pli, 0, &pl));
        pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pci.stage.module = sm;
        pci.stage.pName = "main";
        pci.layout = pl;
        VK(vkCreateComputePipelines(dev, 0, 1, &pci, 0, &pipe));
        VK(vkCreateDescriptorPool(dev, &dpi, 0, &dp));
        dai.descriptorPool = dp;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &dsl;
        VK(vkAllocateDescriptorSets(dev, &dai, &ds));
        w[0].dstSet = w[1].dstSet = ds;
        vkUpdateDescriptorSets(dev, 2, w, 0, 0);
        VK(vkCreateCommandPool(dev, &cpi, 0, &cp));
        cai.commandPool = cp;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VK(vkAllocateCommandBuffers(dev, &cai, &cb));
        VK(vkCreateFence(dev, &fi, 0, &fence));
    }
    for (it = 0; it < iters; it++) {
        VkCommandBufferBeginInfo bgi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        uint32_t pc[2] = { n, (uint32_t)it };
        VkSubmitInfo si2 = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb };
        VkBufferCopy cpy = { 0, 0, size };
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT };

        VK(vkResetCommandBuffer(cb, 0));
        VK(vkBeginCommandBuffer(cb, &bgi));
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, 0);
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
        vkCmdDispatch(cb, (n + 63) / 64, 1, 1);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, 0, 0, 0);
        if (it % 4 == 0) {                                  /* a round trip through device-local memory: b -> dl -> staging */
            VkMemoryBarrier mb2 = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT };

            vkCmdCopyBuffer(cb, b.b, dl.b, 1, &cpy);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb2, 0, 0, 0, 0);
            vkCmdCopyBuffer(cb, dl.b, st.b, 1, &cpy);
        }
        VK(vkEndCommandBuffer(cb));
        VK(vkResetFences(dev, 1, &fence));
        VK(vkQueueSubmit(q, 1, &si2, fence));
        VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 60ull * 1000000000ull));
        for (i = 0; i < n; i++) {
            uint32_t want = i * 3u + (uint32_t)it;

            if (((uint32_t *)b.map)[i] != want)
                bad++;
            if (it % 4 == 0 && ((uint32_t *)st.map)[i] != want)
                bad++;
        }
    }
    vkDeviceWaitIdle(dev);
    printf("{\"fixture\":\"vk_compute\",\"ok\":%s,\"device\":\"%s\",\"iterations\":%d,\"mib\":%u,\"bad\":%llu}\n", bad == 0 ? "true" : "false", props.deviceName, iters, mib, (unsigned long long)bad);
    return bad == 0 ? 0 : 1;
}
