// CryMT D3D12 back end, class Device: GI v2 probes debug overlay (RunProbeView).
// Included inside the class in D3D12Backend.cpp.

    bool EnsureProbeViewPipeline(DXGI_FORMAT fmt)
    {
        if (fmt == DXGI_FORMAT_UNKNOWN)
            return false;
        if (m_probeViewPso && m_probeLinePso && m_probeViewFormat == fmt)
            return true;
        if (m_probeViewFailed && m_probeViewFormat == fmt)
            return false;
        if (m_probeViewFormat != fmt)
        {
            DeferRelease(m_probeViewPso);
            DeferRelease(m_probeLinePso);
            m_probeViewPso = m_probeLinePso = nullptr;
            m_probeViewFailed = false;
        }
        m_probeViewFormat = fmt;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
        {
            m_probeViewFailed = true;
            return false;
        }
        const char* entries[4] = {"vsSphere", "psSphere", "vsLine", "psLine"};
        const char* targets[4] = {"vs_5_0", "ps_5_0", "vs_5_0", "ps_5_0"};
        ID3DBlob* code[4] = {};
        ID3DBlob* errors = nullptr;
        for (int i = 0; i < 4; i++)
        {
            if (FAILED(compile(kProbeViewShader, strlen(kProbeViewShader), "CryMT_ProbeView", nullptr, nullptr, entries[i], targets[i], 1 << 15, 0,
                               &code[i], &errors)))
            {
                Log("probe view shader %s: %s", entries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                for (int j = 0; j < i; j++)
                    if (code[j])
                        code[j]->Release();
                m_probeViewFailed = true;
                return false;
            }
            if (errors)
            {
                errors->Release();
                errors = nullptr;
            }
        }
        HRESULT hr = S_OK;
        if (!m_probeViewRoot)
        {
            D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = 40;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {1, &range};
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_STATIC_SAMPLER_DESC samplers[2]{};
            for (int i = 0; i < 2; i++)
            {
                samplers[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
                samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
                samplers[i].ShaderRegister = i;
                samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            }
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 2;
            rd.pParameters = params;
            rd.NumStaticSamplers = 2;
            rd.pStaticSamplers = samplers;
            ID3DBlob* blob = nullptr;
            ID3DBlob* rootErrors = nullptr;
            hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_probeViewRoot));
            if (blob)
                blob->Release();
            if (rootErrors)
                rootErrors->Release();
        }
        if (SUCCEEDED(hr))
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_probeViewRoot;
            pd.VS = {code[0]->GetBufferPointer(), code[0]->GetBufferSize()};
            pd.PS = {code[1]->GetBufferPointer(), code[1]->GetBufferSize()};
            D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[0];
            b.LogicOp = D3D12_LOGIC_OP_NOOP;
            b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = UINT_MAX;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.DepthStencilState.DepthEnable = TRUE;
            pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = fmt;
            pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            pd.SampleDesc.Count = 1;
            hr = g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_probeViewPso));
            if (SUCCEEDED(hr))
            {
                pd.VS = {code[2]->GetBufferPointer(), code[2]->GetBufferSize()};
                pd.PS = {code[3]->GetBufferPointer(), code[3]->GetBufferSize()};
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
                hr = g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_probeLinePso));
            }
        }
        for (ID3DBlob* b : code)
            b->Release();
        if (FAILED(hr))
        {
            DeferRelease(m_probeViewPso);
            DeferRelease(m_probeLinePso);
            m_probeViewPso = m_probeLinePso = nullptr;
        }
        m_probeViewFailed = FAILED(hr);
        Log("probe view pipeline (fmt %d): %s", static_cast<int>(fmt), SUCCEEDED(hr) ? "ready" : "failed");
        return SUCCEEDED(hr);
    }

    void RunProbeView(TextureCore* backbuffer)
    {
        const int pv = g_giControl.probeView.load();
        if (pv <= 0 || !m_giHaveCamera || !m_voxValid || !Gi().on || Gi().probes <= 0 || !m_probeAtlas[0] || !m_probeDepth[0])
            return;
        const DXGI_FORMAT fmt = VoxViewFormat(backbuffer->format);
        if (!EnsureProbeViewPipeline(fmt))
            return;
        const bool hasHiz = m_hiz.res && m_hizFrame == m_frame;
        if (!hasHiz && !m_giDist[m_giCur])
            return;
        const int last = m_probeCur ^ 1;
        const int cascade = pv == 6 ? 0 : std::min(std::max(pv - 1, 0), static_cast<int>(kProbeCascades) - 1);
        const float depthMode = pv == 6 ? 1.0f : 0.0f;
        if (!m_probeRtvCpu.ptr)
            m_probeRtvCpu = g_rtvCpu.Alloc();
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = fmt;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g.dev->CreateRenderTargetView(backbuffer->res, &rd, m_probeRtvCpu);

        if (!m_probeDsvRes || m_probeDsvW != backbuffer->width || m_probeDsvH != backbuffer->height)
        {
            DeferRelease(m_probeDsvRes);
            m_probeDsvRes = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC dd{};
            dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            dd.Width = backbuffer->width;
            dd.Height = backbuffer->height;
            dd.DepthOrArraySize = 1;
            dd.MipLevels = 1;
            dd.Format = DXGI_FORMAT_D32_FLOAT;
            dd.SampleDesc.Count = 1;
            dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            D3D12_CLEAR_VALUE cv{};
            cv.Format = DXGI_FORMAT_D32_FLOAT;
            cv.DepthStencil.Depth = 1.0f;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_probeDsvRes))))
                return;
            m_probeDsvW = backbuffer->width;
            m_probeDsvH = backbuffer->height;
            if (!m_probeDsvCpu.ptr)
                m_probeDsvCpu = g_dsvCpu.Alloc();
            D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
            dsvd.Format = DXGI_FORMAT_D32_FLOAT;
            dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            g.dev->CreateDepthStencilView(m_probeDsvRes, &dsvd, m_probeDsvCpu);
        }

        Require(backbuffer, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (m_probeAtlasState[last] != kSrvState)
        {
            m_barriers.push_back(Transition(m_probeAtlas[last], m_probeAtlasState[last], kSrvState));
            m_barriers.push_back(Transition(m_probeDepth[last], m_probeAtlasState[last], kSrvState));
            m_probeAtlasState[last] = kSrvState;
        }
        if (hasHiz)
            Require(&m_hiz, kSrvState);
        else
            m_barriers.push_back(Transition(m_giDist[m_giCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
        FlushBarriers();

        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(3, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(m_probeAtlas[last], &sd, cpu);
        g.dev->CreateShaderResourceView(m_probeDepth[last], &sd, {cpu.ptr + g.srvInc});
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        g.dev->CreateShaderResourceView(hasHiz ? m_hiz.res : m_giDist[m_giCur], &sd, {cpu.ptr + 2 * g.srvInc});

        float toWorld[16];
        RigidInverse(m_giView, toWorld);
        float c[40] = {};
        memcpy(c, m_giView, 16 * sizeof(float));
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 4; i++)
                c[16 + j * 4 + i] = toWorld[i * 4 + j];
        c[28] = m_giProj[0];
        c[29] = m_giProj[5];
        c[30] = m_giNearZ;
        c[31] = hasHiz ? 1.0f : 0.0f;
        c[32] = static_cast<float>(cascade);
        c[33] = depthMode;
        c[34] = g_giControl.probeHiRes0.load() != 0 ? 1.0f : 0.0f;
        c[36] = static_cast<float>(backbuffer->width);
        c[37] = static_cast<float>(backbuffer->height);
        c[38] = static_cast<float>(hasHiz ? m_hiz.width : m_giW);
        c[39] = static_cast<float>(hasHiz ? m_hiz.height : m_giH);

        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(backbuffer->width), static_cast<float>(backbuffer->height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(backbuffer->width), static_cast<LONG>(backbuffer->height)};
        m_list->RSSetViewports(1, &vp);
        m_list->RSSetScissorRects(1, &sc);
        m_list->ClearDepthStencilView(m_probeDsvCpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        m_list->OMSetRenderTargets(1, &m_probeRtvCpu, FALSE, &m_probeDsvCpu);
        m_list->SetGraphicsRootSignature(m_probeViewRoot);
        m_list->SetGraphicsRoot32BitConstants(0, 40, c, 0);
        m_list->SetGraphicsRootDescriptorTable(1, gpu);
        m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
        m_list->SetPipelineState(m_probeLinePso);
        m_list->DrawInstanced(2, 16384, 0, 0);
        m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_list->SetPipelineState(m_probeViewPso);
        m_list->DrawInstanced(6, 16384, 0, 0);

        if (!hasHiz)
            m_barriers.push_back(Transition(m_giDist[m_giCur], kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        RestoreListState();
    }
