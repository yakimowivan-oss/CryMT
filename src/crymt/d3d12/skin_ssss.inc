// Included inside class Device (D3D12Backend.cpp): 2-pass Separable Screen-Space SSS for HumanSkin.
// Reuses COLOR3 (m_reflTex[0] / m_optic1pRefl[0]) for linear specular and COLOR4 (m_reflTex[1] / m_optic1pRefl[1])
// for linear albedo + negative skin/1P marker (0 bytes extra G-buffer VRAM). Zero SRV/RTV hazard:
// Pass H (CS) reads scene+refl3+refl4 -> writes m_skinSsssPing; Pass V (PS) reads ping+refl3+refl4 -> writes scene;
// optional Clear (PS) reads ping -> zeroes refl3+refl4 on skin pixels before RunMatSsr.

    bool SkinSsssActive() const
    {
        return Gi().on && Gi().skinPbr && Gi().skinSsss > 0;
    }

    bool EnsureSkinSsssPipeline(DXGI_FORMAT sceneFmt)
    {
        if (m_skinSsssRoot && m_skinSsssHorizPso && m_skinSsssVertPso && m_skinSsssClearPso && m_skinSsssVertFmt == sceneFmt)
            return true;
        if (m_skinSsssFailed)
            return false;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
        {
            m_skinSsssFailed = true;
            return false;
        }
        auto comp = [&](const char* entry, const char* target, ID3DBlob** out) -> bool {
            ID3DBlob* err = nullptr;
            const HRESULT hr = compile(kSkinSsssShader, strlen(kSkinSsssShader), "CryMT_SkinSsss", nullptr, nullptr, entry, target, 1 << 15, 0, out, &err);
            if (FAILED(hr))
            {
                Log("skin SSSS %s: %s", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "failed");
                if (err) err->Release();
                return false;
            }
            if (err) err->Release();
            return true;
        };
        if (!m_skinSsssRoot)
        {
            D3D12_DESCRIPTOR_RANGE ranges[2] = {
                {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7, 0, 0, 0}, // t0..t6
                {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 7}, // u0
            };
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.ShaderRegister = 0;
            params[0].Constants.Num32BitValues = 16;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {2, ranges};
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 2;
            rd.pParameters = params;
            ID3DBlob* blob = nullptr;
            ID3DBlob* rerr = nullptr;
            HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_skinSsssRoot));
            if (blob) blob->Release();
            if (rerr) rerr->Release();
            if (FAILED(hr) || !m_skinSsssRoot)
            {
                m_skinSsssFailed = true;
                Log("skin SSSS root signature failed: 0x%08x", static_cast<unsigned>(hr));
                return false;
            }
        }
        if (!m_skinSsssHorizPso)
        {
            ID3DBlob* cs = nullptr;
            if (!comp("ssssHoriz", "cs_5_0", &cs))
            {
                m_skinSsssFailed = true;
                return false;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_skinSsssRoot;
            pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            const HRESULT hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_skinSsssHorizPso));
            cs->Release();
            if (FAILED(hr) || !m_skinSsssHorizPso)
            {
                m_skinSsssFailed = true;
                Log("skin SSSS horiz PSO failed: 0x%08x", static_cast<unsigned>(hr));
                return false;
            }
        }
        ID3DBlob* vs = nullptr;
        ID3DBlob* psVert = nullptr;
        ID3DBlob* psClear = nullptr;
        if (!comp("ssssVs", "vs_5_0", &vs) || !comp("ssssVertPS", "ps_5_0", &psVert) || !comp("ssssClearPS", "ps_5_0", &psClear))
        {
            if (vs) vs->Release();
            if (psVert) psVert->Release();
            if (psClear) psClear->Release();
            m_skinSsssFailed = true;
            return false;
        }
        if (m_skinSsssVertPso)
        {
            DeferRelease(m_skinSsssVertPso);
            m_skinSsssVertPso = nullptr;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
        gd.pRootSignature = m_skinSsssRoot;
        gd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        gd.PS = {psVert->GetBufferPointer(), psVert->GetBufferSize()};
        gd.BlendState.RenderTarget[0].RenderTargetWriteMask =
            D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        gd.SampleMask = UINT_MAX;
        gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gd.NumRenderTargets = 1;
        gd.RTVFormats[0] = sceneFmt;
        gd.SampleDesc.Count = 1;
        HRESULT hr = g.dev->CreateGraphicsPipelineState(&gd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_skinSsssVertPso));
        if (SUCCEEDED(hr) && !m_skinSsssClearPso)
        {
            gd.PS = {psClear->GetBufferPointer(), psClear->GetBufferSize()};
            gd.NumRenderTargets = 2;
            gd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            gd.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            gd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            hr = g.dev->CreateGraphicsPipelineState(&gd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_skinSsssClearPso));
        }
        vs->Release();
        psVert->Release();
        psClear->Release();
        if (FAILED(hr) || !m_skinSsssVertPso || !m_skinSsssClearPso)
        {
            m_skinSsssFailed = true;
            Log("skin SSSS graphics PSO failed: 0x%08x", static_cast<unsigned>(hr));
            return false;
        }
        if (!m_skinSsssNullUav.ptr)
        {
            m_skinSsssNullUav = g_srvCpu.Alloc();
            D3D12_UNORDERED_ACCESS_VIEW_DESC nud{};
            nud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            nud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            g.dev->CreateUnorderedAccessView(nullptr, nullptr, &nud, m_skinSsssNullUav);
        }
        m_skinSsssVertFmt = sceneFmt;
        Log("skin SSSS pipeline: ready (fmt %d)", static_cast<int>(sceneFmt));
        return true;
    }

    void RunSkinSsss(bool nearestOnly,
                     Rtv12* sceneOverride = nullptr,
                     TextureCore* reflOverride0 = nullptr, TextureCore* reflOverride1 = nullptr,
                     D3D12_CPU_DESCRIPTOR_HANDLE reflSrv0 = {}, D3D12_CPU_DESCRIPTOR_HANDLE reflSrv1 = {},
                     D3D12_CPU_DESCRIPTOR_HANDLE reflRtv0 = {}, D3D12_CPU_DESCRIPTOR_HANDLE reflRtv1 = {},
                     TextureCore* hwDepthOverride = nullptr, D3D12_CPU_DESCRIPTOR_HANDLE hwDepthSrvOverride = {},
                     bool clearSkinRefl = false)
    {
        UnbindReflTargets();
        if (!SkinSsssActive())
            return;
        Rtv12* scene = sceneOverride ? sceneOverride : m_rtv[0];
        if (!scene || !scene->info || scene->info->buffer || scene->samples != 1)
            return;
        auto* sceneTex = static_cast<TextureCore*>(scene->info);
        if (sceneTex->format != DXGI_FORMAT_R16G16B16A16_FLOAT || sceneTex->samples != 1)
            return;
        const bool useOverride = reflOverride0 && reflOverride1 && reflSrv0.ptr && reflSrv1.ptr;
        ResourceInfo* specRes = useOverride ? static_cast<ResourceInfo*>(reflOverride0) : (m_reflSrv[0] ? m_reflSrv[0]->info : nullptr);
        ResourceInfo* albRes = useOverride ? static_cast<ResourceInfo*>(reflOverride1) : (m_reflSrv[1] ? m_reflSrv[1]->info : nullptr);
        D3D12_CPU_DESCRIPTOR_HANDLE specSrvH = useOverride ? reflSrv0 : (m_reflSrv[0] ? m_reflSrv[0]->cpu : D3D12_CPU_DESCRIPTOR_HANDLE{});
        D3D12_CPU_DESCRIPTOR_HANDLE albSrvH = useOverride ? reflSrv1 : (m_reflSrv[1] ? m_reflSrv[1]->cpu : D3D12_CPU_DESCRIPTOR_HANDLE{});
        if (!specRes || !albRes || specRes->buffer || albRes->buffer || !specSrvH.ptr || !albSrvH.ptr)
            return;
        const auto* specTex = static_cast<const TextureCore*>(specRes);
        const auto* albTex = static_cast<const TextureCore*>(albRes);
        const UINT w = sceneTex->width, h = sceneTex->height;
        if (specTex->width != w || specTex->height != h || albTex->width != w || albTex->height != h)
            return;
        if (!EnsureSkinSsssPipeline(scene->format))
            return;
        if (!EnsureNearTex(m_skinSsssPing, m_skinSsssPingSrv, m_skinSsssPingUav, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
            return;

        const bool hasLin = !nearestOnly && m_zTargetFrame == m_frame && m_zTarget && m_zTarget->res &&
                            m_zTarget->width == w && m_zTarget->height == h && m_zTarget->samples == 1;
        const bool hasFol = !nearestOnly && m_foliageSrv && m_foliageFrame == m_frame && m_foliageSrv->info &&
                            m_foliageW == w && m_foliageH == h;
        TextureCore* hwTex = hwDepthOverride;
        const bool hasHw = nearestOnly && hwTex && hwTex->res && hwTex->width == w && hwTex->height == h && hwTex->samples == 1;
        if (hasFol)
            m_foliageSrv->Refresh();

        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(24, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        auto at = [&](UINT table, UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + (table * 8u + i) * g.srvInc}; };
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuH = gpu;
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuV{gpu.ptr + 8u * g.srvInc};
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuC{gpu.ptr + 16u * g.srvInc};
        // Table 0 (Pass H CS): t0..t5 SRVs, t6 null, u0 ping UAV (zero overlap with Pass V/Clear).
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        sd.Format = sceneTex->format;
        g.dev->CreateShaderResourceView(sceneTex->res, &sd, at(0, 0));
        g.dev->CopyDescriptorsSimple(1, at(0, 1), specSrvH, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(0, 2), albSrvH, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (hasLin)
        {
            sd.Format = DXGI_FORMAT_R32_FLOAT;
            g.dev->CreateShaderResourceView(m_zTarget->res, &sd, at(0, 3));
        }
        else
        {
            g.dev->CopyDescriptorsSimple(1, at(0, 3), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        if (hasHw)
        {
            if (hwDepthSrvOverride.ptr)
            {
                g.dev->CopyDescriptorsSimple(1, at(0, 4), hwDepthSrvOverride, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            else
            {
                sd.Format = DepthSrvFormat(hwTex->format);
                g.dev->CreateShaderResourceView(hwTex->res, &sd, at(0, 4));
            }
        }
        else
        {
            g.dev->CopyDescriptorsSimple(1, at(0, 4), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        if (hasFol)
            g.dev->CopyDescriptorsSimple(1, at(0, 5), m_foliageSrv->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        else
            g.dev->CopyDescriptorsSimple(1, at(0, 5), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(0, 6), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(0, 7), m_skinSsssPingUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // Table 1 (Pass V PS): t0 null (scene is RTV), t1..t2 spec/alb SRVs, t3..t5 null, t6 ping SRV, u0 null UAV.
        g.dev->CopyDescriptorsSimple(1, at(1, 0), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(1, 1), specSrvH, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(1, 2), albSrvH, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT i = 3; i <= 5; i++)
            g.dev->CopyDescriptorsSimple(1, at(1, i), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(1, 6), m_skinSsssPingSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(1, 7), m_skinSsssNullUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // Table 2 (Clear PS): t0..t5 null (spec/alb are RTV), t6 ping SRV, u0 null UAV.
        for (UINT i = 0; i <= 5; i++)
            g.dev->CopyDescriptorsSimple(1, at(2, i), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(2, 6), m_skinSsssPingSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, at(2, 7), m_skinSsssNullUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        uint32_t k[16] = {};
        auto putF = [&](int i, float v) { memcpy(&k[i], &v, sizeof(v)); };
        k[0] = w;
        k[1] = h;
        putF(2, 1.0f / static_cast<float>(w));
        putF(3, 1.0f / static_cast<float>(h));
        putF(4, m_sssProj[0] != 0.0f ? m_sssProj[0] : m_giProj[0]);
        putF(5, m_sssProj[5] != 0.0f ? m_sssProj[5] : m_giProj[5]);
        putF(6, m_sssFar > 0.0f ? m_sssFar : 1000.0f);
        k[7] = (hasLin ? 1u : 0u) | (hasFol ? 2u : 0u) | (hasHw ? 4u : 0u) | (nearestOnly ? 8u : 0u);
        putF(8, m_sssWeaponProj[0] != 0.0f ? m_sssWeaponProj[0] : m_giProj[0]);
        putF(9, m_sssWeaponProj[1] != 0.0f ? m_sssWeaponProj[1] : m_giProj[5]);
        putF(10, m_sssWeaponProj[2]);
        putF(11, m_sssWeaponProj[3]);
        const float ssssScale = std::min(std::max(Gi().skinSsss, 0), 200) / 100.0f;
        const float maxPx1440 = 18.0f + 12.0f * std::min(std::max(ssssScale - 1.0f, 0.0f), 1.0f);
        putF(12, 0.016f * ssssScale);                                 // world scatter radius in meters (16 mm at 100%, 32 mm at 200%)
        putF(13, maxPx1440 * (static_cast<float>(h) / 1440.0f));      // max pixel radius cap (18 px <=100%, up to 30 px at 200% on 1440p)
        putF(14, 0.018f);                                             // slope-compensated bilateral depth falloff (18 mm)
        putF(15, ssssScale);

        // Pass H (CS): read scene + COLOR3 + COLOR4 + depth + foliage -> write m_skinSsssPing.
        Require(sceneTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(specRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(albRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (hasLin) Require(m_zTarget, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (hasHw) Require(hwTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (hasFol) Require(m_foliageSrv->info, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_skinSsssPing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();

        m_list->SetComputeRootSignature(m_skinSsssRoot);
        m_list->SetPipelineState(m_skinSsssHorizPso);
        m_list->SetComputeRoot32BitConstants(0, 16, k, 0);
        m_list->SetComputeRootDescriptorTable(1, gpuH);
        m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);

        // Pass V (PS): read ping + COLOR3 + COLOR4 -> write filtered skin pixels back into scene.
        Require(&m_skinSsssPing, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Require(specRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Require(albRes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Require(sceneTex, D3D12_RESOURCE_STATE_RENDER_TARGET);
        FlushBarriers();

        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        m_list->SetGraphicsRootSignature(m_skinSsssRoot);
        m_list->SetPipelineState(m_skinSsssVertPso);
        m_list->SetGraphicsRoot32BitConstants(0, 16, k, 0);
        m_list->SetGraphicsRootDescriptorTable(1, gpuV);
        m_list->RSSetViewports(1, &vp);
        m_list->RSSetScissorRects(1, &sc);
        m_list->OMSetRenderTargets(1, &scene->cpu, FALSE, nullptr);
        m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_list->DrawInstanced(3, 1, 0, 0);

        if (clearSkinRefl && reflRtv0.ptr && reflRtv1.ptr)
        {
            Require(specRes, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Require(albRes, D3D12_RESOURCE_STATE_RENDER_TARGET);
            FlushBarriers();
            const D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {reflRtv0, reflRtv1};
            m_list->SetPipelineState(m_skinSsssClearPso);
            m_list->SetGraphicsRootDescriptorTable(1, gpuC);
            m_list->OMSetRenderTargets(2, rtvs, FALSE, nullptr);
            m_list->DrawInstanced(3, 1, 0, 0);
        }

        RestoreListState();
        static int loggedWorld = 0, logged1P = 0;
        int& logCnt = nearestOnly ? logged1P : loggedWorld;
        if (logCnt < 2)
        {
            logCnt++;
            Log("skin SSSS: pass %s at frame %llu (%ux%u, lin=%d fol=%d hw=%d clear=%d, rad=%.1fmm)",
                nearestOnly ? "1P" : "world", static_cast<unsigned long long>(m_frame), w, h,
                hasLin ? 1 : 0, hasFol ? 1 : 0, hasHw ? 1 : 0, clearSkinRefl ? 1 : 0,
                ssssScale * 16.0f);
        }
    }
