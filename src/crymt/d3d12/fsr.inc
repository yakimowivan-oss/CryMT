    // ---- FSR native AA (2026-11-20; Fsr.cpp: the FidelityFX API) ----------------------------------------------------
    // The anti-aliasing mode kAaFsr at the scene's hand-over (SceneDone), where DLAA runs in its mode: the same inputs
    // (sanitized HDR colour, motion vectors, the jitter), the depth copied into R32F (shaders/fsr.hlsl) and the bias mask
    // (water, particles) as FSR's reactive mask; the result goes back into the scene as DLAA's does.
    ID3D12RootSignature* m_fsrRoot = nullptr;
    ID3D12PipelineState* m_fsrDepthPso = nullptr;
    bool m_fsrFailed = false;
    ID3D12Resource* m_fsrDepth = nullptr;
    UINT m_fsrDepthW = 0, m_fsrDepthH = 0;

    bool EnsureFsrDepth(UINT w, UINT h)
    {
        if (!m_fsrDepthPso && !m_fsrFailed)
        {
            m_fsrFailed = true;
            using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
            HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
            auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
            ID3DBlob* code = nullptr;
            ID3DBlob* errors = nullptr;
            if (!compile || !g_serializeRoot ||
                FAILED(compile(kFsrDepthShader, strlen(kFsrDepthShader), "CryMT_FsrDepth", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &code, &errors)))
            {
                Log("FSR depth shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                return false;
            }
            if (errors)
                errors->Release();
            D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = 2;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {2, ranges};
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 2;
            rd.pParameters = params;
            ID3DBlob* blob = nullptr;
            HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_fsrRoot));
            if (blob)
                blob->Release();
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_fsrRoot;
                pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_fsrDepthPso));
            }
            code->Release();
            m_fsrFailed = FAILED(hr);
            Log("FSR depth copy pipeline: %s", SUCCEEDED(hr) ? "ready" : "failed");
        }
        if (!m_fsrDepthPso)
            return false;
        if (m_fsrDepth && m_fsrDepthW == w && m_fsrDepthH == h)
            return true;
        DeferRelease(m_fsrDepth);
        m_fsrDepth = nullptr;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32_FLOAT;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource),
                                                  reinterpret_cast<void**>(&m_fsrDepth))))
        {
            m_fsrDepth = nullptr;
            return false;
        }
        m_fsrDepthW = w;
        m_fsrDepthH = h;
        return true;
    }

    // FSR into m_dlssOut (unordered access before and after), from colourIn (shader-resource state) and the scene's depth.
    bool RunFsr(ID3D12Resource* colourIn, TextureCore* depth, bool exposure, Srv12* bias, const DlssSceneInfo& info)
    {
        const UINT w = depth->width, h = depth->height;
        if (!fsr::ContextFits(w, h, exposure))
        {
            WaitIdle(); // the old context's resources may still be in flight
            fsr::DestroyContext();
            RestoreListState();
        }
        if (!EnsureFsrDepth(w, h))
            return false;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(2, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        Require(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        FlushBarriers();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DepthSrvFormat(depth->format);
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(depth->res, &sd, cpu);
        g.dev->CreateUnorderedAccessView(m_fsrDepth, nullptr, nullptr, {cpu.ptr + g.srvInc});
        const UINT size[2] = {w, h};
        PassName("CryMT FSR");
        m_list->SetComputeRootSignature(m_fsrRoot);
        m_list->SetComputeRoot32BitConstants(0, 2, size, 0);
        m_list->SetPipelineState(m_fsrDepthPso);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER b = Transition(m_fsrDepth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState);
        m_list->ResourceBarrier(1, &b);
        const fsr::Images images{colourIn, m_fsrDepth, m_dlssMvec, exposure ? m_dlssExposure : nullptr,
                                 bias ? bias->info->res : nullptr, m_dlssOut, w, h};
        const bool done = fsr::Dispatch(g.dev, m_list, images, info);
        b = Transition(m_fsrDepth, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_list->ResourceBarrier(1, &b);
        PassNameEnd();
        RestoreListState();
        if (done)
            m_stats.fsrFrames++;
        return done;
    }
