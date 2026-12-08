// CryMT D3D12 back end, class Device: Screen Space Multiple Scattering (after OCASM/SSMS).
// Included inside the class in D3D12Backend.cpp, where this text stood.

    ID3D12RootSignature* m_ssmsRoot = nullptr;
    ID3D12PipelineState* m_ssmsPso[4] = {}; // 0: prefilter, 1: down, 2: up, 3: composite
    bool m_ssmsFailed = false;
    TextureCore m_ssmsMip[6]{}; // half .. 1/64
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssmsMipSrv[6]{}, m_ssmsMipUav[6]{};
    TextureCore m_ssmsUp[5]{};  // half .. 1/32 upsample targets (avoids read-write aliasing)
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssmsUpSrv[5]{}, m_ssmsUpUav[5]{};
    TextureCore m_ssmsOut{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_ssmsOutUav{};

    static bool SsmsOn()
    {
        const int live = g_giControl.ssms.load(std::memory_order_relaxed);
        return live >= 0 ? live != 0 : Gi().ssms;
    }

    bool EnsureSsms(UINT w, UINT h)
    {
        if (!m_ssmsPso[0] && !m_ssmsFailed)
        {
            m_ssmsFailed = true;
            using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
            HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
            auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
            if (!compile || !g_serializeRoot)
                return false;
            D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = 32;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {2, ranges};
            D3D12_STATIC_SAMPLER_DESC ss{};
            ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            ss.MaxLOD = D3D12_FLOAT32_MAX;
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 2;
            rd.pParameters = params;
            rd.NumStaticSamplers = 1;
            rd.pStaticSamplers = &ss;
            ID3DBlob* blob = nullptr;
            HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_ssmsRoot));
            if (blob)
                blob->Release();
            if (FAILED(hr))
            {
                Log("SSMS root signature: 0x%08x", static_cast<unsigned>(hr));
                return false;
            }
            static const char* const entries[4] = {"prefilter", "down", "up", "composite"};
            for (int i = 0; i < 4; i++)
            {
                ID3DBlob* code = nullptr;
                ID3DBlob* errors = nullptr;
                if (FAILED(compile(kSsmsShader, strlen(kSsmsShader), "CryMT_SSMS", nullptr, nullptr, entries[i], "cs_5_0", 1 << 15, 0, &code, &errors)))
                {
                    Log("SSMS shader %s: %s", entries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                    if (errors)
                        errors->Release();
                    return false;
                }
                if (errors)
                    errors->Release();
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_ssmsRoot;
                pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_ssmsPso[i]));
                code->Release();
                if (FAILED(hr))
                {
                    Log("SSMS PSO %s: 0x%08x", entries[i], static_cast<unsigned>(hr));
                    return false;
                }
            }
            m_ssmsFailed = false;
            Log("SSMS pipeline: ready");
        }
        if (!m_ssmsPso[0] || !m_ssmsPso[3])
            return false;
        UINT mw = std::max(w / 2, 1u), mh = std::max(h / 2, 1u);
        for (int i = 0; i < 6; i++)
        {
            if (!EnsureSmaaTexture(m_ssmsMip[i], mw, mh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &m_ssmsMipSrv[i], &m_ssmsMipUav[i]))
                return false;
            if (i < 5 && !EnsureSmaaTexture(m_ssmsUp[i], mw, mh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &m_ssmsUpSrv[i], &m_ssmsUpUav[i]))
                return false;
            mw = std::max(mw / 2, 1u);
            mh = std::max(mh / 2, 1u);
        }
        return EnsureSmaaTexture(m_ssmsOut, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, nullptr, &m_ssmsOutUav);
    }

    bool AllocSsmsTable(D3D12_CPU_DESCRIPTOR_HANDLE t0, D3D12_CPU_DESCRIPTOR_HANDLE t1, D3D12_CPU_DESCRIPTOR_HANDLE t2,
                        D3D12_CPU_DESCRIPTOR_HANDLE u0, D3D12_GPU_DESCRIPTOR_HANDLE& outGpu)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        while (!m_srvRing.TryAlloc(4, cpu, outGpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        const auto put = [&](int slot, D3D12_CPU_DESCRIPTOR_HANDLE src) {
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + slot * g.srvInc}, src.ptr ? src : g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        };
        put(0, t0);
        put(1, t1);
        put(2, t2);
        put(3, u0);
        return true;
    }

    void RunSsms(TextureCore* color, TextureCore* depth, bool fixPreCopies = false)
    {
        if (!SsmsOn() || !m_giHaveCamera || !color || !depth || color->buffer || depth->buffer ||
            color->format != DXGI_FORMAT_R16G16B16A16_FLOAT || color->samples != 1)
            return;
        if (color->width != depth->width || color->height != depth->height)
            if (TextureCore* aligned = SceneDepth(depth, color->width, color->height))
                depth = aligned;
        if (color->width != depth->width || color->height != depth->height)
            return;
        const GiSettings& s = Gi();
        const bool hasFog = (m_vfogFrame == m_frame || m_vfogTriedFrame == m_frame) &&
                            (m_vfogConstants[0][1] > 1e-6f || m_vfogConstants[0][3] != 0.0f);
        const float haze = (s.vfog == 1 && s.vfogHaze > 0.0f) ? std::min(std::max(s.vfogHaze, 0.0f), 0.9f) : 0.0f;
        const float hazeDens = haze > 0 ? -std::log2(1.0f - haze) / (0.75f * s.vfogHazeReach) : 0.0f;
        if (!hasFog && hazeDens <= 0.0f)
            return;
        const UINT w = color->width, h = color->height;
        if (!EnsureSsms(w, h))
            return;

        float toWorld[16];
        RigidInverse(m_giView, toWorld);
        float c[32] = {};
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 4; i++)
                c[j * 4 + i] = toWorld[i * 4 + j];
        if (hasFog)
            memcpy(c + 12, m_vfogConstants[0], 16);
        c[16] = 1.0f / m_giProj[0];
        c[17] = 1.0f / m_giProj[5];
        c[18] = m_giProj[10];
        c[19] = m_giProj[14];
        const int liveStr = g_giControl.ssmsStrength.load(std::memory_order_relaxed);
        const int liveRad = g_giControl.ssmsRadius.load(std::memory_order_relaxed);
        c[24] = liveStr >= 0 ? static_cast<float>(liveStr) / 100.0f : s.ssmsStrength;
        c[25] = liveRad >= 0 ? static_cast<float>(liveRad) / 100.0f : s.ssmsRadius;
        c[26] = 0.85f;
        c[27] = hazeDens;
        c[28] = s.vfogHazeReach;
        c[29] = hasFog ? 1.0f : 0.0f;

        const D3D12_CPU_DESCRIPTOR_HANDLE colorSrv = g_srvCpu.Alloc();
        const D3D12_CPU_DESCRIPTOR_HANDLE depthSrv = g_srvCpu.Alloc();
        g.dev->CreateShaderResourceView(color->res, nullptr, colorSrv);
        D3D12_SHADER_RESOURCE_VIEW_DESC dsd{};
        dsd.Format = DepthSrvFormat(depth->format);
        dsd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        dsd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        dsd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(depth->res, &dsd, depthSrv);

        PassName("CryMT SSMS");
        m_list->SetComputeRootSignature(m_ssmsRoot);

        auto dispatchPass = [&](int psoIdx, UINT dw, UINT dh, float invSw, float invSh,
                                D3D12_CPU_DESCRIPTOR_HANDLE t0, D3D12_CPU_DESCRIPTOR_HANDLE t1, D3D12_CPU_DESCRIPTOR_HANDLE t2,
                                D3D12_CPU_DESCRIPTOR_HANDLE u0) {
            c[20] = static_cast<float>(dw);
            c[21] = static_cast<float>(dh);
            c[22] = invSw;
            c[23] = invSh;
            D3D12_GPU_DESCRIPTOR_HANDLE gpu;
            AllocSsmsTable(t0, t1, t2, u0, gpu);
            m_list->SetPipelineState(m_ssmsPso[psoIdx]);
            m_list->SetComputeRoot32BitConstants(0, 32, c, 0);
            m_list->SetComputeRootDescriptorTable(1, gpu);
            m_list->Dispatch((dw + 7) / 8, (dh + 7) / 8, 1);
        };

        // 1. Prefilter full -> mip[0]
        Require(color, kSrvState);
        Require(depth, kSrvState);
        Require(&m_ssmsMip[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        dispatchPass(0, m_ssmsMip[0].width, m_ssmsMip[0].height, 1.0f / w, 1.0f / h,
                     colorSrv, depthSrv, {}, m_ssmsMipUav[0]);

        // 2. Downsample mip[i] -> mip[i+1]
        for (int i = 0; i < 5; i++)
        {
            Require(&m_ssmsMip[i], kSrvState);
            Require(&m_ssmsMip[i + 1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            dispatchPass(1, m_ssmsMip[i + 1].width, m_ssmsMip[i + 1].height,
                         1.0f / m_ssmsMip[i].width, 1.0f / m_ssmsMip[i].height,
                         m_ssmsMipSrv[i], {}, {}, m_ssmsMipUav[i + 1]);
        }

        // 3. Upsample + blend mip[5] -> up[4] -> ... -> up[0]
        for (int i = 4; i >= 0; i--)
        {
            TextureCore& low = (i == 4) ? m_ssmsMip[5] : m_ssmsUp[i + 1];
            const D3D12_CPU_DESCRIPTOR_HANDLE lowSrv = (i == 4) ? m_ssmsMipSrv[5] : m_ssmsUpSrv[i + 1];
            Require(&low, kSrvState);
            Require(&m_ssmsMip[i], kSrvState);
            Require(&m_ssmsUp[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            dispatchPass(2, m_ssmsUp[i].width, m_ssmsUp[i].height,
                         1.0f / low.width, 1.0f / low.height,
                         lowSrv, {}, m_ssmsMipSrv[i], m_ssmsUpUav[i]);
        }

        // 4. Composite color + up[0] -> m_ssmsOut
        Require(&m_ssmsUp[0], kSrvState);
        Require(&m_ssmsOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        dispatchPass(3, w, h, 1.0f / w, 1.0f / h,
                     colorSrv, depthSrv, m_ssmsUpSrv[0], m_ssmsOutUav);

        Require(&m_ssmsOut, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(color, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        m_list->CopyResource(color->res, m_ssmsOut.res);
        if (fixPreCopies && g_giControl.fixCopies)
        {
            for (uint32_t i = 0; i < m_preCopyCount; i++)
            {
                auto* t = const_cast<TextureCore*>(static_cast<const TextureCore*>(m_preCopies[i]));
                if (t == color || t->width != w || t->height != h || t->format != color->format || t->samples != 1)
                    continue;
                Require(t, D3D12_RESOURCE_STATE_COPY_DEST);
                FlushBarriers();
                m_list->CopyResource(t->res, m_ssmsOut.res);
            }
        }
        PassNameEnd();
        RestoreListState();
        g_srvCpu.Free(colorSrv);
        g_srvCpu.Free(depthSrv);
        if (m_stats.ssmsRuns++ == 0)
            Log("SSMS: %ux%u, 6 levels (fog %d, haze %.4f)", w, h, hasFog ? 1 : 0, hazeDens);
    }
