#include "CKRenderProfile.h"
#include "CKSdlGpuRasterizerContext.h"

SDL_GPUVertexElementFormat CKSdlGpuVertexFormat(const CKVertexElementDesc &e)
{
    if (e.Count < 1 || e.Count > 4)
        return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
    if (e.Type == CKRST_ATTRIBTYPE_FLOAT)
        return SDL_GPUVertexElementFormat(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT + e.Count - 1);
    if (e.Count != 2 && e.Count != 4)
        return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
    int base = 0;
    switch (e.Type) {
    case CKRST_ATTRIBTYPE_INT8:
        base = e.Normalized ? SDL_GPU_VERTEXELEMENTFORMAT_BYTE2_NORM : SDL_GPU_VERTEXELEMENTFORMAT_BYTE2;
        break;
    case CKRST_ATTRIBTYPE_UINT8:
        base = e.Normalized ? SDL_GPU_VERTEXELEMENTFORMAT_UBYTE2_NORM : SDL_GPU_VERTEXELEMENTFORMAT_UBYTE2;
        break;
    case CKRST_ATTRIBTYPE_INT16:
        base = e.Normalized ? SDL_GPU_VERTEXELEMENTFORMAT_SHORT2_NORM : SDL_GPU_VERTEXELEMENTFORMAT_SHORT2;
        break;
    case CKRST_ATTRIBTYPE_UINT16:
        base =
            e.Normalized ? SDL_GPU_VERTEXELEMENTFORMAT_USHORT2_NORM : SDL_GPU_VERTEXELEMENTFORMAT_USHORT2;
        break;
    case CKRST_ATTRIBTYPE_HALF:
        base = SDL_GPU_VERTEXELEMENTFORMAT_HALF2;
        break;
    default:
        return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
    }
    return SDL_GPUVertexElementFormat(base + (e.Count == 4 ? 1 : 0));
}

static SDL_GPUBlendFactor BlendFactor(unsigned factor, bool alpha)
{
    switch (factor) {
    case VXBLEND_ZERO:
        return SDL_GPU_BLENDFACTOR_ZERO;
    case VXBLEND_ONE:
        return SDL_GPU_BLENDFACTOR_ONE;
    case VXBLEND_SRCCOLOR:
        return alpha ? SDL_GPU_BLENDFACTOR_SRC_ALPHA : SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case VXBLEND_INVSRCCOLOR:
        return alpha ? SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA : SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case VXBLEND_SRCALPHA:
        return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case VXBLEND_INVSRCALPHA:
        return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case VXBLEND_DESTALPHA:
        return SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case VXBLEND_INVDESTALPHA:
        return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case VXBLEND_DESTCOLOR:
        return alpha ? SDL_GPU_BLENDFACTOR_DST_ALPHA : SDL_GPU_BLENDFACTOR_DST_COLOR;
    case VXBLEND_INVDESTCOLOR:
        return alpha ? SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA : SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case VXBLEND_SRCALPHASAT:
        return alpha ? SDL_GPU_BLENDFACTOR_ONE : SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    default:
        return SDL_GPU_BLENDFACTOR_ONE;
    }
}

static void AddVertexStream(const CKSdlGpuProgram &program, const CKSdlGpuLayout *layout, unsigned slot,
                            SDL_GPUVertexAttribute (&locations)[16], SDL_GPUVertexInputState &input,
                            SDL_GPUVertexBufferDescription *streams)
{
    if (!layout)
        return;
    streams[input.num_vertex_buffers++] = {slot, layout->Stride, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    for (const CKVertexElementDesc &element : layout->Elements) {
        const int location = program.AttributeLocations[element.Attrib];
        if (location < 0)
            continue;
        locations[location] = {unsigned(location), slot, CKSdlGpuVertexFormat(element), element.Offset};
    }
}

static SDL_GPUStencilOpState StencilState(unsigned function, unsigned fail, unsigned depthFail,
                                          unsigned pass)
{
    SDL_GPUStencilOpState state = {};
    state.compare_op = SDL_GPUCompareOp(function ? function : VXCMP_ALWAYS);
    state.fail_op = SDL_GPUStencilOp(fail ? fail : VXSTENCILOP_KEEP);
    state.depth_fail_op = SDL_GPUStencilOp(depthFail ? depthFail : VXSTENCILOP_KEEP);
    state.pass_op = SDL_GPUStencilOp(pass ? pass : VXSTENCILOP_KEEP);
    return state;
}

namespace {
// Count queued, running and finished-but-uncollected PSOs. Idle prewarming
// leaves half the budget available for the current run's draws.
const uint64_t kPipelineJobLimit = 128;
const uint64_t kPipelinePrewarmLimit = kPipelineJobLimit / 2;

// Everything SDL needs to create a pipeline. It owns its shaders and arrays,
// so it stays valid after the draw that described it.
struct CKSdlGpuPipelineDesc {
    std::shared_ptr<CKSdlGpuShader> Vertex, Fragment;
    SDL_GPUVertexAttribute Attributes[16] = {};
    SDL_GPUVertexBufferDescription Streams[3] = {};
    SDL_GPUColorTargetDescription Target = {};
    // Pointer members stay null; CreateInfo() points them into this value.
    SDL_GPUGraphicsPipelineCreateInfo Info = {};

    SDL_GPUGraphicsPipelineCreateInfo CreateInfo() const
    {
        SDL_GPUGraphicsPipelineCreateInfo info = Info;
        info.vertex_shader = Vertex->Shader.get();
        info.fragment_shader = Fragment->Shader.get();
        if (info.vertex_input_state.num_vertex_attributes)
            info.vertex_input_state.vertex_attributes = Attributes;
        if (info.vertex_input_state.num_vertex_buffers)
            info.vertex_input_state.vertex_buffer_descriptions = Streams;
        info.target_info.color_target_descriptions = &Target;
        return info;
    }
};

// Creates a program's pipeline on the worker: a specialized program's, or a
// precompiled one's the manifest prewarms. The program may be destroyed
// meanwhile; an unused result is released with the job.
class CKSdlGpuPipelineJob : public CKSdlGpuJob {
public:
    CKSdlGpuPipelineJob(SDL_GPUDevice *device, std::weak_ptr<CKSdlGpuProgram> program,
                        const CKSdlGpuPipelineKey &key, CKSdlGpuFFJitStats &stats)
        : Device(device), Program(std::move(program)), Key(key), Stats(stats)
    {}

    ~CKSdlGpuPipelineJob() override
    {
        if (Result)
            SDL_ReleaseGPUGraphicsPipeline(Device, Result);
    }

    void Run() override
    {
        // A shader the worker could not create has no pipelines.
        if (!Desc.Vertex->Shader || !Desc.Fragment->Shader)
            return;
        const SDL_GPUGraphicsPipelineCreateInfo info = Desc.CreateInfo();
        const Uint64 start = SDL_GetTicksNS();
        Result = SDL_CreateGPUGraphicsPipeline(Device, &info);
        ElapsedNs = SDL_GetTicksNS() - start;
        // Not fatal: the program draws with its fallback, or creates the
        // pipeline itself when a draw needs it.
        if (!Result)
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "FF background pipeline failed: %s", SDL_GetError());
    }

    void Complete() override
    {
        ++Stats.PipelineCompleted;
        if (!Result)
            ++Stats.PipelineBuildFailed;
        Stats.PipelineNs += ElapsedNs;
        Stats.PipelineMaxNs = std::max(Stats.PipelineMaxNs, ElapsedNs);
        const std::shared_ptr<CKSdlGpuProgram> program = Program.lock();
        if (!program)
            return;
        CKSdlGpuPipelineEntry *found = program->Pipelines.FindPtr(Key);
        // Do not recreate a removed entry or attach a late result to a newer
        // request for the same key. Pending entries normally cannot be evicted.
        if (!found || found->Job != this)
            return;
        found->Job = nullptr;
        program->IdlePipelines.Remove(Key);
        // A draw that could not wait for the job created the pipeline itself.
        CKSdlGpuPipelineEntry &entry = *found;
        if (entry.Pipeline)
            return;
        entry.Failed = !Result;
        if (!Result)
            return;
        entry.Pipeline = CKSdlGpuOwn(Device, Result, SDL_ReleaseGPUGraphicsPipeline);
        Result = nullptr;
    }

    CKSdlGpuPipelineDesc Desc;

private:
    SDL_GPUDevice *Device;
    std::weak_ptr<CKSdlGpuProgram> Program;
    CKSdlGpuPipelineKey Key;
    SDL_GPUGraphicsPipeline *Result = nullptr;
    CKSdlGpuFFJitStats &Stats;
    uint64_t ElapsedNs = 0;
};
}

static CKSdlGpuPipelineKey PipelineKey(const CKSdlGpuDraw &draw, SDL_GPUTextureFormat color,
                                       SDL_GPUTextureFormat depth, SDL_GPUSampleCount samples)
{
    const auto &state = draw.State.State;
    // SDL takes 8-bit stencil masks.
    const CKDWORD keyValues[11] = {draw.LayoutHandle,
                                   draw.Layout1Handle,
                                   unsigned(color),
                                   unsigned(depth),
                                   unsigned(samples),
                                   state.Lo,
                                   state.Mid,
                                   state.Hi,
                                   draw.State.StencilReadMask & 0xffu,
                                   draw.State.StencilWriteMask & 0xffu,
                                   draw.State.DepthClipEnabled ? 1u : 0u};
    CKSdlGpuPipelineKey key;
    std::memcpy(key.Values, keyValues, sizeof(keyValues));
    return key;
}

static void DescribePipeline(const CKSdlGpuProgram &program, const CKSdlGpuDraw &draw,
                             SDL_GPUTextureFormat color, SDL_GPUTextureFormat depth,
                             SDL_GPUSampleCount samples, CKSdlGpuPipelineDesc &desc)
{
    const auto &state = draw.State.State;
    SDL_GPUGraphicsPipelineCreateInfo &info = desc.Info;
    desc.Vertex = program.Vertex;
    desc.Fragment = program.Fragment;
    const auto &inputs = program.Interface.VertexInputs;
    if (inputs.Size() != 0) {
        const unsigned defaultSlot = draw.Layout1 ? 2 : 1;
        SDL_GPUVertexAttribute locations[16] = {};
        for (int i = 0; i < inputs.Size(); ++i) {
            const CKFFVertexInput &input = inputs[i];
            locations[input.Location] = {input.Location, defaultSlot,
                                         input.Integer ? SDL_GPU_VERTEXELEMENTFORMAT_UINT4
                                                       : SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4,
                                         input.Location * 16};
        }
        auto &vertexInput = info.vertex_input_state;
        AddVertexStream(program, draw.Layout, 0, locations, vertexInput, desc.Streams);
        AddVertexStream(program, draw.Layout1, 1, locations, vertexInput, desc.Streams);
        desc.Streams[vertexInput.num_vertex_buffers++] = {defaultSlot, 256,
                                                          SDL_GPU_VERTEXINPUTRATE_INSTANCE, 0};
        // Program validation keeps input locations distinct and below 16.
        for (int i = 0; i < inputs.Size(); ++i)
            desc.Attributes[vertexInput.num_vertex_attributes++] = locations[inputs[i].Location];
        // Metal rejects a stream no attribute reads, such as the defaults
        // when the layouts supply every input.
        unsigned read = 0, streams = 0;
        for (unsigned i = 0; i < vertexInput.num_vertex_attributes; ++i)
            read |= 1u << desc.Attributes[i].buffer_slot;
        for (unsigned i = 0; i < vertexInput.num_vertex_buffers; ++i)
            if (read & (1u << desc.Streams[i].slot))
                desc.Streams[streams++] = desc.Streams[i];
        vertexInput.num_vertex_buffers = streams;
    }
    switch ((state.Mid >> 6) & 7) {
    case VX_POINTLIST:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_POINTLIST;
        break;
    case VX_LINELIST:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_LINELIST;
        break;
    case VX_LINESTRIP:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_LINESTRIP;
        break;
    case VX_TRIANGLESTRIP:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
        break;
    default:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        break;
    }
    const unsigned fill = (state.Lo >> 12) & 3, cull = (state.Lo >> 10) & 3;
    if (fill == 2)
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_POINTLIST;
    info.rasterizer_state.fill_mode = fill == 1 ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode =
        cull == 1 ? SDL_GPU_CULLMODE_FRONT : (cull == 2 ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_NONE);
    info.rasterizer_state.front_face = state.Hi & CKRST_STATE_FRONT_CCW
                                           ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE
                                           : SDL_GPU_FRONTFACE_CLOCKWISE;
    info.rasterizer_state.enable_depth_clip = draw.State.DepthClipEnabled != FALSE;
    info.multisample_state.sample_count = samples;
    info.multisample_state.enable_alpha_to_coverage = (state.Lo & CKRST_STATE_ALPHA_COVERAGE) != 0;
    auto &ds = info.depth_stencil_state;
    ds.enable_depth_test =
        depth != SDL_GPU_TEXTUREFORMAT_INVALID && (state.Lo & CKRST_STATE_DEPTH_TEST) != 0;
    ds.enable_depth_write =
        depth != SDL_GPU_TEXTUREFORMAT_INVALID && (state.Lo & CKRST_STATE_DEPTH_WRITE) != 0;
    ds.compare_op = SDL_GPUCompareOp(std::max(1u, (state.Lo >> 6) & 15));
    ds.enable_stencil_test =
        depth != SDL_GPU_TEXTUREFORMAT_INVALID && (state.Mid & CKRST_STENCIL_ENABLE) != 0;
    ds.compare_mask = Uint8(draw.State.StencilReadMask);
    ds.write_mask = Uint8(draw.State.StencilWriteMask);
    ds.front_stencil_state = StencilState((state.Mid >> 10) & 15, (state.Mid >> 14) & 15,
                                          (state.Mid >> 18) & 15, (state.Mid >> 22) & 15);
    ds.back_stencil_state = state.Hi & 0xffff ? StencilState(state.Hi & 15, (state.Hi >> 4) & 15,
                                                             (state.Hi >> 8) & 15, (state.Hi >> 12) & 15)
                                              : ds.front_stencil_state;
    SDL_GPUColorTargetDescription &target = desc.Target;
    target.format = color;
    auto &blend = target.blend_state;
    blend.enable_color_write_mask = true;
    blend.color_write_mask = state.Lo & 15;
    const unsigned src = (state.Lo >> 16) & 15, dst = (state.Lo >> 20) & 15;
    const unsigned srcA = (state.Lo >> 24) & 15, dstA = (state.Lo >> 28) & 15;
    blend.enable_blend = src != 0;
    blend.src_color_blendfactor = BlendFactor(src, false);
    blend.dst_color_blendfactor = BlendFactor(dst, false);
    blend.src_alpha_blendfactor = BlendFactor(srcA ? srcA : src, true);
    blend.dst_alpha_blendfactor = BlendFactor(srcA ? dstA : dst, true);
    const unsigned eq = state.Mid & 7, eqA = (state.Mid >> 3) & 7;
    blend.color_blend_op = SDL_GPUBlendOp(eq ? eq : 1);
    blend.alpha_blend_op = SDL_GPUBlendOp(eqA ? eqA : (eq ? eq : 1));
    info.target_info.num_color_targets = 1;
    info.target_info.has_depth_stencil_target = depth != SDL_GPU_TEXTUREFORMAT_INVALID;
    info.target_info.depth_stencil_format = depth;
}

SDL_GPUGraphicsPipeline *CKSdlGpuRasterizerContext::Pipeline(const CKSdlGpuDraw &draw,
                                                             SDL_GPUTextureFormat color,
                                                             SDL_GPUTextureFormat depth,
                                                             SDL_GPUSampleCount samples,
                                                             const CKSdlGpuProgram **owner)
{
    ++PipelineClock;
    const CKSdlGpuPipelineKey key = PipelineKey(draw, color, depth, samples);
    CKSdlGpuProgram *program = draw.Program;
    if (program->Fallback) {
        ++m_FFJitStats.PipelineSelections;
        // Never create a specialized pipeline while drawing: queue it when
        // budget allows, deduplicate pending work, and use the fallback until
        // the worker's result is collected.
        CKSdlGpuPipelineEntry *found = program->Pipelines.FindPtr(key);
        if (found)
            found->LastUse = PipelineClock;
        if (found && found->Pipeline) {
            ++m_FFJitStats.PipelineReady;
            if (program->VertexJit == CKSdlGpuProgram::POSITIONT_VERTEX)
                ++m_FFJitStats.PositionTReady;
            if (program->VertexJit == CKSdlGpuProgram::UNLIT_VERTEX)
                ++m_FFJitStats.UnlitReady;
            if (program->VertexJit == CKSdlGpuProgram::LIT_VERTEX)
                ++m_FFJitStats.LitReady;
            if (draw.Tween)
                ++m_FFJitStats.TweenReady;
            if (draw.MatrixBlend)
                ++m_FFJitStats.MatrixBlendReady;
            if (draw.DepthPad)
                ++m_FFJitStats.DepthPadReady;
            if (program->UserClip)
                ++m_FFJitStats.ClipReady;
            if (owner)
                *owner = program;
            return UsePipeline(*found);
        }
        if (!found) {
            QueuePipeline(draw, color, depth, samples, CKSDLGPU_JOB_NORMAL);
        } else {
            // A draw now waits for a pipeline queued at idle priority.
            CKSdlGpuJob **idle = program->IdlePipelines.FindPtr(key);
            if (idle) {
                Worker.Promote(*idle);
                program->IdlePipelines.Remove(key);
            }
        }
        // Job pointers are owned by the context thread; reading the shader
        // result here while Run() publishes it would race with the worker.
        found = program->Pipelines.FindPtr(key);
        if (!found)
            ++m_FFJitStats.PipelineDeferred;
        else if (program->Fragment->Job || program->Vertex->Job)
            ++m_FFJitStats.ShaderPending;
        else if (found->Failed)
            ++m_FFJitStats.PipelineFailed;
        else
            ++m_FFJitStats.PipelinePending;
        program = program->Fallback.get();
    }
    CKSdlGpuPipelineEntry *found = program->Pipelines.FindPtr(key);
    if (!found || !found->Pipeline) {
        const uint64_t start = SDL_GetTicksNS();
        found = CreatePipeline(*program, key, draw, color, depth, samples);
        const uint64_t elapsed = SDL_GetTicksNS() - start;
        ++m_FFJitStats.SynchronousRequests;
        m_FFJitStats.SynchronousNs += elapsed;
        m_FFJitStats.SynchronousMaxNs = std::max(m_FFJitStats.SynchronousMaxNs, elapsed);
        if (!found)
            return nullptr;
    }
    found->Drawn = true;
    if (owner)
        *owner = program;
    return UsePipeline(*found);
}

SDL_GPUGraphicsPipeline *CKSdlGpuRasterizerContext::UsePipeline(CKSdlGpuPipelineEntry &entry)
{
    entry.LastUse = PipelineClock;
    // Cache eviction can happen later in this same pass. Retain each selected
    // PSO once per command submission, independently of its program and slot.
    if (entry.RetainedSubmitId != LastSubmitId + 1) {
        PendingPipelines.PushBack(entry.Pipeline);
        entry.RetainedSubmitId = LastSubmitId + 1;
    }
    return entry.Pipeline.get();
}

CKSdlGpuPipelineEntry *CKSdlGpuRasterizerContext::ReservePipeline(CKSdlGpuProgram &program,
                                                                  const CKSdlGpuPipelineKey &key)
{
    if (CKSdlGpuPipelineEntry *found = program.Pipelines.FindPtr(key))
        return found;
    int slot = -1, victim = -1;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < PipelineSlots.Size(); ++i) {
        const auto owner = PipelineSlots[i].Program.lock();
        CKSdlGpuPipelineEntry *entry = owner ? owner->Pipelines.FindPtr(PipelineSlots[i].Key) : nullptr;
        if (!entry) {
            slot = i;
            break;
        }
        if (!entry->Job && (victim < 0 || entry->LastUse < oldest)) {
            victim = i;
            oldest = entry->LastUse;
        }
    }
    if (slot < 0 && PipelineSlots.Size() < PipelineCacheLimit) {
        slot = PipelineSlots.Size();
        PipelineSlots.PushBack(PipelineSlot());
    }
    if (slot < 0) {
        if (victim < 0)
            return nullptr;
        slot = victim;
        const auto owner = PipelineSlots[slot].Program.lock();
        // XSHashTable removal only marks a tombstone; explicitly release the
        // value so a dead bucket cannot keep an evicted GPU object alive.
        *owner->Pipelines.FindPtr(PipelineSlots[slot].Key) = CKSdlGpuPipelineEntry();
        owner->Pipelines.Remove(PipelineSlots[slot].Key);
        ++m_FFJitStats.PipelineEvictions;
    }
    PipelineSlots[slot].Program = program.weak_from_this();
    PipelineSlots[slot].Key = key;
    // Grow by the live count, not tombstone occupancy after repeated eviction.
    program.Pipelines.InsertUnique(key, CKSdlGpuPipelineEntry());
    return program.Pipelines.FindPtr(key);
}

bool CKSdlGpuRasterizerContext::SetPipelineCacheLimitForTests(int limit)
{
    static_assert(DefaultPipelineCacheLimit > kPipelineJobLimit,
                  "pending jobs must leave room for synchronous PSOs");
    if (limit <= static_cast<int>(kPipelineJobLimit) || limit > DefaultPipelineCacheLimit ||
        PipelineSlots.Size() > limit)
        return false;
    PipelineCacheLimit = limit;
    return true;
}

CKSdlGpuRasterizerContext::PipelineCacheCounts CKSdlGpuRasterizerContext::CountPipelineCacheForTests() const
{
    PipelineCacheCounts counts;
    counts.Slots = PipelineSlots.Size();
    for (const auto &slot : PipelineSlots) {
        const auto owner = slot.Program.lock();
        const CKSdlGpuPipelineEntry *entry = owner ? owner->Pipelines.FindPtr(slot.Key) : nullptr;
        if (!entry)
            continue;
        ++counts.Entries;
        if (entry->Pipeline)
            ++counts.Ready;
        if (entry->Job)
            ++counts.Pending;
        if (entry->Failed)
            ++counts.Failed;
    }
    return counts;
}

CKSdlGpuPipelineEntry *CKSdlGpuRasterizerContext::CreatePipeline(
    CKSdlGpuProgram &program, const CKSdlGpuPipelineKey &key, const CKSdlGpuDraw &draw,
    SDL_GPUTextureFormat color, SDL_GPUTextureFormat depth, SDL_GPUSampleCount samples)
{
    if (!ClaimShaders(program))
        return nullptr;
    // The job of a pipeline the manifest prewarms waits only for the shaders.
    if (CKSdlGpuJob **idle = program.IdlePipelines.FindPtr(key)) {
        if (CKSdlGpuJob *job = Worker.Claim(*idle)) {
            job->Complete();
            delete job;
        }
        CKSdlGpuPipelineEntry *found = program.Pipelines.FindPtr(key);
        if (found && found->Pipeline)
            return found;
    }
    CKSdlGpuPipelineDesc desc;
    DescribePipeline(program, draw, color, depth, samples, desc);
    const SDL_GPUGraphicsPipelineCreateInfo info = desc.CreateInfo();
    auto pipeline =
        CKSdlGpuOwn(Device, SDL_CreateGPUGraphicsPipeline(Device, &info), SDL_ReleaseGPUGraphicsPipeline);
    if (!pipeline) {
        unsigned dimensions[3] = {};
        for (const CKFFSamplerBinding &sampler : program.Interface.Samplers)
            ++dimensions[sampler.Dimension];
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "FF pipeline details: fragment_bytes=%u compare_samplers=%u dimensions=%u/%u/%u",
                     program.Fragment->Desc.CodeSize, program.CompareSamplerCount,
                     dimensions[CKFF_TEXTURE_2D], dimensions[CKFF_TEXTURE_CUBE],
                     dimensions[CKFF_TEXTURE_3D]);
        Fail("CreateGPUGraphicsPipeline");
        return nullptr;
    }
    CKSdlGpuPipelineEntry *entry = ReservePipeline(program, key);
    if (!entry) {
        Fail("ReservePipeline");
        return nullptr;
    }
    entry->Pipeline = pipeline;
    entry->Failed = false;
    return entry;
}

bool CKSdlGpuRasterizerContext::QueuePipeline(const CKSdlGpuDraw &draw, SDL_GPUTextureFormat color,
                                              SDL_GPUTextureFormat depth, SDL_GPUSampleCount samples,
                                              CKSdlGpuJobPriority priority)
{
    const CKSdlGpuPipelineKey key = PipelineKey(draw, color, depth, samples);
    CKSdlGpuProgram &program = *draw.Program;
    if (program.Pipelines.FindPtr(key))
        return true;
    const uint64_t pending = m_FFJitStats.PipelineQueued - m_FFJitStats.PipelineCompleted;
    const uint64_t limit = priority == CKSDLGPU_JOB_IDLE ? kPipelinePrewarmLimit : kPipelineJobLimit;
    if (pending >= limit) {
        ++m_FFJitStats.PipelineQueueDeferred;
        if (priority == CKSDLGPU_JOB_IDLE)
            ++m_FFJitStats.PipelinePrewarmDeferred;
        // No placeholder: a later draw must be able to queue this PSO again.
        return false;
    }
    // A null entry marks the pipeline as pending.
    CKSdlGpuPipelineEntry *entry = ReservePipeline(program, key);
    if (!entry) {
        ++m_FFJitStats.PipelineQueueDeferred;
        if (priority == CKSDLGPU_JOB_IDLE)
            ++m_FFJitStats.PipelinePrewarmDeferred;
        return false;
    }
    entry->LastUse = priority == CKSDLGPU_JOB_IDLE ? 0 : PipelineClock;
    auto *job = new CKSdlGpuPipelineJob(Device, program.weak_from_this(), key, m_FFJitStats);
    entry->Job = job;
    DescribePipeline(program, draw, color, depth, samples, job->Desc);
    // The worker owns the job; an idle one is kept only to promote it. The
    // pipeline of shaders the worker is creating waits for them; a compiled
    // fragment shader is created after the precompiled vertex shaders.
    const CKSdlGpuJob *after = program.Fragment->Job ? program.Fragment->Job : program.Vertex->Job;
    if (SubmitJob(job, priority, after)) {
        ++m_FFJitStats.PipelineQueued;
        m_FFJitStats.PipelinePendingPeak = std::max(m_FFJitStats.PipelinePendingPeak, pending + 1);
        if (priority == CKSDLGPU_JOB_IDLE)
            program.IdlePipelines.Insert(key, job, TRUE);
    } else {
        entry->Job = nullptr;
        entry->Failed = true;
    }
    CKRE_PROFILE_VALUE("CKRE.SDL.BackgroundPipelines", 1);
    return true;
}

bool CKSdlGpuRasterizerContext::ClaimShaders(const CKSdlGpuProgram &program)
{
    // Completed out of the order the jobs ran, which nothing depends on.
    // Both shaders may come from one job.
    for (const CKSdlGpuShader *shader : {program.Vertex.get(), program.Fragment.get()}) {
        if (CKSdlGpuJob *job = Worker.Claim(shader->Job)) {
            job->Complete();
            delete job;
        }
    }
    return program.Vertex->Shader && program.Fragment->Shader;
}

static SDL_GPUSamplerAddressMode AddressMode(CK_ADDRESS_MODE mode)
{
    if (mode == CKRST_ADDRESS_WRAP)
        return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    if (mode == CKRST_ADDRESS_MIRROR)
        return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
    // BORDER is evaluated by the shader wrapper, including filter footprints.
    return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
}

std::shared_ptr<SDL_GPUSampler> CKSdlGpuRasterizerContext::Sampler(const CKSamplerDesc &desc,
                                                                   bool pointTexels)
{
    const CKDWORD keyValues[9] = {unsigned(desc.MinFilter) | (pointTexels ? 0x100u : 0u),
                                  unsigned(desc.MagFilter),
                                  unsigned(desc.MipFilter),
                                  unsigned(desc.AddressU),
                                  unsigned(desc.AddressV),
                                  unsigned(desc.AddressW),
                                  unsigned(desc.CompareFunc),
                                  desc.MinMipLevel,
                                  desc.MaxAnisotropy};
    CKSdlGpuSamplerKey key;
    std::memcpy(key.Values, keyValues, sizeof(keyValues));
    std::shared_ptr<SDL_GPUSampler> *found = Samplers.FindPtr(key);
    if (found)
        return *found;
    SDL_GPUSamplerCreateInfo info = {};
    // Point texels keep the mip mode and anisotropy so the shader's LOD query
    // is unchanged. An anisotropic sampler keeps linear min/mag: D3D12 has no
    // point anisotropic filter, and SDL's D3D12 backend encodes the invalid
    // one, which breaks the device.
    const bool anisotropic =
        desc.MinFilter == CKRST_FILTER_ANISOTROPIC || desc.MagFilter == CKRST_FILTER_ANISOTROPIC;
    const bool point = pointTexels && !anisotropic;
    info.min_filter =
        point || desc.MinFilter == CKRST_FILTER_NEAREST ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    info.mag_filter =
        point || desc.MagFilter == CKRST_FILTER_NEAREST ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    info.mipmap_mode = desc.MipFilter == CKRST_FILTER_LINEAR || desc.MipFilter == CKRST_FILTER_ANISOTROPIC
                           ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR
                           : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    info.address_mode_u = AddressMode(desc.AddressU);
    info.address_mode_v = AddressMode(desc.AddressV);
    info.address_mode_w = AddressMode(desc.AddressW);
    // The shaders apply the legacy bias explicitly through SampleBias and
    // SampleGrad. SampleCmp has no bias operand, so a biased comparison stage
    // takes the explicit-gradient path: Metal and lavapipe ignore a sampler
    // bias in comparisons.
    info.enable_anisotropy = anisotropic;
    info.max_anisotropy =
        info.enable_anisotropy ? float(desc.MaxAnisotropy ? desc.MaxAnisotropy : 16u) : 1.0f;
    info.min_lod = desc.MipFilter == CKRST_FILTER_NONE ? 0.0f : float(desc.MinMipLevel);
    info.max_lod = desc.MipFilter == CKRST_FILTER_NONE ? 0.0f : 1000.0f;
    static const SDL_GPUCompareOp compare[] = {SDL_GPU_COMPAREOP_ALWAYS,
                                               SDL_GPU_COMPAREOP_LESS,
                                               SDL_GPU_COMPAREOP_LESS_OR_EQUAL,
                                               SDL_GPU_COMPAREOP_EQUAL,
                                               SDL_GPU_COMPAREOP_GREATER_OR_EQUAL,
                                               SDL_GPU_COMPAREOP_GREATER,
                                               SDL_GPU_COMPAREOP_NOT_EQUAL,
                                               SDL_GPU_COMPAREOP_NEVER,
                                               SDL_GPU_COMPAREOP_ALWAYS};
    info.enable_compare = desc.CompareFunc != CKRST_COMPARE_NONE;
    info.compare_op = compare[unsigned(desc.CompareFunc) <= 8 ? unsigned(desc.CompareFunc) : 0];
    auto sampler = CKSdlGpuOwn(Device, SDL_CreateGPUSampler(Device, &info), SDL_ReleaseGPUSampler);
    if (!sampler) {
        Fail("CreateGPUSampler");
        return {};
    }
    Samplers.Insert(key, sampler, FALSE);
    return sampler;
}

CKERROR CKSdlGpuRasterizerContext::ClearRect(SDL_GPURenderPass *pass, const CKRenderPassDesc &desc,
                                             SDL_GPUTextureFormat color, SDL_GPUTextureFormat depth,
                                             SDL_GPUSampleCount samples, CKDWORD colorWrites)
{
    CKSdlGpuDraw draw;
    draw.Program = ClearProgram.get();
    draw.State.State.Lo = desc.ClearFlags & CKRST_CTXCLEAR_COLOR ? colorWrites : 0;
    draw.State.State.Mid = CKRST_STATE_PT(VX_TRIANGLELIST);
    draw.State.State.Hi = 0;
    if (desc.ClearFlags & CKRST_CTXCLEAR_DEPTH)
        draw.State.State.Lo |=
            CKRST_STATE_DEPTH_TEST | CKRST_STATE_DEPTH_WRITE | CKRST_STATE_DEPTH_FUNC(VXCMP_ALWAYS);
    if (desc.ClearFlags & CKRST_CTXCLEAR_STENCIL)
        draw.State.State.Mid |=
            CKRST_STENCIL_OPS(VXCMP_ALWAYS, VXSTENCILOP_REPLACE, VXSTENCILOP_REPLACE, VXSTENCILOP_REPLACE);
    auto pipeline = Pipeline(draw, color, depth, samples);
    if (!pipeline)
        return Error;
    const float vertexParams[4] = {desc.ClearZ, 0, 0, 0};
    const float rgba[4] = {float((desc.ClearColor >> 16) & 255) / 255,
                           float((desc.ClearColor >> 8) & 255) / 255, float(desc.ClearColor & 255) / 255,
                           float(desc.ClearColor >> 24) / 255};
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_SetGPUStencilReference(pass, Uint8(desc.ClearStencil));
    SDL_PushGPUVertexUniformData(Commands, 0, vertexParams, unsigned(sizeof(vertexParams)));
    SDL_PushGPUFragmentUniformData(Commands, 0, rgba, unsigned(sizeof(rgba)));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    return CK_OK;
}
