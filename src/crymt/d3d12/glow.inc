    // ---- the glow (2026-11-25) ---------------------------------------------------------------------------------------
    // The engine draws the glowing materials (TechniqueGlow) into a full-size RGBA16F target, adds that to the scene's
    // colour before the hand-over (so the anti-aliasing resolves it) and draws it into a half-size RGBA8 target, whose
    // blurred levels its post-processing adds to the finished picture (PostEffects' glow): that copy keeps the camera's
    // jitter, so the halos shook with DLAA, FSR and TAA alike (level 123, still camera, 8 frames: the glowing panels' edges
    // 2.7 levels of standard deviation against 0.14 without an anti-aliasing; SMAA T2x mixes finished frames: 0.13). After
    // the anti-aliasing RunGlow resolves the copy over time (shaders/glow.hlsl) with the hand-over's motion vectors.
    // CRYMT_GLOWAA=0 (crymt_gictl glowaa 0): not.
    ResourceInfo* m_glowTarget = nullptr; // the last glow list's target, this frame's when m_glowTargetFrame is
    uint64_t m_glowTargetFrame = ~0ull;
    TextureCore* m_glowCopy = nullptr; // its half-size copy
    uint64_t m_glowCopyFrame = ~0ull;
    ID3D12RootSignature* m_glowRoot = nullptr;
    ID3D12PipelineState* m_glowPso = nullptr;
    bool m_glowFailed = false;
    TextureCore m_glowHist[2]{}, m_glowOut{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_glowHistSrv[2]{}, m_glowHistUav[2]{}, m_glowOutUav{};
    int m_glowCur = 0;
    int m_glowPrevMode = -1;
    uint64_t m_glowScene = ~0ull; // the scene (m_stats.scenes) its history was last written in

    void NoteGlowCopy(TextureCore* t)
    {
        const auto* full = static_cast<const TextureCore*>(m_glowTarget);
        if (m_glowTarget->buffer || t->buffer || t->format != DXGI_FORMAT_R8G8B8A8_UNORM || t->samples != 1 || t->mips != 1 ||
            t->width != full->width / 2 || t->height != full->height / 2)
            return;
        m_glowCopy = t;
        m_glowCopyFrame = m_frame;
    }

    bool EnsureGlow(UINT w, UINT h)
    {
        if (!m_glowPso && !m_glowFailed)
        {
            m_glowFailed = true;
            using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
            HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
            auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
            ID3DBlob* code = nullptr;
            ID3DBlob* errors = nullptr;
            if (!compile || !g_serializeRoot ||
                FAILED(compile(kGlowShader, strlen(kGlowShader), "CryMT_Glow", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &code, &errors)))
            {
                Log("glow shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                return false;
            }
            if (errors)
                errors->Release();
            D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 3}};
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = 16;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {2, ranges};
            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 2;
            rd.pParameters = params;
            rd.NumStaticSamplers = 1;
            rd.pStaticSamplers = &sampler;
            ID3DBlob* blob = nullptr;
            HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_glowRoot));
            if (blob)
                blob->Release();
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_glowRoot;
                pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_glowPso));
            }
            code->Release();
            m_glowFailed = FAILED(hr);
            Log("glow pipeline: %s", SUCCEEDED(hr) ? "ready" : "failed");
        }
        if (!m_glowPso)
            return false;
        if (m_glowOut.res && (m_glowOut.width != w || m_glowOut.height != h))
            m_glowScene = ~0ull;
        return EnsureSmaaTexture(m_glowHist[0], w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &m_glowHistSrv[0], &m_glowHistUav[0]) &&
               EnsureSmaaTexture(m_glowHist[1], w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &m_glowHistSrv[1], &m_glowHistUav[1]) &&
               EnsureSmaaTexture(m_glowOut, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true, nullptr, &m_glowOutUav);
    }

    static int GlowAaBase()
    {
        static const int mode = [] {
            char v[8] = {};
            if (!GetEnvironmentVariableA("CRYMT_GLOWAA", v, sizeof(v)) || !v[0])
                return 1;
            const int n = atoi(v);
            return n == 0 ? 0 : n == 2 ? 2 : 1;
        }();
        return mode;
    }
    static int GlowAaMode()
    {
        const int live = g_giControl.glowAa;
        return live >= 0 ? std::min(std::max(live, 0), 2) : GlowAaBase();
    }

    // After DLAA, FSR or TAA at the scene's hand-over: the half-size glow copy resolved over time, back into itself.
    void RunGlow(const DlssSceneInfo& info, UINT sceneW, UINT sceneH, bool motion)
    {
        const int mode = GlowAaMode();
        if (mode == 0 || m_glowCopyFrame != m_frame || !m_glowCopy || !m_dlssMvec)
            return;
        TextureCore* copy = m_glowCopy;
        const UINT w = copy->width, h = copy->height;
        // An editor's viewport may be smaller than the targets (the window's size): it stands at their top left.
        if (w < sceneW / 2 || h < sceneH / 2)
        {
            LogLimited("glowsize", "glow copy %ux%u, scene %ux%u: not resolved", w, h, sceneW, sceneH);
            return;
        }
        if (!EnsureGlow(w, h))
            return;
        const bool reset = info.reset || m_glowScene == ~0ull || m_glowScene + 1 != m_stats.scenes || m_glowPrevMode != mode;
        m_glowPrevMode = mode;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(5, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        const int prev = m_glowCur ^ 1;
        Require(copy, kSrvState);
        Require(&m_glowHist[prev], kSrvState);
        Require(&m_glowHist[m_glowCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_glowOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        const auto at = [&](int i) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + i * g.srvInc}; };
        g.dev->CreateShaderResourceView(copy->res, nullptr, at(0));
        g.dev->CopyDescriptorsSimple(1, at(1), m_glowHistSrv[prev], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CreateShaderResourceView(m_dlssMvec, nullptr, at(2));
        g.dev->CopyDescriptorsSimple(1, at(3), m_glowHistUav[m_glowCur], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(4), m_glowOutUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const float c[16] = {static_cast<float>(w), static_cast<float>(h), 1.0f / w, 1.0f / h, info.jitterX * 0.5f, info.jitterY * 0.5f, reset ? 1.0f : 0.0f,
                             motion ? 1.0f : 0.0f, static_cast<float>(sceneW), static_cast<float>(sceneH), 0.08f, 0.65f, 3.0f, 0.02f,
                             static_cast<float>(mode), 0.08f};
        PassName("CryMT glow resolve");
        m_list->SetComputeRootSignature(m_glowRoot);
        m_list->SetComputeRoot32BitConstants(0, 16, c, 0);
        m_list->SetPipelineState(m_glowPso);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        Require(&m_glowOut, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(copy, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        m_list->CopyResource(copy->res, m_glowOut.res);
        PassNameEnd();
        RestoreListState();
        m_glowCur = prev;
        m_glowScene = m_stats.scenes;
        if (m_stats.glowRuns++ == 0)
            Log("glow: halos resolved over time, copy %ux%u, scene %ux%u", w, h, sceneW, sceneH);
        if (reset)
            m_stats.glowResets++;
    }

    // CRYMT_POSTLOG=1 (diagnostics): in three frames (the 200th, 1500th and 4000th with glow lists) every draw, clear, copy
    // and resolve from the first glow list to the present: targets, the pixel shader and the textures it reads, to d3d12.txt.
    bool m_glowList = false; // between CryMT's "CryMT glow" marks (PassName), stream order
    bool m_postLog = false;
    uint64_t m_glowFrame = ~0ull; // the last frame with glow lists
    uint32_t m_glowFrames = 0;
    int m_postLogLines = 0;

    void PostLogStart()
    {
        if (m_glowFrame == m_frame)
            return;
        m_glowFrame = m_frame;
        m_glowFrames++;
        static const bool on = GetEnvironmentVariableW(L"CRYMT_POSTLOG", nullptr, 0) != 0;
        if (!on || (m_glowFrames != 200 && m_glowFrames != 1500 && m_glowFrames != 4000))
            return;
        m_postLog = true;
        m_postLogLines = 0;
        Log("post log: frame %llu, glow frame %u, anti-aliasing mode %d", static_cast<unsigned long long>(m_frame), m_glowFrames, Dx12AaMode());
    }

    static std::string PostLogName(const ResourceInfo* info)
    {
        if (!info)
            return "-";
        char text[96];
        if (info->buffer)
            snprintf(text, sizeof(text), "buffer");
        else
        {
            const auto* t = static_cast<const TextureCore*>(info);
            snprintf(text, sizeof(text), "%05llx %ux%u f%d%s", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(t) >> 4 & 0xFFFFF), t->width, t->height,
                     static_cast<int>(t->format), t->samples > 1 ? " ms" : t->mips > 1 ? " mips" : "");
        }
        return text;
    }

    void PostLogText(const char* what, const ResourceInfo* a, const ResourceInfo* b)
    {
        if (++m_postLogLines > 400)
            return;
        Log("post log: %s %s <- %s", what, PostLogName(a).c_str(), PostLogName(b).c_str());
    }

    // crymt_gictl decallog 1: one frame's blended draws into the scene's colour: blending, depth test, the pixel shader, the
    // textures, the first bytes of its constants.
    uint64_t m_decalLogFrame = ~0ull;
    int m_decalLogLines = 0;
    void DecalLogDraw()
    {
        // Every blended draw into the scene's colour of one frame, from its first draw after the request to the hand-over.
        const bool blended = m_blend && m_blend->d12.RenderTarget[0].BlendEnable && m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer &&
                             m_rtv[0]->format == DXGI_FORMAT_R16G16B16A16_FLOAT && m_dsv && !m_pastScene && !m_engineCubePass;
        if (m_decalLogFrame == ~0ull)
        {
            if (!blended)
                return;
            m_decalLogFrame = m_frame + 1; // the next whole frame
            m_decalLogLines = 0;
            Log("decal log: frame %llu", static_cast<unsigned long long>(m_decalLogFrame));
        }
        if (m_frame > m_decalLogFrame)
        {
            m_decalLogFrame = ~0ull;
            g_giControl.decalLog = false;
            return;
        }
        if (!blended || m_frame != m_decalLogFrame || ++m_decalLogLines > 400)
            return;
        std::string reads;
        if (m_ps)
            for (UINT i = 0; i < std::min<UINT>(m_ps->srvEnd, 12); i++)
                if (Srv12* v = m_stage[kPS].srv[i])
                    reads += " t" + std::to_string(i) + "=[" + PostLogName(v->info) + "]";
        const D3D12_RENDER_TARGET_BLEND_DESC b = m_blend ? m_blend->d12.RenderTarget[0] : D3D12_RENDER_TARGET_BLEND_DESC{};
        std::string cbs;
        for (int slot = 0; slot < 8; slot++)
        {
            const Buffer12* c = m_ps && (m_ps->cbMask >> slot & 1) ? m_stage[kPS].cb[slot] : nullptr;
            if (!c || !c->Dynamic() || !c->slice.cpu)
                continue;
            char text[64];
            snprintf(text, sizeof(text), " cb%d(%u)=", slot, c->desc.ByteWidth);
            cbs += text;
            const auto* f = reinterpret_cast<const float*>(c->slice.cpu);
            for (UINT k = 0; k < std::min<UINT>(c->desc.ByteWidth / 4, 64); k++)
            {
                snprintf(text, sizeof(text), "%.3g%s", f[k], k % 4 == 3 ? "|" : ",");
                cbs += text;
            }
        }
        Log("decal draw: blend %d src %d dst %d op %d, alpha src %d dst %d, mask %x; depth %s func %d; rt %s; ps %016llx vs %016llx%s%s",
            b.BlendEnable ? 1 : 0, b.SrcBlend, b.DestBlend, b.BlendOp, b.SrcBlendAlpha, b.DestBlendAlpha, b.RenderTargetWriteMask,
            m_depth && m_depth->d12.DepthWriteMask ? "write" : "read", m_depth ? static_cast<int>(m_depth->d12.DepthFunc) : -1,
            PostLogName(m_rtv[0] ? m_rtv[0]->info : nullptr).c_str(), static_cast<unsigned long long>(m_ps ? m_ps->contentHash : 0),
            static_cast<unsigned long long>(m_vs ? m_vs->contentHash : 0), reads.c_str(), cbs.c_str());
    }

    void PostLogDraw()
    {
        if (++m_postLogLines > 400)
            return;
        std::string reads;
        if (m_ps)
            for (UINT i = 0; i < std::min<UINT>(m_ps->srvEnd, 8); i++)
                if (Srv12* v = m_stage[kPS].srv[i])
                    reads += " t" + std::to_string(i) + "=[" + PostLogName(v->info) + "]";
        const bool blends = m_blend && m_blend->d12.RenderTarget[0].BlendEnable;
        Log("post log: draw%s %s%s depth %s ps %016llx%s%s", m_glowList ? " GLOW" : "", PostLogName(m_rtv[0] ? m_rtv[0]->info : nullptr).c_str(),
            m_rtv[1] ? "+" : "", m_dsv ? PostLogName(m_dsv->info).c_str() : "-", static_cast<unsigned long long>(m_ps ? m_ps->contentHash : 0),
            blends ? " blend" : "", reads.c_str());
    }
