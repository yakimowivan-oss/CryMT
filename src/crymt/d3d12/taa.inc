    // ---- TAA (2026-11-20; shaders/taa.hlsl) ------------------------------------------------------------------------
    // The anti-aliasing mode kAaTaa at the scene's hand-over (SceneDone), where DLAA and FSR run, with their inputs (the
    // sanitized HDR colour, the motion vectors, the jitter, the bias mask) and the scene's depth; two history textures in
    // turn (the colour's format), the result into m_dlssOut, which SceneDone puts back into the scene as DLAA's.
    // CRYMT_TAA_FEEDBACK (0.9), CRYMT_TAA_GAMMA (1.25: 1.0 flickered more on the rails), CRYMT_TAA_SPEED (0.045 a pixel of motion), CRYMT_TAA_SHARPEN (0.3)
    // for tuning (feedback, gamma and sharpening also live: crymt_gictl taafeedback / taagamma / taasharpen, percent); the
    // panel's "TAA: debug" shows where the history was clipped (red), used (green) or missing (blue). The output is the
    // result sharpened (a second pass, CAS), the history the result itself.
    ID3D12RootSignature* m_taaRoot = nullptr;
    ID3D12PipelineState* m_taaPso = nullptr;
    ID3D12PipelineState* m_taaSharpenPso = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE m_taaNullUav{};
    bool m_taaFailed = false;
    ID3D12Resource* m_taaHist[2] = {};
    D3D12_RESOURCE_STATES m_taaState[2] = {};
    ID3D12Resource* m_taaPrevMv = nullptr;
    D3D12_RESOURCE_STATES m_taaPrevMvState = D3D12_RESOURCE_STATE_COMMON;
    UINT m_taaW = 0, m_taaH = 0;
    DXGI_FORMAT m_taaFormat = DXGI_FORMAT_UNKNOWN;
    int m_taaCur = 0;
    uint64_t m_taaFrame = ~0ull; // the frame its history was last written in
    bool m_taaHavePrev = false;
    float m_taaPrevView[16] = {}, m_taaPrevPos[3] = {};

    // This frame's share on still pixels, percent (CRYMT_TAA_STATIC 0..1, 0 off; live: crymt_gictl taastatic, the panel).
    static int TaaStaticBase()
    {
        static const int base = [] {
            char t[32] = {};
            return GetEnvironmentVariableA("CRYMT_TAA_STATIC", t, sizeof(t)) ? static_cast<int>(atof(t) * 100.0 + 0.5) : 5;
        }();
        return base;
    }
    static int TaaStatic()
    {
        const int live = g_giControl.taaStatic;
        return live >= 0 ? live : TaaStaticBase();
    }

    static DXGI_FORMAT TypedColour(DXGI_FORMAT f)
    {
        return f == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : f;
    }

    bool EnsureTaa(UINT w, UINT h, DXGI_FORMAT format)
    {
        if (!m_taaPso && !m_taaFailed)
        {
            m_taaFailed = true;
            using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
            HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
            auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
            ID3DBlob* code = nullptr;
            ID3DBlob* sharpenCode = nullptr;
            ID3DBlob* errors = nullptr;
            if (!compile || !g_serializeRoot ||
                FAILED(compile(kTaaShader, strlen(kTaaShader), "CryMT_TAA", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &code, &errors)) ||
                FAILED(compile(kTaaShader, strlen(kTaaShader), "CryMT_TAA", nullptr, nullptr, "sharpen", "cs_5_0", 1 << 15, 0, &sharpenCode, &errors)))
            {
                Log("TAA shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                if (code)
                    code->Release();
                return false;
            }
            if (errors)
                errors->Release();
            D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 6}};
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
                                                reinterpret_cast<void**>(&m_taaRoot));
            if (blob)
                blob->Release();
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_taaRoot;
                pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_taaPso));
                pd.CS = {sharpenCode->GetBufferPointer(), sharpenCode->GetBufferSize()};
                if (SUCCEEDED(hr))
                    hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_taaSharpenPso));
            }
            code->Release();
            sharpenCode->Release();
            if (SUCCEEDED(hr))
            {
                m_taaNullUav = g_srvCpu.Alloc();
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                g.dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, m_taaNullUav);
            }
            m_taaFailed = FAILED(hr);
            Log("TAA pipeline: %s", SUCCEEDED(hr) ? "ready" : "failed");
        }
        if (!m_taaPso)
            return false;
        if (m_taaHist[0] && m_taaPrevMv && m_taaW == w && m_taaH == h && m_taaFormat == format)
            return true;
        for (ID3D12Resource*& r : m_taaHist)
        {
            DeferRelease(r);
            r = nullptr;
        }
        DeferRelease(m_taaPrevMv);
        m_taaPrevMv = nullptr;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = TypedColour(format);
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        for (int i = 0; i < 2; i++)
        {
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_taaHist[i]))))
            {
                m_taaHist[i] = nullptr;
                return false;
            }
            m_taaState[i] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        d.Format = DXGI_FORMAT_R16G16_FLOAT;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSrvState, nullptr, __uuidof(ID3D12Resource),
                                                  reinterpret_cast<void**>(&m_taaPrevMv))))
        {
            m_taaPrevMv = nullptr;
            return false;
        }
        m_taaPrevMvState = kSrvState;
        m_taaW = w;
        m_taaH = h;
        m_taaFormat = format;
        m_taaFrame = ~0ull; // no history
        return true;
    }

    // TAA into m_dlssOut (unordered access before and after) from colourIn (shader-resource state).
    bool RunTaa(ID3D12Resource* colourIn, DXGI_FORMAT colourFormat, TextureCore* depth, ID3D12Resource* biasRes, const DlssSceneInfo& info)
    {
        const UINT w = depth->width, h = depth->height;
        if (!EnsureTaa(w, h, colourFormat))
            return false;
        static const float feedbackBase = [] {
            char t[32] = {};
            return GetEnvironmentVariableA("CRYMT_TAA_FEEDBACK", t, sizeof(t)) ? static_cast<float>(atof(t)) : 0.9f;
        }();
        static const float gammaBase = [] {
            char t[32] = {};
            return GetEnvironmentVariableA("CRYMT_TAA_GAMMA", t, sizeof(t)) ? static_cast<float>(atof(t)) : 1.25f;
        }();
        // Live for tuning in one run (crymt_gictl taafeedback / taagamma, percent).
        const int liveFeedback = g_giControl.taaFeedback, liveGamma = g_giControl.taaGamma;
        const float feedback = liveFeedback >= 0 ? liveFeedback * 0.01f : feedbackBase;
        const float gamma = liveGamma >= 0 ? liveGamma * 0.01f : gammaBase;
        static const float sharpBase = [] {
            char t[32] = {};
            return GetEnvironmentVariableA("CRYMT_TAA_SHARPEN", t, sizeof(t)) ? static_cast<float>(atof(t)) : 0.3f;
        }();
        const int liveSharp = g_giControl.taaSharpen;
        const float sharpness = liveSharp >= 0 ? liveSharp * 0.01f : sharpBase;
        // Still pixels (the shader's staticShare): the history's alpha is needed for it.
        const float staticShare = TypedColour(colourFormat) == DXGI_FORMAT_R16G16B16A16_FLOAT ? TaaStatic() * 0.01f : 0.0f;
        const bool debugView = Dx12AaMode() == kAaTaaDebug;
        const bool sharpen = !debugView && sharpness > 0.0f;
        static const float speed = [] {
            char t[32] = {};
            return GetEnvironmentVariableA("CRYMT_TAA_SPEED", t, sizeof(t)) ? static_cast<float>(atof(t)) : 0.045f;
        }();
        // A camera cut (more than 10 m or 45 degrees in a frame), the first frame, or a gap (another mode, menus): no history.
        const float* pos = info.camPos[3] == 1.0f ? info.camPos : nullptr;
        bool cut = !m_taaHavePrev;
        if (m_taaHavePrev)
        {
            float moved = 0.0f;
            if (pos)
                for (int i = 0; i < 3; i++)
                    moved += (pos[i] - m_taaPrevPos[i]) * (pos[i] - m_taaPrevPos[i]);
            double turn = 0.0;
            for (int r = 0; r < 3; r++)
                for (int k = 0; k < 3; k++)
                    turn += static_cast<double>(info.view[r * 4 + k]) * m_taaPrevView[r * 4 + k];
            cut = moved > 100.0f || (turn - 1.0) / 2.0 < 0.7071;
        }
        memcpy(m_taaPrevView, info.view, sizeof(m_taaPrevView));
        if (pos)
            memcpy(m_taaPrevPos, pos, sizeof(m_taaPrevPos));
        m_taaHavePrev = true;
        const bool reset = info.reset || cut || m_taaFrame + 1 != m_frame;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(16, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        const int prev = m_taaCur ^ 1;
        Require(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        D3D12_RESOURCE_BARRIER b[3];
        UINT nb = 0;
        if (m_taaState[prev] != kSrvState)
            b[nb++] = Transition(m_taaHist[prev], m_taaState[prev], kSrvState);
        if (m_taaState[m_taaCur] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            b[nb++] = Transition(m_taaHist[m_taaCur], m_taaState[m_taaCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (m_taaPrevMvState != kSrvState)
            b[nb++] = Transition(m_taaPrevMv, m_taaPrevMvState, kSrvState);
        FlushBarriers();
        if (nb)
            m_list->ResourceBarrier(nb, b);
        m_taaState[prev] = kSrvState;
        m_taaState[m_taaCur] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        m_taaPrevMvState = kSrvState;
        const auto at = [&](int i) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + i * g.srvInc}; };
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = TypedColour(colourFormat);
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(colourIn, &sd, at(0));
        g.dev->CreateShaderResourceView(m_taaHist[prev], &sd, at(1));
        g.dev->CreateShaderResourceView(m_dlssMvec, nullptr, at(2));
        sd.Format = DepthSrvFormat(depth->format);
        g.dev->CreateShaderResourceView(depth->res, &sd, at(3));
        if (biasRes)
            g.dev->CreateShaderResourceView(biasRes, nullptr, at(4));
        else
            g.dev->CopyDescriptorsSimple(1, at(4), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CreateShaderResourceView(m_taaPrevMv, nullptr, at(5));
        g.dev->CreateUnorderedAccessView(m_dlssOut, nullptr, nullptr, at(6));
        g.dev->CreateUnorderedAccessView(m_taaHist[m_taaCur], nullptr, nullptr, at(7));
        const float c[16] = {static_cast<float>(w), static_cast<float>(h), 1.0f / w, 1.0f / h, reset ? 1.0f : 0.0f, feedback, gamma,
                             biasRes ? 1.0f : 0.0f, debugView ? 1.0f : 0.0f, speed, info.jitterX, info.jitterY, sharpness, sharpen ? 0.0f : 1.0f,
                             staticShare, 5.0f};
        PassName("CryMT TAA");
        m_list->SetComputeRootSignature(m_taaRoot);
        m_list->SetComputeRoot32BitConstants(0, 16, c, 0);
        m_list->SetPipelineState(m_taaPso);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        if (sharpen)
        {
            // The second table: t0 the colour (its alpha), t1 this frame's result, u0 the output.
            const auto at2 = [&](int i) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + (8 + i) * g.srvInc}; };
            D3D12_RESOURCE_BARRIER toRead = Transition(m_taaHist[m_taaCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState);
            m_list->ResourceBarrier(1, &toRead);
            m_taaState[m_taaCur] = kSrvState;
            g.dev->CopyDescriptorsSimple(1, at2(0), at(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            sd.Format = TypedColour(colourFormat);
            g.dev->CreateShaderResourceView(m_taaHist[m_taaCur], &sd, at2(1));
            for (int i = 2; i < 6; i++)
                g.dev->CopyDescriptorsSimple(1, at2(i), at(i), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at2(6), at(6), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at2(7), m_taaNullUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            m_list->SetPipelineState(m_taaSharpenPso);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + 8 * g.srvInc});
            m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        }
        if (m_dlssMvec && m_taaPrevMv && m_dlssWidth == w && m_dlssHeight == h)
        {
            const D3D12_RESOURCE_BARRIER toCopy[2] = {
                Transition(m_dlssMvec, kSrvState, D3D12_RESOURCE_STATE_COPY_SOURCE),
                Transition(m_taaPrevMv, m_taaPrevMvState, D3D12_RESOURCE_STATE_COPY_DEST),
            };
            m_list->ResourceBarrier(2, toCopy);
            m_list->CopyResource(m_taaPrevMv, m_dlssMvec);
            const D3D12_RESOURCE_BARRIER toSrv[2] = {
                Transition(m_dlssMvec, D3D12_RESOURCE_STATE_COPY_SOURCE, kSrvState),
                Transition(m_taaPrevMv, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState),
            };
            m_list->ResourceBarrier(2, toSrv);
            m_taaPrevMvState = kSrvState;
        }
        PassNameEnd();
        RestoreListState();
        m_taaFrame = m_frame;
        m_taaCur = prev;
        m_stats.taaFrames++;
        if (reset)
            m_stats.taaResets++;
        if (m_stats.taaFrames == 1) // as SMAA's and FSR's lines: TAA ran (the Sandbox X chat had only the pipeline line to go by)
            Log("TAA: first run, %ux%u, sharpening %.2f, feedback %.2f, gamma %.2f", w, h, sharpen ? sharpness : 0.0f, feedback, gamma);
        return true;
    }
