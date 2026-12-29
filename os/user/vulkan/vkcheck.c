/* vkcheck: does Vulkan work on this computer's graphics card? Three checks, each compared on the CPU:
 *   1 device   the card, its driver and memory
 *   2 compute  a shader hashes 4 Mi numbers 64 rounds each; every result is compared with the CPU's
 *   3 draw     a 256x256 picture cleared blue with a red triangle (dynamic rendering), copied back; colours and area checked
 *   4 speed    the compute shader again, 2048 rounds, in the card's own memory: how long the card took
 * Exit 0 only when every check passed. A glibc program (NVIDIA's driver is glibc's), with its own _start so that it
 * needs no C runtime files: build.sh links it against the Vulkan loader and C library it runs with. */
#include "dvvk.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "shaders.h"

__asm__(".globl _start\n_start:\n xor %ebp,%ebp\n mov %rdx,%r9\n pop %rsi\n mov %rsp,%rdx\n and $-16,%rsp\n push %rax\n push %rsp\n"
        " xor %r8d,%r8d\n xor %ecx,%ecx\n lea main(%rip),%rdi\n call *__libc_start_main@GOTPCREL(%rip)\n hlt\n");

static int failed;
#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { printf("vkcheck: FAIL %s = %d (line %d)\n", #call, r_, __LINE__); exit(1); } } while (0)

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkPhysicalDeviceMemoryProperties memprops;
static VkCommandPool pool;

static uint32_t memtype(uint32_t bits, VkFlags want, VkFlags nice)
{
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < memprops.memoryTypeCount; i++) {
            VkFlags f = memprops.memoryTypes[i].propertyFlags;
            if ((bits >> i & 1) && (f & want) == want && (pass || (f & nice) == nice)) return i;
        }
    printf("vkcheck: FAIL no memory type with flags %x (bits %x)\n", want, bits);
    exit(1);
}

struct buf { VkBuffer b; VkDeviceMemory m; void *map; VkDeviceSize size; };
static struct buf mkbuf(VkDeviceSize size, VkFlags usage, VkFlags want, VkFlags nice)
{
    struct buf r = { .size = size };
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, 0 };
    CHECK(vkCreateBuffer(dev, &bi, 0, &r.b));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, r.b, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memtype(mr.memoryTypeBits, want, nice) };
    CHECK(vkAllocateMemory(dev, &ai, 0, &r.m));
    CHECK(vkBindBufferMemory(dev, r.b, r.m, 0));
    if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) CHECK(vkMapMemory(dev, r.m, 0, VK_WHOLE_SIZE, 0, &r.map));
    return r;
}

static VkShaderModule shader(const uint32_t *code, size_t len)
{
    VkShaderModuleCreateInfo si = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, len, code };
    VkShaderModule m;
    CHECK(vkCreateShaderModule(dev, &si, 0, &m));
    return m;
}

static VkCommandBuffer begin(void)
{
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkCommandBuffer cb;
    CHECK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 0 };
    CHECK(vkBeginCommandBuffer(cb, &bi));
    return cb;
}

/* submit and wait; the time from submit to the fence, in ms */
static double run(VkCommandBuffer cb)
{
    CHECK(vkEndCommandBuffer(cb));
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, 0 };
    VkFence f;
    CHECK(vkCreateFence(dev, &fi, 0, &f));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb, 0, 0 };
    double t0 = now_ms();
    CHECK(vkQueueSubmit(queue, 1, &si, f));
    VkResult r = vkWaitForFences(dev, 1, &f, VK_TRUE, 10000000000ull);
    if (r != VK_SUCCESS) { printf("vkcheck: FAIL the card did not finish in 10 s (%d)\n", r); exit(1); }
    return now_ms() - t0;
}

static uint32_t hash(uint32_t i, uint32_t rounds)
{
    uint32_t x = i * 2654435761u + 12345u;
    for (uint32_t r = 0; r < rounds; r++) { x ^= x >> 15; x *= 2246822519u; x ^= x >> 13; x += r; }
    return x;
}

static VkPipelineLayout clayout;
static VkPipeline cpipe;
static VkDescriptorSetLayout cdsl;
static VkDescriptorPool dpool;

static void compute_setup(void)
{
    VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0 };
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 1, &b };
    CHECK(vkCreateDescriptorSetLayout(dev, &li, 0, &cdsl));
    VkPushConstantRange pc = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 8 };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &cdsl, 1, &pc };
    CHECK(vkCreatePipelineLayout(dev, &pli, 0, &clayout));
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, 0, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_COMPUTE_BIT,
          shader(fill_comp_spv, sizeof fill_comp_spv), "main", 0 }, clayout, 0, -1 };
    CHECK(vkCreateComputePipelines(dev, 0, 1, &ci, 0, &cpipe));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16 };
    VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, 0, 16, 1, &ps };
    CHECK(vkCreateDescriptorPool(dev, &pi, 0, &dpool));
}

static double dispatch(struct buf *out, uint32_t n, uint32_t rounds)
{
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, dpool, 1, &cdsl };
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(dev, &ai, &set));
    VkDescriptorBufferInfo bi = { out->b, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, &bi, 0 };
    vkUpdateDescriptorSets(dev, 1, &w, 0, 0);
    VkCommandBuffer cb = begin();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, clayout, 0, 1, &set, 0, 0);
    uint32_t pc[2] = { n, rounds };
    vkCmdPushConstants(cb, clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    vkCmdDispatch(cb, (n + 255) / 256, 1, 1);
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, 0, 0, 0);
    return run(cb);
}

static void barrier(VkCommandBuffer cb, VkImage img, int32_t from, int32_t to, VkFlags sa, VkFlags da, VkFlags ss, VkFlags ds)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, sa, da, from, to, VK_QUEUE_FAMILY_IGNORED,
                               VK_QUEUE_FAMILY_IGNORED, img, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cb, ss, ds, 0, 0, 0, 0, 0, 1, &b);
}

static void draw_check(void)
{
    enum { W = 256, H = 256 };
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, 0, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, { W, H, 1 }, 1, 1,
                             VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, 0,
                             VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img;
    CHECK(vkCreateImage(dev, &ii, 0, &img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size,
                                memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0) };
    VkDeviceMemory im;
    CHECK(vkAllocateMemory(dev, &ai, 0, &im));
    CHECK(vkBindImageMemory(dev, img, im, 0));
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, 0, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                 { 0, 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkImageView view;
    CHECK(vkCreateImageView(dev, &vi, 0, &view));

    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 0, 0, 0, 0 };
    VkPipelineLayout gl;
    CHECK(vkCreatePipelineLayout(dev, &pli, 0, &gl));
    VkPipelineShaderStageCreateInfo st[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_VERTEX_BIT, shader(tri_vert_spv, sizeof tri_vert_spv), "main", 0 },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_FRAGMENT_BIT, shader(tri_frag_spv, sizeof tri_frag_spv), "main", 0 },
    };
    VkPipelineVertexInputStateCreateInfo vin = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, 0, 0, 0, 0, 0, 0 };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, 0, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0 };
    VkViewport vp = { 0, 0, W, H, 0, 1 };
    VkRect2D sc = { { 0, 0 }, { W, H } };
    VkPipelineViewportStateCreateInfo vs = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, 0, 0, 1, &vp, 1, &sc };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, 0, 0, 0, 0, VK_POLYGON_MODE_FILL,
                                                  VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, 0, 0, VK_SAMPLE_COUNT_1_BIT, 0, 0, 0, 0, 0 };
    VkPipelineColorBlendAttachmentState cba = { 0, 0, 0, 0, 0, 0, 0, 0xf };
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, 0, 0, 0, 0, 1, &cba, { 0, 0, 0, 0 } };
    int32_t fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo pr = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, 0, 0, 1, &fmt, 0, 0 };
    VkGraphicsPipelineCreateInfo gi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr, 0, 2, st, &vin, &ia, 0, &vs, &rs, &ms, 0, &cb, 0,
                                        gl, 0, 0, 0, -1 };
    VkPipeline gp;
    CHECK(vkCreateGraphicsPipelines(dev, 0, 1, &gi, 0, &gp));

    struct buf out = mkbuf(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    memset(out.map, 0x55, W * H * 4);
    VkCommandBuffer c = begin();
    barrier(c, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, 0, view, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, 0, 0,
                                     VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, { .color = { .float32 = { 0, 0, 1, 1 } } } };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO, 0, 0, { { 0, 0 }, { W, H } }, 1, 0, 1, &ca, 0, 0 };
    vkCmdBeginRendering(c, &ri);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, gp);
    vkCmdDraw(c, 3, 1, 0, 0);
    vkCmdEndRendering(c);
    barrier(c, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy rg = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { W, H, 1 } };
    vkCmdCopyImageToBuffer(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.b, 1, &rg);
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, 0, 0, 0);
    double ms_ = run(c);

    const uint8_t *px = out.map;
    unsigned red = 0, blue = 0, other = 0;
    for (int i = 0; i < W * H; i++) {
        const uint8_t *p = px + i * 4;
        if (p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255) red++;
        else if (p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255) blue++;
        else other++;
    }
    const uint8_t *mid = px + (H / 2 * W + W / 2) * 4, *corner = px + (2 * W + 2) * 4;
    /* the triangle covers half of a 128x128 square: 8192 pixels, give or take its edges */
    int ok = mid[0] == 255 && mid[2] == 0 && corner[2] == 255 && corner[0] == 0 && other == 0 && red > 8000 && red < 8400;
    printf("vkcheck: 3 draw %s: %dx%d picture in %.2f ms, %u red (a triangle of about 8192), %u blue, %u other; centre %02x%02x%02x%02x, corner %02x%02x%02x%02x\n",
           ok ? "ok" : "FAIL", W, H, ms_, red, blue, other, mid[0], mid[1], mid[2], mid[3], corner[0], corner[1], corner[2], corner[3]);
    if (!ok) failed++;
    if (getenv("VKCHECK_PPM")) {
        FILE *f = fopen(getenv("VKCHECK_PPM"), "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", W, H);
            for (int i = 0; i < W * H; i++) fwrite(px + i * 4, 1, 3, f);
            fclose(f);
        }
    }
}

int main(void)
{
    setvbuf(stdout, 0, 1 /* _IOLBF in glibc */, 0);
    double t0 = now_ms();
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkcheck", 1, "DeviOS", 1, VK_MAKE_API_VERSION(0, 1, 3, 0) };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 0, 0 };
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, 0, &inst));
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(inst, &n, &phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) { printf("vkcheck: FAIL no Vulkan device (%d)\n", r); return 1; }
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(phys, &pp);
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    uint64_t vram = 0;
    for (uint32_t i = 0; i < memprops.memoryHeapCount; i++)
        if (memprops.memoryHeaps[i].flags & 1) vram += memprops.memoryHeaps[i].size;
    VkQueueFamilyProperties qf[16];
    uint32_t nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    qfam = ~0u;
    for (uint32_t i = 0; i < nq; i++)
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) { qfam = i; break; }
    if (qfam == ~0u) { printf("vkcheck: FAIL no queue that draws and computes\n"); return 1; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, qfam, 1, &prio };
    VkPhysicalDeviceDynamicRenderingFeatures dr = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, 0, VK_TRUE };
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &dr, 0, 1, &qi, 0, 0, 0, 0, 0 };
    CHECK(vkCreateDevice(phys, &di, 0, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, qfam };
    CHECK(vkCreateCommandPool(dev, &cpi, 0, &pool));
    printf("vkcheck: 1 device ok: %s, Vulkan %u.%u.%u, driver %u.%u.%u, %llu MiB of its own memory, %u queue families; up in %.0f ms\n",
           pp.deviceName, pp.apiVersion >> 22, pp.apiVersion >> 12 & 1023, pp.apiVersion & 4095,
           pp.driverVersion >> 22, pp.driverVersion >> 14 & 255, pp.driverVersion >> 6 & 255,
           (unsigned long long)(vram >> 20), nq, now_ms() - t0);

    compute_setup();
    const uint32_t N = 4u << 20, R = 64;
    struct buf hb = mkbuf(N * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    memset(hb.map, 0, N * 4ull);
    double ms_ = dispatch(&hb, N, R);
    const uint32_t *v = hb.map;
    uint32_t bad = 0, first = ~0u;
    for (uint32_t i = 0; i < N; i++)
        if (v[i] != hash(i, R)) { if (!bad) first = i; bad++; }
    printf("vkcheck: 2 compute %s: %u numbers x %u rounds in %.2f ms, %u differ from the CPU's", bad ? "FAIL" : "ok", N, R, ms_, bad);
    if (bad) printf(" (first at %u: %08x, wanted %08x)", first, v[first], hash(first, R));
    printf("\n");
    if (bad) failed++;

    draw_check();

    struct buf db = mkbuf(N * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    const uint32_t RS = 2048;
    dispatch(&db, N, RS);                       /* warm: clocks up */
    double best = 1e9;
    for (int i = 0; i < 5; i++) { double t = dispatch(&db, N, RS); if (t < best) best = t; }
    /* each round: 2 shifts, 2 xors, a multiply, an add */
    printf("vkcheck: 4 speed: %u x %u hash rounds in %.2f ms at best of 5: %.0f G integer operations a second\n",
           N, RS, best, (double)N * RS * 6 / (best / 1e3) / 1e9);

    vkDeviceWaitIdle(dev);
    printf("vkcheck: %s (%d failed) in %.0f ms\n", failed ? "FAIL" : "all passed", failed, now_ms() - t0);
    return failed ? 1 : 0;
}
