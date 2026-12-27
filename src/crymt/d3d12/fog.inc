// CryMT D3D12 back end, class Device: the GI in the fog (froxel volume).
// Included inside the class in D3D12Backend.cpp, where this text stood.

    bool CreateVfogPipeline(const char* entry, const D3D12_ROOT_SIGNATURE_DESC& signature,
                            ID3D12RootSignature*& root, ID3D12PipelineState*& pso)
    {
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        if (FAILED(compile(kVfogShader, strlen(kVfogShader), "CryMT_VFog", nullptr, nullptr, entry, "cs_5_0", 1 << 15, 0, &code, &errors)))
        {
            Log("%s shader: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
            if (errors)
                errors->Release();
            return false;
        }
        if (errors)
            errors->Release();

        ID3DBlob* blob = nullptr;
        HRESULT hr = g_serializeRoot(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&root));
        if (blob)
            blob->Release();
        if (SUCCEEDED(hr))
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = root;
            pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
        }
        code->Release();
        if (FAILED(hr))
        {
            Log("%s pipeline: 0x%08x", entry, static_cast<unsigned>(hr));
            if (root)
            {
                root->Release();
                root = nullptr;
            }
            return false;
        }
        return true;
    }

    bool EnsureVfogPipeline(bool rays = false)
    {
        auto*& pso = rays ? m_fogRaysPso : m_vfogPso;
        auto*& root = rays ? m_fogRaysRoot : m_vfogRoot;
        bool& failed = rays ? m_fogRaysFailed : m_vfogFailed;
        if (pso || failed)
            return pso != nullptr;
        // t0 the particles' volumes, t1..t4 the sun's cascades; u0 the volume, u1 the fog pass's parameters, u2 local FogVolume light;
        // b1 the cascades' matrices.
        // The ray pass binds the same cascades, then scene depth and the fallback volume (t5/t6), and its half-size output (u3).
        const UINT srvCount = kVfogCascades + (rays ? 2 : 1);
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvCount, rays ? 1u : 0u, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, rays ? 1u : 3u, rays ? 3u : 0u, 0, srvCount}};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = rays ? 2 : 0;
        params[0].Constants.Num32BitValues = 44;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[2].Descriptor.ShaderRegister = 1;
        D3D12_STATIC_SAMPLER_DESC ss[2]{};
        ss[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss[0].AddressU = ss[0].AddressV = ss[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss[0].MaxLOD = D3D12_FLOAT32_MAX;
        ss[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        ss[1] = ss[0];
        ss[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
        ss[1].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL; // lit: the point no deeper than the map's nearest caster
        ss[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 3;
        rd.pParameters = params;
        rd.NumStaticSamplers = 2;
        rd.pStaticSamplers = ss;
        failed = !CreateVfogPipeline(rays ? "fogRays" : "vfog", rd, root, pso);
        return !failed;
    }

    bool EnsureFogRaysBlurPipeline()
    {
        if (m_fogRaysBlurPso || m_fogRaysBlurFailed)
            return m_fogRaysBlurPso != nullptr;
        D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 7, 0, 0},
                                           {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3, 0, 1}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {3, 0, 2}; // b3: horizontal or vertical axis
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        m_fogRaysBlurFailed = !CreateVfogPipeline("fogRaysBlur", rd, m_fogRaysBlurRoot, m_fogRaysBlurPso);
        return !m_fogRaysBlurFailed;
    }

    bool EnsureGlobalFogRaysPipeline()
    {
        if (m_globalFogRaysPso || m_globalFogRaysFailed)
            return m_globalFogRaysPso != nullptr;
        // t1..t4 sun cascades, t5 scene depth; u4 output (R16G16F); b4 constants (28 floats); b1 cascade matrices.
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kVfogCascades + 1, 1, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 0, kVfogCascades + 1}};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 4;
        params[0].Constants.Num32BitValues = 28;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[2].Descriptor.ShaderRegister = 1;
        D3D12_STATIC_SAMPLER_DESC ss[2]{};
        ss[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss[0].AddressU = ss[0].AddressV = ss[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss[0].MaxLOD = D3D12_FLOAT32_MAX;
        ss[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        ss[1] = ss[0];
        ss[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
        ss[1].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        ss[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 3;
        rd.pParameters = params;
        rd.NumStaticSamplers = 2;
        rd.pStaticSamplers = ss;
        m_globalFogRaysFailed = !CreateVfogPipeline("globalFogRays", rd, m_globalFogRaysRoot, m_globalFogRaysPso);
        return !m_globalFogRaysFailed;
    }

    bool EnsureGlobalFogRaysBlurPipeline()
    {
        if (m_globalFogRaysBlurPso || m_globalFogRaysBlurFailed)
            return m_globalFogRaysBlurPso != nullptr;
        D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 8, 0, 0},
                                           {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 0, 1}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {3, 0, 2}; // b3: horizontal or vertical axis
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        m_globalFogRaysBlurFailed = !CreateVfogPipeline("globalFogRaysBlur", rd, m_globalFogRaysBlurRoot, m_globalFogRaysBlurPso);
        return !m_globalFogRaysBlurFailed;
    }

    // A null 3D view (the fog volume's slot without a volume: reads zero), made on first use.
    D3D12_CPU_DESCRIPTOR_HANDLE VfogNull3d()
    {
        if (!m_vfogNull3d.ptr)
        {
            m_vfogNull3d = g_srvCpu.Alloc();
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture3D.MipLevels = 1;
            g.dev->CreateShaderResourceView(nullptr, &d, m_vfogNull3d);
        }
        return m_vfogNull3d;
    }

    // The engine's SSAO pass (AmbientOcclusion.cfx, SSAO_params: x the amount - r_SSAO_amount times the time of day's -, y the
    // bias, z the radius): kept for GTAO, which takes that pass's place.
    void NoteSsaoParams()
    {
        const float* p = PsFogConstant(4, 16);
        if (!p || !std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]))
            return;
        m_ssaoFrame = m_frame;
        if (memcmp(m_ssaoParams, p, 16))
        {
            static int lines = 0;
            if (lines++ < 12)
                Log("SSAO_params: amount %.3f bias %.3f radius %.3f %.3f", p[0], p[1], p[2], p[3]);
            memcpy(m_ssaoParams, p, 16);
        }
    }

    // An engine constant the bound pixel shader declares (Shader12::fogSlot), from its dynamic constant buffer; null when
    // not there.
    const float* PsFogConstant(int i, UINT bytes) const
    {
        const int slot = m_ps ? m_ps->fogSlot[i] : -1;
        if (slot < 0 || slot >= static_cast<int>(kRootCbSlots[kPS]))
            return nullptr;
        const Buffer12* b = m_stage[kPS].cb[slot];
        if (!b || !b->Dynamic() || !b->slice.cpu || m_ps->fogOffset[i] + bytes > b->desc.ByteWidth)
            return nullptr;
        return reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(b->slice.cpu) + m_ps->fogOffset[i]);
    }

    template <class Shader>
    const float* FogRayConstantData(const Shader* shader, Stage stage, UINT variable, UINT count) const
    {
        const auto& c = shader->fogRayConstants[variable];
        if (static_cast<UINT>(c.slot) >= kRootCbSlots[stage])
            return nullptr;
        const Buffer12* b = m_stage[stage].cb[c.slot];
        if (!b || !b->Dynamic() || !b->slice.cpu || c.offset + count * sizeof(float) > b->desc.ByteWidth)
            return nullptr;
        const auto* data = reinterpret_cast<const float*>(static_cast<const uint8_t*>(b->slice.cpu) + c.offset);
        return std::all_of(data, data + count, [](float f) { return std::isfinite(f); }) ? data : nullptr;
    }

    int PrepareVfogCascades(const float* eyePosition, bool enabled, int* mapIndices,
                            D3D12_GPU_VIRTUAL_ADDRESS& cascadeCb)
    {
        struct Pick
        {
            int index;
            double width;
        };
        Pick picks[kSunMaps];
        int picked = 0;
        const double eye[3] = {eyePosition[0], eyePosition[1], eyePosition[2]};
        for (int i = 0; i < kSunMaps && enabled; i++)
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
        std::sort(picks, picks + picked, [](const Pick& a, const Pick& b) { return a.width < b.width; });
        picked = std::min(picked, kVfogCascades);
        cascadeCb = 0;
        const UploadAlloc up = FrameUpload(512, 256);
        if (up.cpu)
        {
            auto* f = reinterpret_cast<float*>(up.cpu);
            memset(f, 0, 512);
            for (int c = 0; c < picked; c++)
            {
                mapIndices[c] = picks[c].index;
                const SunMap& sm = m_sunMaps[mapIndices[c]];
                for (int j = 0; j < 4; j++)
                {
                    double t = sm.mv[12 + j];
                    for (int r = 0; r < 3; r++)
                        t += eye[r] * sm.mv[r * 4 + j];
                    if (j == 2)
                        t -= 0.25; // bias (m)
                    const double scale = j == 2 ? 1.0 / sm.lightFar : 1.0;
                    for (int r = 0; r < 3; r++)
                        f[c * 16 + r * 4 + j] = static_cast<float>(sm.mv[r * 4 + j] * scale);
                    f[c * 16 + 12 + j] = static_cast<float>(t * scale);
                }
            }
            f[64] = static_cast<float>(picked);
            cascadeCb = up.res->GetGPUVirtualAddress() + up.offset;
        }
        else
            picked = 0;
        return picked;
    }

    void BindVfogCascades(D3D12_CPU_DESCRIPTOR_HANDLE cpu, const int* mapIndices, int picked)
    {
        for (int c = 0; c < kVfogCascades; c++)
        {
            const D3D12_CPU_DESCRIPTOR_HANDLE at{cpu.ptr + c * g.srvInc};
            if (c < picked)
            {
                ResourceInfo* map = m_sunMaps[mapIndices[c]].view->info;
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
    }

    void BlurFogRays(UINT width, UINT height)
    {
        if (!EnsureFogRaysBlurPipeline() ||
            !EnsureSmaaTexture(m_fogRaysScratch, width, height, m_fogRays.format, true, &m_fogRaysScratchSrv, &m_fogRaysScratchUav))
            return;

        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        if (!m_srvRing.TryAlloc(4, cpu, gpu))
            return;
        const D3D12_CPU_DESCRIPTOR_HANDLE views[] = {m_fogRaysSrv, m_fogRaysScratchUav, m_fogRaysScratchSrv, m_fogRaysUav};
        for (UINT i = 0; i < 4; ++i)
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + i * g.srvInc}, views[i], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        m_list->SetComputeRootSignature(m_fogRaysBlurRoot);
        m_list->SetPipelineState(m_fogRaysBlurPso);
        auto dispatch = [&](TextureCore& input, TextureCore& output, UINT pass)
        {
            Require(&input, kSrvState);
            Require(&output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            const UINT axis[] = {1 - pass, pass};
            m_list->SetComputeRoot32BitConstants(0, 2, axis, 0);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + 2 * pass * g.srvInc});
            m_list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        };
        dispatch(m_fogRays, m_fogRaysScratch, 0);
        dispatch(m_fogRaysScratch, m_fogRays, 1);
    }

    // Half-res sun-ray raymarch for stock FogVolume draws (no engine/Lua hooks required).
    bool RunFogRays()
    {
        const GiSettings& s = Gi();
        if (!s.on || s.vfogVolumes <= 0 || s.vfogSun <= 0 || s.vfog == 2 || !m_vs || !m_giInScene || !m_giHaveCamera ||
            m_engineCubePass || m_giSun[3] <= 0 || !m_rtv[0] || m_vfogLocalFrame != m_frame ||
            m_rtv[0]->info != m_vfogLocalTarget || static_cast<UINT>(m_ps->fogSceneDepthSlot) >= kTableSrvs)
            return false;
        const Srv12* depth = m_stage[kPS].srv[m_ps->fogSceneDepthSlot];
        if (!depth || !depth->info || depth->info->buffer || depth->info->outputBound ||
            depth->d12.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D || depth->d12.Texture2D.MostDetailedMip != 0)
            return false;
        const auto* t = static_cast<const TextureCore*>(depth->info);
        if (t->width != m_giFullW || t->height != m_giFullH || m_numViewports != 1 || m_viewports[0].TopLeftX != 0 ||
            m_viewports[0].TopLeftY != 0 || m_viewports[0].Width != t->width || m_viewports[0].Height != t->height)
            return false;

        const float* invObject = FogRayConstantData(m_vs, kVS, VS12::FogInvObject, 12);
        const float* ellipsoidEye = FogRayConstantData(m_ps, kPS, PS12::FogEyeLocalX2, 3);
        const float* localEye = ellipsoidEye ? ellipsoidEye : FogRayConstantData(m_vs, kVS, VS12::FogEyeLocal, 3);
        const float* eye = FogRayConstantData(m_ps, kPS, PS12::FogEyeWorld, 3);
        const float* front = FogRayConstantData(m_ps, kPS, PS12::FogFront, 3);
        const float* clip = FogRayConstantData(m_ps, kPS, PS12::FogFarClip, 2);
        // Stock compatibility: always read 2 floats of globalDensity (never globalDensity.zw / SunRayIntensity).
        const float* density = FogRayConstantData(m_ps, kPS, PS12::FogDensity, 2);
        const float* base = FogRayConstantData(m_ps, kPS, PS12::FogHeightBase, 3);
        const float* height = FogRayConstantData(m_ps, kPS, PS12::FogHeightDir, 3);
        if (!invObject || !localEye || !eye || !front || !clip || !density || !base || !height || clip[1] <= 0 ||
            density[1] <= 0 || std::fabs(m_giProj[0]) < 1e-5f || std::fabs(m_giProj[5]) < 1e-5f)
            return false;
        for (int j = 0; j < 3; ++j)
            if (std::fabs(eye[j] - m_giCamPos[j]) > 0.1f)
                return false;

        int mapIndices[kVfogCascades]{};
        D3D12_GPU_VIRTUAL_ADDRESS cascadeCb = 0;
        const int picked = PrepareVfogCascades(eye, true, mapIndices, cascadeCb);
        const UINT width = (t->width + 1) / 2, heightPixels = (t->height + 1) / 2;
        if (!picked || !cascadeCb || !EnsureVfogPipeline(true) ||
            !EnsureSmaaTexture(m_fogRays, width, heightPixels, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &m_fogRaysSrv, &m_fogRaysUav))
            return false;

        float toWorld[16];
        RigidInverse(m_giView, toWorld);
        float constants[44]{};
        float eyeHeight = 0;
        for (int j = 0; j < 3; ++j)
        {
            for (int i = 0; i < 3; ++i)
            {
                constants[j * 4 + i] = toWorld[i * 4 + j];
                constants[12 + j * 4 + i] = invObject[m_vs->fogInvObjectColumns ? i * 4 + j : j * 4 + i];
            }
            constants[24 + j] = localEye[j] * (ellipsoidEye ? 0.5f : 1.0f);
            constants[32 + j] = -front[j];
            constants[36 + j] = height[j];
            eyeHeight += (eye[j] - base[j]) * height[j];
        }
        constants[27] = ellipsoidEye ? 1.0f : 0.0f;
        constants[28] = 1.0f / m_giProj[0];
        constants[29] = 1.0f / m_giProj[5];
        constants[30] = m_giShift[0];
        constants[31] = m_giShift[1];
        constants[35] = clip[1];
        const float sunDensity = m_ps->fogRaysComposite ? 0.01442695f : density[1];
        constants[39] = std::log2(sunDensity) - eyeHeight * 1.442695f;
        constants[40] = s.vfogSun;

        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        if (!m_srvRing.TryAlloc(kVfogCascades + 3, cpu, gpu))
            return false;
        BindVfogCascades(cpu, mapIndices, picked);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + kVfogCascades * g.srvInc}, depth->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + (kVfogCascades + 1) * g.srvInc}, m_vfogLocalSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + (kVfogCascades + 2) * g.srvInc}, m_fogRaysUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        Require(depth->info, kSrvState);
        Require(&m_fogRays, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetComputeRootSignature(m_fogRaysRoot);
        m_list->SetPipelineState(m_fogRaysPso);
        m_list->SetComputeRoot32BitConstants(0, 44, constants, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->SetComputeRootConstantBufferView(2, cascadeCb);
        m_list->Dispatch((width + 7) / 8, (heightPixels + 7) / 8, 1);
        BlurFogRays(width, heightPixels);
        Require(&m_fogRays, kSrvState);
        FlushBarriers();
        RestoreListState();
        m_stats.fogRaysRuns++;
        return true;
    }

    const Srv12* GlobalFogDepthSrv(UINT rtW, UINT rtH, ResourceInfo*& outInfo, D3D12_CPU_DESCRIPTOR_HANDLE& outCpu) const
    {
        if (m_ps && static_cast<UINT>(m_ps->fogZMapSlot) < kTableSrvs)
        {
            const Srv12* z = m_stage[kPS].srv[m_ps->fogZMapSlot];
            if (z && z->info && !z->info->buffer && !z->info->outputBound &&
                z->d12.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && z->d12.Texture2D.MostDetailedMip == 0)
            {
                const auto* t = static_cast<const TextureCore*>(z->info);
                if (t->width == rtW && t->height == rtH)
                {
                    outInfo = z->info;
                    outCpu = z->cpu;
                    return z;
                }
            }
        }
        if (m_zTargetFrame == m_frame && m_zTarget && m_zTarget->res && !m_zTarget->outputBound &&
            m_zTarget->width == rtW && m_zTarget->height == rtH && m_zTarget->samples == 1)
        {
            outInfo = m_zTarget;
            outCpu = {};
            return nullptr;
        }
        outInfo = nullptr;
        outCpu = {};
        return nullptr;
    }

    bool RunGlobalFogRays(const float* fogParams, const float* toWorld, const int* mapIndices, int picked,
                          D3D12_GPU_VIRTUAL_ADDRESS cascadeCb, UINT rtW, UINT rtH,
                          ResourceInfo* depthInfo, D3D12_CPU_DESCRIPTOR_HANDLE depthCpu,
                          float hazeDensity, float hazeReach, float sunStr)
    {
        const UINT width = (rtW + 1) / 2, height = (rtH + 1) / 2;
        if (!picked || !cascadeCb || !depthInfo || !fogParams || m_giFarZ <= 0.1f ||
            std::fabs(m_giProj[0]) < 1e-5f || std::fabs(m_giProj[5]) < 1e-5f ||
            !EnsureGlobalFogRaysPipeline() || !EnsureGlobalFogRaysBlurPipeline() ||
            !EnsureSmaaTexture(m_globalFogRays, width, height, DXGI_FORMAT_R16G16_FLOAT, true, &m_globalFogRaysSrv, &m_globalFogRaysUav) ||
            !EnsureSmaaTexture(m_globalFogRaysScratch, width, height, DXGI_FORMAT_R16G16_FLOAT, true, &m_globalFogRaysScratchSrv, &m_globalFogRaysScratchUav))
            return false;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(kVfogCascades + 2 + 4, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        BindVfogCascades(cpu, mapIndices, picked);
        const D3D12_CPU_DESCRIPTOR_HANDLE depthSlot{cpu.ptr + kVfogCascades * g.srvInc};
        if (depthCpu.ptr)
            g.dev->CopyDescriptorsSimple(1, depthSlot, depthCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        else
        {
            const auto* dt = static_cast<const TextureCore*>(depthInfo);
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DepthSrvFormat(dt->format);
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            g.dev->CreateShaderResourceView(depthInfo->res, &sd, depthSlot);
        }
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + (kVfogCascades + 1) * g.srvInc}, m_globalFogRaysUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const UINT blurBase = kVfogCascades + 2;
        const D3D12_CPU_DESCRIPTOR_HANDLE views[] = {m_globalFogRaysSrv, m_globalFogRaysScratchUav, m_globalFogRaysScratchSrv, m_globalFogRaysUav};
        for (UINT i = 0; i < 4; ++i)
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + (blurBase + i) * g.srvInc}, views[i], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        float c[28] = {};
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 4; i++)
                c[j * 4 + i] = toWorld[i * 4 + j];
        memcpy(c + 12, fogParams, 4 * sizeof(float));
        c[16] = 1.0f / m_giProj[0];
        c[17] = 1.0f / m_giProj[5];
        c[18] = m_giShift[0];
        c[19] = m_giShift[1];
        c[20] = m_giFarZ;
        c[21] = kVfogReach;
        c[22] = hazeDensity;
        c[23] = hazeReach;
        c[24] = sunStr;
        c[25] = CloudSunTransmission();

        Require(depthInfo, kSrvState);
        Require(&m_globalFogRays, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetComputeRootSignature(m_globalFogRaysRoot);
        m_list->SetPipelineState(m_globalFogRaysPso);
        m_list->SetComputeRoot32BitConstants(0, 28, c, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->SetComputeRootConstantBufferView(2, cascadeCb);
        m_list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

        m_list->SetComputeRootSignature(m_globalFogRaysBlurRoot);
        m_list->SetPipelineState(m_globalFogRaysBlurPso);
        auto blurPass = [&](TextureCore& inTex, TextureCore& outTex, UINT pass)
        {
            Require(&inTex, kSrvState);
            Require(&outTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            const UINT axis[] = {1 - pass, pass};
            m_list->SetComputeRoot32BitConstants(0, 2, axis, 0);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + (blurBase + 2 * pass) * g.srvInc});
            m_list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        };
        blurPass(m_globalFogRays, m_globalFogRaysScratch, 0);
        blurPass(m_globalFogRaysScratch, m_globalFogRays, 1);
        Require(&m_globalFogRays, kSrvState);
        FlushBarriers();
        m_globalFogRaysFrame = m_frame;
        m_stats.globalFogRaysRuns++;
        return true;
    }

    // Volumetric fog, stage 1 (kVfogShader): before the first draw of the scene's fog pass (the patched FogPass reads the
    // vfog placeholder), or local-only before the first FogVolume draw when FogPass hasn't run yet in this frame.
    // Other targets' fog passes (the water's reflection, the engine cube's faces) keep the engine's fog.
    void RunVfog(bool localOnly = false)
    {
        const GiSettings& s = Gi();
        const auto* rt = m_rtv[0] ? static_cast<const TextureCore*>(m_rtv[0]->info) : nullptr;
        if (!SyncMainSceneForEffect(rt))
        {
            if (!localOnly)
                m_stats.vfogOtherTarget++;
            return;
        }
        if (localOnly)
        {
            if (m_vfogLocalFrame == m_frame || !s.on || s.vfogVolumes <= 0 || m_pvolFrame != m_frame || !m_pvolCpu.ptr)
                return;
        }
        else
        {
            m_vfogTriedFrame = m_frame;
            if (!s.on || !s.vfog)
                return;
            if (m_pvolFrame != m_frame || !m_pvolCpu.ptr)
            {
                m_stats.vfogNoVolume++;
                return;
            }
        }
        const float* params = localOnly ? nullptr : PsFogConstant(0, 16);
        if (!localOnly && !params)
        {
            m_stats.vfogNoConstants++;
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                Log("volumetric fog: the fog pass's vfParams not found (slot %d, offset %u)", m_ps ? m_ps->fogSlot[0] : -1, m_ps ? m_ps->fogOffset[0] : 0);
            }
            return;
        }
        if (!EnsureVfogPipeline())
            return;
        const UINT gx = (rt->width + 15) / 16, gy = (rt->height + 15) / 16;
        if (!m_vfog.res || m_vfog.width != gx || m_vfog.height != gy)
        {
            DeferRelease(m_vfog.res);
            m_vfog.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
            d.Width = gx;
            d.Height = gy;
            d.DepthOrArraySize = static_cast<UINT16>(kVfogSlices);
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_vfog.res))))
            {
                m_vfog.res = nullptr;
                m_vfog.width = m_vfog.height = 0;
                return;
            }
            m_vfog.dim = D3D10_RESOURCE_DIMENSION_TEXTURE3D;
            m_vfog.width = gx;
            m_vfog.height = gy;
            m_vfog.depthOrArray = kVfogSlices;
            m_vfog.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            m_vfog.samples = 1;
            m_vfog.mips = 1;
            m_vfog.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!m_vfogSrv.ptr)
                m_vfogSrv = g_srvCpu.Alloc();
            if (!m_vfogUav.ptr)
                m_vfogUav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_vfog.res, nullptr, m_vfogSrv);
            g.dev->CreateUnorderedAccessView(m_vfog.res, nullptr, nullptr, m_vfogUav);
        }
        if (!m_vfogLocal.res || m_vfogLocal.width != gx || m_vfogLocal.height != gy)
        {
            DeferRelease(m_vfogLocal.res);
            m_vfogLocal.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
            d.Width = gx;
            d.Height = gy;
            d.DepthOrArraySize = static_cast<UINT16>(kVfogSlices);
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_vfogLocal.res))))
            {
                m_vfogLocal.res = nullptr;
                m_vfogLocal.width = m_vfogLocal.height = 0;
                return;
            }
            m_vfogLocal.dim = D3D10_RESOURCE_DIMENSION_TEXTURE3D;
            m_vfogLocal.width = gx;
            m_vfogLocal.height = gy;
            m_vfogLocal.depthOrArray = kVfogSlices;
            m_vfogLocal.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            m_vfogLocal.samples = 1;
            m_vfogLocal.mips = 1;
            m_vfogLocal.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!m_vfogLocalSrv.ptr)
                m_vfogLocalSrv = g_srvCpu.Alloc();
            if (!m_vfogLocalUav.ptr)
                m_vfogLocalUav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_vfogLocal.res, nullptr, m_vfogLocalSrv);
            g.dev->CreateUnorderedAccessView(m_vfogLocal.res, nullptr, nullptr, m_vfogLocalUav);
        }
        if (!m_vfogParam.res)
        {
            // The fog pass's parameters (the pass writes them): 4x1 RGBA32F (0: near air + fogVol strength + mark, 1: sunDir, 2: sunCol).
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = 4;
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_vfogParam.res))))
            {
                m_vfogParam.res = nullptr;
                return;
            }
            m_vfogParam.dim = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
            m_vfogParam.format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            m_vfogParam.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            m_vfogParamSrv = g_srvCpu.Alloc();
            m_vfogParamUav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_vfogParam.res, nullptr, m_vfogParamSrv);
            g.dev->CreateUnorderedAccessView(m_vfogParam.res, nullptr, nullptr, m_vfogParamUav);
            Log("volumetric fog volume %ux%ux%u and its parameters", gx, gy, kVfogSlices);
        }
        float toWorld[16];
        RigidInverse(m_giView, toWorld);
        int mapIndices[kVfogCascades]{};
        D3D12_GPU_VIRTUAL_ADDRESS cascadeCb = 0;
        const int picked = PrepareVfogCascades(toWorld + 12, s.vfogSun > 0, mapIndices, cascadeCb);
        m_vfogCascadesUsed = static_cast<uint32_t>(picked);
        if (!cascadeCb)
            return;
        const float haze = (!localOnly && s.vfog == 1) ? std::min(std::max(s.vfogHaze, 0.0f), 0.9f) : 0.0f;
        const float hazeDensity = haze > 0 ? -std::log2(1.0f - haze) / (0.75f * s.vfogHazeReach) : 0.0f;
        ResourceInfo* gDepthInfo = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE gDepthCpu{};
        const bool wantGlobalRays = !localOnly && s.vfog == 1 && picked > 0 && s.vfogSun > 0 && params != nullptr &&
                                    (GlobalFogDepthSrv(rt->width, rt->height, gDepthInfo, gDepthCpu), gDepthInfo != nullptr);
        const UINT gRayW = wantGlobalRays ? (rt->width + 1) / 2 : 0;
        const UINT gRayH = wantGlobalRays ? (rt->height + 1) / 2 : 0;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(4 + kVfogCascades, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        g.dev->CopyDescriptorsSimple(1, cpu, m_pvolCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        BindVfogCascades({cpu.ptr + g.srvInc}, mapIndices, picked);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + (1 + kVfogCascades) * g.srvInc}, m_vfogUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + (2 + kVfogCascades) * g.srvInc}, m_vfogParamUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + (3 + kVfogCascades) * g.srvInc}, m_vfogLocalUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        float k[44] = {};
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 4; i++)
                k[j * 4 + i] = toWorld[i * 4 + j];
        if (params)
            memcpy(k + 12, params, 4 * sizeof(float));
        k[16] = static_cast<float>(gx);
        k[17] = static_cast<float>(gy);
        k[18] = static_cast<float>(kVfogSlices);
        k[19] = kVfogReach;
        k[20] = 1.0f / m_giProj[0];
        k[21] = 1.0f / m_giProj[5];
        k[22] = s.vfogGi;
        k[23] = localOnly ? 3.0f : static_cast<float>(s.vfog);
        k[24] = s.vfogOutdoor; // the fog's own darkening outdoors (not the particles' particleOutdoor)
        k[25] = s.particleMax;
        k[26] = picked > 0 ? s.vfogSun : 0.0f;
        // The near air: s.vfogHaze of the light taken over its reach (its depth there is 0.75 x reach at full density).
        k[28] = hazeDensity;
        k[29] = s.vfogHazeReach;
        k[30] = static_cast<float>(s.vfogSamples); // the sun's shadow sub-samples per cell
        k[31] = s.vfogVolumes >= 2 ? 1.5f : (s.vfogVolumes == 1 ? 1.0f : 0.0f);
        k[32] = m_giSun[0];
        k[33] = m_giSun[1];
        k[34] = m_giSun[2];
        k[35] = m_giSun[3] > 0 ? 1.0f : 0.0f;
        k[36] = m_giSun[4];
        k[37] = m_giSun[5];
        k[38] = m_giSun[6];
        k[39] = 0.65f;
        k[40] = static_cast<float>((rt->width + 1) / 2);
        k[41] = static_cast<float>((rt->height + 1) / 2);
        k[42] = static_cast<float>(gRayW);
        k[43] = static_cast<float>(gRayH);
        Require(&m_vfog, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_vfogParam, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_vfogLocal, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetComputeRootSignature(m_vfogRoot);
        m_list->SetPipelineState(m_vfogPso);
        m_list->SetComputeRoot32BitConstants(0, 44, k, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->SetComputeRootConstantBufferView(2, cascadeCb);
        m_list->Dispatch((gx + 7) / 8, (gy + 7) / 8, 1);
        Require(&m_vfogParam, kSrvState);
        Require(&m_vfog, kSrvState); // read by the frame's fog pass draws from here on
        Require(&m_vfogLocal, kSrvState);
        FlushBarriers();
        if (wantGlobalRays)
        {
            const bool gOk = RunGlobalFogRays(params, toWorld, mapIndices, picked, cascadeCb, rt->width, rt->height,
                                              gDepthInfo, gDepthCpu, hazeDensity, s.vfogHazeReach, s.vfogSun);
            if (!gOk)
                m_globalFogRaysFrame = ~0ull;
        }
        RestoreListState();
        m_vfogLocalFrame = m_frame;
        m_vfogLocalTarget = m_rtv[0]->info;
        if (localOnly)
        {
            m_stats.vfogLocalRuns++;
            return;
        }
        m_vfogFrame = m_frame;
        m_vfogTarget = m_rtv[0]->info;
        m_stats.vfogRuns++;
        if (picked > 0)
        {
            m_stats.vfogCascadeFrames++;
            m_stats.vfogCascadeSum += static_cast<uint64_t>(picked);
        }
        // The fog's constants in the log (the sun's and the fog colour's parts of its light): the first frame, then every
        // 3600th.
        static const UINT kBytes[4] = {16, 12, 12, 12};
        for (int i = 0; i < 4; i++)
            if (const float* f = PsFogConstant(i, kBytes[i]))
                memcpy(m_vfogConstants[i], f, kBytes[i]);
        if (m_stats.vfogRuns % 3600 == 1)
        {
            const float(*c)[4] = m_vfogConstants;
            Log("volumetric fog: vfParams %g %g %g %g, fog colour %g %g %g, Mie %g %g %g, Rayleigh %g %g %g (slots %d %d %d %d)", c[0][0], c[0][1],
                c[0][2], c[0][3], c[1][0], c[1][1], c[1][2], c[2][0], c[2][1], c[2][2], c[3][0], c[3][1], c[3][2], m_ps->fogSlot[0], m_ps->fogSlot[1],
                m_ps->fogSlot[2], m_ps->fogSlot[3]);
        }
    }
