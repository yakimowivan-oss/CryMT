// CryMT D3D12 back end, class Device: the engine cube's copies, the materials' cube and 2D maps.
// Included inside the class in D3D12Backend.cpp, where this text stood.

    D3D12_CPU_DESCRIPTOR_HANDLE NullSrv2DArray()
    {
        if (!m_nullSrv2DArr.ptr)
        {
            m_nullSrv2DArr = g_srvCpu.Alloc();
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.Texture2DArray = {0, 1, 0, 6, 0, 0.0f};
            g.dev->CreateShaderResourceView(nullptr, &vd, m_nullSrv2DArr);
        }
        return m_nullSrv2DArr;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE NullSrvCube()
    {
        if (!m_nullSrvCube.ptr)
        {
            m_nullSrvCube = g_srvCpu.Alloc();
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.TextureCube = {0, 1, 0.0f};
            g.dev->CreateShaderResourceView(nullptr, &vd, m_nullSrvCube);
        }
        return m_nullSrvCube;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE NullSrvCubeArray()
    {
        if (!m_nullSrvCubeArr.ptr)
        {
            m_nullSrvCubeArr = g_srvCpu.Alloc();
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.TextureCubeArray = {0, 1, 0, kEnvPoolSlots, 0.0f};
            g.dev->CreateShaderResourceView(nullptr, &vd, m_nullSrvCubeArr);
        }
        return m_nullSrvCubeArr;
    }

    bool EnsureCubePipeline()
    {
        if (m_cubeDecodePso || m_cubeFailed)
            return m_cubeDecodePso != nullptr;
        m_cubeFailed = true;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{DXGI_FORMAT_R16G16B16A16_FLOAT, {}, {}};
        if (FAILED(g.dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) || !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
        {
            Log("engine cube in HDR: no typed UAV loads of RGBA16F here, the water reads the engine's RGBK cube as it is");
            return false;
        }
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code[7] = {};
        const char* entries[7] = {"cubeDecode", "cubeDown", "cubePrefilter", "cubeGiMean", "cubeGi", "cubeData", "cubeGiProbe"};
        for (int i = 0; i < 7; i++)
        {
            ID3DBlob* errors = nullptr;
            if (FAILED(compile(kCubeShader, strlen(kCubeShader), "CryMT_Cube", nullptr, nullptr, entries[i], "cs_5_0", 1 << 15, 0, &code[i], &errors)))
            {
                Log("engine cube shader %s: %s", entries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                for (int j = 0; j < i; j++)
                    code[j]->Release();
                return false;
            }
            if (errors)
                errors->Release();
        }
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 4}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 32; // 8 for every entry, then box[0..5]
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_STATIC_SAMPLER_DESC linear{};
        linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        linear.MaxLOD = D3D12_FLOAT32_MAX;
        linear.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        rd.NumStaticSamplers = 1;
        rd.pStaticSamplers = &linear;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_cubeRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();
        ID3D12PipelineState** psos[7] = {&m_cubeDecodePso, &m_cubeDownPso, &m_cubeEncodePso, &m_cubeGiPso[0],
                                         &m_cubeGiPso[1], &m_cubeDataPso, &m_cubeGiProbePso};
        for (int i = 0; i < 7; i++)
        {
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_cubeRoot;
                pd.CS = {code[i]->GetBufferPointer(), code[i]->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(psos[i]));
            }
            code[i]->Release();
        }
        if (FAILED(hr) && m_cubeDecodePso)
        {
            m_cubeDecodePso->Release();
            m_cubeDecodePso = nullptr;
        }
        m_cubeFailed = FAILED(hr);
        Log("engine cube in HDR: pipeline %s", SUCCEEDED(hr) ? "ready" : "failed");
        return SUCCEEDED(hr);
    }

    // Before the engine draws a face of its cube: with local probes enabled (envRoomGi), compute local GI + sky share
    // at the probe's fixed world position from the DDGI probe atlas (cubeGiProbe -> cubeGi); otherwise use main-view mean.
    void RunCubeGi()
    {
        if (!EnsureCubePipeline() || !m_cubeGiPso[1])
            return;
        const bool poolOrRoomGi = g_giControl.envPool.load() != 0 || g_giControl.envRoomGi.load() != 0;
        const bool roomGiWanted = m_cubeDrawInfo.envRoomGiOn && poolOrRoomGi && Gi().on && m_cubeGiProbePso != nullptr;
        if (!roomGiWanted && (EngineCubeOwnLight() != 1 || !Gi().on || !m_giFull || !m_giFullSrv.ptr ||
                              m_giCpu.ptr != m_giFullSrv.ptr || m_giRunFrame + 2 < m_frame))
            return;
        for (int i = 0; i < 2; i++)
        {
            TextureCore& t = i ? m_cubeGi : m_cubeGiMean;
            if (t.res)
                continue;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = d.Height = i ? 64 : 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
            {
                t.res = nullptr;
                return;
            }
            t.width = t.height = i ? 64 : 1;
            t.depthOrArray = 1;
            t.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            t.samples = 1;
            t.mips = 1;
            t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (i)
            {
                m_cubeGiSrv = g_srvCpu.Alloc();
                g.dev->CreateShaderResourceView(t.res, nullptr, m_cubeGiSrv);
            }
            m_cubeGiTime = 0;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(7, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        if (!roomGiWanted)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.Texture2DArray = {0, 1, 0, 1, 0, 0.0f};
            g.dev->CreateShaderResourceView(m_giFull, &vd, cpu);
        }
        else
            g.dev->CopyDescriptorsSimple(1, cpu, NullSrv2DArray(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, NullSrvCube(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, NullSrvCubeArray(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const int lastProbe = m_probeCur ^ 1;
        const bool hasProbes = roomGiWanted && Gi().probes > 0 && m_voxValid && m_probeAtlas[lastProbe] != nullptr &&
                               m_probeAtlasState[lastProbe] == kSrvState;
        if (hasProbes)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC pd{};
            pd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            pd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            pd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            pd.Texture2D.MipLevels = 1;
            g.dev->CreateShaderResourceView(m_probeAtlas[lastProbe], &pd, {cpu.ptr + 3 * g.srvInc});
        }
        else
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        ud.Texture2DArray = {0, 0, 1, 0};
        g.dev->CreateUnorderedAccessView(m_cubeGi.res, nullptr, &ud, {cpu.ptr + 4 * g.srvInc});
        g.dev->CreateUnorderedAccessView(m_cubeGiMean.res, nullptr, &ud, {cpu.ptr + 5 * g.srvInc});
        g.dev->CreateUnorderedAccessView(m_cubeGiMean.res, nullptr, &ud, {cpu.ptr + 6 * g.srvInc});
        Require(&m_cubeGi, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetComputeRootSignature(m_cubeRoot);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        uint32_t k[32] = {};
        if (roomGiWanted)
        {
            const GiSettings& s = Gi();
            const float occMul = (g_giControl.active ? g_giControl.occlusionScale.load() : 1.0f) * s.voxelOcclusion;
            const float vals[13] = {
                m_cubeDrawInfo.probeWorldPos[0], m_cubeDrawInfo.probeWorldPos[1], m_cubeDrawInfo.probeWorldPos[2],
                m_cubeDrawInfo.isRoom ? 1.0f : 0.0f,
                m_giEye[0], m_giEye[1], m_giEye[2], s.probeStrength,
                occMul, s.occStrength, s.outdoorStrength, s.ambientFloor,
                hasProbes ? 1.0f : 0.0f};
            memcpy(&k[8], vals, sizeof(vals));
            m_list->SetPipelineState(m_cubeGiProbePso);
            m_list->SetComputeRoot32BitConstants(0, 32, k, 0);
            m_list->Dispatch(1, 1, 1);
        }
        else
        {
            const double now = static_cast<double>(GetTickCount64());
            const float blend = m_cubeGiTime > 0 ? static_cast<float>(1.0 - std::exp(-std::max(now - m_cubeGiTime, 0.0) / 700.0)) : 1.0f;
            m_cubeGiTime = now;
            k[0] = m_giFullH;
            k[1] = m_giFullW;
            memcpy(&k[2], &blend, sizeof(float));
            m_list->SetPipelineState(m_cubeGiPso[0]);
            m_list->SetComputeRoot32BitConstants(0, 32, k, 0);
            m_list->Dispatch(1, 1, 1);
        }
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = m_cubeGiMean.res;
        m_list->ResourceBarrier(1, &uav);
        const float useProbeMark = roomGiWanted ? 1.0f : 0.0f;
        memcpy(&k[8], &useProbeMark, sizeof(float));
        m_list->SetComputeRoot32BitConstants(0, 32, k, 0);
        m_list->SetPipelineState(m_cubeGiPso[1]);
        m_list->Dispatch(8, 8, 1);
        m_list->ResourceBarrier(1, &uav);
        if (m_giDumpWanted) // <tag>_cubegi.f16: the value (texel 1 on)
        {
            Require(&m_cubeGi, D3D12_RESOURCE_STATE_COPY_SOURCE);
            FlushBarriers();
            RecordDump(m_cubeGi.res, "cubegi", 1);
        }
        Require(&m_cubeGi, kSrvState);
        FlushBarriers();
        RestoreListState();
        m_cubeGiFrame = m_frame;
    }

    bool EnsureCubePoolTex(TextureCore& t, D3D12_CPU_DESCRIPTOR_HANDLE& srv, D3D12_CPU_DESCRIPTOR_HANDLE uav[kEnvPoolSlots][12],
                           UINT size, UINT mips, const char* label)
    {
        if (t.res && t.width == size && t.mips == mips)
            return true;
        DeferRelease(t.res);
        t.res = nullptr;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = size;
        d.Height = size;
        d.DepthOrArraySize = 6 * kEnvPoolSlots;
        d.MipLevels = static_cast<UINT16>(mips);
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
        {
            t.res = nullptr;
            t.width = 0;
            Log("%s: no %ux%u pool (%u cubes)", label, size, size, static_cast<unsigned>(kEnvPoolSlots));
            return false;
        }
        t.width = t.height = size;
        t.depthOrArray = 6 * kEnvPoolSlots;
        t.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        t.samples = 1;
        t.mips = mips;
        t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (!srv.ptr)
            srv = g_srvCpu.Alloc();
        D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
        vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
        vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        vd.TextureCubeArray = {0, mips, 0, kEnvPoolSlots, 0.0f};
        g.dev->CreateShaderResourceView(t.res, &vd, srv);
        for (int s = 0; s < kEnvPoolSlots; s++)
            for (UINT m = 0; m < mips; m++)
            {
                if (!uav[s][m].ptr)
                    uav[s][m] = g_srvCpu.Alloc();
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                ud.Texture2DArray = {m, static_cast<UINT>(6 * s), 6, 0};
                g.dev->CreateUnorderedAccessView(t.res, nullptr, &ud, uav[s][m]);
            }
        Log("%s: %ux%u, %u levels, %d slots", label, size, size, mips, kEnvPoolSlots);
        return true;
    }

    // After the engine drew a face of its cube: copy raw face into pool slot, decode + downsample slot's HDR cube,
    // sync slot 0 to m_hdrCube (for water), and prefilter materials' pool slot.
    void RunCubeUpdate(int face, bool fresh, int slot)
    {
        slot = std::min(std::max(slot, 0), kEnvPoolSlots - 1);
        ID3D10Resource* rawCubeRes = m_engineCubeDrawRes ? m_engineCubeDrawRes : m_engineCubeRes;
        ResourceInfo* srcInfo = rawCubeRes ? Info(rawCubeRes) : nullptr;
        if (!srcInfo || !srcInfo->res || face < 0 || face > 5 || !EnsureCubePipeline())
            return;
        const D3D12_RESOURCE_DESC sd = srcInfo->res->GetDesc();
        const UINT size = static_cast<UINT>(sd.Width);
        const UINT srcMips = std::max(1u, static_cast<UINT>(sd.MipLevels));
        UINT mips = 1;
        while (mips < 12 && (size >> mips) > 0)
            mips++;
        if (!m_rawPool.res || m_rawPool.width != size || m_rawPool.format != sd.Format)
        {
            DeferRelease(m_rawPool.res);
            m_rawPool.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = size;
            rd.Height = size;
            rd.DepthOrArraySize = 6 * kEnvPoolSlots;
            rd.MipLevels = 1;
            rd.Format = sd.Format;
            rd.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_rawPool.res))))
            {
                m_rawPool.res = nullptr;
                m_rawPool.width = 0;
                m_cubeFailed = true;
                return;
            }
            m_rawPool.width = m_rawPool.height = size;
            m_rawPool.depthOrArray = 6 * kEnvPoolSlots;
            m_rawPool.format = sd.Format;
            m_rawPool.samples = 1;
            m_rawPool.mips = 1;
            m_rawPool.state = D3D12_RESOURCE_STATE_COPY_DEST;
            memset(m_poolSlotGen, 0, sizeof(m_poolSlotGen));
            memset(m_rawFaceMask, 0, sizeof(m_rawFaceMask));
            memset(m_poolFaceValid, 0, sizeof(m_poolFaceValid));
            memset(m_poolSlotReady, 0, sizeof(m_poolSlotReady));
            memset(m_hdrFaceValid, 0, sizeof(m_hdrFaceValid));
            memset(m_hdrPrefSlotValid, 0, sizeof(m_hdrPrefSlotValid));
            m_ldrPoolReady = false;
            m_ldrCubeReady = false;
            m_hdrPrefPoolReady = false;
            m_hdrPrefCubeReady = false;
            m_paramsFrame = ~0ull;
            m_paramsTruePbr = false;
            m_stage[kPS].srvDirty = true;
            m_stage[kPS].truePbrHdrBound = false;
        }
        if (!EnsureCubePoolTex(m_hdrPool, m_hdrPoolSrv, m_hdrPoolUav, size, mips, "engine cube HDR pool"))
        {
            m_cubeFailed = true;
            return;
        }
        if (!m_hdrCube.res || m_hdrCube.width != size)
        {
            DeferRelease(m_hdrCube.res);
            m_hdrCube.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = size;
            d.Height = size;
            d.DepthOrArraySize = 6;
            d.MipLevels = static_cast<UINT16>(mips);
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_hdrCube.res))))
            {
                m_hdrCube.res = nullptr;
                m_hdrCube.width = 0;
                Log("engine cube in HDR: no %ux%u texture", size, size);
                m_cubeFailed = true;
                return;
            }
            m_hdrCube.width = m_hdrCube.height = size;
            m_hdrCube.depthOrArray = 6;
            m_hdrCube.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            m_hdrCube.samples = 1;
            m_hdrCube.mips = mips;
            m_hdrCube.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!m_hdrCubeSrv.ptr)
                m_hdrCubeSrv = g_srvCpu.Alloc();
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.TextureCube.MipLevels = mips;
            g.dev->CreateShaderResourceView(m_hdrCube.res, &vd, m_hdrCubeSrv);
            for (UINT m = 0; m < mips; m++)
            {
                if (!m_hdrCubeUav[m].ptr)
                    m_hdrCubeUav[m] = g_srvCpu.Alloc();
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                ud.Texture2DArray = {m, 0, 6, 0};
                g.dev->CreateUnorderedAccessView(m_hdrCube.res, nullptr, &ud, m_hdrCubeUav[m]);
            }
            memset(m_poolSlotGen, 0, sizeof(m_poolSlotGen));
            memset(m_rawFaceMask, 0, sizeof(m_rawFaceMask));
            memset(m_poolFaceValid, 0, sizeof(m_poolFaceValid));
            memset(m_poolSlotReady, 0, sizeof(m_poolSlotReady));
            memset(m_hdrFaceValid, 0, sizeof(m_hdrFaceValid));
            memset(m_hdrPrefSlotValid, 0, sizeof(m_hdrPrefSlotValid));
            Log("engine cube in HDR: %ux%u, %u levels", size, size, mips);
        }
        if (m_cubeDrawInfo.slotGen != 0 && m_poolSlotGen[slot] != m_cubeDrawInfo.slotGen)
        {
            m_poolSlotGen[slot] = m_cubeDrawInfo.slotGen;
            m_rawFaceMask[slot] = 0;
            memset(m_poolFaceValid[slot], 0, sizeof(m_poolFaceValid[slot]));
            m_poolSlotReady[slot] = false;
            m_hdrPrefSlotValid[slot] = false;
        }
        // Isolate freshly rendered raw face into slot's raw pool slice before decoding wide FOV seams.
        Require(srcInfo, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(&m_rawPool, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        D3D12_TEXTURE_COPY_LOCATION srcLoc{}, dstLoc{};
        srcLoc.pResource = srcInfo->res;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = static_cast<UINT>(face) * srcMips;
        dstLoc.pResource = m_rawPool.res;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = static_cast<UINT>(6 * slot + face);
        m_list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        m_rawFaceMask[slot] |= static_cast<uint8_t>(1u << face);

        const bool effFresh = fresh || !m_poolFaceValid[slot][face];
        const float blend = effFresh ? 1.0f : EngineCubeBlend();
        Require(srcInfo, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_rawPool, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_hdrPool, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu0;
        while (!m_srvRing.TryAlloc(7 * mips, cpu0, gpu0))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        FlushBarriers();
        m_list->SetComputeRootSignature(m_cubeRoot);
        for (UINT m = 0; m < mips; m++)
        {
            const UINT dsize = std::max(1u, size >> m);
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu{cpu0.ptr + 7 * m * g.srvInc};
            const D3D12_GPU_DESCRIPTOR_HANDLE gpu{gpu0.ptr + 7 * m * g.srvInc};
            if (m == 0)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
                vd.Format = sd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS   ? DXGI_FORMAT_R8G8B8A8_UNORM
                            : sd.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                                         : sd.Format;
                vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                vd.Texture2DArray = {0, 1, static_cast<UINT>(6 * slot), 6, 0, 0.0f};
                g.dev->CreateShaderResourceView(m_rawPool.res, &vd, cpu);
            }
            else
                g.dev->CopyDescriptorsSimple(1, cpu, NullSrv2DArray(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, NullSrvCube(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (m > 0)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC pv{};
                pv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                pv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
                pv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                pv.TextureCubeArray = {m - 1, 1, 0, kEnvPoolSlots, 0.0f};
                g.dev->CreateShaderResourceView(m_hdrPool.res, &pv, {cpu.ptr + 2 * g.srvInc});
            }
            else
                g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, NullSrvCubeArray(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 4 * g.srvInc}, m_hdrPoolUav[slot][m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 5 * g.srvInc}, m_hdrPoolUav[slot][m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 6 * g.srvInc}, m_hdrPoolUav[slot][m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            uint32_t k[32] = {dsize, static_cast<uint32_t>(face), 0, 0, 0, 0, 0, m == 0 ? m_rawFaceMask[slot] : 0u};
            memcpy(&k[2], &blend, sizeof(float));
            const float tanHalf = g_engineCubeTanHalf.load();
            memcpy(&k[3], &tanHalf, sizeof(float));
            const float fSlot = static_cast<float>(slot);
            memcpy(&k[28], &fSlot, sizeof(float));
            D3D12_RESOURCE_BARRIER above[6]{};
            if (m > 0)
            {
                for (UINT f = 0; f < 6; f++)
                {
                    above[f] = Transition(m_hdrPool.res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    above[f].Transition.Subresource = (m - 1) + (static_cast<UINT>(6 * slot) + f) * mips;
                }
                m_list->ResourceBarrier(6, above);
            }
            m_list->SetPipelineState(m ? m_cubeDownPso : m_cubeDecodePso);
            m_list->SetComputeRoot32BitConstants(0, 32, k, 0);
            m_list->SetComputeRootDescriptorTable(1, gpu);
            m_list->Dispatch((dsize + 7) / 8, (dsize + 7) / 8, 6);
            if (m > 0)
            {
                for (D3D12_RESOURCE_BARRIER& t : above)
                    std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
                m_list->ResourceBarrier(6, above);
            }
        }
        Require(&m_hdrPool, kSrvState);
        m_poolFaceValid[slot][face] = true;
        bool slotAll = true;
        for (bool f : m_poolFaceValid[slot])
            slotAll = slotAll && f;
        if (slotAll)
            m_poolSlotReady[slot] = true;
        if (slot == 0)
        {
            Require(&m_hdrPool, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Require(&m_hdrCube, D3D12_RESOURCE_STATE_COPY_DEST);
            FlushBarriers();
            for (UINT f = 0; f < 6; f++)
                for (UINT m = 0; m < mips; m++)
                {
                    D3D12_TEXTURE_COPY_LOCATION sLoc{}, dLoc{};
                    sLoc.pResource = m_hdrPool.res;
                    sLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    sLoc.SubresourceIndex = m + f * mips;
                    dLoc.pResource = m_hdrCube.res;
                    dLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dLoc.SubresourceIndex = m + f * mips;
                    m_list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);
                }
            Require(&m_hdrPool, kSrvState);
            Require(&m_hdrCube, kSrvState);
            FlushBarriers();
            for (int f = 0; f < 6; f++)
                m_hdrFaceValid[f] = m_poolFaceValid[0][f];
        }
        else
            FlushBarriers();
        if (EnvEngineOn())
            EncodeMaterialsCube(size, mips, slot, effFresh);
        RestoreListState();
        m_hdrCubeRuns++;
        m_stats.engineCubeHdrRuns++;
    }

    // A materials' copy at the HDR copy's size and levels (RGBA16F, unordered access), with its cube view and level UAVs.
    bool EnsureMaterialsCube(TextureCore& t, D3D12_CPU_DESCRIPTOR_HANDLE& srv, D3D12_CPU_DESCRIPTOR_HANDLE* uav, UINT size, UINT mips)
    {
        if (t.res && t.width == size)
            return true;
        DeferRelease(t.res);
        t.res = nullptr;
        if (&t == &m_ldrCube || &t == &m_ldrCubeOwn)
            m_ldrCubeReady = false;
        else if (&t == &m_hdrPrefCube)
        {
            m_hdrPrefCubeReady = false;
            m_paramsFrame = ~0ull;
            m_paramsTruePbr = false;
            m_stage[kPS].srvDirty = true;
            m_stage[kPS].truePbrHdrBound = false;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = size;
        d.Height = size;
        d.DepthOrArraySize = 6;
        d.MipLevels = static_cast<UINT16>(mips);
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
        {
            t.res = nullptr;
            t.width = 0;
            return false;
        }
        t.width = t.height = size;
        t.depthOrArray = 6;
        t.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        t.samples = 1;
        t.mips = mips;
        t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (!srv.ptr)
            srv = g_srvCpu.Alloc();
        D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
        vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        vd.TextureCube.MipLevels = mips;
        g.dev->CreateShaderResourceView(t.res, &vd, srv);
        for (UINT m = 0; m < mips; m++)
        {
            if (!uav[m].ptr)
                uav[m] = g_srvCpu.Alloc();
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            ud.Texture2DArray = {m, 0, 6, 0};
            g.dev->CreateUnorderedAccessView(t.res, nullptr, &ud, uav[m]);
        }
        Log("engine cube for the materials: %ux%u, %u levels (GGX)", size, size, mips);
        return true;
    }

    void SyncActiveForwardCube(int slot)
    {
        if (!m_ldrPoolReady || !m_ldrPool.res || !m_ldrPoolOwn.res || !m_ldrCube.res || !m_ldrCubeOwn.res ||
            slot < 0 || slot >= kEnvPoolSlots)
            return;
        const UINT mips = m_ldrCube.mips;
        Require(&m_ldrPool, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(&m_ldrPoolOwn, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(&m_ldrCube, D3D12_RESOURCE_STATE_COPY_DEST);
        Require(&m_ldrCubeOwn, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        for (UINT f = 0; f < 6; f++)
            for (UINT m = 0; m < mips; m++)
            {
                D3D12_TEXTURE_COPY_LOCATION sLoc{}, dLoc{};
                sLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                sLoc.SubresourceIndex = m + (static_cast<UINT>(6 * slot) + f) * mips;
                dLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dLoc.SubresourceIndex = m + f * mips;
                sLoc.pResource = m_ldrPool.res;
                dLoc.pResource = m_ldrCube.res;
                m_list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);
                sLoc.pResource = m_ldrPoolOwn.res;
                dLoc.pResource = m_ldrCubeOwn.res;
                m_list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);
            }
        Require(&m_ldrPool, kSrvState);
        Require(&m_ldrPoolOwn, kSrvState);
        Require(&m_ldrCube, kSrvState);
        Require(&m_ldrCubeOwn, kSrvState);
        FlushBarriers();
        m_activeFwdSlot = slot;
        m_ldrCubeReady = true;
        if (m_hdrPrefPoolReady && m_hdrPrefPool.res && m_hdrPrefCube.res && m_hdrPrefCube.mips == mips)
        {
            Require(&m_hdrPrefPool, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Require(&m_hdrPrefCube, D3D12_RESOURCE_STATE_COPY_DEST);
            FlushBarriers();
            for (UINT f = 0; f < 6; f++)
                for (UINT m = 0; m < mips; m++)
                {
                    D3D12_TEXTURE_COPY_LOCATION sLoc{}, dLoc{};
                    sLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    sLoc.SubresourceIndex = m + (static_cast<UINT>(6 * slot) + f) * mips;
                    dLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dLoc.SubresourceIndex = m + f * mips;
                    sLoc.pResource = m_hdrPrefPool.res;
                    dLoc.pResource = m_hdrPrefCube.res;
                    m_list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);
                }
            Require(&m_hdrPrefPool, kSrvState);
            Require(&m_hdrPrefCube, kSrvState);
            FlushBarriers();
            m_hdrPrefCubeReady = true;
        }
        RunCubeBoxData();
        RunEnv2D(mips);
        RestoreListState();
    }

    // The materials' copies (every material, own maps) from HDR pool slot `slot` into LDR pool slot `slot`.
    void EncodeMaterialsCube(UINT size, UINT mips, int slot, bool fresh = false)
    {
        if (!m_cubeEncodePso ||
            !EnsureCubePoolTex(m_ldrPool, m_ldrPoolSrv, m_ldrPoolUav, size, mips, "engine cube LDR pool (all)") ||
            !EnsureCubePoolTex(m_ldrPoolOwn, m_ldrPoolOwnSrv, m_ldrPoolOwnUav, size, mips, "engine cube LDR pool (own)") ||
            !EnsureMaterialsCube(m_ldrCube, m_ldrCubeSrv, m_ldrCubeUav, size, mips) ||
            !EnsureMaterialsCube(m_ldrCubeOwn, m_ldrCubeOwnSrv, m_ldrCubeOwnUav, size, mips))
            return;
        const bool hdrPoolWasSame = m_hdrPrefPool.res && m_hdrPrefPool.width == size && m_hdrPrefPool.mips == mips;
        const bool hdrPrefOk = EnsureCubePoolTex(m_hdrPrefPool, m_hdrPrefPoolSrv, m_hdrPrefPoolUav, size, mips, "engine cube HDR prefilter pool") &&
                               EnsureMaterialsCube(m_hdrPrefCube, m_hdrPrefCubeSrv, m_hdrPrefCubeUav, size, mips);
        if (hdrPrefOk && !hdrPoolWasSame)
        {
            memset(m_hdrPrefSlotValid, 0, sizeof(m_hdrPrefSlotValid));
            m_hdrPrefPoolReady = false;
            m_hdrPrefCubeReady = false;
            m_paramsFrame = ~0ull;
            m_paramsTruePbr = false;
            m_stage[kPS].srvDirty = true;
            m_stage[kPS].truePbrHdrBound = false;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu0;
        while (!m_srvRing.TryAlloc(7 * mips, cpu0, gpu0))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        Require(&m_hdrPool, kSrvState);
        Require(&m_ldrPool, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_ldrPoolOwn, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (hdrPrefOk)
            Require(&m_hdrPrefPool, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        const bool keys = g_giControl.active;
        const float scaleAll = keys ? g_giControl.envAllScale.load() : 1.0f, scaleOwn = keys ? g_giControl.envOwnScale.load() : 1.0f;
        m_list->SetComputeRootSignature(m_cubeRoot);
        m_list->SetPipelineState(m_cubeEncodePso);
        for (UINT m = 0; m < mips; m++)
        {
            const UINT dsize = std::max(1u, size >> m);
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu{cpu0.ptr + 7 * m * g.srvInc};
            const D3D12_GPU_DESCRIPTOR_HANDLE gpu{gpu0.ptr + 7 * m * g.srvInc};
            g.dev->CopyDescriptorsSimple(1, cpu, NullSrv2DArray(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, NullSrvCube(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, m_hdrPoolSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 4 * g.srvInc}, m_ldrPoolUav[slot][m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 5 * g.srvInc}, m_ldrPoolOwnUav[slot][m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 6 * g.srvInc}, hdrPrefOk ? m_hdrPrefPoolUav[slot][m] : m_ldrPoolUav[slot][m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const float r = std::min(m / 6.0f, 1.0f), alpha = r * r;
            uint32_t k[32] = {dsize, 0, 0, 0, 0, 0, 0, size};
            const float mark = GlossEnv() ? 2.0f : 1.0f;
            memcpy(&k[2], &mark, sizeof(float));
            memcpy(&k[4], &alpha, sizeof(float));
            memcpy(&k[5], &scaleAll, sizeof(float));
            memcpy(&k[6], &scaleOwn, sizeof(float));
            const float fSlot = static_cast<float>(slot);
            const float hdrBlend = (!m_hdrPrefSlotValid[slot] || fresh) ? 1.0f : std::min(EngineCubeBlend(), 0.20f);
            memcpy(&k[28], &fSlot, sizeof(float));
            memcpy(&k[29], &hdrBlend, sizeof(float));
            m_list->SetComputeRoot32BitConstants(0, 32, k, 0);
            m_list->SetComputeRootDescriptorTable(1, gpu);
            m_list->Dispatch((dsize + 7) / 8, (dsize + 7) / 8, 6);
        }
        Require(&m_ldrPool, kSrvState);
        Require(&m_ldrPoolOwn, kSrvState);
        if (hdrPrefOk)
        {
            Require(&m_hdrPrefPool, kSrvState);
            m_hdrPrefSlotValid[slot] = true;
            m_hdrPrefPoolReady = true;
        }
        FlushBarriers();
        m_ldrPoolReady = true;
        const int wantSlot = (m_envPoolPkt.activeFwdSlot >= 0 && m_envPoolPkt.activeFwdSlot < kEnvPoolSlots) ? m_envPoolPkt.activeFwdSlot : 0;
        if (slot == wantSlot || !m_ldrCubeReady)
            SyncActiveForwardCube(slot);
    }

    // The box projection's data (m_envPoolPkt.fwdBox) in the ALPHA of the materials' cubes' last two levels (cubeData).
    void RunCubeBoxData()
    {
        if (!m_ldrCubeReady || !m_cubeDataPso || !m_ldrCube.res || !m_ldrCubeOwn.res || m_ldrCube.mips != m_ldrCubeOwn.mips)
            return;
        const UINT mips = m_ldrCube.mips;
        if (mips < 9)
        {
            m_stats.envBoxNoLevel++;
            return;
        }
        const float last = static_cast<float>(mips - 1);
        const float* fb = m_envPoolPkt.fwdBox;
        const float strength = std::min(std::max(fb[0], 0.0f), 1.0f);
        const float glossMark = GlossEnv() ? 2.0f : 1.0f;
        const float mark = strength > 0 ? -(last + 0.99f * strength) : glossMark;
        const float face[8] = {mark, fb[1], fb[2], fb[3], fb[4], 0.0f, 0.0f, 0.0f};
        const float before[8] = {
            strength > 0 ? fb[5] : glossMark, strength > 0 ? fb[6] : glossMark, strength > 0 ? fb[7] : glossMark, 0.0f,
            (strength > 0 && fb[11] > 0.5f) ? fb[8] : glossMark,
            (strength > 0 && fb[11] > 0.5f) ? fb[9] : glossMark,
            (strength > 0 && fb[11] > 0.5f) ? fb[10] : glossMark,
            (strength > 0 && fb[11] > 0.5f) ? -12.5f : glossMark};
        const bool hdrBox = m_hdrPrefCubeReady && m_hdrPrefCube.res && m_hdrPrefCube.mips == mips;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu0;
        while (!m_srvRing.TryAlloc(14, cpu0, gpu0))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        Require(&m_ldrCube, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_ldrCubeOwn, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (hdrBox)
            Require(&m_hdrPrefCube, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetComputeRootSignature(m_cubeRoot);
        m_list->SetPipelineState(m_cubeDataPso);
        for (UINT pass = 0; pass < 2; pass++)
        {
            const UINT m = pass == 0 ? mips - 1 : mips - 2;
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu{cpu0.ptr + 7 * pass * g.srvInc};
            const D3D12_GPU_DESCRIPTOR_HANDLE gpu{gpu0.ptr + 7 * pass * g.srvInc};
            g.dev->CopyDescriptorsSimple(1, cpu, NullSrv2DArray(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, NullSrvCube(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, NullSrvCubeArray(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 4 * g.srvInc}, m_ldrCubeUav[m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 5 * g.srvInc}, m_ldrCubeOwnUav[m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 6 * g.srvInc}, hdrBox ? m_hdrPrefCubeUav[m] : m_ldrCubeUav[m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            uint32_t k[32] = {1, pass, 0, 0, 0, 0, 0, 1};
            memcpy(&k[8], face, sizeof(face));
            memcpy(&k[16], before, sizeof(before));
            m_list->SetComputeRoot32BitConstants(0, 32, k, 0);
            m_list->SetComputeRootDescriptorTable(1, gpu);
            m_list->Dispatch(1, 1, 6);
        }
        Require(&m_ldrCube, kSrvState);
        Require(&m_ldrCubeOwn, kSrvState);
        if (hdrBox)
            Require(&m_hdrPrefCube, kSrvState);
        FlushBarriers();
        RestoreListState();
        m_stats.envBoxWrites++;
    }

    // The weapons' 2D environment map from the materials' cube (kEnv2DShader), after each update of the cube.
    void RunEnv2D(UINT cubeMips)
    {
        if (!m_ldrCubeOwn.res || !m_ldrCubeOwnSrv.ptr)
            return;
        if (!m_env2DPso && !m_env2DFailed)
        {
            m_env2DFailed = true;
            using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
            HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
            auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
            ID3DBlob* code = nullptr;
            ID3DBlob* errors = nullptr;
            if (compile && g_serializeRoot &&
                SUCCEEDED(compile(kEnv2DShader, strlen(kEnv2DShader), "CryMT_Env2D", nullptr, nullptr, "env2d", "cs_5_0", 1 << 15, 0, &code, &errors)))
            {
                D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
                D3D12_ROOT_PARAMETER params[2]{};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[0].Constants.Num32BitValues = 2;
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[1].DescriptorTable = {2, ranges};
                D3D12_STATIC_SAMPLER_DESC ss{};
                ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
                ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                ss.MaxLOD = D3D12_FLOAT32_MAX;
                ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                D3D12_ROOT_SIGNATURE_DESC rd{};
                rd.NumParameters = 2;
                rd.pParameters = params;
                rd.NumStaticSamplers = 1;
                rd.pStaticSamplers = &ss;
                ID3DBlob* blob = nullptr;
                HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
                if (SUCCEEDED(hr))
                    hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                    reinterpret_cast<void**>(&m_env2DRoot));
                if (blob)
                    blob->Release();
                if (SUCCEEDED(hr))
                {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                    pd.pRootSignature = m_env2DRoot;
                    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                    hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_env2DPso));
                }
                m_env2DFailed = FAILED(hr);
                if (m_env2DFailed)
                {
                    m_env2DPso = nullptr;
                    Log("weapons' 2D environment map pipeline: 0x%08x", static_cast<unsigned>(hr));
                }
            }
            else
                Log("weapons' 2D environment map shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
            if (code)
                code->Release();
            if (errors)
                errors->Release();
        }
        if (!m_env2DPso)
            return;
        constexpr UINT kSize = 64;
        if (!m_ldr2D.res)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = kSize;
            d.Height = kSize;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_ldr2D.res))))
            {
                m_ldr2D.res = nullptr;
                m_env2DPso = nullptr;
                m_env2DFailed = true;
                return;
            }
            m_ldr2D.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            m_ldr2D.width = m_ldr2D.height = kSize;
            m_ldr2D.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            m_ldr2D.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            m_ldr2DSrv = g_srvCpu.Alloc();
            m_ldr2DUav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_ldr2D.res, nullptr, m_ldr2DSrv);
            g.dev->CreateUnorderedAccessView(m_ldr2D.res, nullptr, nullptr, m_ldr2DUav);
            Log("weapons' 2D environment map from the engine cube: %ux%u", kSize, kSize);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(2, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        g.dev->CopyDescriptorsSimple(1, cpu, m_ldrCubeOwnSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, m_ldr2DUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        Require(&m_ldrCubeOwn, kSrvState);
        Require(&m_ldr2D, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        // Level 3 of the materials' cube (GGX alpha 0.25): about the voxel 2D map's blur (its cones' half tangent 0.25).
        const float lod = static_cast<float>(std::min(3u, cubeMips ? cubeMips - 1 : 0u));
        uint32_t k[2] = {kSize, 0};
        memcpy(&k[1], &lod, sizeof(float));
        m_list->SetComputeRootSignature(m_env2DRoot);
        m_list->SetPipelineState(m_env2DPso);
        m_list->SetComputeRoot32BitConstants(0, 2, k, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((kSize + 7) / 8, (kSize + 7) / 8, 1);
        Require(&m_ldr2D, kSrvState);
        FlushBarriers();
        m_ldr2DReady = true;
    }
