// Included only in a private profiling build of SDL_gpu_vulkan.c on Windows.
#include <windows.h>

typedef struct CKTraceSample {
    Uint64 ticks;
    Uint64 cycles;
    Uint64 reasons;
    DWORD switches;
    DWORD cpu;
} CKTraceSample;

typedef struct CKTraceRecord {
    CKTraceSample begin, acquire, ready, acquired, submit, submitted, presented;
    Uint64 gpu[2];
    unsigned id, prior;
    int pending;
    int signaled;
    int present;
} CKTraceRecord;

typedef struct CKTrace {
    DWORD thread;
    HANDLE profiling;
    CKTraceRecord *records;
    unsigned count;
    unsigned capacity;
    Uint64 calibration[2];
    Uint64 deviation;
    float period;
    char *path;
} CKTrace;

static void CKTraceMark(VulkanRenderer *renderer, CKTraceSample *sample)
{
    PERFORMANCE_DATA data;
    data.Size = sizeof(data);
    data.Version = PERFORMANCE_DATA_VERSION;
    if (ReadThreadProfilingData(renderer->trace->profiling, READ_THREAD_PROFILING_FLAG_DISPATCHING, &data) == ERROR_SUCCESS) {
        sample->switches = data.ContextSwitchCount;
        sample->reasons = data.WaitReasonBitMap;
        sample->cycles = data.CycleTime;
    }
    sample->cpu = GetCurrentProcessorNumber();
    sample->ticks = SDL_GetPerformanceCounter();
}

static bool CKTraceCalibrate(VulkanRenderer *renderer, Uint64 *pair, Uint64 *deviation)
{
    VkCalibratedTimestampInfoEXT domains[2] = {
        { VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, NULL, VK_TIME_DOMAIN_DEVICE_EXT },
        { VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, NULL, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT }
    };
    return renderer->vkGetCalibratedTimestampsEXT &&
           renderer->vkGetCalibratedTimestampsEXT(renderer->logicalDevice, 2, domains, pair, deviation) == VK_SUCCESS;
}

static void CKTraceInit(VulkanRenderer *renderer)
{
    const char *path = SDL_getenv("CKRE_VK_TRACE");
    if (!path || !*path)
        return;

    // The decoder works with unwrapped 64-bit device timestamps.
    Uint32 count = 0;
    renderer->vkGetPhysicalDeviceQueueFamilyProperties(renderer->physicalDevice, &count, NULL);
    VkQueueFamilyProperties *queues = SDL_calloc(count, sizeof(*queues));
    if (!queues)
        return;
    renderer->vkGetPhysicalDeviceQueueFamilyProperties(renderer->physicalDevice, &count, queues);
    bool valid = renderer->queueFamilyIndex < count && queues[renderer->queueFamilyIndex].timestampValidBits == 64;
    SDL_free(queues);
    if (!valid) {
        SDL_LogError(SDL_LOG_CATEGORY_GPU, "Trace requires 64-bit queue timestamps");
        return;
    }

    CKTrace *trace = SDL_calloc(1, sizeof(*trace));
    if (!trace)
        return;
    trace->capacity = 131072;
    trace->records = SDL_calloc(trace->capacity, sizeof(*trace->records));
    if (!trace->records || !CKTraceCalibrate(renderer, trace->calibration, &trace->deviation) ||
        EnableThreadProfiling(GetCurrentThread(), 1, 0, &trace->profiling) != ERROR_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_GPU, "GPU or thread timing unavailable");
        SDL_free(trace->records);
        SDL_free(trace);
        return;
    }
    trace->path = SDL_strdup(path);
    trace->thread = GetCurrentThreadId();
    trace->period = renderer->physicalDeviceProperties.properties.limits.timestampPeriod;
    renderer->trace = trace;
}

static void CKTraceBegin(VulkanRenderer *renderer, VulkanCommandBuffer *cmd)
{
    CKTrace *trace = renderer->trace;
    cmd->record = NULL;
    if (!trace || trace->thread != GetCurrentThreadId() || trace->count == trace->capacity)
        return;
    if (!cmd->timestamps) {
        VkQueryPoolCreateInfo info = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 2;
        if (renderer->vkCreateQueryPool(renderer->logicalDevice, &info, NULL, &cmd->timestamps) != VK_SUCCESS)
            return;
    }
    cmd->record = &trace->records[trace->count++];
    cmd->record->id = trace->count;
    cmd->record->signaled = -1;
    CKTraceMark(renderer, &cmd->record->begin);
    renderer->vkCmdResetQueryPool(cmd->commandBuffer, cmd->timestamps, 0, 2);
    renderer->vkCmdWriteTimestamp(cmd->commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, cmd->timestamps, 0);
}

static void CKTraceCollect(VulkanRenderer *renderer, VulkanCommandBuffer *cmd)
{
    // SDL calls this only after the submission fence signals. Never wait for a query.
    if (cmd->record && renderer->vkGetQueryPoolResults(renderer->logicalDevice, cmd->timestamps, 0, 2,
            sizeof(cmd->record->gpu), cmd->record->gpu, sizeof(Uint64), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        cmd->record->gpu[0] = cmd->record->gpu[1] = 0;
}

static void CKTraceFinish(VulkanRenderer *renderer)
{
    CKTrace *trace = renderer->trace;
    if (!trace)
        return;
    Uint64 pair[2] = {0}, deviation = 0;
    CKTraceCalibrate(renderer, pair, &deviation);
    DisableThreadProfiling(trace->profiling);
    SDL_IOStream *out = trace->path ? SDL_IOFromFile(trace->path, "wb") : NULL;
    SDL_free(trace->path);
    if (out) {
        SDL_IOprintf(out, "frequency,period,thread,gpu0,qpc0,error0,gpu1,qpc1,error1\n"
                          "%llu,%.9f,%lu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                     SDL_GetPerformanceFrequency(), trace->period, trace->thread,
                     trace->calibration[0], trace->calibration[1], trace->deviation, pair[0], pair[1], deviation);
        const char *names[] = { "begin", "acquire", "ready", "acquired", "submit", "submitted", "presented" };
        for (unsigned j = 0; j < SDL_arraysize(names); ++j)
            SDL_IOprintf(out, "%s,%s_cycles,%s_reasons,%s_switches,%s_cpu,", names[j], names[j], names[j], names[j], names[j]);
        SDL_IOprintf(out, "gpuBegin,gpuEnd,pending,signaled,present,id,prior\n");
        for (unsigned i = 0; i < trace->count; ++i) {
            const CKTraceRecord *r = &trace->records[i];
            const CKTraceSample *samples[] = { &r->begin, &r->acquire, &r->ready, &r->acquired, &r->submit, &r->submitted, &r->presented };
            char line[1024];
            int offset = 0;
            for (unsigned j = 0; j < SDL_arraysize(samples); ++j) {
                const CKTraceSample *s = samples[j];
                offset += SDL_snprintf(line + offset, sizeof(line) - offset, "%llu,%llu,%llu,%lu,%lu,",
                                       s->ticks, s->cycles, s->reasons, s->switches, s->cpu);
            }
            offset += SDL_snprintf(line + offset, sizeof(line) - offset, "%llu,%llu,%d,%d,%d,%u,%u\n",
                                   r->gpu[0], r->gpu[1], r->pending, r->signaled, r->present, r->id, r->prior);
            SDL_WriteIO(out, line, offset);
        }
        SDL_CloseIO(out);
    }
    SDL_free(trace->records);
    SDL_free(trace);
    renderer->trace = NULL;
}
