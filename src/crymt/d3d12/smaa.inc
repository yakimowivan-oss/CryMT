    // ---- SMAA 1x (2026-11-20; the user: an anti-aliasing by default where DLAA does not run) ----------------------------
    // SMAA by Jorge Jimenez et al. (MIT; shaders/smaa_lib.hlsl) with its three passes as compute shaders (shaders/smaa.hlsl)
    // on the finished frame, once a frame: at CryMT's "CryMT HUD" mark (CryMT.cpp: before the first Scaleform draw, so the
    // HUD stays sharp) or else at the scene's present before CryMT's panel (the editor, menus). Only in the anti-aliasing
    // modes with SMAA (GiControl.h kAa*, Dx12AaMode: the default where DLSS did not start; CRYMT_SMAA=0 the game's edge
    // blur instead; the panel's Engine > Anti-aliasing, crymt_gictl aa N). The frame is copied (SMAA reads it while the
    // result is written), edges (RG8) and blending weights (RGBA8) are full size, the result is copied back.
    // The back buffer must be R8G8B8A8_UNORM (the game's); gamma-encoded, as SMAA's luma edges want.
    ID3D12RootSignature* m_smaaRoot = nullptr;
    ID3D12PipelineState* m_smaaPso[3] = {};
    bool m_smaaFailed = false;
    TextureCore m_smaaColor{}, m_smaaEdges{}, m_smaaBlend{}, m_smaaOut{};
    D3D12_CPU_DESCRIPTOR_HANDLE m_smaaColorSrv{}, m_smaaEdgesSrv{}, m_smaaEdgesUav{}, m_smaaBlendSrv{}, m_smaaBlendUav{}, m_smaaOutUav{}, m_smaaNullUav{};
    Srv12* m_smaaArea = nullptr;
    Srv12* m_smaaSearch = nullptr;
    uint64_t m_smaaFrame = ~0ull;             // the frame (m_frame) it last ran in
    TextureCore* m_sceneBackbuffer = nullptr; // the back buffer of the scene's swap chain (its last present)
    bool m_smaaFormatLogged = false;

    bool EnsureSmaaPipelines()
    {
        if (m_smaaPso[2] || m_smaaFailed)
            return m_smaaPso[2] != nullptr;
        m_smaaFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code[3] = {};
        const char* entries[3] = {"edges", "weights", "blend"};
        for (int i = 0; i < 3; i++)
        {
            ID3DBlob* errors = nullptr;
            if (FAILED(compile(kSmaaShader, strlen(kSmaaShader), "CryMT_SMAA", nullptr, nullptr, entries[i], "cs_5_0", 1 << 15, 0, &code[i], &errors)))
            {
                Log("SMAA shader %s: %s", entries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                for (int k = 0; k < i; k++)
                    code[k]->Release();
                return false;
            }
            if (errors)
                errors->Release();
        }
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 5}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 8;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        for (int i = 0; i < 2; i++)
        {
            samplers[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
            samplers[i].ShaderRegister = i;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        rd.NumStaticSamplers = 2;
        rd.pStaticSamplers = samplers;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_smaaRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();
        for (int i = 0; i < 3; i++)
        {
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_smaaRoot;
                pd.CS = {code[i]->GetBufferPointer(), code[i]->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_smaaPso[i]));
            }
            code[i]->Release();
        }
        // SMAA's lookup textures (AreaTex.h: 160x560 RG8, SearchTex.h: 64x16 R8), through this device like any texture.
        if (SUCCEEDED(hr))
        {
            const struct
            {
                UINT width, height, pitch;
                DXGI_FORMAT format;
                const void* data;
                Srv12** view;
            } luts[2] = {{AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH, DXGI_FORMAT_R8G8_UNORM, areaTexBytes, &m_smaaArea},
                         {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, SEARCHTEX_PITCH, DXGI_FORMAT_R8_UNORM, searchTexBytes, &m_smaaSearch}};
            for (const auto& l : luts)
            {
                D3D10_TEXTURE2D_DESC d{l.width, l.height, 1, 1, l.format, {1, 0}, D3D10_USAGE_IMMUTABLE, D3D10_BIND_SHADER_RESOURCE, 0, 0};
                D3D10_SUBRESOURCE_DATA init{l.data, l.pitch, 0};
                ID3D10Texture2D* tex = nullptr;
                ID3D10ShaderResourceView* view = nullptr;
                if (SUCCEEDED(hr))
                    hr = CreateTexture2D(&d, &init, &tex);
                if (SUCCEEDED(hr))
                    hr = CreateShaderResourceView(tex, nullptr, &view);
                if (tex)
                    tex->Release(); // the view keeps it
                if (view)
                    *l.view = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(view));
            }
        }
        if (SUCCEEDED(hr))
        {
            m_smaaNullUav = g_srvCpu.Alloc();
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            g.dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, m_smaaNullUav);
        }
        m_smaaFailed = FAILED(hr);
        Log("SMAA 1x pipelines: %s", SUCCEEDED(hr) ? "ready" : "failed");
        return SUCCEEDED(hr);
    }

    // One full-size texture of the SMAA chain (made again at another size).
    bool EnsureSmaaTexture(TextureCore& t, UINT w, UINT h, DXGI_FORMAT format, bool uav, D3D12_CPU_DESCRIPTOR_HANDLE* srv, D3D12_CPU_DESCRIPTOR_HANDLE* uavView)
    {
        if (t.res && t.width == w && t.height == h && t.format == format)
            return true;
        DeferRelease(t.res);
        t.res = nullptr;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        const D3D12_RESOURCE_STATES state = uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
        {
            t.res = nullptr;
            t.width = t.height = 0;
            return false;
        }
        t.width = w;
        t.height = h;
        t.format = format;
        t.samples = 1;
        t.mips = 1;
        t.state = state;
        if (srv)
        {
            if (!srv->ptr)
                *srv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(t.res, nullptr, *srv);
        }
        if (uavView)
        {
            if (!uavView->ptr)
                *uavView = g_srvCpu.Alloc();
            g.dev->CreateUnorderedAccessView(t.res, nullptr, nullptr, *uavView);
        }
        return true;
    }

    // atHud: from the "CryMT HUD" mark (else the present's fallback).
    void RunSmaa(TextureCore* bb, bool atHud)
    {
        const int mode = Dx12AaMode();
        if (!bb || !bb->res || m_smaaFrame == m_frame || !AaSmaa(mode))
            return;
        if (bb->format != DXGI_FORMAT_R8G8B8A8_UNORM || bb->samples != 1)
        {
            if (!m_smaaFormatLogged)
            {
                m_smaaFormatLogged = true;
                Log("SMAA: the back buffer is format %d, %u samples (R8G8B8A8_UNORM single-sampled wanted): not run", static_cast<int>(bb->format), bb->samples);
            }
            return;
        }
        const UINT w = bb->width, h = bb->height;
        if (!EnsureSmaaPipelines() || !EnsureSmaaTexture(m_smaaColor, w, h, bb->format, false, &m_smaaColorSrv, nullptr) ||
            !EnsureSmaaTexture(m_smaaEdges, w, h, DXGI_FORMAT_R8G8_UNORM, true, &m_smaaEdgesSrv, &m_smaaEdgesUav) ||
            !EnsureSmaaTexture(m_smaaBlend, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true, &m_smaaBlendSrv, &m_smaaBlendUav) ||
            !EnsureSmaaTexture(m_smaaOut, w, h, bb->format, true, nullptr, &m_smaaOutUav))
            return;
        m_smaaFrame = m_frame;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu0;
        while (!m_srvRing.TryAlloc(24, cpu0, gpu0))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        PassName("CryMT SMAA");
        // The frame into the copy SMAA reads.
        const D3D12_RESOURCE_STATES before = bb->state;
        Require(bb, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(&m_smaaColor, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        m_list->CopyResource(m_smaaColor.res, bb->res);
        Require(&m_smaaColor, kSrvState);
        Require(&m_smaaEdges, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_smaaBlend, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_smaaOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(m_smaaArea->info, kSrvState);
        Require(m_smaaSearch->info, kSrvState);
        FlushBarriers();
        m_smaaArea->Refresh();
        m_smaaSearch->Refresh();
        // Three tables of 5 views (t0 colour, t1 edges, t2 area, t3 search, t4 weights) and 3 UAVs (edges, weights, result):
        // each pass gets only what it reads and writes, the rest null.
        const D3D12_CPU_DESCRIPTOR_HANDLE srvs[3][5] = {{m_smaaColorSrv, g_nullSrv, g_nullSrv, g_nullSrv, g_nullSrv},
                                                        {g_nullSrv, m_smaaEdgesSrv, m_smaaArea->cpu, m_smaaSearch->cpu, g_nullSrv},
                                                        {m_smaaColorSrv, m_smaaEdgesSrv, g_nullSrv, g_nullSrv, m_smaaBlendSrv}};
        const D3D12_CPU_DESCRIPTOR_HANDLE uavs[3][3] = {{m_smaaEdgesUav, m_smaaNullUav, m_smaaNullUav},
                                                        {m_smaaNullUav, m_smaaBlendUav, m_smaaNullUav},
                                                        {m_smaaNullUav, m_smaaNullUav, m_smaaOutUav}};
        for (int p = 0; p < 3; p++)
            for (int k = 0; k < 8; k++)
                g.dev->CopyDescriptorsSimple(1, {cpu0.ptr + (p * 8 + k) * g.srvInc}, k < 5 ? srvs[p][k] : uavs[p][k - 5], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const uint32_t view = mode == kAaSmaaEdgesView ? 1 : mode == kAaSmaaSplit ? 2 : 0; // the debug views (smaa.hlsl blend)
        float constants[8] = {1.0f / w, 1.0f / h, static_cast<float>(w), static_cast<float>(h)};
        memcpy(&constants[4], &view, 4);
        m_list->SetComputeRootSignature(m_smaaRoot);
        for (int p = 0; p < 3; p++)
        {
            if (p == 1)
                Require(&m_smaaEdges, kSrvState);
            if (p == 2)
                Require(&m_smaaBlend, kSrvState);
            FlushBarriers();
            m_list->SetPipelineState(m_smaaPso[p]);
            m_list->SetComputeRoot32BitConstants(0, 8, constants, 0);
            m_list->SetComputeRootDescriptorTable(1, {gpu0.ptr + p * 8 * g.srvInc});
            m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        }
        // The result back into the frame.
        Require(&m_smaaOut, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(bb, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        m_list->CopyResource(bb->res, m_smaaOut.res);
        Require(bb, before);
        FlushBarriers();
        RestoreListState();
        PassNameEnd();
        m_stats.smaaRuns++;
        if (atHud)
            m_stats.smaaAtHud++;
        if (m_stats.smaaRuns == 1)
            Log("SMAA 1x: first run, %ux%u, %s", w, h, atHud ? "before the HUD" : "at the present");
    }
