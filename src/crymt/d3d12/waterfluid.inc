// CryMT D3D12 back end, class Device: optional GPU interactive ocean water simulation v6.0 (Stage 2.5: 2D SWE
// Staggered MAC + GPU JFA SDF + 2D NS Vorticity/Pressure/BFECC, fixed-timestep 60 Hz, 448x640 dense radial mesh).
// Included inside the class in D3D12Backend.cpp.

    bool EnsureWaterFluidPipeline()
    {
        if (m_waterFluidInitPso && m_waterFluidFluxPso && m_waterFluidHeightPso && m_waterFluidFoamPso &&
            m_waterFluidBuildPso && m_waterFluidJfaSeedPso && m_waterFluidJfaStepPso &&
            m_waterFluidJfaResolvePso && m_waterFluidJfaNormPso &&
            m_waterFluidNsStepPso && m_waterFluidNsDivPso && m_waterFluidNsJacobiPso &&
            m_waterFluidNsProjPso && m_waterFluidFoamFwdPso)
            return true;
        if (m_waterFluidFailed)
            return false;
        m_waterFluidFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;

        auto compileCs = [&](const char* entry, ID3DBlob** out) -> bool {
            ID3DBlob* errors = nullptr;
            const HRESULT hr = compile(kWaterFluidShader, strlen(kWaterFluidShader), "CryMT_WaterFluid", nullptr, nullptr, entry, "cs_5_0",
                                       1 << 15, 0, out, &errors);
            if (FAILED(hr))
            {
                Log("water fluid %s shader: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                return false;
            }
            if (errors)
                errors->Release();
            return true;
        };

        ID3DBlob* initCode = nullptr;
        ID3DBlob* fluxCode = nullptr;
        ID3DBlob* heightCode = nullptr;
        ID3DBlob* foamCode = nullptr;
        ID3DBlob* buildCode = nullptr;
        ID3DBlob* jfaSeedCode = nullptr;
        ID3DBlob* jfaStepCode = nullptr;
        ID3DBlob* jfaResolveCode = nullptr;
        ID3DBlob* jfaNormCode = nullptr;
        ID3DBlob* nsStepCode = nullptr;
        ID3DBlob* nsDivCode = nullptr;
        ID3DBlob* nsJacobiCode = nullptr;
        ID3DBlob* nsProjCode = nullptr;
        ID3DBlob* foamFwdCode = nullptr;
        const bool okCompile = compileCs("initStep", &initCode) && compileCs("fluxStep", &fluxCode) &&
                               compileCs("heightStep", &heightCode) && compileCs("foamStep", &foamCode) &&
                               compileCs("build", &buildCode) && compileCs("jfaSeed", &jfaSeedCode) &&
                               compileCs("jfaStep", &jfaStepCode) && compileCs("jfaResolve", &jfaResolveCode) &&
                               compileCs("jfaNorm", &jfaNormCode) && compileCs("nsStep", &nsStepCode) &&
                               compileCs("nsDiv", &nsDivCode) && compileCs("nsJacobi", &nsJacobiCode) &&
                               compileCs("nsProject", &nsProjCode) && compileCs("foamAdvectFwd", &foamFwdCode);
        if (!okCompile)
        {
            for (ID3DBlob* b : {initCode, fluxCode, heightCode, foamCode, buildCode,
                                jfaSeedCode, jfaStepCode, jfaResolveCode, jfaNormCode,
                                nsStepCode, nsDivCode, nsJacobiCode, nsProjCode, foamFwdCode})
                if (b)
                    b->Release();
            return false;
        }

        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 12, 0, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 12}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_STATIC_SAMPLER_DESC ss[2]{};
        ss[0].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        ss[0].AddressU = ss[0].AddressV = ss[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss[0].MaxLOD = D3D12_FLOAT32_MAX;
        ss[0].ShaderRegister = 0;
        ss[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        ss[1] = ss[0];
        ss[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        rd.NumStaticSamplers = 2;
        rd.pStaticSamplers = ss;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_waterFluidRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();

        auto createPso = [&](ID3DBlob* code, ID3D12PipelineState*& dst) {
            if (FAILED(hr))
                return;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_waterFluidRoot;
            pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&dst));
        };
        createPso(initCode, m_waterFluidInitPso);
        createPso(fluxCode, m_waterFluidFluxPso);
        createPso(heightCode, m_waterFluidHeightPso);
        createPso(foamCode, m_waterFluidFoamPso);
        createPso(buildCode, m_waterFluidBuildPso);
        createPso(jfaSeedCode, m_waterFluidJfaSeedPso);
        createPso(jfaStepCode, m_waterFluidJfaStepPso);
        createPso(jfaResolveCode, m_waterFluidJfaResolvePso);
        createPso(jfaNormCode, m_waterFluidJfaNormPso);
        createPso(nsStepCode, m_waterFluidNsStepPso);
        createPso(nsDivCode, m_waterFluidNsDivPso);
        createPso(nsJacobiCode, m_waterFluidNsJacobiPso);
        createPso(nsProjCode, m_waterFluidNsProjPso);
        createPso(foamFwdCode, m_waterFluidFoamFwdPso);

        for (ID3DBlob* b : {initCode, fluxCode, heightCode, foamCode, buildCode,
                            jfaSeedCode, jfaStepCode, jfaResolveCode, jfaNormCode,
                            nsStepCode, nsDivCode, nsJacobiCode, nsProjCode, foamFwdCode})
            b->Release();

        if (FAILED(hr) || !m_waterFluidInitPso || !m_waterFluidFluxPso || !m_waterFluidHeightPso ||
            !m_waterFluidFoamPso || !m_waterFluidBuildPso || !m_waterFluidJfaSeedPso ||
            !m_waterFluidJfaStepPso || !m_waterFluidJfaResolvePso || !m_waterFluidJfaNormPso ||
            !m_waterFluidNsStepPso || !m_waterFluidNsDivPso || !m_waterFluidNsJacobiPso ||
            !m_waterFluidNsProjPso || !m_waterFluidFoamFwdPso)
        {
            Log("water fluid pipeline: 0x%08x", static_cast<unsigned>(hr));
            m_waterFluidInitPso = m_waterFluidFluxPso = m_waterFluidHeightPso = nullptr;
            m_waterFluidFoamPso = m_waterFluidBuildPso = nullptr;
            m_waterFluidJfaSeedPso = m_waterFluidJfaStepPso = m_waterFluidJfaResolvePso = m_waterFluidJfaNormPso = nullptr;
            m_waterFluidNsStepPso = m_waterFluidNsDivPso = m_waterFluidNsJacobiPso = m_waterFluidNsProjPso = m_waterFluidFoamFwdPso = nullptr;
            return false;
        }
        m_waterFluidFailed = false;
        if (!m_waterFluidNullUav.ptr)
        {
            m_waterFluidNullUav = g_srvCpu.Alloc();
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            g.dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, m_waterFluidNullUav);
        }
        if (!m_waterFluidNullVoxSrv.ptr)
        {
            m_waterFluidNullVoxSrv = g_srvCpu.Alloc();
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R32_UINT;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.Texture3D.MipLevels = 1;
            g.dev->CreateShaderResourceView(nullptr, &vd, m_waterFluidNullVoxSrv);
        }
        return true;
    }

    bool EnsureWaterMesh()
    {
        if (m_waterMeshVb && m_waterMeshIb)
            return true;
        if (m_waterMeshFailed || !g.dev || !m_list)
            return false;
        m_waterMeshFailed = true;

        constexpr UINT kRings = 448;
        constexpr UINT kSectors = 640;
        constexpr UINT kVertCols = kSectors + 1;
        constexpr UINT kVerts = (kRings + 1) * kVertCols;
        constexpr UINT kIndices = kRings * kSectors * 6;
        const UINT vbBytes = kVerts * 16;
        const UINT ibBytes = kIndices * sizeof(uint32_t);

        D3D12_HEAP_PROPERTIES hpDef{}, hpUp{};
        hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
        hpUp.Type = D3D12_HEAP_TYPE_UPLOAD;
        auto makeBufDesc = [](UINT bytes) {
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = bytes;
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            return d;
        };
        const D3D12_RESOURCE_DESC vbDesc = makeBufDesc(vbBytes);
        const D3D12_RESOURCE_DESC ibDesc = makeBufDesc(ibBytes);

        ID3D12Resource* vbUp = nullptr;
        ID3D12Resource* ibUp = nullptr;
        if (FAILED(g.dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &vbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_waterMeshVb))) ||
            FAILED(g.dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &ibDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_waterMeshIb))) ||
            FAILED(g.dev->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &vbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&vbUp))) ||
            FAILED(g.dev->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &ibDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&ibUp))))
        {
            if (vbUp) vbUp->Release();
            if (ibUp) ibUp->Release();
            if (m_waterMeshVb) { m_waterMeshVb->Release(); m_waterMeshVb = nullptr; }
            if (m_waterMeshIb) { m_waterMeshIb->Release(); m_waterMeshIb = nullptr; }
            return false;
        }

        void* vbCpu = nullptr;
        void* ibCpu = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(vbUp->Map(0, &emptyRange, &vbCpu)) || FAILED(ibUp->Map(0, &emptyRange, &ibCpu)))
        {
            vbUp->Release();
            ibUp->Release();
            m_waterMeshVb->Release(); m_waterMeshVb = nullptr;
            m_waterMeshIb->Release(); m_waterMeshIb = nullptr;
            return false;
        }

        auto* verts = static_cast<float*>(vbCpu);
        for (UINT ir = 0; ir <= kRings; ir++)
        {
            const float t = static_cast<float>(ir) / static_cast<float>(kRings);
            for (UINT ia = 0; ia <= kSectors; ia++)
            {
                const float ang = (ia == kSectors) ? 0.0f : (static_cast<float>(ia) * (2.0f * 3.14159265f / static_cast<float>(kSectors)));
                const size_t idx = (static_cast<size_t>(ir) * kVertCols + ia) * 4;
                verts[idx + 0] = cosf(ang);
                verts[idx + 1] = sinf(ang);
                verts[idx + 2] = -1.0f - t;
                verts[idx + 3] = 1.0f;
            }
        }
        vbUp->Unmap(0, nullptr);

        auto* inds = static_cast<uint32_t*>(ibCpu);
        size_t p = 0;
        for (UINT ir = 0; ir < kRings; ir++)
        {
            for (UINT ia = 0; ia < kSectors; ia++)
            {
                const uint32_t v00 = ir * kVertCols + ia;
                const uint32_t v10 = v00 + 1;
                const uint32_t v01 = v00 + kVertCols;
                const uint32_t v11 = v01 + 1;
                inds[p++] = v00;
                inds[p++] = v01;
                inds[p++] = v10;
                inds[p++] = v10;
                inds[p++] = v01;
                inds[p++] = v11;
            }
        }
        ibUp->Unmap(0, nullptr);

        m_list->CopyResource(m_waterMeshVb, vbUp);
        m_list->CopyResource(m_waterMeshIb, ibUp);
        m_barriers.push_back(Transition(m_waterMeshVb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER));
        m_barriers.push_back(Transition(m_waterMeshIb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER));
        FlushBarriers();
        DeferRelease(vbUp);
        DeferRelease(ibUp);

        m_waterMeshVbView = {m_waterMeshVb->GetGPUVirtualAddress(), vbBytes, 16};
        m_waterMeshIbView = {m_waterMeshIb->GetGPUVirtualAddress(), ibBytes, DXGI_FORMAT_R32_UINT};
        m_waterMeshIndexCount = kIndices;
        m_waterMeshFailed = false;
        Log("water fluid dense mesh created: %ux%u (%u verts, %u indices)", kRings, kSectors, kVerts, kIndices);
        return true;
    }

    bool UploadWaterTerrainIfNeeded()
    {
        if (!m_waterTerrain.res)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = 128;
            d.Height = 128;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32_FLOAT;
            d.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_waterTerrain.res))))
            {
                m_waterTerrain.res = nullptr;
                return false;
            }
            m_waterTerrain.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            m_waterTerrain.width = 128;
            m_waterTerrain.height = 128;
            m_waterTerrain.depthOrArray = 1;
            m_waterTerrain.format = DXGI_FORMAT_R32_FLOAT;
            m_waterTerrain.samples = 1;
            m_waterTerrain.mips = 1;
            m_waterTerrain.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!m_waterTerrainSrv.ptr)
                m_waterTerrainSrv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_waterTerrain.res, nullptr, m_waterTerrainSrv);
        }

        // Upload CTerrain 128x128 depth window whenever the CPU heightmap shifted or reloaded
        static float terrCpu[128 * 128];
        bool terrChanged = false;
        int terrOrig[2] = {};
        const bool haveTerr = CryMTGetWaterTerrain(m_waterTerrainSerial, terrOrig, terrCpu, terrChanged);
        if (haveTerr && (terrChanged || !m_waterTerrainReady))
        {
            float minD = terrCpu[0], maxD = terrCpu[0];
            for (int i = 1; i < 128 * 128; i++)
            {
                minD = std::min(minD, terrCpu[i]);
                maxD = std::max(maxD, terrCpu[i]);
            }
            const UploadAlloc up = FrameUpload(128 * 128 * sizeof(float), 512);
            if (up.cpu)
            {
                memcpy(up.cpu, terrCpu, sizeof(terrCpu));
                Require(&m_waterTerrain, D3D12_RESOURCE_STATE_COPY_DEST);
                FlushBarriers();
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = m_waterTerrain.res;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.pResource = up.res;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Offset = up.offset;
                src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 128, 128, 1, 512};
                m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                Require(&m_waterTerrain, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                m_waterTerrainOrigin[0] = terrOrig[0];
                m_waterTerrainOrigin[1] = terrOrig[1];
                m_waterTerrainMinD = minD;
                m_waterTerrainMaxD = maxD;
                m_waterTerrainReady = true;
                m_waterTerrainUploads++;
            }
        }
        return haveTerr && terrChanged;
    }

    void EnsureWaterFoam()
    {
        if (m_waterFoamTried)
            return;
        m_waterFoamTried = true;
        const std::wstring dir = CryMTDirW();
        const auto loadOne = [&](const wchar_t* name) -> ID3D10ShaderResourceView* {
            ID3D10ShaderResourceView* v = ::Dx12PbrLoadDds((dir + L"custom\\" + name).c_str(), false);
            if (!v)
                v = ::Dx12PbrLoadDds((dir + L"cache\\" + name).c_str(), false);
            return v;
        };
        m_waterFoamLaceView = loadOne(L"water_foam_lace.dds");
        m_waterFoamBubblesView = loadOne(L"water_foam_bubbles.dds");
        if (m_waterFoamLaceView || m_waterFoamBubblesView)
        {
            std::lock_guard<std::recursive_mutex> guard(g.lock);
            ExecuteUploads();
        }
        Log("water foam runtime views: water_foam_lace.dds=%s water_foam_bubbles.dds=%s",
            m_waterFoamLaceView ? "ready" : "stock", m_waterFoamBubblesView ? "ready" : "stock");
    }

    void RunWaterFluid()
    {
        const auto* rt = m_rtv[0] ? static_cast<const TextureCore*>(m_rtv[0]->info) : nullptr;
        if (!rt || rt->width != m_giFullW || rt->height != m_giFullH || !SceneColourLike(m_rtv[0]->info))
            return;
        const GiSettings& s = Gi();
        g_giControl.waterTerrainWanted.store(s.on && s.waterFluid > 0, std::memory_order_relaxed);
        if (!s.on || s.waterFluid <= 0 || !m_giHaveCamera || m_giOceanLevel <= -1e5f || m_waterFluidFailed ||
            m_zTargetFrame != m_frame || !m_zTarget || !m_zTarget->res || m_zTarget->samples != 1)
            return;
        m_waterFluidTriedFrame = m_frame;
        EnsureWaterFoam();
        if (!EnsureWaterFluidPipeline())
            return;

        auto allocTex = [](TextureCore& t, D3D12_CPU_DESCRIPTOR_HANDLE& srv, D3D12_CPU_DESCRIPTOR_HANDLE* uav, UINT w, UINT h,
                           DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT,
                           D3D12_RESOURCE_STATES initState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            if (t.res)
                return true;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initState, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
            {
                t.res = nullptr;
                return false;
            }
            t.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            t.width = w;
            t.height = h;
            t.depthOrArray = 1;
            t.format = fmt;
            t.samples = 1;
            t.mips = 1;
            t.state = initState;
            if (!srv.ptr)
                srv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(t.res, nullptr, srv);
            if (uav)
            {
                if (!uav->ptr)
                    *uav = g_srvCpu.Alloc();
                g.dev->CreateUnorderedAccessView(t.res, nullptr, nullptr, *uav);
            }
            return true;
        };
        if (!allocTex(m_waterFluid[0], m_waterFluidSrv[0], &m_waterFluidUav[0], 512, 512) ||
            !allocTex(m_waterFluid[1], m_waterFluidSrv[1], &m_waterFluidUav[1], 512, 512) ||
            !allocTex(m_waterVel[0], m_waterVelSrv[0], &m_waterVelUav[0], 512, 512) ||
            !allocTex(m_waterVel[1], m_waterVelSrv[1], &m_waterVelUav[1], 512, 512) ||
            !allocTex(m_waterExtra[0], m_waterExtraSrv[0], &m_waterExtraUav[0], 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterExtra[1], m_waterExtraSrv[1], &m_waterExtraUav[1], 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterJfa[0], m_waterJfaSrv[0], &m_waterJfaUav[0], 256, 256, DXGI_FORMAT_R32G32B32A32_FLOAT) ||
            !allocTex(m_waterJfa[1], m_waterJfaSrv[1], &m_waterJfaUav[1], 256, 256, DXGI_FORMAT_R32G32B32A32_FLOAT) ||
            !allocTex(m_waterSdf, m_waterSdfSrv, &m_waterSdfUav, 256, 256, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterFlow[0], m_waterFlowSrv[0], &m_waterFlowUav[0], 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterFlow[1], m_waterFlowSrv[1], &m_waterFlowUav[1], 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterPress[0], m_waterPressSrv[0], &m_waterPressUav[0], 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterPress[1], m_waterPressSrv[1], &m_waterPressUav[1], 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterFoamTmp, m_waterFoamTmpSrv, &m_waterFoamTmpUav, 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_waterTerrain, m_waterTerrainSrv, nullptr, 128, 128, DXGI_FORMAT_R32_FLOAT,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
            !allocTex(m_waterFluidOut, m_waterFluidOutSrv, &m_waterFluidOutUav, 512, 2053))
            return;

        double eye[3];
        CameraPlace(m_giView, m_giCamPos, eye);
        static constexpr float kRanges[5] = {32.0f, 48.0f, 64.0f, 96.0f, 128.0f};
        const float windowMeters = kRanges[std::min(std::max(s.waterFluidRange, 0), 4)];
        const float cellMeters = windowMeters / 512.0f;
        const int gx = static_cast<int>(std::floor(eye[0] / cellMeters)) - 256;
        const int gy = static_cast<int>(std::floor(eye[1] / cellMeters)) - 256;
        int shiftX = 0, shiftY = 0;

        const bool hardReset = !m_waterFluidValid || std::fabs(m_giOceanLevel - m_waterFluidPrevLevel) > 0.5f ||
                               std::fabs(windowMeters - m_waterFluidPrevRange) > 0.5f;
        const bool softPause = (m_waterFluidFrame == ~0ull) || (m_frame > m_waterFluidFrame + 2) ||
                               (m_giFrameTime > 0.10f) || (rt->width != m_waterFluidRtW) || (rt->height != m_waterFluidRtH);

        bool reset = hardReset;
        if (!reset)
        {
            shiftX = gx - m_waterFluidGrid[0];
            shiftY = gy - m_waterFluidGrid[1];
            if (std::abs(shiftX) >= 64 || std::abs(shiftY) >= 64)
                reset = true;
        }
        if (reset)
        {
            if (m_waterFluidValid)
                m_stats.waterFluidResets++;
            m_waterFluidWarmup = 4;
            m_waterSdfValid = false;
            m_waterSdfAge = 0;
            m_waterJfaStepIdx = 0;
            m_waterJfaCur = 0;
            m_waterJfaPending = false;
            m_wfTickPhase = 0;
        }
        else if (softPause)
        {
            if (m_waterFluidValid)
                m_stats.waterFluidSoftPauses++;
            m_waterFluidWarmup = std::max(m_waterFluidWarmup, 3);
        }

        if (reset || !m_waterSdfValid || m_waterJfaStepIdx == 0)
        {
            if (UploadWaterTerrainIfNeeded())
                m_waterJfaPending = true;
        }

        const float dt = std::min(std::max(m_giFrameTime > 0.0f ? m_giFrameTime : (1.0f / 60.0f), 1.0f / 240.0f), 1.0f / 20.0f);
        float velX = 0.0f, velY = 0.0f;
        if (!reset && !softPause)
        {
            velX = static_cast<float>((eye[0] - m_waterFluidPrevEye[0]) / dt);
            velY = static_cast<float>((eye[1] - m_waterFluidPrevEye[1]) / dt);
        }

        // Fixed timestep 60 Hz accumulator with phased NS/Foam amortization on >70 FPS to eliminate frame-time spikes
        constexpr float kFixedDt = 1.0f / 60.0f;
        constexpr float kSubDt = kFixedDt * 0.25f;
        int plannedPhases[6] = {};
        int plannedCount = 0;
        if (reset)
        {
            plannedPhases[0] = 0;
            plannedPhases[1] = 1;
            plannedPhases[2] = 2;
            plannedCount = 3;
            m_waterFluidAccum = 0.0f;
            m_waterFluidSimTime = 0.0f;
            m_wfTickPhase = 0;
            m_waterFluidGrid[0] = gx;
            m_waterFluidGrid[1] = gy;
        }
        else
        {
            m_waterFluidAccum = std::min(m_waterFluidAccum + dt, kFixedDt * 2.5f);
            int maxPhases = 1;
            if (dt >= kFixedDt * 0.85f)
                maxPhases = 6;
            else if (dt >= kFixedDt * 0.45f)
                maxPhases = (m_wfTickPhase == 1) ? 2 : 1;
            if (m_waterFluidAccum >= kFixedDt * 1.5f && maxPhases < 3)
                maxPhases = std::min(maxPhases + 1, 3);
            int simPhase = m_wfTickPhase;
            float simAccum = m_waterFluidAccum;
            while (plannedCount < maxPhases)
            {
                if (simPhase == 0)
                {
                    if (simAccum < kFixedDt)
                        break;
                    simAccum -= kFixedDt;
                }
                plannedPhases[plannedCount++] = simPhase;
                simPhase = (simPhase + 1) % 3;
            }
            m_waterFluidAccum = simAccum;
        }

        // Level OceanAnimation (wind & waves), overridden or modulated by user's sea state setting
        float windDirX = m_giOceanParamsValid ? m_giOceanParams1[1] : 0.78f;
        float windDirY = m_giOceanParamsValid ? m_giOceanParams1[2] : 0.62f;
        const float wdLen = std::sqrt(windDirX * windDirX + windDirY * windDirY);
        if (wdLen > 1e-3f)
        {
            windDirX /= wdLen;
            windDirY /= wdLen;
        }
        else
        {
            windDirX = 0.78f;
            windDirY = 0.62f;
        }
        float windSpeed = m_giOceanParamsValid ? std::min(std::max(m_giOceanParams0[1], 0.0f), 12.0f) : 4.0f;
        float wavesSpeed = m_giOceanParamsValid ? std::min(std::max(m_giOceanParams0[2], 0.0f), 3.0f) : 1.0f;
        const float wavesAmount = m_giOceanParamsValid ? std::min(std::max(m_giOceanParams0[3], 0.2f), 4.0f) : 1.5f;
        float waveSize = m_giOceanParamsValid ? std::min(std::max(m_giOceanParams1[0], 0.0f), 3.0f) : 0.75f;

        float surfMul = 1.0f, foamSeaMul = 1.0f;
        if (s.waterFluidSea == 1)
        {
            windSpeed = 1.0f;
            wavesSpeed = 0.6f;
            waveSize = 0.22f;
            surfMul = 0.35f;
            foamSeaMul = 0.65f;
        }
        else if (s.waterFluidSea == 2)
        {
            windSpeed = 5.0f;
            wavesSpeed = 1.15f;
            waveSize = 0.85f;
            surfMul = 1.05f;
            foamSeaMul = 1.05f;
        }
        else if (s.waterFluidSea == 3)
        {
            windSpeed = 10.0f;
            wavesSpeed = 1.55f;
            waveSize = 1.65f;
            surfMul = 1.50f;
            foamSeaMul = 1.12f;
        }
        else
        {
            const float wsCurve = (waveSize <= 0.001f) ? 0.0f : std::pow(waveSize, 0.38f);
            surfMul = std::min(std::max(wsCurve * 1.38f, 0.0f), 1.55f);
            foamSeaMul = std::min(std::max(0.12f + wsCurve * 0.98f, 0.12f), 1.15f);
        }

        float actorRelX = 0.0f, actorRelY = 0.0f, actorVelX = velX, actorVelY = velY;
        float actorHAbove = static_cast<float>(eye[2] - m_giOceanLevel);
        float actorValidFlag = 0.0f;
        if (m_giActorPosValid)
        {
            const float adx = static_cast<float>(m_giActorPos[0] - eye[0]);
            const float ady = static_cast<float>(m_giActorPos[1] - eye[1]);
            const float adz = static_cast<float>(m_giActorPos[2] - eye[2]);
            if (std::isfinite(adx) && std::isfinite(ady) && std::isfinite(adz) && (adx * adx + ady * ady) < 144.0f)
            {
                actorRelX = adx;
                actorRelY = ady;
                actorHAbove = static_cast<float>(m_giActorPos[2] - m_giOceanLevel);
                actorValidFlag = 1.0f;
                if (!reset && !softPause && m_waterFluidPrevActorValid)
                {
                    actorVelX = static_cast<float>((m_giActorPos[0] - m_waterFluidPrevActor[0]) / dt);
                    actorVelY = static_cast<float>((m_giActorPos[1] - m_waterFluidPrevActor[1]) / dt);
                }
            }
        }
        const float pSpeed = std::sqrt(actorVelX * actorVelX + actorVelY * actorVelY);
        const float vehBoost = std::min(std::max((pSpeed - 5.5f) / 3.5f, 0.0f), 1.0f);
        const float hMax = 2.8f + vehBoost * 1.4f; // up to 4.2m for fast boats/hovercraft/APC in 1st person
        const float minW = (actorValidFlag > 0.5f) ? -1.8f : -1.0f;
        const float maxW = (actorValidFlag > 0.5f) ? ((vehBoost > 0.5f) ? 1.25f : 0.22f) : hMax;
        const float inWater = (actorHAbove > minW && actorHAbove < maxW)
                                  ? std::min(1.0f, std::max(0.0f, (maxW - actorHAbove) / ((actorValidFlag > 0.5f) ? 0.30f : 1.4f)))
                                  : 0.0f;
        const float normalGain = s.waterFluidStrength * (s.waterFluid == 2 ? 0.72f : 0.48f);
        const float foamGain = s.waterFluidFoam * foamSeaMul * (s.waterFluid == 2 ? 1.05f : 0.75f);
        static constexpr float kSurfGains[4] = {0.0f, 0.55f, 1.0f, 1.45f};
        const float surfGain = kSurfGains[std::min(std::max(s.waterFluidSurf, 0), 3)] * surfMul * (s.waterFluid == 2 ? 1.25f : 1.0f);
        const float vortScale = std::min(std::max(s.waterFluidVort, 0.0f), 2.0f);
        const float rainGain = (m_rainSeenFrame != ~0ull && m_frame <= m_rainSeenFrame + 4) ? 1.0f : 0.0f;

        float vp[16] = {};
        for (int r = 0; r < 4; r++)
        {
            for (int c = 0; c < 4; c++)
            {
                float v = 0.0f;
                if (r < 3)
                {
                    for (int k = 0; k < 3; k++)
                        v += m_giView[r * 4 + k] * m_giProj[k * 4 + c];
                }
                else
                {
                    v = m_giProj[12 + c];
                }
                vp[r * 4 + c] = v;
            }
        }

        const float c2 = std::min(0.15f, 16.0f * (kSubDt * kSubDt) / (cellMeters * cellMeters));
        static constexpr float kDamps[3] = {0.009f, 0.015f, 0.025f};
        const float damp = kDamps[std::min(std::max(s.waterFluidDamp, 0), 2)];
        const float terrValidFlag = m_waterTerrainReady ? 1.0f : 0.0f;

        const ResourceInfo* hwInfo = (m_dsv && m_dsv->info && !m_dsv->info->buffer) ? m_dsv->info : m_giSceneDepth;
        TextureCore* hwDepth = (hwInfo && !hwInfo->buffer) ? static_cast<TextureCore*>(const_cast<ResourceInfo*>(hwInfo)) : nullptr;
        if (hwDepth && (hwDepth->width != m_zTarget->width || hwDepth->height != m_zTarget->height || hwDepth->samples != 1 || !hwDepth->res))
            hwDepth = nullptr;

        const EnvView waterCube = WaterEnvCube();
        const float waterCubeScale = waterCube.info ? (waterCube.kind != 0 ? EngineCubeScale() : WaterSky()) : 0.0f;
        const float waterCubeKind = waterCube.info ? static_cast<float>(waterCube.kind) : -1.0f;

        bool haveVoxL[3] = {};
        for (int l = 0; l < 3; l++)
            haveVoxL[l] = m_voxValid && Gi().geometry && m_voxOcc[l] && (m_voxPrevGrid[l][0] > -(1 << 20));
        const bool anyVox = haveVoxL[0] || haveVoxL[1] || haveVoxL[2];

        float wfSplashes[8][4] = {};
        uint32_t wfSplashN = 0;
        if (m_waterSplashConsumedFrame != m_frame && m_waterFluidWarmup == 0)
        {
            for (uint32_t k = 0; k < m_giSplashCount && wfSplashN < 8u; k++)
            {
                if (std::fabs(m_giSplashZ[k] - m_giOceanLevel) < 3.5f)
                {
                    memcpy(wfSplashes[wfSplashN], m_giSplashes[k], 4 * sizeof(float));
                    wfSplashN++;
                }
            }
        }

        auto fillCb = [&](int gridX, int gridY, int sx, int sy, bool rst, float simTime, float warmupFlag, uint32_t splashN,
                          const int* mapOrigin, float mapValidFlag, float jfaStep = 0.0f) -> D3D12_GPU_VIRTUAL_ADDRESS {
            const UploadAlloc up = FrameUpload(512, 256);
            if (!up.cpu)
                return 0;
            auto* f = reinterpret_cast<float*>(up.cpu);
            memset(f, 0, 512);
            memcpy(f, vp, 16 * sizeof(float));
            f[16] = static_cast<float>(gridX * static_cast<double>(cellMeters) - eye[0]);
            f[17] = static_cast<float>(gridY * static_cast<double>(cellMeters) - eye[1]);
            f[18] = cellMeters;
            f[19] = static_cast<float>(m_giOceanLevel - eye[2]);
            f[20] = static_cast<float>(sx);
            f[21] = static_cast<float>(sy);
            f[22] = m_giFarZ;
            f[23] = rst ? 1.0f : 0.0f;
            f[24] = kSubDt;
            f[25] = c2;
            f[26] = damp;
            f[27] = simTime;
            f[28] = actorVelX;
            f[29] = actorVelY;
            f[30] = inWater;
            f[31] = hwDepth ? 1.0f : 0.0f;
            f[32] = normalGain;
            f[33] = foamGain;
            f[34] = static_cast<float>(s.waterFluid);
            f[35] = 4244.0f;
            f[36] = m_giShift[0];
            f[37] = m_giShift[1];
            f[38] = static_cast<float>(eye[0]);
            f[39] = static_cast<float>(eye[1]);
            f[40] = kFixedDt;
            f[41] = warmupFlag;
            f[42] = surfGain;
            f[43] = vortScale;
            f[44] = windDirX;
            f[45] = windDirY;
            f[46] = windSpeed;
            f[47] = rainGain;
            f[48] = wavesSpeed;
            f[49] = wavesAmount;
            f[50] = waveSize;
            f[51] = static_cast<float>(splashN);
            for (uint32_t k = 0; k < splashN; k++)
            {
                f[52 + k * 4 + 0] = static_cast<float>(wfSplashes[k][0] - eye[0]);
                f[52 + k * 4 + 1] = static_cast<float>(wfSplashes[k][1] - eye[1]);
                f[52 + k * 4 + 2] = wfSplashes[k][2];
                f[52 + k * 4 + 3] = wfSplashes[k][3];
            }
            f[84] = static_cast<float>(mapOrigin[0] - eye[0]);
            f[85] = static_cast<float>(mapOrigin[1] - eye[1]);
            f[86] = 1.0f / 128.0f;
            f[87] = mapValidFlag;
            f[88] = waterCubeScale;
            f[89] = waterCubeKind;
            f[90] = jfaStep;
            f[91] = m_giOceanLevel;
            for (int l = 0; l < 3; l++)
            {
                f[92 + l * 4 + 0] = static_cast<float>(m_voxPrevGrid[l][0]);
                f[92 + l * 4 + 1] = static_cast<float>(m_voxPrevGrid[l][1]);
                f[92 + l * 4 + 2] = static_cast<float>(m_voxPrevGrid[l][2]);
                f[92 + l * 4 + 3] = haveVoxL[l] ? (Gi().voxelSize * static_cast<float>(1 << l)) : 0.0f;
            }
            f[104] = (m_giNearWaterValid && std::fabs(m_giNearWaterZ - m_giOceanLevel) > 1.0f)
                         ? static_cast<float>(m_giNearWaterZ - eye[2])
                         : -1e5f;
            f[105] = static_cast<float>(s.riverStyle);
            f[108] = actorRelX;
            f[109] = actorRelY;
            f[110] = actorValidFlag;
            f[111] = 0.0f;
            return up.res->GetGPUVirtualAddress() + up.offset;
        };

        int jfaStepsToRun = 0;
        if (terrValidFlag > 0.5f)
        {
            if (reset || !m_waterSdfValid)
            {
                m_waterJfaOrigin[0] = m_waterTerrainOrigin[0];
                m_waterJfaOrigin[1] = m_waterTerrainOrigin[1];
                m_waterJfaStepIdx = 0;
                m_waterJfaCur = 0;
                m_waterJfaPending = false;
                jfaStepsToRun = 11;
            }
            else if (m_waterJfaStepIdx > 0)
            {
                jfaStepsToRun = std::min(3, 11 - m_waterJfaStepIdx);
            }
            else if (m_waterJfaPending || m_waterSdfAge >= 12)
            {
                m_waterJfaOrigin[0] = m_waterTerrainOrigin[0];
                m_waterJfaOrigin[1] = m_waterTerrainOrigin[1];
                m_waterJfaStepIdx = 0;
                m_waterJfaCur = 0;
                m_waterJfaPending = false;
                jfaStepsToRun = 3;
            }
        }
        const bool willRunJfaSeed = (jfaStepsToRun > 0 && m_waterJfaStepIdx == 0);
        bool willRunPhase0 = false;
        int simDispatches = 0;
        for (int pi = 0; pi < plannedCount; pi++)
        {
            if (plannedPhases[pi] == 0)
            {
                willRunPhase0 = true;
                simDispatches += 9;
            }
            else if (plannedPhases[pi] == 1)
                simDispatches += 6;
            else
                simDispatches += 7;
        }
        const UINT neededDescs = static_cast<UINT>(jfaStepsToRun + simDispatches + 1) * 15u;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        if (!m_srvRing.TryAlloc(neededDescs, cpu, gpu))
        {
            PollFence();
            m_srvRing.Reclaim();
            while (!m_srvRing.TryAlloc(neededDescs, cpu, gpu))
            {
                m_stats.waterFluidSrvWaits++;
                Submit();
                WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                PollFence();
                m_srvRing.Reclaim();
            }
        }
        auto at = [&](int idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + idx * g.srvInc}; };
        auto gpuAt = [&](int idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{gpu.ptr + idx * g.srvInc}; };

        D3D12_SHADER_RESOURCE_VIEW_DESC zSd{};
        zSd.Format = DXGI_FORMAT_R32_FLOAT;
        zSd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        zSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        zSd.Texture2D.MipLevels = 1;

        const D3D12_CPU_DESCRIPTOR_HANDLE terrSrv = terrValidFlag > 0.5f ? m_waterTerrainSrv : g_nullSrv;
        D3D12_SHADER_RESOURCE_VIEW_DESC voxSd{};
        voxSd.Format = DXGI_FORMAT_R32_UINT;
        voxSd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        voxSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        voxSd.Texture3D.MipLevels = 1;
        auto fillTable = [&](int base, D3D12_CPU_DESCRIPTOR_HANDLE t0, bool t1IsZ, D3D12_CPU_DESCRIPTOR_HANDLE t2,
                             D3D12_CPU_DESCRIPTOR_HANDLE t3, D3D12_CPU_DESCRIPTOR_HANDLE t4,
                             D3D12_CPU_DESCRIPTOR_HANDLE t5, D3D12_CPU_DESCRIPTOR_HANDLE t7,
                             D3D12_CPU_DESCRIPTOR_HANDLE t8, D3D12_CPU_DESCRIPTOR_HANDLE u0,
                             D3D12_CPU_DESCRIPTOR_HANDLE u1, D3D12_CPU_DESCRIPTOR_HANDLE u2,
                             bool bindVox = false) {
            g.dev->CopyDescriptorsSimple(1, at(base + 0), t0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (t1IsZ)
                g.dev->CreateShaderResourceView(m_zTarget->res, &zSd, at(base + 1));
            else
                g.dev->CopyDescriptorsSimple(1, at(base + 1), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 2), t2, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 3), t3, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 4), t4, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 5), t5, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (t1IsZ && hwDepth)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC hd = zSd;
                hd.Format = DepthSrvFormat(hwDepth->format);
                g.dev->CreateShaderResourceView(hwDepth->res, &hd, at(base + 6));
            }
            else
                g.dev->CopyDescriptorsSimple(1, at(base + 6), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 7), t7, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 8), t8, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (int l = 0; l < 3; l++)
            {
                if (bindVox && haveVoxL[l])
                    g.dev->CreateShaderResourceView(m_voxOcc[l], &voxSd, at(base + 9 + l));
                else
                    g.dev->CopyDescriptorsSimple(1, at(base + 9 + l), m_waterFluidNullVoxSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            g.dev->CopyDescriptorsSimple(1, at(base + 12), u0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 13), u1, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 14), u2, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        };

        int cur = m_waterFluidCur & 1;
        int velCur = m_waterFluidVelCur & 1;
        int extCur = m_waterFluidExtraCur & 1;
        int flowCur = m_waterFlowCur & 1;
        int pressCur = m_waterPressCur & 1;
        int tableOff = 0;

        bool voxInSrv[3] = {};
        if (anyVox && (willRunJfaSeed || willRunPhase0))
        {
            for (int l = 0; l < 3; l++)
            {
                if (haveVoxL[l])
                {
                    m_barriers.push_back(Transition(m_voxOcc[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                    voxInSrv[l] = true;
                }
            }
        }
        auto restoreVox = [&]() {
            bool anyToRestore = false;
            for (int l = 0; l < 3; l++)
            {
                if (voxInSrv[l])
                {
                    m_barriers.push_back(Transition(m_voxOcc[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                    voxInSrv[l] = false;
                    anyToRestore = true;
                }
            }
            if (anyToRestore)
                FlushBarriers();
        };

        if (willRunPhase0)
        {
            Require(m_zTarget, kSrvState);
            if (m_waterTerrainReady)
                Require(&m_waterTerrain, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (hwDepth)
                Require(hwDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        m_list->SetComputeRootSignature(m_waterFluidRoot);

        // 1. 256x256 GPU JFA SDF (shoreSDF + obsSDF + shoreNormal) amortized up to 3 passes/frame while keeping previous m_waterSdf valid
        if (jfaStepsToRun > 0)
        {
            PassName("CryMT WaterFluid JFA");
            const int jfaGridX = reset ? gx : m_waterFluidGrid[0];
            const int jfaGridY = reset ? gy : m_waterFluidGrid[1];
            const D3D12_GPU_VIRTUAL_ADDRESS cbJfaBase =
                fillCb(jfaGridX, jfaGridY, 0, 0, false, m_waterFluidSimTime + m_waterFluidAccum, 0.0f, 0u,
                       m_waterJfaOrigin, terrValidFlag, 0.0f);
            if (!cbJfaBase)
            {
                restoreVox();
                PassNameEnd();
                return;
            }
            for (int js = 0; js < jfaStepsToRun; js++)
            {
                const int stepIdx = m_waterJfaStepIdx;
                if (stepIdx == 0)
                {
                    m_waterJfaCur = 0;
                    fillTable(tableOff, m_waterFluidSrv[cur], false, g_nullSrv, m_waterExtraSrv[extCur], terrSrv,
                              g_nullSrv, g_nullSrv, g_nullSrv,
                              m_waterJfaUav[0], m_waterFluidNullUav, m_waterFluidNullUav, true);
                    if (m_waterTerrainReady)
                        Require(&m_waterTerrain, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterExtra[extCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterJfa[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidJfaSeedPso);
                    m_list->SetComputeRootConstantBufferView(0, cbJfaBase);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(32, 32, 1);
                    tableOff += 15;
                }
                else if (stepIdx >= 1 && stepIdx <= 8)
                {
                    const int stepPx = 128 >> (stepIdx - 1);
                    const D3D12_GPU_VIRTUAL_ADDRESS cbStep =
                        fillCb(jfaGridX, jfaGridY, 0, 0, false, m_waterFluidSimTime + m_waterFluidAccum,
                               0.0f, 0u, m_waterJfaOrigin, terrValidFlag, static_cast<float>(stepPx));
                    if (!cbStep)
                    {
                        restoreVox();
                        PassNameEnd();
                        return;
                    }
                    const int jfaNxt = m_waterJfaCur ^ 1;
                    fillTable(tableOff, m_waterJfaSrv[m_waterJfaCur], false, g_nullSrv, g_nullSrv, g_nullSrv,
                              g_nullSrv, g_nullSrv, g_nullSrv,
                              m_waterJfaUav[jfaNxt], m_waterFluidNullUav, m_waterFluidNullUav);
                    Require(&m_waterJfa[m_waterJfaCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterJfa[jfaNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidJfaStepPso);
                    m_list->SetComputeRootConstantBufferView(0, cbStep);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(32, 32, 1);
                    tableOff += 15;
                    m_waterJfaCur = jfaNxt;
                }
                else if (stepIdx == 9)
                {
                    const int jfaRes = m_waterJfaCur ^ 1;
                    fillTable(tableOff, m_waterJfaSrv[m_waterJfaCur], false, g_nullSrv, g_nullSrv, terrSrv,
                              g_nullSrv, g_nullSrv, g_nullSrv,
                              m_waterJfaUav[jfaRes], m_waterFluidNullUav, m_waterFluidNullUav);
                    if (m_waterTerrainReady)
                        Require(&m_waterTerrain, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterJfa[m_waterJfaCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterJfa[jfaRes], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidJfaResolvePso);
                    m_list->SetComputeRootConstantBufferView(0, cbJfaBase);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(32, 32, 1);
                    tableOff += 15;
                    m_waterJfaCur = jfaRes;
                }
                else
                {
                    fillTable(tableOff, m_waterJfaSrv[m_waterJfaCur], false, g_nullSrv, g_nullSrv, g_nullSrv,
                              g_nullSrv, g_nullSrv, g_nullSrv,
                              m_waterSdfUav, m_waterFluidNullUav, m_waterFluidNullUav);
                    Require(&m_waterJfa[m_waterJfaCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterSdf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidJfaNormPso);
                    m_list->SetComputeRootConstantBufferView(0, cbJfaBase);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(32, 32, 1);
                    tableOff += 15;
                    m_waterSdfOrigin[0] = m_waterJfaOrigin[0];
                    m_waterSdfOrigin[1] = m_waterJfaOrigin[1];
                    m_waterSdfValid = true;
                    m_waterSdfAge = 0;
                }
                m_waterJfaStepIdx = (stepIdx + 1) % 11;
            }
            PassNameEnd();
        }

        const bool haveSdfNow = (terrValidFlag > 0.5f && m_waterSdfValid);
        const D3D12_CPU_DESCRIPTOR_HANDLE sdfTickSrv = haveSdfNow ? m_waterSdfSrv : g_nullSrv;

        auto saveCursors = [&]() {
            m_waterFluidCur = cur;
            m_waterFluidVelCur = velCur;
            m_waterFluidExtraCur = extCur;
            m_waterFlowCur = flowCur;
            m_waterPressCur = pressCur;
        };

        bool ranPhase0 = false;
        if (plannedCount > 0)
            PassName("CryMT WaterFluid Sim");
        for (int pi = 0; pi < plannedCount; pi++)
        {
            const int phase = plannedPhases[pi];
            if (phase == 0)
            {
                const bool tickReset = reset && !ranPhase0;
                const int tickShiftX = (!tickReset) ? (gx - m_waterFluidGrid[0]) : 0;
                const int tickShiftY = (!tickReset) ? (gy - m_waterFluidGrid[1]) : 0;
                m_waterFluidGrid[0] = gx;
                m_waterFluidGrid[1] = gy;
                m_wfTickGrid[0] = gx;
                m_wfTickGrid[1] = gy;
                m_waterFluidSimTime += kFixedDt;
                m_wfTickSimTime = m_waterFluidSimTime;
                m_wfTickWarmup = m_waterFluidWarmup > 0 ? 1.0f : 0.0f;
                const uint32_t splashN = (!ranPhase0 && m_waterFluidWarmup == 0) ? wfSplashN : 0u;
                ranPhase0 = true;
                const D3D12_GPU_VIRTUAL_ADDRESS cbInit =
                    fillCb(m_wfTickGrid[0], m_wfTickGrid[1], tickShiftX, tickShiftY, tickReset,
                           m_wfTickSimTime, m_wfTickWarmup, splashN, m_waterTerrainOrigin, terrValidFlag);
                if (!cbInit)
                {
                    saveCursors();
                    restoreVox();
                    PassNameEnd();
                    return;
                }

                // 1. initStep
                const int nxtInit = cur ^ 1;
                const int velNxtInit = velCur ^ 1;
                const int extNxtInit = extCur ^ 1;
                fillTable(tableOff, m_waterFluidSrv[cur], true, m_waterVelSrv[velCur], m_waterExtraSrv[extCur], terrSrv,
                          g_nullSrv, g_nullSrv, g_nullSrv,
                          m_waterFluidUav[nxtInit], m_waterVelUav[velNxtInit], m_waterExtraUav[extNxtInit], true);
                Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterExtra[extCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFluid[nxtInit], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                Require(&m_waterVel[velNxtInit], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                Require(&m_waterExtra[extNxtInit], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_waterFluidInitPso);
                m_list->SetComputeRootConstantBufferView(0, cbInit);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(64, 64, 1);
                tableOff += 15;
                cur = nxtInit;
                velCur = velNxtInit;
                extCur = extNxtInit;

                // 2. 4x (fluxStep -> heightStep)
                for (int sub = 0; sub < 4; sub++)
                {
                    const int velNxt = velCur ^ 1;
                    fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterVelSrv[velCur], g_nullSrv, g_nullSrv,
                              g_nullSrv, g_nullSrv, g_nullSrv,
                              m_waterVelUav[velNxt], m_waterFluidNullUav, m_waterFluidNullUav);
                    Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterVel[velNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidFluxPso);
                    m_list->SetComputeRootConstantBufferView(0, cbInit);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(64, 64, 1);
                    tableOff += 15;
                    velCur = velNxt;

                    const int fNxt = cur ^ 1;
                    const int eNxt = extCur ^ 1;
                    fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterVelSrv[velCur], m_waterExtraSrv[extCur], g_nullSrv,
                              g_nullSrv, g_nullSrv, g_nullSrv,
                              m_waterFluidUav[fNxt], m_waterExtraUav[eNxt], m_waterFluidNullUav);
                    Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterExtra[extCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterFluid[fNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    Require(&m_waterExtra[eNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidHeightPso);
                    m_list->SetComputeRootConstantBufferView(0, cbInit);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(64, 64, 1);
                    tableOff += 15;
                    cur = fNxt;
                    extCur = eNxt;
                }
                m_wfTickPhase = 1;
            }
            else if (phase == 1)
            {
                const D3D12_GPU_VIRTUAL_ADDRESS cbNs =
                    fillCb(m_wfTickGrid[0], m_wfTickGrid[1], 0, 0, false, m_wfTickSimTime, m_wfTickWarmup, 0u,
                           m_waterSdfOrigin, haveSdfNow ? 1.0f : 0.0f);
                if (!cbNs)
                {
                    saveCursors();
                    restoreVox();
                    PassNameEnd();
                    return;
                }
                if (haveSdfNow)
                    Require(&m_waterSdf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                // 3a. nsStep
                const int flowNxt1 = flowCur ^ 1;
                fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterVelSrv[velCur], g_nullSrv, g_nullSrv,
                          sdfTickSrv, m_waterFlowSrv[flowCur], g_nullSrv,
                          m_waterFlowUav[flowNxt1], m_waterFluidNullUav, m_waterFluidNullUav);
                Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFlow[flowCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFlow[flowNxt1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_waterFluidNsStepPso);
                m_list->SetComputeRootConstantBufferView(0, cbNs);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(64, 64, 1);
                tableOff += 15;
                flowCur = flowNxt1;

                // 3b. nsDiv
                const int pressNxtDiv = pressCur ^ 1;
                fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterPressSrv[pressCur], g_nullSrv, g_nullSrv,
                          sdfTickSrv, m_waterFlowSrv[flowCur], g_nullSrv,
                          m_waterPressUav[pressNxtDiv], m_waterFluidNullUav, m_waterFluidNullUav);
                Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterPress[pressCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFlow[flowCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterPress[pressNxtDiv], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_waterFluidNsDivPso);
                m_list->SetComputeRootConstantBufferView(0, cbNs);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(64, 64, 1);
                tableOff += 15;
                pressCur = pressNxtDiv;

                // 3c-A. first 4x nsJacobi
                for (int ji = 0; ji < 4; ji++)
                {
                    const int pressNxt = pressCur ^ 1;
                    fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterPressSrv[pressCur], g_nullSrv, g_nullSrv,
                              sdfTickSrv, g_nullSrv, g_nullSrv,
                              m_waterPressUav[pressNxt], m_waterFluidNullUav, m_waterFluidNullUav);
                    Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterPress[pressCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterPress[pressNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidNsJacobiPso);
                    m_list->SetComputeRootConstantBufferView(0, cbNs);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(64, 64, 1);
                    tableOff += 15;
                    pressCur = pressNxt;
                }
                m_wfTickPhase = 2;
            }
            else
            {
                const D3D12_GPU_VIRTUAL_ADDRESS cbNs =
                    fillCb(m_wfTickGrid[0], m_wfTickGrid[1], 0, 0, false, m_wfTickSimTime, m_wfTickWarmup, 0u,
                           m_waterSdfOrigin, haveSdfNow ? 1.0f : 0.0f);
                if (!cbNs)
                {
                    saveCursors();
                    restoreVox();
                    PassNameEnd();
                    return;
                }
                if (haveSdfNow)
                    Require(&m_waterSdf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                // 3c-B. remaining 4x nsJacobi
                for (int ji = 4; ji < 8; ji++)
                {
                    const int pressNxt = pressCur ^ 1;
                    fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterPressSrv[pressCur], g_nullSrv, g_nullSrv,
                              sdfTickSrv, g_nullSrv, g_nullSrv,
                              m_waterPressUav[pressNxt], m_waterFluidNullUav, m_waterFluidNullUav);
                    Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterPress[pressCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Require(&m_waterPress[pressNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    FlushBarriers();
                    m_list->SetPipelineState(m_waterFluidNsJacobiPso);
                    m_list->SetComputeRootConstantBufferView(0, cbNs);
                    m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                    m_list->Dispatch(64, 64, 1);
                    tableOff += 15;
                    pressCur = pressNxt;
                }

                // 3d. nsProject
                const int flowNxt2 = flowCur ^ 1;
                fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterPressSrv[pressCur], m_waterExtraSrv[extCur], g_nullSrv,
                          sdfTickSrv, m_waterFlowSrv[flowCur], g_nullSrv,
                          m_waterFlowUav[flowNxt2], m_waterFluidNullUav, m_waterFluidNullUav);
                Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterPress[pressCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterExtra[extCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFlow[flowCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFlow[flowNxt2], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_waterFluidNsProjPso);
                m_list->SetComputeRootConstantBufferView(0, cbNs);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(64, 64, 1);
                tableOff += 15;
                flowCur = flowNxt2;

                // 3e. foamAdvectFwd -> foamStep (BFECC / MacCormack)
                fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterVelSrv[velCur], g_nullSrv, g_nullSrv,
                          sdfTickSrv, m_waterFlowSrv[flowCur], g_nullSrv,
                          m_waterFoamTmpUav, m_waterFluidNullUav, m_waterFluidNullUav);
                Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFlow[flowCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFoamTmp, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_waterFluidFoamFwdPso);
                m_list->SetComputeRootConstantBufferView(0, cbNs);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(64, 64, 1);
                tableOff += 15;

                const int fNxtFoam = cur ^ 1;
                const int eNxtFoam = extCur ^ 1;
                fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterVelSrv[velCur], m_waterExtraSrv[extCur], g_nullSrv,
                          sdfTickSrv, m_waterFlowSrv[flowCur], m_waterFoamTmpSrv,
                          m_waterFluidUav[fNxtFoam], m_waterExtraUav[eNxtFoam], m_waterFluidNullUav);
                Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterExtra[extCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFlow[flowCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFoamTmp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_waterFluid[fNxtFoam], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                Require(&m_waterExtra[eNxtFoam], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_waterFluidFoamPso);
                m_list->SetComputeRootConstantBufferView(0, cbNs);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(64, 64, 1);
                tableOff += 15;
                cur = fNxtFoam;
                extCur = eNxtFoam;

                if (m_waterFluidWarmup > 0)
                    m_waterFluidWarmup--;
                if (terrValidFlag > 0.5f && m_waterJfaStepIdx == 0)
                    m_waterSdfAge++;
                m_wfTickPhase = 0;
            }
        }
        if (plannedCount > 0)
            PassNameEnd();

        saveCursors();

        // 4. build (every rendered frame so eye-relative grid origin stays exact on 145+ FPS even when ticks == 0)
        const D3D12_GPU_VIRTUAL_ADDRESS cbBuild =
            fillCb(m_waterFluidGrid[0], m_waterFluidGrid[1], 0, 0, false, m_waterFluidSimTime + m_waterFluidAccum, 0.0f, 0u,
                   m_waterSdfOrigin, haveSdfNow ? 1.0f : 0.0f);
        if (!cbBuild)
        {
            restoreVox();
            return;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE sdfSrv = (terrValidFlag > 0.5f && m_waterSdfValid) ? m_waterSdfSrv : g_nullSrv;
        fillTable(tableOff, m_waterFluidSrv[cur], false, m_waterVelSrv[velCur], m_waterExtraSrv[extCur], g_nullSrv,
                  sdfSrv, m_waterFlowSrv[flowCur], m_waterPressSrv[pressCur],
                  m_waterFluidOutUav, m_waterFluidNullUav, m_waterFluidNullUav);
        Require(&m_waterFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_waterVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_waterExtra[extCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_waterFlow[flowCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_waterPress[pressCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (terrValidFlag > 0.5f && m_waterSdfValid)
            Require(&m_waterSdf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_waterFluidOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetPipelineState(m_waterFluidBuildPso);
        m_list->SetComputeRootConstantBufferView(0, cbBuild);
        m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
        m_list->Dispatch(64, 64, 1);

        restoreVox();
        Require(&m_waterFluidOut, kSrvState);
        FlushBarriers();
        RestoreListState();

        m_waterFluidPrevEye[0] = eye[0];
        m_waterFluidPrevEye[1] = eye[1];
        if (actorValidFlag > 0.5f)
        {
            m_waterFluidPrevActor[0] = m_giActorPos[0];
            m_waterFluidPrevActor[1] = m_giActorPos[1];
            m_waterFluidPrevActorValid = true;
        }
        else
        {
            m_waterFluidPrevActorValid = false;
        }
        m_waterFluidPrevLevel = m_giOceanLevel;
        m_waterFluidPrevRange = windowMeters;
        m_waterFluidRtW = rt->width;
        m_waterFluidRtH = rt->height;
        m_waterFluidValid = true;
        if (ranPhase0)
            m_waterSplashConsumedFrame = m_frame;
        m_waterFluidFrame = m_frame;
        m_waterFluidTarget = m_rtv[0]->info;
        m_stats.waterFluidRuns++;
    }

    bool EnsureRiverFluidPipeline()
    {
        if (m_riverInitPso && m_riverFluxPso && m_riverHeightPso && m_riverNsDivPso &&
            m_riverNsJacobiPso && m_riverNsProjPso && m_riverFoamFwdPso && m_riverFoamStepPso && m_riverBuildPso &&
            m_riverJfaSeedPso && m_riverJfaStepPso && m_riverJfaResolvePso)
            return true;
        if (m_riverFluidFailed)
            return false;
        if (!EnsureWaterFluidPipeline() || !m_waterFluidRoot)
            return false;
        m_riverFluidFailed = true;

        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile)
            return false;

        auto compileCs = [&](const char* entry, ID3DBlob** out) -> bool {
            ID3DBlob* errors = nullptr;
            const HRESULT hr = compile(kRiverFluidShader, strlen(kRiverFluidShader), "CryMT_RiverFluid", nullptr, nullptr, entry, "cs_5_0",
                                       1 << 15, 0, out, &errors);
            if (FAILED(hr))
            {
                Log("river fluid %s shader: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                return false;
            }
            if (errors)
                errors->Release();
            return true;
        };

        ID3DBlob* initCode = nullptr;
        ID3DBlob* fluxCode = nullptr;
        ID3DBlob* heightCode = nullptr;
        ID3DBlob* nsDivCode = nullptr;
        ID3DBlob* nsJacCode = nullptr;
        ID3DBlob* nsProjCode = nullptr;
        ID3DBlob* foamFwdCode = nullptr;
        ID3DBlob* foamStepCode = nullptr;
        ID3DBlob* buildCode = nullptr;
        ID3DBlob* jfaSeedCode = nullptr;
        ID3DBlob* jfaStepCode = nullptr;
        ID3DBlob* jfaResCode = nullptr;
        if (!compileCs("riverInit", &initCode) || !compileCs("riverFlux", &fluxCode) ||
            !compileCs("riverHeight", &heightCode) || !compileCs("riverNsDiv", &nsDivCode) ||
            !compileCs("riverNsJacobi", &nsJacCode) || !compileCs("riverNsProject", &nsProjCode) ||
            !compileCs("riverFoamAdvectFwd", &foamFwdCode) || !compileCs("riverFoamStep", &foamStepCode) ||
            !compileCs("riverBuild", &buildCode) || !compileCs("riverJfaSeed", &jfaSeedCode) ||
            !compileCs("riverJfaStep", &jfaStepCode) || !compileCs("riverJfaResolve", &jfaResCode))
        {
            for (ID3DBlob* b : {initCode, fluxCode, heightCode, nsDivCode, nsJacCode, nsProjCode, foamFwdCode, foamStepCode, buildCode,
                                jfaSeedCode, jfaStepCode, jfaResCode})
                if (b) b->Release();
            return false;
        }

        HRESULT hr = S_OK;
        auto createPso = [&](ID3DBlob* code, ID3D12PipelineState*& dst) {
            if (FAILED(hr) || dst)
                return;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_waterFluidRoot;
            pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&dst));
        };
        createPso(initCode, m_riverInitPso);
        createPso(fluxCode, m_riverFluxPso);
        createPso(heightCode, m_riverHeightPso);
        createPso(nsDivCode, m_riverNsDivPso);
        createPso(nsJacCode, m_riverNsJacobiPso);
        createPso(nsProjCode, m_riverNsProjPso);
        createPso(foamFwdCode, m_riverFoamFwdPso);
        createPso(foamStepCode, m_riverFoamStepPso);
        createPso(buildCode, m_riverBuildPso);
        createPso(jfaSeedCode, m_riverJfaSeedPso);
        createPso(jfaStepCode, m_riverJfaStepPso);
        createPso(jfaResCode, m_riverJfaResolvePso);
        for (ID3DBlob* b : {initCode, fluxCode, heightCode, nsDivCode, nsJacCode, nsProjCode, foamFwdCode, foamStepCode, buildCode,
                            jfaSeedCode, jfaStepCode, jfaResCode})
            b->Release();

        if (FAILED(hr) || !m_riverInitPso || !m_riverFluxPso || !m_riverHeightPso || !m_riverNsDivPso ||
            !m_riverNsJacobiPso || !m_riverNsProjPso || !m_riverFoamFwdPso || !m_riverFoamStepPso || !m_riverBuildPso ||
            !m_riverJfaSeedPso || !m_riverJfaStepPso || !m_riverJfaResolvePso)
        {
            Log("river fluid pipeline: 0x%08x", static_cast<unsigned>(hr));
            for (ID3D12PipelineState** p : {&m_riverInitPso, &m_riverFluxPso, &m_riverHeightPso, &m_riverNsDivPso,
                                            &m_riverNsJacobiPso, &m_riverNsProjPso, &m_riverFoamFwdPso, &m_riverFoamStepPso,
                                            &m_riverBuildPso, &m_riverJfaSeedPso, &m_riverJfaStepPso, &m_riverJfaResolvePso})
            {
                if (*p)
                {
                    (*p)->Release();
                    *p = nullptr;
                }
            }
            ReleaseRiverJfaAndResources();
            return false;
        }
        m_riverFluidFailed = false;
        return true;
    }

    void RunRiverFluid()
    {
        const auto* rt = m_rtv[0] ? static_cast<const TextureCore*>(m_rtv[0]->info) : nullptr;
        if (!rt || rt->width != m_giFullW || rt->height != m_giFullH || !SceneColourLike(m_rtv[0]->info))
            return;
        const GiSettings& s = Gi();
        if (!s.on || s.waterFluid <= 0 || !m_giHaveCamera || !m_giNearWaterValid || m_riverFluidFailed ||
            m_zTargetFrame != m_frame || !m_zTarget || !m_zTarget->res || m_zTarget->samples != 1)
            return;
        if (m_giOceanLevel > -1e5f && std::fabs(m_giNearWaterZ - m_giOceanLevel) <= 1.0f)
            return;
        m_riverFluidTriedFrame = m_frame;
        if (!EnsureRiverFluidPipeline())
            return;

        auto allocTex = [](TextureCore& t, D3D12_CPU_DESCRIPTOR_HANDLE& srv, D3D12_CPU_DESCRIPTOR_HANDLE* uav, UINT w, UINT h,
                           DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT,
                           D3D12_RESOURCE_STATES initState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            if (t.res)
                return true;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initState, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
            {
                t.res = nullptr;
                return false;
            }
            t.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            t.width = w;
            t.height = h;
            t.depthOrArray = 1;
            t.format = fmt;
            t.samples = 1;
            t.mips = 1;
            t.state = initState;
            if (!srv.ptr)
                srv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(t.res, nullptr, srv);
            if (uav)
            {
                if (!uav->ptr)
                    *uav = g_srvCpu.Alloc();
                g.dev->CreateUnorderedAccessView(t.res, nullptr, nullptr, *uav);
            }
            return true;
        };
        if (!allocTex(m_riverFluid[0], m_riverFluidSrv[0], &m_riverFluidUav[0], 256, 256) ||
            !allocTex(m_riverFluid[1], m_riverFluidSrv[1], &m_riverFluidUav[1], 256, 256) ||
            !allocTex(m_riverVel[0], m_riverVelSrv[0], &m_riverVelUav[0], 256, 256) ||
            !allocTex(m_riverVel[1], m_riverVelSrv[1], &m_riverVelUav[1], 256, 256) ||
            !allocTex(m_riverPress[0], m_riverPressSrv[0], &m_riverPressUav[0], 256, 256) ||
            !allocTex(m_riverPress[1], m_riverPressSrv[1], &m_riverPressUav[1], 256, 256) ||
            !allocTex(m_riverFoamTmp, m_riverFoamTmpSrv, &m_riverFoamTmpUav, 256, 256) ||
            !allocTex(m_riverJfa[0], m_riverJfaSrv[0], &m_riverJfaUav[0], 128, 128, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_riverJfa[1], m_riverJfaSrv[1], &m_riverJfaUav[1], 128, 128, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_riverObsSdf, m_riverObsSdfSrv, &m_riverObsSdfUav, 128, 128, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            !allocTex(m_riverField, m_riverFieldSrv, nullptr, 64, 64, DXGI_FORMAT_R32G32B32A32_FLOAT,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
            !allocTex(m_riverFluidOut, m_riverFluidOutSrv, &m_riverFluidOutUav, 256, 772))
        {
            ReleaseRiverJfaAndResources();
            return;
        }

        UploadWaterTerrainIfNeeded();

        static float fieldCpu[64 * 64 * 4];
        bool fieldChanged = false;
        int fieldOrig[2] = {};
        const bool haveField = CryMTGetRiverField(m_riverFieldSerial, fieldOrig, fieldCpu, fieldChanged);
        if (haveField && (fieldChanged || !m_riverFieldReady))
        {
            const UploadAlloc up = FrameUpload(64 * 64 * 16, 512);
            if (up.cpu)
            {
                for (int row = 0; row < 64; row++)
                    memcpy(static_cast<uint8_t*>(up.cpu) + row * 1024, fieldCpu + row * 64 * 4, 64 * 4 * sizeof(float));
                Require(&m_riverField, D3D12_RESOURCE_STATE_COPY_DEST);
                FlushBarriers();
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = m_riverField.res;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.pResource = up.res;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Offset = up.offset;
                src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 64, 1, 1024};
                m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                Require(&m_riverField, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                m_riverFieldOrigin[0] = fieldOrig[0];
                m_riverFieldOrigin[1] = fieldOrig[1];
                m_riverFieldReady = true;

                int wetC = 0, physC = 0, slopeC = 0;
                float avgSpd = 0.0f;
                CryMTGetRiverFieldStats(wetC, physC, slopeC, avgSpd);
                if (m_riverFieldLastWet < 0 || std::abs(wetC - m_riverFieldLastWet) > 8 || std::abs(slopeC - m_riverFieldLastSlope) > 8)
                {
                    Log("river field: origin=%d,%d wet=%d phys=%d slope=%d avgSpd=%.2f",
                        fieldOrig[0], fieldOrig[1], wetC, physC, slopeC, avgSpd);
                    m_riverFieldLastWet = wetC;
                    m_riverFieldLastSlope = slopeC;
                }
            }
        }

        double eye[3];
        CameraPlace(m_giView, m_giCamPos, eye);
        constexpr float windowMeters = 64.0f;
        constexpr float cellMeters = windowMeters / 256.0f;
        const int gx = static_cast<int>(std::floor(eye[0] / cellMeters)) - 128;
        const int gy = static_cast<int>(std::floor(eye[1] / cellMeters)) - 128;
        int shiftX = 0, shiftY = 0;

        const bool hardReset = !m_riverFluidValid || std::fabs(m_giNearWaterZ - m_riverFluidPrevLevel) > 12.0f;
        const bool softPause = (m_riverFluidFrame == ~0ull) || (m_frame > m_riverFluidFrame + 2) ||
                               (m_giFrameTime > 0.10f) || (rt->width != m_riverFluidRtW) || (rt->height != m_riverFluidRtH);
        bool reset = hardReset;
        if (!reset)
        {
            shiftX = gx - m_riverFluidGrid[0];
            shiftY = gy - m_riverFluidGrid[1];
            if (std::abs(shiftX) >= 48 || std::abs(shiftY) >= 48)
                reset = true;
        }
        if (reset)
        {
            m_riverFluidWarmup = 3;
            m_riverObsSdfValid = false;
            m_riverObsSdfAge = 0;
        }
        else if (softPause)
            m_riverFluidWarmup = std::max(m_riverFluidWarmup, 2);

        const float dt = std::min(std::max(m_giFrameTime > 0.0f ? m_giFrameTime : (1.0f / 60.0f), 1.0f / 240.0f), 1.0f / 20.0f);
        float velX = 0.0f, velY = 0.0f;
        if (!reset && !softPause)
        {
            velX = static_cast<float>((eye[0] - m_riverFluidPrevEye[0]) / dt);
            velY = static_cast<float>((eye[1] - m_riverFluidPrevEye[1]) / dt);
        }

        constexpr float kFixedDt = 1.0f / 60.0f;
        constexpr float kSubDt = kFixedDt * 0.5f;
        int ticks = 0;
        if (reset)
        {
            ticks = 1;
            m_riverFluidAccum = 0.0f;
            m_riverFluidSimTime = 0.0f;
            m_riverFluidGrid[0] = gx;
            m_riverFluidGrid[1] = gy;
        }
        else
        {
            m_riverFluidAccum = std::min(m_riverFluidAccum + dt, kFixedDt * 2.5f);
            while (m_riverFluidAccum >= kFixedDt && ticks < 2)
            {
                m_riverFluidAccum -= kFixedDt;
                ticks++;
            }
        }

        float actorRelX = 0.0f, actorRelY = 0.0f, actorVelX = velX, actorVelY = velY;
        float actorHAbove = static_cast<float>(eye[2] - m_giNearWaterZ);
        float actorValidFlag = 0.0f;
        if (m_giActorPosValid)
        {
            const float adx = static_cast<float>(m_giActorPos[0] - eye[0]);
            const float ady = static_cast<float>(m_giActorPos[1] - eye[1]);
            const float adz = static_cast<float>(m_giActorPos[2] - eye[2]);
            if (std::isfinite(adx) && std::isfinite(ady) && std::isfinite(adz) && (adx * adx + ady * ady) < 144.0f)
            {
                actorRelX = adx;
                actorRelY = ady;
                actorHAbove = static_cast<float>(m_giActorPos[2] - m_giNearWaterZ);
                actorValidFlag = 1.0f;
                if (!reset && !softPause && m_riverFluidPrevActorValid)
                {
                    actorVelX = static_cast<float>((m_giActorPos[0] - m_riverFluidPrevActor[0]) / dt);
                    actorVelY = static_cast<float>((m_giActorPos[1] - m_riverFluidPrevActor[1]) / dt);
                }
            }
        }
        const float pSpeed = std::sqrt(actorVelX * actorVelX + actorVelY * actorVelY);
        const float vehBoost = std::min(std::max((pSpeed - 5.5f) / 3.5f, 0.0f), 1.0f);
        const float hMax = 3.4f + vehBoost * 1.4f;
        const float minW = (actorValidFlag > 0.5f) ? -1.8f : -1.0f;
        const float maxW = (actorValidFlag > 0.5f) ? ((vehBoost > 0.5f) ? 1.25f : 0.22f) : hMax;
        const float inWater = (actorHAbove > minW && actorHAbove < maxW)
                                  ? std::min(1.0f, std::max(0.0f, (maxW - actorHAbove) / ((actorValidFlag > 0.5f) ? 0.30f : 1.4f)))
                                  : 0.0f;
        const float normalGain = s.waterFluidStrength * (s.waterFluid == 2 ? 0.85f : 0.58f);
        const float foamGain = s.waterFluidFoam * (s.waterFluid == 2 ? 1.15f : 0.88f);
        const float rainGain = (m_rainSeenFrame != ~0ull && m_frame <= m_rainSeenFrame + 4) ? 1.0f : 0.0f;

        float rFlowX = m_giNearWaterFlow[0], rFlowY = m_giNearWaterFlow[1];
        const float rFlowLen = std::sqrt(rFlowX * rFlowX + rFlowY * rFlowY);
        if (rFlowLen > 18.0f)
        {
            rFlowX *= 18.0f / rFlowLen;
            rFlowY *= 18.0f / rFlowLen;
        }

        float vp[16] = {};
        for (int r = 0; r < 4; r++)
        {
            for (int c = 0; c < 4; c++)
            {
                float v = 0.0f;
                if (r < 3)
                {
                    for (int k = 0; k < 3; k++)
                        v += m_giView[r * 4 + k] * m_giProj[k * 4 + c];
                }
                else
                {
                    v = m_giProj[12 + c];
                }
                vp[r * 4 + c] = v;
            }
        }

        static constexpr float kDamps[3] = {0.06f, 0.10f, 0.16f};
        const float damp = kDamps[std::min(std::max(s.waterFluidDamp, 0), 2)];
        const ResourceInfo* hwInfo = (m_dsv && m_dsv->info && !m_dsv->info->buffer) ? m_dsv->info : m_giSceneDepth;
        TextureCore* hwDepth = (hwInfo && !hwInfo->buffer) ? static_cast<TextureCore*>(const_cast<ResourceInfo*>(hwInfo)) : nullptr;
        if (hwDepth && (hwDepth->width != m_zTarget->width || hwDepth->height != m_zTarget->height || hwDepth->samples != 1 || !hwDepth->res))
            hwDepth = nullptr;

        bool haveVoxL[3] = {};
        for (int l = 0; l < 3; l++)
            haveVoxL[l] = m_voxValid && Gi().geometry && m_voxOcc[l] && (m_voxPrevGrid[l][0] > -(1 << 20));
        const bool anyVox = haveVoxL[0] || haveVoxL[1] || haveVoxL[2];

        float rfSplashes[8][4] = {};
        uint32_t rfSplashN = 0;
        if (m_riverSplashConsumedFrame != m_frame && m_riverFluidWarmup == 0)
        {
            for (uint32_t k = 0; k < m_giSplashCount && rfSplashN < 8u; k++)
            {
                if (std::fabs(m_giSplashZ[k] - m_giNearWaterZ) < 2.5f)
                {
                    memcpy(rfSplashes[rfSplashN], m_giSplashes[k], 4 * sizeof(float));
                    rfSplashN++;
                }
            }
        }

        auto fillCb = [&](int gridX, int gridY, int sx, int sy, bool rst, float simTime, float warmupFlag, uint32_t splashN,
                          float jfaStepPx = 0.0f, float obsSdfValidFlag = 0.0f) -> D3D12_GPU_VIRTUAL_ADDRESS {
            const UploadAlloc up = FrameUpload(512, 256);
            if (!up.cpu)
                return 0;
            auto* f = reinterpret_cast<float*>(up.cpu);
            memset(f, 0, 512);
            memcpy(f, vp, 16 * sizeof(float));
            f[16] = static_cast<float>(gridX * static_cast<double>(cellMeters) - eye[0]);
            f[17] = static_cast<float>(gridY * static_cast<double>(cellMeters) - eye[1]);
            f[18] = cellMeters;
            f[19] = static_cast<float>(m_giNearWaterZ - eye[2]);
            f[20] = static_cast<float>(sx);
            f[21] = static_cast<float>(sy);
            f[22] = m_giFarZ;
            f[23] = rst ? 1.0f : 0.0f;
            f[24] = kSubDt;
            f[25] = 0.0f;
            f[26] = damp;
            f[27] = simTime;
            f[28] = actorVelX;
            f[29] = actorVelY;
            f[30] = inWater;
            f[31] = hwDepth ? 1.0f : 0.0f;
            f[32] = normalGain;
            f[33] = foamGain;
            f[34] = static_cast<float>(s.waterFluid);
            f[35] = 4245.0f;
            f[36] = m_giShift[0];
            f[37] = m_giShift[1];
            f[38] = static_cast<float>(eye[0]);
            f[39] = static_cast<float>(eye[1]);
            f[40] = kFixedDt;
            f[41] = warmupFlag;
            f[42] = static_cast<float>(s.riverStyle);
            f[43] = s.waterFluidVort;
            f[44] = rFlowX;
            f[45] = rFlowY;
            f[46] = rFlowLen;
            f[47] = rainGain;
            f[51] = static_cast<float>(splashN);
            for (uint32_t k = 0; k < splashN; k++)
            {
                f[52 + k * 4 + 0] = static_cast<float>(rfSplashes[k][0] - eye[0]);
                f[52 + k * 4 + 1] = static_cast<float>(rfSplashes[k][1] - eye[1]);
                f[52 + k * 4 + 2] = rfSplashes[k][2];
                f[52 + k * 4 + 3] = rfSplashes[k][3];
            }
            f[84] = static_cast<float>(m_waterTerrainOrigin[0] - eye[0]);
            f[85] = static_cast<float>(m_waterTerrainOrigin[1] - eye[1]);
            f[86] = 1.0f / 128.0f;
            f[87] = m_waterTerrainReady ? 1.0f : 0.0f;
            f[88] = m_giOceanLevel;
            f[89] = jfaStepPx;
            f[90] = obsSdfValidFlag;
            f[91] = m_giNearWaterZ;
            for (int l = 0; l < 3; l++)
            {
                f[92 + l * 4 + 0] = static_cast<float>(m_voxPrevGrid[l][0]);
                f[92 + l * 4 + 1] = static_cast<float>(m_voxPrevGrid[l][1]);
                f[92 + l * 4 + 2] = static_cast<float>(m_voxPrevGrid[l][2]);
                f[92 + l * 4 + 3] = haveVoxL[l] ? (Gi().voxelSize * static_cast<float>(1 << l)) : 0.0f;
            }
            f[104] = static_cast<float>(m_riverFieldOrigin[0] - eye[0]);
            f[105] = static_cast<float>(m_riverFieldOrigin[1] - eye[1]);
            f[106] = 1.0f / 64.0f;
            f[107] = m_riverFieldReady ? 1.0f : 0.0f;
            f[108] = actorRelX;
            f[109] = actorRelY;
            f[110] = actorValidFlag;
            f[111] = 0.0f;
            return up.res->GetGPUVirtualAddress() + up.offset;
        };

        const bool runRiverJfa = reset || !m_riverObsSdfValid || fieldChanged || std::abs(shiftX) >= 4 || std::abs(shiftY) >= 4 || m_riverObsSdfAge >= 4;
        const UINT neededDescs = static_cast<UINT>((runRiverJfa ? 9 : 0) + ticks * 15 + 1) * 15u;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        if (!m_srvRing.TryAlloc(neededDescs, cpu, gpu))
        {
            PollFence();
            m_srvRing.Reclaim();
            while (!m_srvRing.TryAlloc(neededDescs, cpu, gpu))
            {
                Submit();
                WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                PollFence();
                m_srvRing.Reclaim();
            }
        }
        auto at = [&](int idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + idx * g.srvInc}; };
        auto gpuAt = [&](int idx) { return D3D12_GPU_DESCRIPTOR_HANDLE{gpu.ptr + idx * g.srvInc}; };

        D3D12_SHADER_RESOURCE_VIEW_DESC zSd{};
        zSd.Format = DXGI_FORMAT_R32_FLOAT;
        zSd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        zSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        zSd.Texture2D.MipLevels = 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC voxSd{};
        voxSd.Format = DXGI_FORMAT_R32_UINT;
        voxSd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        voxSd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        voxSd.Texture3D.MipLevels = 1;

        auto fillTable = [&](int base, D3D12_CPU_DESCRIPTOR_HANDLE t0, bool t1IsZ, D3D12_CPU_DESCRIPTOR_HANDLE t2,
                             D3D12_CPU_DESCRIPTOR_HANDLE u0, D3D12_CPU_DESCRIPTOR_HANDLE u1, bool bindVox = false,
                             D3D12_CPU_DESCRIPTOR_HANDLE pressSrv = {}, D3D12_CPU_DESCRIPTOR_HANDLE foamTmpSrv = {},
                             D3D12_CPU_DESCRIPTOR_HANDLE u2 = {}, bool bindObsSdf = true) {
            g.dev->CopyDescriptorsSimple(1, at(base + 0), t0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (t1IsZ)
                g.dev->CreateShaderResourceView(m_zTarget->res, &zSd, at(base + 1));
            else
                g.dev->CopyDescriptorsSimple(1, at(base + 1), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 2), t2, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (int k = 3; k <= 8; k++)
            {
                if (k == 3 && m_riverFieldReady && m_riverFieldSrv.ptr)
                    g.dev->CopyDescriptorsSimple(1, at(base + 3), m_riverFieldSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                else if (k == 4 && m_waterTerrainReady && m_waterTerrainSrv.ptr)
                    g.dev->CopyDescriptorsSimple(1, at(base + 4), m_waterTerrainSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                else if (k == 5 && pressSrv.ptr)
                    g.dev->CopyDescriptorsSimple(1, at(base + 5), pressSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                else if (k == 6 && t1IsZ && hwDepth)
                {
                    D3D12_SHADER_RESOURCE_VIEW_DESC hd = zSd;
                    hd.Format = DepthSrvFormat(hwDepth->format);
                    g.dev->CreateShaderResourceView(hwDepth->res, &hd, at(base + 6));
                }
                else if (k == 7 && foamTmpSrv.ptr)
                    g.dev->CopyDescriptorsSimple(1, at(base + 7), foamTmpSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                else if (k == 8 && bindObsSdf && m_riverObsSdfValid && m_riverObsSdfSrv.ptr)
                    g.dev->CopyDescriptorsSimple(1, at(base + 8), m_riverObsSdfSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                else
                    g.dev->CopyDescriptorsSimple(1, at(base + k), g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            for (int l = 0; l < 3; l++)
            {
                if (bindVox && haveVoxL[l])
                    g.dev->CreateShaderResourceView(m_voxOcc[l], &voxSd, at(base + 9 + l));
                else
                    g.dev->CopyDescriptorsSimple(1, at(base + 9 + l), m_waterFluidNullVoxSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            g.dev->CopyDescriptorsSimple(1, at(base + 12), u0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 13), u1, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, at(base + 14), u2.ptr ? u2 : m_waterFluidNullUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        };

        int cur = m_riverFluidCur & 1;
        int velCur = m_riverFluidVelCur & 1;
        int pCur = m_riverPressCur & 1;
        int tableOff = 0;
        bool voxInSrv[3] = {};
        if (anyVox && (ticks > 0 || runRiverJfa))
        {
            for (int l = 0; l < 3; l++)
            {
                if (haveVoxL[l])
                {
                    m_barriers.push_back(Transition(m_voxOcc[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                    voxInSrv[l] = true;
                }
            }
        }
        auto restoreVox = [&]() {
            bool anyToRestore = false;
            for (int l = 0; l < 3; l++)
            {
                if (voxInSrv[l])
                {
                    m_barriers.push_back(Transition(m_voxOcc[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                    voxInSrv[l] = false;
                    anyToRestore = true;
                }
            }
            if (anyToRestore)
                FlushBarriers();
        };

        if (ticks > 0 || runRiverJfa)
        {
            if (m_waterTerrainReady)
                Require(&m_waterTerrain, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (m_riverFieldReady)
                Require(&m_riverField, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (ticks > 0)
        {
            Require(m_zTarget, kSrvState);
            if (hwDepth)
                Require(hwDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        m_list->SetComputeRootSignature(m_waterFluidRoot);

        // 128x128 GPU JFA SDF (obsSDF + obsGrad + bankSDF) before ticks so riverInit/riverFlux/riverFoamStep read synced obstacle distances
        if (runRiverJfa)
        {
            const int jfaGridX = (ticks > 0 || reset) ? gx : m_riverFluidGrid[0];
            const int jfaGridY = (ticks > 0 || reset) ? gy : m_riverFluidGrid[1];
            const int jfaShiftX = (ticks > 0 && !reset) ? shiftX : 0;
            const int jfaShiftY = (ticks > 0 && !reset) ? shiftY : 0;
            const D3D12_GPU_VIRTUAL_ADDRESS cbJfaBase =
                fillCb(jfaGridX, jfaGridY, jfaShiftX, jfaShiftY, reset, m_riverFluidSimTime + m_riverFluidAccum, 0.0f, 0u, 0.0f, 0.0f);
            if (!cbJfaBase)
            {
                restoreVox();
                return;
            }
            fillTable(tableOff, m_riverFluidSrv[cur], false, g_nullSrv, m_riverJfaUav[0], m_waterFluidNullUav, true, {}, {}, {}, false);
            Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverJfa[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetPipelineState(m_riverJfaSeedPso);
            m_list->SetComputeRootConstantBufferView(0, cbJfaBase);
            m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
            m_list->Dispatch(16, 16, 1);
            tableOff += 15;

            int jfaCur = 0;
            for (int stepPx = 64; stepPx >= 1; stepPx >>= 1)
            {
                const D3D12_GPU_VIRTUAL_ADDRESS cbStep =
                    fillCb(jfaGridX, jfaGridY, jfaShiftX, jfaShiftY, reset, m_riverFluidSimTime + m_riverFluidAccum, 0.0f, 0u,
                           static_cast<float>(stepPx), 0.0f);
                if (!cbStep)
                {
                    restoreVox();
                    return;
                }
                const int jfaNxt = jfaCur ^ 1;
                fillTable(tableOff, m_riverJfaSrv[jfaCur], false, g_nullSrv, m_riverJfaUav[jfaNxt], m_waterFluidNullUav, false, {}, {}, {}, false);
                Require(&m_riverJfa[jfaCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverJfa[jfaNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_riverJfaStepPso);
                m_list->SetComputeRootConstantBufferView(0, cbStep);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(16, 16, 1);
                tableOff += 15;
                jfaCur = jfaNxt;
            }

            fillTable(tableOff, m_riverJfaSrv[jfaCur], false, g_nullSrv, m_riverObsSdfUav, m_waterFluidNullUav, false, {}, {}, {}, false);
            Require(&m_riverJfa[jfaCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverObsSdf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetPipelineState(m_riverJfaResolvePso);
            m_list->SetComputeRootConstantBufferView(0, cbJfaBase);
            m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
            m_list->Dispatch(16, 16, 1);
            tableOff += 15;

            m_riverObsSdfValid = true;
            m_riverObsSdfAge = 0;
        }
        else
        {
            m_riverObsSdfAge++;
        }

        if (m_riverObsSdfValid && ticks > 0)
            Require(&m_riverObsSdf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        const float obsSdfValidFlag = m_riverObsSdfValid ? 1.0f : 0.0f;

        for (int t = 0; t < ticks; t++)
        {
            const bool tickReset = reset && (t == 0);
            const int tickShiftX = (t == 0 && !reset) ? shiftX : 0;
            const int tickShiftY = (t == 0 && !reset) ? shiftY : 0;
            if (t == 0)
            {
                m_riverFluidGrid[0] = gx;
                m_riverFluidGrid[1] = gy;
            }
            m_riverFluidSimTime += kFixedDt;
            const float warmupFlag = m_riverFluidWarmup > 0 ? 1.0f : 0.0f;
            const uint32_t splashN = (t == 0 && m_riverFluidWarmup == 0) ? rfSplashN : 0u;
            const D3D12_GPU_VIRTUAL_ADDRESS cbTick =
                fillCb(gx, gy, tickShiftX, tickShiftY, tickReset, m_riverFluidSimTime, warmupFlag, splashN, 0.0f, obsSdfValidFlag);
            if (!cbTick)
            {
                restoreVox();
                return;
            }

            const int nxtInit = cur ^ 1;
            const int velNxtInit = velCur ^ 1;
            const int pNxtInit = pCur ^ 1;
            fillTable(tableOff, m_riverFluidSrv[cur], true, m_riverVelSrv[velCur], m_riverFluidUav[nxtInit], m_riverVelUav[velNxtInit], true,
                      m_riverPressSrv[pCur], {}, m_riverPressUav[pNxtInit]);
            Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverPress[pCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverFluid[nxtInit], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Require(&m_riverVel[velNxtInit], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Require(&m_riverPress[pNxtInit], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetPipelineState(m_riverInitPso);
            m_list->SetComputeRootConstantBufferView(0, cbTick);
            m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
            m_list->Dispatch(32, 32, 1);
            tableOff += 15;
            cur = nxtInit;
            velCur = velNxtInit;
            pCur = pNxtInit;

            for (int sub = 0; sub < 2; sub++)
            {
                const int velNxt = velCur ^ 1;
                fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverVelUav[velNxt], m_waterFluidNullUav);
                Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverVel[velNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_riverFluxPso);
                m_list->SetComputeRootConstantBufferView(0, cbTick);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(32, 32, 1);
                tableOff += 15;
                velCur = velNxt;

                const int fNxt = cur ^ 1;
                fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverFluidUav[fNxt], m_waterFluidNullUav);
                Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverFluid[fNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_riverHeightPso);
                m_list->SetComputeRootConstantBufferView(0, cbTick);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(32, 32, 1);
                tableOff += 15;
                cur = fNxt;
            }

            // 2D incompressible pressure projection (divergence + 6x Jacobi + projection)
            const int pNxtDiv = pCur ^ 1;
            fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverPressUav[pNxtDiv], m_waterFluidNullUav, false, m_riverPressSrv[pCur]);
            Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverPress[pCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_riverPress[pNxtDiv], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetPipelineState(m_riverNsDivPso);
            m_list->SetComputeRootConstantBufferView(0, cbTick);
            m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
            m_list->Dispatch(32, 32, 1);
            tableOff += 15;
            pCur = pNxtDiv;

            for (int jac = 0; jac < 6; jac++)
            {
                const int pNxt = pCur ^ 1;
                fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverPressUav[pNxt], m_waterFluidNullUav, false, m_riverPressSrv[pCur]);
                Require(&m_riverPress[pCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverPress[pNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_riverNsJacobiPso);
                m_list->SetComputeRootConstantBufferView(0, cbTick);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(32, 32, 1);
                tableOff += 15;
                pCur = pNxt;
            }

            {
                const int velNxt = velCur ^ 1;
                fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverVelUav[velNxt], m_waterFluidNullUav, false, m_riverPressSrv[pCur]);
                Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverPress[pCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverVel[velNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_riverNsProjPso);
                m_list->SetComputeRootConstantBufferView(0, cbTick);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(32, 32, 1);
                tableOff += 15;
                velCur = velNxt;
            }

            // MacCormack 2-channel foam advection (foamTrail + foamCore) + bow/wake/riffle foam generation
            {
                fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverFoamTmpUav, m_waterFluidNullUav, false, m_riverPressSrv[pCur]);
                Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverPress[pCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverFoamTmp, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_riverFoamFwdPso);
                m_list->SetComputeRootConstantBufferView(0, cbTick);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(32, 32, 1);
                tableOff += 15;

                const int fNxt = cur ^ 1;
                const int pNxtFoam = pCur ^ 1;
                fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverFluidUav[fNxt], m_riverPressUav[pNxtFoam], false,
                          m_riverPressSrv[pCur], m_riverFoamTmpSrv);
                Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverPress[pCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverFoamTmp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_riverFluid[fNxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                Require(&m_riverPress[pNxtFoam], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetPipelineState(m_riverFoamStepPso);
                m_list->SetComputeRootConstantBufferView(0, cbTick);
                m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
                m_list->Dispatch(32, 32, 1);
                tableOff += 15;
                cur = fNxt;
                pCur = pNxtFoam;
            }

            if (m_riverFluidWarmup > 0)
                m_riverFluidWarmup--;
        }

        m_riverFluidCur = cur;
        m_riverFluidVelCur = velCur;
        m_riverPressCur = pCur;

        const D3D12_GPU_VIRTUAL_ADDRESS cbBuild =
            fillCb(m_riverFluidGrid[0], m_riverFluidGrid[1], 0, 0, false, m_riverFluidSimTime + m_riverFluidAccum, 0.0f, 0u, 0.0f, obsSdfValidFlag);
        if (!cbBuild)
        {
            restoreVox();
            return;
        }
        fillTable(tableOff, m_riverFluidSrv[cur], false, m_riverVelSrv[velCur], m_riverFluidOutUav, m_waterFluidNullUav, false, m_riverPressSrv[pCur]);
        Require(&m_riverFluid[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_riverVel[velCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_riverPress[pCur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (m_riverFieldReady)
            Require(&m_riverField, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (m_riverObsSdfValid)
            Require(&m_riverObsSdf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_riverFluidOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetPipelineState(m_riverBuildPso);
        m_list->SetComputeRootConstantBufferView(0, cbBuild);
        m_list->SetComputeRootDescriptorTable(1, gpuAt(tableOff));
        m_list->Dispatch(32, 32, 1);

        restoreVox();
        Require(&m_riverFluidOut, kSrvState);
        FlushBarriers();
        RestoreListState();

        m_riverFluidPrevEye[0] = eye[0];
        m_riverFluidPrevEye[1] = eye[1];
        if (actorValidFlag > 0.5f)
        {
            m_riverFluidPrevActor[0] = m_giActorPos[0];
            m_riverFluidPrevActor[1] = m_giActorPos[1];
            m_riverFluidPrevActorValid = true;
        }
        else
        {
            m_riverFluidPrevActorValid = false;
        }
        m_riverFluidPrevLevel = m_giNearWaterZ;
        m_riverFluidRtW = rt->width;
        m_riverFluidRtH = rt->height;
        m_riverFluidValid = true;
        if (ticks > 0)
            m_riverSplashConsumedFrame = m_frame;
        m_riverFluidFrame = m_frame;
        m_riverFluidTarget = m_rtv[0]->info;
        m_riverFluidRuns++;
    }

    uint8_t RiverStencilMask() const
    {
        if (!Gi().on || Gi().waterFluid <= 0 || m_engineCubePass || !m_dsv || m_dsv->samples != 1)
            return 0;
        if (m_dsv->format != DXGI_FORMAT_D24_UNORM_S8_UINT && m_dsv->format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
            return 0;
        if (!m_depth || !m_depth->d12.DepthEnable || m_depth->d12.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO || m_depth->d12.StencilEnable)
            return 0;
        if (m_ps && m_ps->waterVolInto)
            return 0x80;
        if (m_ps && m_ps->riverFluidSlot >= 0 && m_ps->waterFluidSlot < 0)
            return 0x40;
        return 0;
    }

    bool EnsureRiverStencilClearPso(DXGI_FORMAT fmt)
    {
        if (fmt == DXGI_FORMAT_UNKNOWN)
            return false;
        if (m_riverStencilPso && m_riverStencilDsvFmt == fmt)
            return true;
        if (m_riverStencilFailed && m_riverStencilDsvFmt == fmt)
            return false;
        if (m_riverStencilDsvFmt != fmt && m_riverStencilPso)
        {
            DeferRelease(m_riverStencilPso);
            m_riverStencilPso = nullptr;
            m_riverStencilFailed = false;
        }
        m_riverStencilDsvFmt = fmt;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
        {
            m_riverStencilFailed = true;
            return false;
        }
        static const char kClearVs[] =
            "float4 main(uint id : SV_VertexID) : SV_Position { return float4((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0, 0.0, 1.0); }\n";
        ID3DBlob* vsBlob = nullptr;
        ID3DBlob* err = nullptr;
        if (FAILED(compile(kClearVs, sizeof(kClearVs) - 1, "CryMT_RiverStencilClear", nullptr, nullptr, "main", "vs_5_0", 1 << 15, 0, &vsBlob, &err)))
        {
            Log("river stencil VS: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "compile failed");
            if (err)
                err->Release();
            m_riverStencilFailed = true;
            return false;
        }
        if (err)
            err->Release();

        HRESULT hr = S_OK;
        if (!m_riverStencilRoot)
        {
            D3D12_ROOT_SIGNATURE_DESC rd{};
            ID3DBlob* blob = nullptr;
            ID3DBlob* rootErr = nullptr;
            hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErr);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_riverStencilRoot));
            if (blob)
                blob->Release();
            if (rootErr)
                rootErr->Release();
        }
        if (SUCCEEDED(hr))
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_riverStencilRoot;
            pd.VS = {vsBlob->GetBufferPointer(), vsBlob->GetBufferSize()};
            pd.SampleMask = UINT_MAX;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.DepthStencilState.DepthEnable = FALSE;
            pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            pd.DepthStencilState.StencilEnable = TRUE;
            pd.DepthStencilState.StencilReadMask = 0xC0;
            pd.DepthStencilState.StencilWriteMask = 0xC0;
            pd.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_COMPARISON_FUNC_ALWAYS};
            pd.DepthStencilState.BackFace = pd.DepthStencilState.FrontFace;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 0;
            pd.DSVFormat = fmt;
            pd.SampleDesc = {1, 0};
            hr = g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_riverStencilPso));
        }
        vsBlob->Release();
        if (FAILED(hr))
        {
            m_riverStencilPso = nullptr;
            m_riverStencilFailed = true;
            return false;
        }
        m_riverStencilFailed = false;
        return true;
    }

    void ClearRiverStencilBits()
    {
        if (!m_dsv || !m_dsv->info || m_dsv->info->buffer || !EnsureRiverStencilClearPso(m_dsv->format))
            return;
        const auto* dt = static_cast<const TextureCore*>(m_dsv->info);
        if (!dt->width || !dt->height)
            return;
        m_riverStencilClearFrame = m_frame;
        m_riverStencilClearDsv = m_dsv->info;
        Require(m_dsv->info, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        FlushBarriers();
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dt->width), static_cast<float>(dt->height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(dt->width), static_cast<LONG>(dt->height)};
        m_list->RSSetViewports(1, &vp);
        m_list->RSSetScissorRects(1, &sc);
        m_list->OMSetRenderTargets(0, nullptr, FALSE, &m_dsv->cpu);
        m_list->SetGraphicsRootSignature(m_riverStencilRoot);
        m_list->SetPipelineState(m_riverStencilPso);
        m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_list->OMSetStencilRef(0);
        m_list->DrawInstanced(3, 1, 0, 0);
        RestoreListState();
    }
