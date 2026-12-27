// CryMT D3D12 back end, class Device: sun shadow atlas for water (RunWaterShadow).
// Included inside the class in D3D12Backend.cpp, where this text stood.

    bool EnsureWaterShadowPipeline()
    {
        if (m_waterShadowPso || m_waterShadowFailed)
            return m_waterShadowPso != nullptr;
        m_waterShadowFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        if (FAILED(compile(kWaterShadowShader, strlen(kWaterShadowShader), "CryMT_WaterShadow", nullptr, nullptr, "waterShadow", "cs_5_0", 1 << 15, 0, &code, &errors)))
        {
            Log("water shadow shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
            if (errors)
                errors->Release();
            return false;
        }
        if (errors)
            errors->Release();
        // b0: meta[20] (cascade matrices + params + texelM/lightFar/biasM); t0..t3: sun cascades; u0: 2048x2049 R32_FLOAT atlas.
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kVfogCascades, 0, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, kVfogCascades}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_STATIC_SAMPLER_DESC ss{};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        rd.NumStaticSamplers = 1;
        rd.pStaticSamplers = &ss;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_waterShadowRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();
        if (SUCCEEDED(hr))
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_waterShadowRoot;
            pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_waterShadowPso));
        }
        code->Release();
        if (FAILED(hr))
        {
            Log("water shadow pipeline: 0x%08x", static_cast<unsigned>(hr));
            m_waterShadowPso = nullptr;
            return false;
        }
        m_waterShadowFailed = false;
        return true;
    }

    // Packs active sun shadow cascades and camera-relative matrices into m_waterShadow (2048x2049 R32_FLOAT) once per frame
    // before the first main-scene water draw (WaterVolume / Water / WaterVols / WaterSurface).
    void RunWaterShadow()
    {
        const auto* rt = m_rtv[0] ? static_cast<const TextureCore*>(m_rtv[0]->info) : nullptr;
        if (!SyncMainSceneForEffect(rt))
            return;
        m_waterShadowTriedFrame = m_frame;
        const GiSettings& s = Gi();
        if (!s.on || s.waterShadow <= 0 || !m_giHaveCamera || m_waterShadowFailed || m_giSun[3] <= 0.0f || m_giSun[2] <= 0.01f)
            return;
        float toWorld[16];
        RigidInverse(m_giView, toWorld);
        const double eye[3] = {toWorld[12], toWorld[13], toWorld[14]};
        struct Pick
        {
            int index;
            double width;
        };
        Pick picks[kSunMaps];
        int picked = 0;
        for (int i = 0; i < kSunMaps; i++)
        {
            SunMap& sm = m_sunMaps[i];
            if (sm.view && sm.frame + 600 < m_frame)
                DropSunMap(sm);
            if (!sm.view || !sm.view->info->res)
                continue;
            double w = sm.mv[15], sx = 0;
            for (int r = 0; r < 3; r++)
            {
                w += eye[r] * sm.mv[r * 4 + 3];
                sx += static_cast<double>(sm.mv[r * 4]) * sm.mv[r * 4];
            }
            if (!(w > 0) || !(sx > 0))
                continue;
            picks[picked++] = {i, w / std::sqrt(sx)};
        }
        if (picked == 0)
            return;
        std::sort(picks, picks + picked, [](const Pick& a, const Pick& b) { return a.width < b.width; });
        picked = std::min(picked, kVfogCascades);
        if (!EnsureWaterShadowPipeline())
            return;
        if (!m_waterShadow.res)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = 2048;
            d.Height = 2049;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_waterShadow.res))))
            {
                m_waterShadow.res = nullptr;
                return;
            }
            m_waterShadow.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            m_waterShadow.width = 2048;
            m_waterShadow.height = 2049;
            m_waterShadow.depthOrArray = 1;
            m_waterShadow.format = DXGI_FORMAT_R32_FLOAT;
            m_waterShadow.samples = 1;
            m_waterShadow.mips = 1;
            m_waterShadow.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!m_waterShadowSrv.ptr)
                m_waterShadowSrv = g_srvCpu.Alloc();
            if (!m_waterShadowUav.ptr)
                m_waterShadowUav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_waterShadow.res, nullptr, m_waterShadowSrv);
            g.dev->CreateUnorderedAccessView(m_waterShadow.res, nullptr, nullptr, m_waterShadowUav);
            Log("water shadow atlas: 2048x2049 R32_FLOAT");
        }
        const UploadAlloc up = FrameUpload(512, 256);
        if (!up.cpu)
            return;
        auto* f = reinterpret_cast<float*>(up.cpu);
        memset(f, 0, 512);
        for (int c = 0; c < picked; c++)
        {
            const SunMap& sm = m_sunMaps[picks[c].index];
            const double bias = std::min(std::max(0.08 + 0.002 * picks[c].width, 0.08), 0.35);
            for (int j = 0; j < 4; j++)
            {
                double t = sm.mv[12 + j];
                for (int r = 0; r < 3; r++)
                    t += eye[r] * sm.mv[r * 4 + j];
                if (j == 2)
                    t -= bias;
                const double scale = j == 2 ? 1.0 / sm.lightFar : 1.0;
                for (int r = 0; r < 3; r++)
                    f[c * 16 + r * 4 + j] = static_cast<float>(sm.mv[r * 4 + j] * scale);
                f[c * 16 + 12 + j] = static_cast<float>(t * scale);
            }
        }
        f[64] = static_cast<float>(picked);
        f[65] = 1.0f;
        f[66] = s.waterShadow >= 2 ? 0.20f : 0.34f;
        f[67] = 4243.0f;
        for (int c = 0; c < picked; c++)
        {
            const SunMap& sm = m_sunMaps[picks[c].index];
            const double bias = std::min(std::max(0.08 + 0.002 * picks[c].width, 0.08), 0.35);
            f[68 + c] = static_cast<float>(2.0 * picks[c].width / 1024.0);
            f[72 + c] = static_cast<float>(sm.lightFar);
            f[76 + c] = static_cast<float>(bias);
        }
        const D3D12_GPU_VIRTUAL_ADDRESS metaCb = up.res->GetGPUVirtualAddress() + up.offset;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(1 + kVfogCascades, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        for (int c = 0; c < kVfogCascades; c++)
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE at{cpu.ptr + c * g.srvInc};
            if (c < picked)
            {
                ResourceInfo* map = m_sunMaps[picks[c].index].view->info;
                const auto* t = static_cast<const TextureCore*>(map);
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = DepthSrvFormat(t->format);
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MipLevels = 1;
                g.dev->CreateShaderResourceView(map->res, &sd, at);
                Require(map, kSrvState);
            }
            else
                g.dev->CopyDescriptorsSimple(1, at, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + kVfogCascades * g.srvInc}, m_waterShadowUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        Require(&m_waterShadow, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetComputeRootSignature(m_waterShadowRoot);
        m_list->SetPipelineState(m_waterShadowPso);
        m_list->SetComputeRootConstantBufferView(0, metaCb);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch(256, 256, 1);
        Require(&m_waterShadow, kSrvState);
        FlushBarriers();
        RestoreListState();
        m_waterShadowFrame = m_frame;
        m_waterShadowTarget = m_rtv[0]->info;
        m_waterShadowCascadesUsed = static_cast<uint32_t>(picked);
        m_stats.waterShadowRuns++;
    }
