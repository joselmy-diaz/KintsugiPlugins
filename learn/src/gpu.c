// El aprendizaje en la gráfica, con Vulkan: vale para las de Intel, AMD y NVIDIA. No se
// enlaza: libvulkan se abre al usarla, y sin ella se aprende en la CPU.
//
// El trabajo va en tandas de unos TARGET_MS: el escritorio usa la misma gráfica y se
// pararía, y si una tarda segundos el sistema la da por colgada y la reinicia.
#define VK_NO_PROTOTYPES
#include "train.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "layer_spv.h"      // layer.comp compilado (LAYER_SPV)

#define TARGET_MS 40.0
#define MAX_STEPS 256u              // lotes en una tanda
#define MAX_ORDER (1u << 20)        // ejemplos en una tanda (o un lote, si es mayor)
#define MAX_WORK 2e10               // pesos por ejemplos de un lote: más de eso tardaría demasiado
#define STAGING (16u << 20)
#define WAIT_NS 20000000000ull      // 20 s: más es que se colgó

enum { GATHER, FORWARD, OUTPUT, HIDDEN, UPDATE, LOSS, KINDS };
enum { STATE, INPUTS, TARGETS, ORDER, LOSSES, CODES, BUFFERS };

#define INSTANCE_FUNCTIONS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(CreateDevice) X(GetDeviceProcAddr)
#define DEVICE_FUNCTIONS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) \
    X(CreatePipelineLayout) X(CreateComputePipelines) X(CreateDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) X(CmdPipelineBarrier) X(CmdCopyBuffer) X(CmdFillBuffer) \
    X(QueueSubmit) X(CreateFence) X(WaitForFences) X(ResetFences) X(CreateBuffer) X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory)

#define DECLARE(name) static PFN_vk##name vk##name;
INSTANCE_FUNCTIONS(DECLARE)
DEVICE_FUNCTIONS(DECLARE)

typedef struct { VkBuffer buffer; VkDeviceMemory memory; void* data; VkDeviceSize size; } Memory;

// Una vez por programa; `lock`: se aprende una red a la vez.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool tried, ready;
static char reason[256], name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static VkPhysicalDeviceLimits limits;
static VkPhysicalDeviceMemoryProperties memories;
static VkDevice device;
static VkQueue queue;
static VkPipelineLayout pipeline_layout;
static VkPipeline pipelines[KINDS];
static VkDescriptorSet set;
static VkCommandBuffer commands;
static VkFence fence;
static Memory staging;

// Lo mismo que Push en layer.comp.
typedef struct {
    uint32_t count, batch, from, to, w, wt, m, v, a0, a0t, a1, a1t, d1, d1t, d2, w2t, next, order_at, code_at, loss_at;
    float rate;
} Push;

static bool no(const char* why) {
    snprintf(reason, sizeof reason, "%s", why);
    return false;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

// ---------------------------------------------------------------------------
// Memoria
// ---------------------------------------------------------------------------

static void memory_free(Memory* m) {
    if (m->buffer) vkDestroyBuffer(device, m->buffer, NULL);
    if (m->memory) vkFreeMemory(device, m->memory, NULL);
    *m = (Memory){ 0 };
}

static int memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < memories.memoryTypeCount; i++)
        if ((allowed >> i & 1) && (memories.memoryTypes[i].propertyFlags & wanted) == wanted) return (int)i;
    return -1;
}

// `shared`: la que ve también la CPU.
static bool memory_new(Memory* m, VkDeviceSize size, bool shared) {
    if (size < 16) size = 16;
    if (size > limits.maxStorageBufferRange) return false;
    VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    if (vkCreateBuffer(device, &info, NULL, &m->buffer) != VK_SUCCESS) return false;
    m->size = size;
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device, m->buffer, &need);
    VkMemoryPropertyFlags see = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int type = memory_type(need.memoryTypeBits, shared ? see | VK_MEMORY_PROPERTY_HOST_CACHED_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type < 0) type = memory_type(need.memoryTypeBits, shared ? see : 0);
    VkMemoryAllocateInfo ask = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size, .memoryTypeIndex = (uint32_t)type };
    if (type < 0 || vkAllocateMemory(device, &ask, NULL, &m->memory) != VK_SUCCESS || vkBindBufferMemory(device, m->buffer, m->memory, 0) != VK_SUCCESS ||
        (shared && vkMapMemory(device, m->memory, 0, VK_WHOLE_SIZE, 0, &m->data) != VK_SUCCESS)) {
        memory_free(m);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Órdenes
// ---------------------------------------------------------------------------

static bool begin(void) {
    VkCommandBufferBeginInfo info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    return vkBeginCommandBuffer(commands, &info) == VK_SUCCESS;
}

// Lo escrito antes, a la vista de lo de después (y de la CPU, tras la valla).
static void barrier(void) {
    VkMemoryBarrier all = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT };
    VkPipelineStageFlags work = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    vkCmdPipelineBarrier(commands, work, work | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &all, 0, NULL, 0, NULL);
}

static bool finish(void) {
    barrier();
    VkSubmitInfo info = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands };
    return vkEndCommandBuffer(commands) == VK_SUCCESS && vkResetFences(device, 1, &fence) == VK_SUCCESS &&
        vkQueueSubmit(queue, 1, &info, fence) == VK_SUCCESS && vkWaitForFences(device, 1, &fence, VK_TRUE, WAIT_NS) == VK_SUCCESS;
}

static bool copy(Memory* gpu, VkDeviceSize at, VkDeviceSize size, bool up) {
    VkBufferCopy part = { .srcOffset = up ? 0 : at, .dstOffset = up ? at : 0, .size = size };
    if (!begin()) return false;
    vkCmdCopyBuffer(commands, up ? staging.buffer : gpu->buffer, up ? gpu->buffer : staging.buffer, 1, &part);
    return finish();
}

static bool upload(Memory* to, const void* data, size_t size) {
    for (size_t at = 0; at < size;) {
        size_t n = size - at < STAGING ? size - at : STAGING;
        memcpy(staging.data, (const char*)data + at, n);
        if (!copy(to, at, n, true)) return false;
        at += n;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Abrir la gráfica
// ---------------------------------------------------------------------------

static bool open_pipelines(void) {
    VkDescriptorSetLayoutBinding bindings[BUFFERS];
    for (uint32_t i = 0; i < BUFFERS; i++)
        bindings[i] = (VkDescriptorSetLayoutBinding){ .binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
    VkDescriptorSetLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = BUFFERS, .pBindings = bindings };
    VkDescriptorSetLayout set_layout;
    if (vkCreateDescriptorSetLayout(device, &layout, NULL, &set_layout) != VK_SUCCESS) return false;
    VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push) };
    VkPipelineLayoutCreateInfo pipe = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
    if (vkCreatePipelineLayout(device, &pipe, NULL, &pipeline_layout) != VK_SUCCESS) return false;
    VkDescriptorPoolSize pool_size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, BUFFERS };
    VkDescriptorPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size };
    VkDescriptorPool pool;
    if (vkCreateDescriptorPool(device, &pool_info, NULL, &pool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo ask = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout };
    if (vkAllocateDescriptorSets(device, &ask, &set) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo code = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof LAYER_SPV, .pCode = LAYER_SPV };
    VkShaderModule module;
    if (vkCreateShaderModule(device, &code, NULL, &module) != VK_SUCCESS) return false;
    bool ok = true;
    for (uint32_t kind = 0; kind < KINDS && ok; kind++) {
        VkSpecializationMapEntry entry = { 0, 0, sizeof kind };
        VkSpecializationInfo special = { 1, &entry, sizeof kind, &kind };
        VkComputePipelineCreateInfo info = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pipeline_layout,
            .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main", .pSpecializationInfo = &special } };
        ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &pipelines[kind]) == VK_SUCCESS;
    }
    vkDestroyShaderModule(device, module, NULL);
    return ok;
}

static bool open_device(VkPhysicalDevice physical, uint32_t family) {
    float priority = 1;
    VkDeviceQueueCreateInfo queues = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queues };
    if (vkCreateDevice(physical, &info, NULL, &device) != VK_SUCCESS) return no("the graphics card could not be opened");
#define LOAD_DEVICE(f) if (!(vk##f = (PFN_vk##f)vkGetDeviceProcAddr(device, "vk" #f))) return no("the driver lacks vk" #f);
    DEVICE_FUNCTIONS(LOAD_DEVICE)
    vkGetDeviceQueue(device, family, 0, &queue);
    VkCommandPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family };
    VkCommandPool pool;
    VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (vkCreateCommandPool(device, &pool_info, NULL, &pool) != VK_SUCCESS) return no("the graphics card could not be opened");
    VkCommandBufferAllocateInfo ask = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    if (vkAllocateCommandBuffers(device, &ask, &commands) != VK_SUCCESS || vkCreateFence(device, &fence_info, NULL, &fence) != VK_SUCCESS ||
        !memory_new(&staging, STAGING, true) || !open_pipelines()) return no("the graphics card could not be prepared");
    return true;
}

static bool open_gpu(void) {
    void* library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) return no("Vulkan is not installed (libvulkan.so.1)");
    PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create = get ? (PFN_vkCreateInstance)get(NULL, "vkCreateInstance") : NULL;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "Kintsugi learn", .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance instance;
    if (!create || create(&info, NULL, &instance) != VK_SUCCESS) return no("Vulkan could not start");
#define LOAD_INSTANCE(f) if (!(vk##f = (PFN_vk##f)get(instance, "vk" #f))) return no("Vulkan lacks vk" #f);
    INSTANCE_FUNCTIONS(LOAD_INSTANCE)
    VkPhysicalDevice all[16], best = VK_NULL_HANDLE;
    uint32_t count = 16, best_family = 0;
    int best_score = 0;
    VkResult listed = vkEnumeratePhysicalDevices(instance, &count, all);
    if (listed != VK_SUCCESS && listed != VK_INCOMPLETE) count = 0;
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties about;
        vkGetPhysicalDeviceProperties(all[i], &about);
        // Las que son un programa (llvmpipe) no: para eso está cpu.c.
        int score = about.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : about.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
            : about.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 1 : 0;
        VkQueueFamilyProperties families[16];
        uint32_t n = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(all[i], &n, families);
        for (uint32_t k = 0; k < n && score > best_score; k++) {
            if (!(families[k].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
            best = all[i];
            best_family = k;
            best_score = score;
            limits = about.limits;
            snprintf(name, sizeof name, "%s", about.deviceName);
        }
    }
    if (best_score == 0) {
        vkDestroyInstance(instance, NULL);
        return no("there is no graphics card with Vulkan");
    }
    vkGetPhysicalDeviceMemoryProperties(best, &memories);
    return open_device(best, best_family);
}

// Con el candado.
static bool open_once(void) {
    if (!tried) {
        tried = true;
        ready = open_gpu();
    }
    return ready;
}

const char* gpu_name(char* why, size_t size) {
    pthread_mutex_lock(&lock);
    bool ok = open_once();
    if (!ok) snprintf(why, size, "%s", reason);
    pthread_mutex_unlock(&lock);
    return ok ? name : NULL;
}

// ---------------------------------------------------------------------------
// Aprender
// ---------------------------------------------------------------------------

static uint32_t wide(uint32_t n) { return (n + 3) / 4; }

// Dónde está lo de cada capa en STATE, en vec4 (la 0 son las entradas).
typedef struct { uint32_t w, wt, m, v, a, at, d, dt, codes; } Place;

// false si no cabe en 32 bits.
static bool places(const Job* job, Place* at, uint64_t* total) {
    uint64_t next = 0;
    uint32_t codes = 0, batch = job->batch;
#define TAKE(field, rows, columns) do { at[l].field = (uint32_t)next; next += (uint64_t)(rows) * wide(columns); } while (0)
    for (uint32_t l = 0; l <= job->layers; l++) {
        uint32_t to = job->sizes[l];
        TAKE(a, batch, to + 1);
        TAKE(at, to + 1, batch);
        if (l == 0) continue;
        uint32_t from = job->sizes[l - 1];
        TAKE(w, to, from + 1);
        TAKE(m, to, from + 1);
        TAKE(v, to, from + 1);
        TAKE(wt, from, to);
        TAKE(d, batch, to);
        TAKE(dt, to, batch);
        at[l].codes = codes;
        codes += to;
    }
#undef TAKE
    *total = next * 16;
    return next < UINT32_MAX;
}

static void dispatch(int kind, const Push* push, uint32_t x, uint32_t y) {
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[kind]);
    vkCmdPushConstants(commands, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *push, push);
    vkCmdDispatch(commands, (x + 7) / 8, (y + 7) / 8, 1);
}

// Un lote: la ida, el error, la vuelta y el cambio de los pesos.
static void record_step(const Job* job, const Place* at, uint32_t count, uint32_t order_at, uint32_t loss_at, uint64_t t) {
    uint32_t last = job->layers, batch = job->batch;
    Push layer[MAX_LAYERS + 1];
    for (uint32_t l = 0; l <= last; l++) {
        layer[l] = (Push){ .count = count, .batch = batch, .to = job->sizes[l], .a1 = at[l].a, .a1t = at[l].at,
            .order_at = order_at, .loss_at = loss_at, .rate = job_rate(job, t) };
        if (l == 0) continue;
        Push* p = &layer[l];
        p->from = job->sizes[l - 1];
        p->w = at[l].w; p->wt = at[l].wt; p->m = at[l].m; p->v = at[l].v;
        p->a0 = at[l - 1].a; p->a0t = at[l - 1].at;
        p->d1 = at[l].d; p->d1t = at[l].dt;
        p->code_at = at[l].codes;
        if (l < last) { p->d2 = at[l + 1].d; p->w2t = at[l + 1].wt; p->next = job->sizes[l + 1]; }
    }
    dispatch(GATHER, &layer[0], job->sizes[0] + 1, batch);
    barrier();
    for (uint32_t l = 1; l <= last; l++) {
        dispatch(FORWARD, &layer[l], job->sizes[l] + 1, batch);
        barrier();
    }
    dispatch(LOSS, &layer[last], count < 1024 ? count : 1024, (count + 1023) / 1024);
    dispatch(OUTPUT, &layer[last], job->sizes[last], batch);
    barrier();
    for (uint32_t l = last - 1; l >= 1; l--) {
        dispatch(HIDDEN, &layer[l], job->sizes[l], batch);
        barrier();
    }
    for (uint32_t l = 1; l <= last; l++) dispatch(UPDATE, &layer[l], job->sizes[l - 1] + 1, job->sizes[l]);
    barrier();
}

// Los pesos entre su orden (job->weights) y el de la gráfica, por el camino de la CPU.
static bool move_weights(Job* job, const Place* at, Memory* state, float* to) {
    const float* from = job->weights;
    bool up = to == NULL;
    for (uint32_t l = 1; l <= job->layers; l++) {
        uint32_t in = job->sizes[l - 1] + 1, out = job->sizes[l], row = wide(in) * 4;
        uint32_t fit = STAGING / 4 / row;       // filas de cada vez; una siempre cabe (MAX_SIZE)
        for (uint32_t n = 0; n < out; n += fit) {
            uint32_t rows = out - n < fit ? out - n : fit;
            VkDeviceSize where = ((VkDeviceSize)at[l].w * 4 + (VkDeviceSize)n * row) * 4, size = (VkDeviceSize)rows * row * 4;
            float* s = staging.data;
            if (!up && !copy(state, where, size, false)) return false;
            for (uint32_t r = 0; r < rows; r++) {
                if (up) {
                    memset(s + (size_t)r * row, 0, row * sizeof(float));
                    memcpy(s + (size_t)r * row, from, in * sizeof(float));
                    from += in;
                } else {
                    memcpy(to, s + (size_t)r * row, in * sizeof(float));
                    to += in;
                }
            }
            if (up && !copy(state, where, size, true)) return false;
        }
        if (!up) continue;
        // Los mismos, por entradas.
        const float* w = from - (size_t)in * out;
        uint32_t column = wide(out) * 4;
        fit = STAGING / 4 / column;
        for (uint32_t k = 0; k + 1 < in; k += fit) {
            uint32_t rows = in - 1 - k < fit ? in - 1 - k : fit;
            float* s = staging.data;
            memset(s, 0, (size_t)rows * column * sizeof(float));
            for (uint32_t r = 0; r < rows; r++) for (uint32_t n = 0; n < out; n++) s[(size_t)r * column + n] = w[(size_t)n * in + k + r + 1];
            if (!copy(state, ((VkDeviceSize)at[l].wt * 4 + (VkDeviceSize)k * column) * 4, (VkDeviceSize)rows * column * 4, true)) return false;
        }
    }
    return true;
}

static bool learn(Job* job, const Place* at, Memory* m, uint32_t max_steps) {
    uint32_t* orders = m[ORDER].data;
    float* losses = m[LOSSES].data;
    uint32_t epoch = 0, sample = 0, steps = 1, batch = job->batch;
    uint64_t t = 0;
    double squares = 0;     // de la vuelta que está a medias
    while (epoch < job->epochs) {
        if (job_stopped(job)) return true;
        double start = now();
        uint32_t ended = 0, n = 0;     // vueltas que acaban en esta tanda, y lotes
        memset(losses, 0, (size_t)steps * batch * sizeof(float));
        if (!begin()) return false;
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &set, 0, NULL);
        for (; n < steps && epoch + ended < job->epochs; n++) {
            if (sample == 0) job_shuffle(job);
            uint32_t count = job->samples - sample < batch ? job->samples - sample : batch;
            memcpy(orders + (size_t)n * batch, job->order + sample, count * sizeof *orders);
            // El error de cada ejemplo se suma en el sitio de su vuelta (`ended`).
            record_step(job, at, count, n * batch, ended * batch, ++t);
            sample += count;
            if (sample == job->samples) { ended++; sample = 0; }
        }
        if (!finish()) return false;
        for (uint32_t e = 0; e <= ended && e < n; e++) {
            for (uint32_t b = 0; b < batch; b++) squares += losses[(size_t)e * batch + b];
            if (e == ended) break;      // la que sigue a medias
            if (!job_epoch(job, squares)) return true;
            squares = 0;
        }
        epoch += ended;
        double ms = (now() - start) * 1000;
        double fit = steps * TARGET_MS / (ms > 0.1 ? ms : 0.1);
        steps = fit > steps * 4.0 ? steps * 4 : fit < 1 ? 1 : (uint32_t)fit;
        if (steps > max_steps) steps = max_steps;
    }
    return true;
}

static GpuResult train(Job* job) {
    if ((double)job->weight_count * job->batch > MAX_WORK) {
        snprintf(job->error, sizeof job->error, "the batch is too big for a network of this size on the graphics card: use a smaller one");
        return GPU_NONE;
    }
    Place at[MAX_LAYERS + 1] = { 0 };
    uint64_t state = 0;
    uint32_t max_steps = MAX_ORDER / job->batch;
    if (max_steps < 1) max_steps = 1;
    if (max_steps > MAX_STEPS) max_steps = MAX_STEPS;
    Memory m[BUFFERS] = { 0 };
    size_t inputs = (size_t)job->samples * job->sizes[0] * 4, targets = (size_t)job->samples * job->sizes[job->layers] * 4, chunk = (size_t)max_steps * job->batch * 4;
    GpuResult result = GPU_NONE;
    if (!places(job, at, &state) || !memory_new(&m[STATE], state, false) || !memory_new(&m[INPUTS], inputs, false) || !memory_new(&m[TARGETS], targets, false) ||
        !memory_new(&m[ORDER], chunk, true) || !memory_new(&m[LOSSES], chunk, true) || !memory_new(&m[CODES], job->code_count * 4, false)) {
        snprintf(job->error, sizeof job->error, "the network and its samples do not fit in the graphics card");
        goto out;
    }
    VkDescriptorBufferInfo infos[BUFFERS];
    VkWriteDescriptorSet writes[BUFFERS];
    for (uint32_t i = 0; i < BUFFERS; i++) {
        infos[i] = (VkDescriptorBufferInfo){ m[i].buffer, 0, VK_WHOLE_SIZE };
        writes[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i] };
    }
    vkUpdateDescriptorSets(device, BUFFERS, writes, 0, NULL);
    snprintf(job->used, sizeof job->used, "gpu: %s", name);
    // Lo aprendido se guarda aparte: si falla a medias, la red sigue como estaba.
    float* learned = malloc(job->weight_count * sizeof(float));
    bool ok = learned && begin();
    if (ok) {
        vkCmdFillBuffer(commands, m[STATE].buffer, 0, VK_WHOLE_SIZE, 0);
        ok = finish() && upload(&m[INPUTS], job->inputs, inputs) && upload(&m[TARGETS], job->targets, targets) &&
            upload(&m[CODES], job->codes, job->code_count * 4) && move_weights(job, at, &m[STATE], NULL) &&
            learn(job, at, m, max_steps) && move_weights(job, at, &m[STATE], learned);
    }
    if (ok) {
        memcpy(job->weights, learned, job->weight_count * sizeof(float));
        result = GPU_DONE;
    } else {
        // Tras un fallo no se sabe cómo quedó: no se vuelve a usar en este programa,
        // ni se libera lo que quizá siga usando.
        snprintf(job->error, sizeof job->error, "the graphics card stopped answering");
        no("the graphics card stopped answering");
        ready = false;
        free(learned);
        return GPU_FAILED;
    }
    free(learned);
out:
    for (int i = 0; i < BUFFERS; i++) memory_free(&m[i]);
    return result;
}

GpuResult gpu_train(Job* job) {
    pthread_mutex_lock(&lock);
    GpuResult result = GPU_NONE;
    if (!open_once()) snprintf(job->error, sizeof job->error, "%s", reason);
    else result = train(job);
    pthread_mutex_unlock(&lock);
    return result;
}
