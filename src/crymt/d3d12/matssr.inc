// CryMT D3D12 back end, class Device: screen-space reflections on the materials (shaders/matssr.hlsl).
// Included inside the class in D3D12Backend.cpp.
//
// The patched Illum / Metal pixel shaders (Settings.cpp: CryMT_IlluminationPS, CryMT_MetalPS) write per pixel what their
// environment term added per unit of the cube's radiance (k) with the cube level's roughness (SV_Target3), and the
// reflection's direction (SV_Target4). For opaque scene draws the back end binds two targets there (BindReflTargets);
// once a frame, before the scene's fog pass (the opaque scene is done), a compute pass marches the depth pyramid, another
// smooths what it found over rough surfaces, and a full-screen pass adds k (previous frame's scene - cube) where the ray
// met the scene (RunMatSsr). Needs the engine cube for the materials (the subtraction reads the same cube) and the water's
// previous-frame machinery (WaterPrevFrame); not the GI (SceneCopyDone makes the previous frame's scene without it).

    // CRYMT_MATSSR: 0 off, 1 on (default), 2 debug (hits magenta, the weapon's cyan), 3 the weapon's pixels coloured by
    // why they take none; the reflections page's "SSR на материалах".
    static int MatSsrBase()
    {
        static const int env = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_MATSSR", v, 8) ? std::min(std::max(_wtoi(v), 0), 3) : 1;
        }();
        return env;
    }
    static int MatSsrMode()
    {
        const int panel = g_giControl.matSsr;
        return panel < 0 ? MatSsrBase() : std::min(panel, 3);
    }
    // Its strength, percent (CRYMT_MATSSR_STRENGTH, 100), and the roughness it reaches to (CRYMT_MATSSR_ROUGH, percent of
    // the cube's level / 6: 80 since the rough ones take the blurred scene; faded over 15 below).
    static int MatSsrStrengthBase()
    {
        static const int env = [] {
            wchar_t v[16] = {};
            const int p = GetEnvironmentVariableW(L"CRYMT_MATSSR_STRENGTH", v, 16) ? _wtoi(v) : 100; // the user's panel
            return std::min(std::max(p, 0), 400);
        }();
        return env;
    }
    static int MatSsrStrength()
    {
        const int panel = g_giControl.matSsrStrength;
        return panel >= 0 ? panel : MatSsrStrengthBase();
    }
    static int MatSsrRoughBase()
    {
        static const int env = [] {
            wchar_t v[16] = {};
            const int p = GetEnvironmentVariableW(L"CRYMT_MATSSR_ROUGH", v, 16) ? _wtoi(v) : 80; // with the blurred scene
            return std::min(std::max(p, 10), 100);
        }();
        return env;
    }
    static int MatSsrRough()
    {
        const int panel = g_giControl.matSsrRough;
        return panel > 0 ? panel : MatSsrRoughBase();
    }

    // A switch or a number from the environment, the live value over it.
    static int MatSsrSetting(const wchar_t* name, int fallback, int lo, int hi)
    {
        wchar_t v[16] = {};
        return std::min(std::max(GetEnvironmentVariableW(name, v, 16) ? _wtoi(v) : fallback, lo), hi);
    }
    // The hits' fade at the screen's borders, percent of its height (CRYMT_MATSSR_EDGE, 15; 5 until 2026-11-25: a hard arc
    // in mirror spheres where the ground under the screen's lower border ends).
    static int MatSsrEdgeBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_MATSSR_EDGE", 15, 1, 40);
        return env;
    }
    static int MatSsrEdge() { return g_giControl.matSsrEdge > 0 ? std::min(g_giControl.matSsrEdge.load(), 40) : MatSsrEdgeBase(); }
    // The smoothing of rough surfaces' hits (CRYMT_MATSSR_SMOOTH, 1).
    static int MatSsrSmoothBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_MATSSR_SMOOTH", 1, 0, 1);
        return env;
    }
    static int MatSsrSmooth() { return g_giControl.matSsrSmooth >= 0 ? g_giControl.matSsrSmooth.load() : MatSsrSmoothBase(); }
    // The scene's brightness in it: 1 (default) as the cube holds it (1 - exp(-0.5 x)), 0 as on the screen (CRYMT_MATSSR_ENC).
    static int MatSsrEncBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_MATSSR_ENC", 1, 0, 1);
        return env;
    }
    static int MatSsrEnc() { return g_giControl.matSsrEnc >= 0 ? g_giControl.matSsrEnc.load() : MatSsrEncBase(); }
    // B (the user's list, 2026-11-25; on since the same day): the materials' reflections (SSR and cube) without the light the engine shades
    // the environment by (CRYMT_MATSSR_LIGHTFREE): the scene's own brightness x the surface's reflectance (matssr.hlsl ps).
    static int MatSsrLightFreeBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_MATSSR_LIGHTFREE", 1, 0, 1);
        return env;
    }
    static int MatSsrLightFree() { return g_giControl.matSsrLightFree >= 0 ? g_giControl.matSsrLightFree.load() : MatSsrLightFreeBase(); }
    // Rays that meet nothing take the sky from the screen where it shows (CRYMT_MATSSR_SKY, 1; crymt_gictl matssrsky;
    // 2026-11-28, the user's puddles): the skybox as drawn instead of the engine cube's blurred 256 a face.
    static int MatSsrSky()
    {
        static const int env = MatSsrSetting(L"CRYMT_MATSSR_SKY", 1, 0, 1);
        return g_giControl.matSsrSky >= 0 ? g_giControl.matSsrSky.load() : env;
    }
    // The first-person view's stock materials (CRYMT_MATSSR_FIRST; the panel's "Отражения оружия и рук", the user compares):
    // 0 the engine's way with the scene as on the screen (default), 1 the same as the cube holds it, 2 as B, 3 as B with low
    // reflectances lifted. Materials with a .pbr companion take B (when it is on) in every case.
    static int MatSsrFirstBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_MATSSR_FIRST", 0, 0, 3);
        return env;
    }
    static int MatSsrFirst() { return g_giControl.matSsrFirst >= 0 ? std::min(g_giControl.matSsrFirst.load(), 3) : MatSsrFirstBase(); }
    // A (the same list; on since 2026-11-25, the user): Illum's gloss map (its alpha scales the specular power) in the environment's level and so in
    // the SSR's roughness (CRYMT_GLOSSENV): the materials' cubes carry it to the shaders in their alpha (2: on).
    static int GlossEnvBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_GLOSSENV", 1, 0, 1);
        return env;
    }
    static int GlossEnv() { return g_giControl.glossEnv >= 0 ? g_giControl.glossEnv.load() : GlossEnvBase(); }
    static int MatSsrSpecOcc() { return g_giControl.matSsrSpecOcc >= 0 ? std::min(g_giControl.matSsrSpecOcc.load(), 2) : 1; }
    static int MatSsrTemporal() { return g_giControl.matSsrTemporal >= 0 ? (g_giControl.matSsrTemporal.load() != 0 ? 1 : 0) : 1; }
    static int MatSsrVoxelBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_MATSSR_VOXEL", 1, 0, 1);
        return env;
    }
    static int MatSsrVoxel() { return g_giControl.matSsrVoxel >= 0 ? (g_giControl.matSsrVoxel.load() != 0 ? 1 : 0) : MatSsrVoxelBase(); }
    static int EnvGroundBase()
    {
        static const int env = MatSsrSetting(L"CRYMT_ENVGROUND", 0, 0, 1);
        return env;
    }
    static int EnvGround() { return g_giControl.envGround >= 0 ? (g_giControl.envGround.load() != 0 ? 1 : 0) : EnvGroundBase(); }
    static bool GpuOptBase()
    {
        static const bool env = MatSsrSetting(L"CRYMT_GPUOPT", 1, 0, 1) != 0;
        return env;
    }
    static bool GpuOptOn()
    {
        const int live = g_giControl.gpuOpt.load(std::memory_order_relaxed);
        return live >= 0 ? (live != 0) : GpuOptBase();
    }

    // The first-person weapon and hands (CRYMT_MATSSR_WEAPON): 0 none, 1 exact (only directions that land on the screen),
    // 2 the screen as a probe (default: off-screen directions take the nearest screen point, blurred and weaker the
    // further off; most of a weapon's directions leave the screen).
    static int MatSsrWeaponBase()
    {
        static const int env = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_MATSSR_WEAPON", v, 8) ? std::min(std::max(_wtoi(v), 0), 2) : 2;
        }();
        return env;
    }
    static int MatSsrWeapon()
    {
        const int panel = g_giControl.matSsrWeapon;
        return panel < 0 ? MatSsrWeaponBase() : std::min(panel, 2);
    }

    // The water's SSR blur (CRYMT_WATER_SSR_BLUR, the reflections page's "Размытие SSR воды"): 0 none, 1 low, 2 medium
    // (default), 3 high: the waves' roughness for the hit's footprint (the frame texture's texel 12.x).
    static int WaterBlurBase()
    {
        static const int env = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_WATER_SSR_BLUR", v, 8) ? std::min(std::max(_wtoi(v), 0), 3) : 2;
        }();
        return env;
    }
    static int WaterBlurLevel()
    {
        const int panel = g_giControl.waterBlur;
        return panel < 0 ? WaterBlurBase() : std::min(panel, 3);
    }
    static float WaterBlurAlpha()
    {
        static const float kAlpha[4] = {0.0f, 0.03f, 0.06f, 0.12f};
        return kAlpha[WaterBlurLevel()];
    }

    // The far water's sky (CRYMT_WATER_FARSKY, the reflections page): 0 the screen's where the mirrored direction lands
    // (default), 1 the cube's, blurred, where a pixel covers many waves (nearer the game's look; the user has not chosen).
    static int WaterFarSkyBase()
    {
        static const int env = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_WATER_FARSKY", v, 8) ? std::min(std::max(_wtoi(v), 0), 1) : 0;
        }();
        return env;
    }
    static int WaterFarSky()
    {
        const int panel = g_giControl.waterFarSky;
        return panel < 0 ? WaterFarSkyBase() : std::min(panel, 1);
    }

    // The two targets (RGBA16F, the scene's size) beside the scene's colour for an opaque draw of a patched material;
    // cleared to zero (no reflection) at the frame's first such draw.
    void BindReflTargets()
    {
        const UINT w = m_foliageW, h = m_foliageH;
        if (!m_reflRtv[0] || w != m_reflW || h != m_reflH)
        {
            for (int i = 0; i < 2; i++)
            {
                if (m_reflSrv[i])
                    m_reflSrv[i]->Release();
                if (m_reflRtv[i])
                    m_reflRtv[i]->Release();
                if (m_reflTex[i])
                    m_reflTex[i]->Release();
                m_reflSrv[i] = nullptr;
                m_reflRtv[i] = nullptr;
                m_reflTex[i] = nullptr;
            }
            m_reflFrame = ~0ull;
            D3D10_TEXTURE2D_DESC td{};
            td.Width = w;
            td.Height = h;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D10_USAGE_DEFAULT;
            td.BindFlags = D3D10_BIND_RENDER_TARGET | D3D10_BIND_SHADER_RESOURCE;
            for (int i = 0; i < 2; i++)
            {
                ID3D10Texture2D* tex = nullptr;
                ID3D10RenderTargetView* rtv = nullptr;
                ID3D10ShaderResourceView* srv = nullptr;
                if (FAILED(CreateTexture2D(&td, nullptr, &tex)) || FAILED(CreateRenderTargetView(tex, nullptr, &rtv)) ||
                    FAILED(CreateShaderResourceView(tex, nullptr, &srv)))
                {
                    if (rtv)
                        rtv->Release();
                    if (tex)
                        tex->Release();
                    Log("materials' reflection targets %ux%u: failed", w, h);
                    m_reflW = m_reflH = 0;
                    return;
                }
                m_reflTex[i] = tex;
                m_reflRtv[i] = static_cast<Rtv12*>(rtv);
                m_reflSrv[i] = static_cast<Srv12*>(srv);
            }
            m_reflW = w;
            m_reflH = h;
            Log("materials' reflection targets %ux%u (their SSR)", w, h);
        }
        if (m_reflFrame != m_frame)
        {
            static const FLOAT kZero[4] = {};
            ClearRenderTargetView(m_reflRtv[0], kZero);
            ClearRenderTargetView(m_reflRtv[1], kZero);
            m_reflFrame = m_frame;
        }
        m_reflDraws++;
        m_reflScene = m_rtv[0]->info;
        if (m_matSsrTriedFrame == m_frame || m_vfogTriedFrame == m_frame) // after the main pass: the first-person weapon and hands (their late pass)
        {
            m_reflLateFrame = m_frame;
            m_stats.reflLateDraws++;
        }
        for (int i = 0; i < 2; i++)
        {
            m_reflRtv[i]->info->outputBound++;
            Bind(m_rtv[3 + i], m_reflRtv[i]);
        }
        m_omDirty = m_psoDirty = true;
    }

    // A draw whose pixel shader does not write them: the targets off again (what a shader leaves unwritten is undefined).
    void UnbindReflTargets()
    {
        if (!m_rtv[3] || m_rtv[3] != m_reflRtv[0])
            return;
        Bind(m_rtv[3], static_cast<Rtv12*>(nullptr));
        Bind(m_rtv[4], static_cast<Rtv12*>(nullptr));
        m_omDirty = m_psoDirty = true;
    }

    bool EnsureMatSsrPipeline()
    {
        if (m_matSsrPso || m_matSsrFailed)
            return m_matSsrPso != nullptr;
        m_matSsrFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code[6] = {};
        const char* entries[6] = {"vs", "ps", "trace", "resolve", "temporal", "voxSpec"};
        const char* targets[6] = {"vs_5_0", "ps_5_0", "cs_5_0", "cs_5_0", "cs_5_0", "cs_5_0"};
        for (int i = 0; i < 6; i++)
        {
            ID3DBlob* errors = nullptr;
            if (FAILED(compile(kMatSsrShader, strlen(kMatSsrShader), "CryMT_MatSsr", nullptr, nullptr, entries[i], targets[i], 1 << 15, 0, &code[i], &errors)))
            {
                Log("materials SSR shader %s: %s", entries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                for (int j = 0; j < i; j++)
                    code[j]->Release();
                return false;
            }
            if (errors)
                errors->Release();
        }
        // One layout for the five passes: t0..t15, t16 camGiTex, t17 voxSpecTex, t18..t53 voxel 3D grids, then u0..u2, plus b1.
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 54, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 54}};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 40;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[2].Descriptor.ShaderRegister = 1;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC samplers[3]{};
        for (int i = 0; i < 3; i++)
        {
            samplers[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW =
                i == 2 ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
            samplers[i].ShaderRegister = i;
            samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 3;
        rd.pParameters = params;
        rd.NumStaticSamplers = 3;
        rd.pStaticSamplers = samplers;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_matSsrRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();
        if (SUCCEEDED(hr))
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_matSsrRoot;
            pd.VS = {code[0]->GetBufferPointer(), code[0]->GetBufferSize()};
            pd.PS = {code[1]->GetBufferPointer(), code[1]->GetBufferSize()};
            // Added onto the scene: rgb plus (the replacement may be negative: a darker scene than the cube), alpha kept.
            D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[0];
            b.BlendEnable = TRUE;
            b.SrcBlend = b.DestBlend = D3D12_BLEND_ONE;
            b.BlendOp = D3D12_BLEND_OP_ADD;
            b.SrcBlendAlpha = D3D12_BLEND_ZERO;
            b.DestBlendAlpha = D3D12_BLEND_ONE;
            b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            b.LogicOp = D3D12_LOGIC_OP_NOOP;
            b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
            pd.SampleMask = UINT_MAX;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.DepthStencilState.DepthEnable = FALSE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            pd.SampleDesc.Count = 1;
            hr = g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_matSsrPso));
        }
        for (int i = 0; i < 4 && SUCCEEDED(hr); i++)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = m_matSsrRoot;
            cd.CS = {code[2 + i]->GetBufferPointer(), code[2 + i]->GetBufferSize()};
            hr = g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_matSsrCs[i]));
        }
        for (ID3DBlob* c : code)
            c->Release();
        if (SUCCEEDED(hr) && !m_ssrNull3d[0].ptr)
        {
            static const DXGI_FORMAT kFmts[4] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                                                 DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R11G11B10_FLOAT};
            for (int f = 0; f < 4; f++)
            {
                m_ssrNull3d[f] = g_srvCpu.Alloc();
                D3D12_SHADER_RESOURCE_VIEW_DESC nd{};
                nd.Format = kFmts[f];
                nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nd.Texture3D.MipLevels = 1;
                g.dev->CreateShaderResourceView(nullptr, &nd, m_ssrNull3d[f]);
            }
        }
        if (SUCCEEDED(hr) && !m_ssrNullUav.ptr)
        {
            m_ssrNullUav = g_srvCpu.Alloc();
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            g.dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, m_ssrNullUav);
        }
        if (SUCCEEDED(hr) && !m_ssrNullDistUav.ptr)
        {
            m_ssrNullDistUav = g_srvCpu.Alloc();
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R16_FLOAT;
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            g.dev->CreateUnorderedAccessView(nullptr, nullptr, &ud, m_ssrNullDistUav);
        }
        if (FAILED(hr))
            m_matSsrPso = nullptr;
        m_matSsrFailed = FAILED(hr);
        Log("materials SSR pipeline: %s", SUCCEEDED(hr) ? "ready" : "failed");
        return SUCCEEDED(hr);
    }

    // The trace/resolve results (RGBA16F), hit distance (R16F), and ping-pong temporal history + metadata (RGBA16F).
    bool EnsureSsrHit()
    {
        auto ensureTex = [&](TextureCore& t, D3D12_CPU_DESCRIPTOR_HANDLE& srv, D3D12_CPU_DESCRIPTOR_HANDLE& uav, DXGI_FORMAT fmt,
                             D3D12_RESOURCE_STATES initState) -> bool {
            if (t.res && t.width == m_reflW && t.height == m_reflH)
                return true;
            DeferRelease(t.res);
            t.res = nullptr;
            t.width = t.height = 0;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = m_reflW;
            d.Height = m_reflH;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initState, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&t.res))))
            {
                t.res = nullptr;
                return false;
            }
            t.width = m_reflW;
            t.height = m_reflH;
            t.format = fmt;
            t.state = initState;
            if (!srv.ptr)
                srv = g_srvCpu.Alloc();
            if (!uav.ptr)
                uav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(t.res, nullptr, srv);
            g.dev->CreateUnorderedAccessView(t.res, nullptr, nullptr, uav);
            return true;
        };
        const bool histNew = !m_ssrHitHist[0].res || m_ssrHitHist[0].width != m_reflW || m_ssrHitHist[0].height != m_reflH;
        for (int i = 0; i < 2; i++)
        {
            if (!ensureTex(m_ssrHit[i], m_ssrHitSrv[i], m_ssrHitUav[i], DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                return false;
            if (!ensureTex(m_ssrHitHist[i], m_ssrHitHistSrv[i], m_ssrHitHistUav[i], DXGI_FORMAT_R16G16B16A16_FLOAT, kSrvState))
                return false;
            if (!ensureTex(m_ssrMetaHist[i], m_ssrMetaHistSrv[i], m_ssrMetaHistUav[i], DXGI_FORMAT_R16G16B16A16_FLOAT, kSrvState))
                return false;
        }
        if (!ensureTex(m_ssrDist, m_ssrDistSrv, m_ssrDistUav, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
            return false;
        if (histNew)
        {
            m_ssrHistFrame = ~0ull;
            m_ssrHistCur = 0;
        }
        const UINT vw = std::max(1u, m_reflW / 2), vh = std::max(1u, m_reflH / 2);
        if (!m_ssrVox.res || m_ssrVox.width != vw || m_ssrVox.height != vh)
        {
            DeferRelease(m_ssrVox.res);
            m_ssrVox.res = nullptr;
            m_ssrVox.width = m_ssrVox.height = 0;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = vw;
            d.Height = vh;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_ssrVox.res))))
            {
                m_ssrVox.res = nullptr;
                return false;
            }
            m_ssrVox.width = vw;
            m_ssrVox.height = vh;
            m_ssrVox.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            m_ssrVox.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!m_ssrVoxSrv.ptr)
                m_ssrVoxSrv = g_srvCpu.Alloc();
            if (!m_ssrVoxUav.ptr)
                m_ssrVoxUav = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_ssrVox.res, nullptr, m_ssrVoxSrv);
            g.dev->CreateUnorderedAccessView(m_ssrVox.res, nullptr, nullptr, m_ssrVoxUav);
        }
        return true;
    }

    // CRYMT_SSR_NOWEAPON: 1 (default) masks first-person weapon/hands out of prevScene.a and blur pyramid so SSR falls back to cube.
    static bool SsrNoWeapon()
    {
        static const bool env = MatSsrSetting(L"CRYMT_SSR_NOWEAPON", 1, 0, 1) != 0;
        return env;
    }

    bool EnsureSsrBlurPipeline()
    {
        if (m_ssrBlurPso[0] || m_ssrBlurFailed)
            return m_ssrBlurPso[0] != nullptr;
        m_ssrBlurFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code[3] = {};
        const char* entries[3] = {"downFirst", "downNext", "copyScene"};
        for (int i = 0; i < 3; i++)
        {
            ID3DBlob* errors = nullptr;
            if (FAILED(compile(kSsrBlurShader, strlen(kSsrBlurShader), "CryMT_SsrBlur", nullptr, nullptr, entries[i], "cs_5_0", 1 << 15, 0, &code[i], &errors)))
            {
                Log("SSR blur shader %s: %s", entries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                if (errors)
                    errors->Release();
                for (int j = 0; j < i; j++)
                    code[j]->Release();
                return false;
            }
            if (errors)
                errors->Release();
        }
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 6;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        rd.NumStaticSamplers = 1;
        rd.pStaticSamplers = &sampler;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr))
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_ssrBlurRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();
        for (int i = 0; i < 3; i++)
        {
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_ssrBlurRoot;
                pd.CS = {code[i]->GetBufferPointer(), code[i]->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_ssrBlurPso[i]));
            }
            code[i]->Release();
        }
        if (FAILED(hr))
            m_ssrBlurPso[0] = m_ssrBlurPso[1] = m_ssrBlurPso[2] = nullptr;
        m_ssrBlurFailed = FAILED(hr);
        Log("SSR blur pipeline: %s", SUCCEEDED(hr) ? "ready" : "failed");
        return SUCCEEDED(hr);
    }

    // Copies the finished HDR scene into prevScene, marking first-person pixels (hwDepth < 0.1) as alpha = 0 so SSR
    // does not smear or reflect the previous frame's weapon/hands.
    bool CopySceneMasked(TextureCore* color, TextureCore* depth, ID3D12Resource* dstRes, D3D12_CPU_DESCRIPTOR_HANDLE dstUav, UINT w, UINT h)
    {
        if (!color || !color->res || color->samples != 1 || !dstRes || !dstUav.ptr || !EnsureSsrBlurPipeline())
            return false;
        const bool useDepth = SsrNoWeapon() && depth && depth->res && depth->samples == 1 && depth->width >= w && depth->height >= h;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(4, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        g.dev->CreateShaderResourceView(color->res, nullptr, cpu);
        if (useDepth)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DepthSrvFormat(depth->format);
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            g.dev->CreateShaderResourceView(depth->res, &sd, {cpu.ptr + g.srvInc});
        }
        else
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, dstUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, dstUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        Require(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (useDepth)
            Require(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        m_barriers.push_back(Transition(dstRes, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        FlushBarriers();
        const uint32_t k[6] = {w, h, useDepth ? depth->width : w, useDepth ? depth->height : h, useDepth ? 1u : 0u, 0u};
        m_list->SetComputeRootSignature(m_ssrBlurRoot);
        m_list->SetPipelineState(m_ssrBlurPso[2]);
        m_list->SetComputeRoot32BitConstants(0, 6, k, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        m_barriers.push_back(Transition(dstRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
        FlushBarriers();
        RestoreListState();
        return true;
    }

    // The previous frame's scene (the GI's copy, m_ssrPrevRes) halved level by level: level 0 half its size, 6 levels.
    void RunSsrBlur()
    {
        if (m_ssrBlurFrame == m_frame || !m_ssrPrevOn || !m_ssrPrevRes || !m_ssrPrevSrv.ptr || !EnsureSsrBlurPipeline())
            return;
        const D3D12_RESOURCE_DESC sd = m_ssrPrevRes->GetDesc();
        const UINT sw = static_cast<UINT>(sd.Width), sh = sd.Height;
        const UINT w = std::max(1u, sw / 2), h = std::max(1u, sh / 2);
        if (!m_ssrBlur.res || m_ssrBlur.width != w || m_ssrBlur.height != h)
        {
            DeferRelease(m_ssrBlur.res);
            m_ssrBlur.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = kSsrBlurLevels;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_ssrBlur.res))))
            {
                m_ssrBlur.res = nullptr;
                m_ssrBlur.width = m_ssrBlur.height = 0;
                return;
            }
            m_ssrBlur.width = w;
            m_ssrBlur.height = h;
            m_ssrBlur.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            m_ssrBlur.samples = 1;
            m_ssrBlur.mips = kSsrBlurLevels;
            m_ssrBlur.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!m_ssrBlurSrv.ptr)
                m_ssrBlurSrv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_ssrBlur.res, nullptr, m_ssrBlurSrv);
            for (UINT m = 0; m < kSsrBlurLevels; m++)
            {
                if (!m_ssrBlurMipSrv[m].ptr)
                    m_ssrBlurMipSrv[m] = g_srvCpu.Alloc();
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MostDetailedMip = m;
                sd.Texture2D.MipLevels = 1;
                g.dev->CreateShaderResourceView(m_ssrBlur.res, &sd, m_ssrBlurMipSrv[m]);
                if (!m_ssrBlurUav[m].ptr)
                    m_ssrBlurUav[m] = g_srvCpu.Alloc();
                D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                ud.Texture2D.MipSlice = m;
                g.dev->CreateUnorderedAccessView(m_ssrBlur.res, nullptr, &ud, m_ssrBlurUav[m]);
            }
            Log("SSR blur %ux%u, %u levels", w, h, kSsrBlurLevels);
        }
        auto subTransition = [](ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after, UINT sub) {
            D3D12_RESOURCE_BARRIER b = Transition(r, before, after);
            b.Transition.Subresource = sub;
            return b;
        };
        D3D12_CPU_DESCRIPTOR_HANDLE cpu0;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu0;
        while (!m_srvRing.TryAlloc(4 * kSsrBlurLevels, cpu0, gpu0))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        Require(&m_ssrBlur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetComputeRootSignature(m_ssrBlurRoot);
        UINT pw = sw, ph = sh;
        for (UINT m = 0; m < kSsrBlurLevels; m++)
        {
            const UINT dw = std::max(1u, w >> m), dh = std::max(1u, h >> m);
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu{cpu0.ptr + 4 * m * g.srvInc};
            const D3D12_GPU_DESCRIPTOR_HANDLE gpu{gpu0.ptr + 4 * m * g.srvInc};
            if (m > 0)
            {
                m_barriers.push_back(subTransition(m_ssrBlur.res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState, m - 1));
                FlushBarriers();
            }
            g.dev->CopyDescriptorsSimple(1, cpu, m ? m_ssrBlurMipSrv[m - 1] : m_ssrPrevSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, m_ssrBlurUav[m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, m_ssrBlurUav[m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const uint32_t k[6] = {dw, dh, pw, ph, 0, 0};
            m_list->SetPipelineState(m_ssrBlurPso[m ? 1 : 0]);
            m_list->SetComputeRoot32BitConstants(0, 6, k, 0);
            m_list->SetComputeRootDescriptorTable(1, gpu);
            m_list->Dispatch((dw + 7) / 8, (dh + 7) / 8, 1);
            pw = dw;
            ph = dh;
        }
        m_barriers.push_back(subTransition(m_ssrBlur.res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState, kSsrBlurLevels - 1));
        FlushBarriers();
        m_ssrBlur.state = kSrvState;
        RestoreListState();
        m_ssrBlurFrame = m_frame;
    }

    // Before the scene's fog pass (m_rtv[0]: the scene's colour): the depth pyramid if the water has not made it yet, the
    // blurred previous scene, then the full-screen pass added onto the scene. nearestOnly: the late pass for the
    // materials drawn after it (the first-person weapon and hands), their pixels only.
    void RunMatSsr(bool nearestOnly = false, bool late = false,
                   Rtv12* sceneOverride = nullptr,
                   TextureCore* reflOverride0 = nullptr, TextureCore* reflOverride1 = nullptr,
                   D3D12_CPU_DESCRIPTOR_HANDLE reflSrv0 = {}, D3D12_CPU_DESCRIPTOR_HANDLE reflSrv1 = {})
    {
        UnbindReflTargets(); // read now
        Rtv12* scene = sceneOverride ? sceneOverride : m_rtv[0];
        const bool useOpticRefl = reflOverride0 && reflOverride1 && reflSrv0.ptr && reflSrv1.ptr;
        if (useOpticRefl)
        {
            if (!m_reflTex[0] && (m_reflW != reflOverride0->width || m_reflH != reflOverride0->height))
            {
                m_reflW = reflOverride0->width;
                m_reflH = reflOverride0->height;
            }
            if (m_reflW != reflOverride0->width || m_reflH != reflOverride0->height)
                return;
        }
        if (!scene || (!useOpticRefl && (!m_reflSrv[0] || !m_reflSrv[1])) || !m_ssrPrevOn || !m_ssrPrevRes || !m_ssrPrevSrv.ptr || !m_jitterCpu.ptr || !EnvEngineOn() ||
            !m_ldrCubeReady || !m_ldrCubeSrv.ptr)
        {
            m_stats.matSsrSkipped++;
            if (!scene || (!useOpticRefl && (!m_reflSrv[0] || !m_reflSrv[1])))
                m_stats.matSsrSkipNoRefl++;
            else if (!m_ssrPrevOn || !m_ssrPrevSrv.ptr || !m_jitterCpu.ptr)
                m_stats.matSsrSkipNoPrev++;
            else
                m_stats.matSsrSkipNoCube++;
            return;
        }
        if (m_hizFrame != m_frame && m_zTargetFrame == m_frame)
        {
            m_hizTriedFrame = m_frame; // the water's turn taken: it reads this one
            PassName("CryMT HiZ");
            RunHiz();
            PassNameEnd();
        }
        if (m_hizFrame != m_frame || !EnsureMatSsrPipeline() || !EnsureSsrHit())
        {
            m_stats.matSsrSkipped++;
            m_stats.matSsrSkipNoHiz++;
            return;
        }
        RunSsrBlur(); // once a frame
        const bool blur = m_ssrBlurFrame == m_frame && m_ssrBlurSrv.ptr;
        const bool smooth = MatSsrSmooth() != 0;
        const bool giOk = Gi().on && m_giRunFrame == m_frame && m_giCpu.ptr != 0;
        const bool useOpticGi = useOpticRefl && m_optic1pLitFrame == m_frame && m_optic1pGi.res && m_optic1pGiSrv.ptr;
        const bool camGiOk = giOk && m_giCam != nullptr;
        const bool conesOk = giOk && m_voxValid && Gi().voxelMix > 0 && Gi().voxelMix < 4 && m_vox[0] && m_voxDir[0] && m_voxL1[0];
        const bool voxSpecOn = conesOk && MatSsrVoxel() != 0 && m_matSsrCs[3] != nullptr && m_ssrVox.res != nullptr;
        const bool envGroundOn = EnvGround() != 0 && m_giTerrainCamValid;
        const UINT voxW = std::max(1u, m_reflW / 2), voxH = std::max(1u, m_reflH / 2);
        const UploadAlloc poolUp = FrameUpload(512, 256);
        const bool poolReady = m_ldrPoolReady && m_ldrPoolSrv.ptr != 0;
        const bool poolActive = m_envPoolPkt.envPoolOn != 0 && poolReady;
        if (poolUp.cpu)
        {
            auto* f = reinterpret_cast<float*>(poolUp.cpu);
            memset(f, 0, 512);
            f[0] = poolActive ? 1.0f : 0.0f;
            f[1] = m_envPoolPkt.envContactOn ? 1.0f : 0.0f;
            f[2] = static_cast<float>(m_activeFwdSlot);
            for (int s = 0; s < kEnvPoolSlots; s++)
            {
                const EnvPoolSlotMeta& m = m_envPoolPkt.slots[s];
                float* sp = f + 4 + s * 4;
                float* sb = f + 4 + kEnvPoolSlots * 4 + s * 4;
                float* se = f + 4 + kEnvPoolSlots * 8 + s * 4;
                sp[0] = m.probeRelCam[0];
                sp[1] = m.probeRelCam[1];
                sp[2] = m.probeRelCam[2];
                sp[3] = m_poolSlotReady[s] ? m.kind : 0.0f;
                sb[0] = m.boxRelCam[0];
                sb[1] = m.boxRelCam[1];
                sb[2] = m.boxRelCam[2];
                sb[3] = m.yaw;
                se[0] = m.halfExt[0];
                se[1] = m.halfExt[1];
                se[2] = m.halfExt[2];
                se[3] = m.volume;
            }
            for (int l = 0; l < kVoxLevels; l++)
            {
                float* vg = f + 76 + l * 4;
                vg[0] = static_cast<float>(m_voxPrevGrid[l][0]);
                vg[1] = static_cast<float>(m_voxPrevGrid[l][1]);
                vg[2] = static_cast<float>(m_voxPrevGrid[l][2]);
                vg[3] = (voxSpecOn && m_vox[l] && m_voxPrevGrid[l][0] > -(1 << 20)) ? 1.0f : 0.0f;
            }
            f[92] = Gi().voxelSize;
            f[93] = voxSpecOn ? std::min(std::max(Gi().voxelReach, 64.0f), 160.0f) : 0.0f;
            f[94] = static_cast<float>(ConeDirMode());
            f[95] = (Gi().mipOpacity > 3) ? 1.0f : 0.0f;
            f[96] = envGroundOn ? 1.0f : 0.0f;
            f[97] = m_giTerrainCamZ - m_matSsrBoxH[11]; // groundRelZ = terrZ - camWorldZ (boxH[2].w)
            f[98] = static_cast<float>(voxW);
            f[99] = static_cast<float>(voxH);
        }
        const D3D12_GPU_VIRTUAL_ADDRESS poolCbGpu = poolUp.res ? (poolUp.res->GetGPUVirtualAddress() + poolUp.offset) : 0;
        constexpr UINT kTable = 57; // t0..t53, u0..u2
        const UINT numPasses = voxSpecOn ? 5u : 4u;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(numPasses * kTable, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        const bool isMainWorld = !nearestOnly && !late;
        const bool wantTemporal = isMainWorld && MatSsrTemporal() != 0;
        const bool histValid = wantTemporal && !m_ssrCamCut && m_ssrPrevCamFrame != ~0ull && m_ssrHistFrame == m_ssrPrevCamFrame && m_ssrPrevOn;
        const int prevHist = m_ssrHistCur;
        const int curHist = 1 - m_ssrHistCur;
        const bool bendOk = g_objectMotion && m_bendSrv && m_bendSrv->info && m_bendFrame == m_frame && m_bendW == m_reflW && m_bendH == m_reflH;
        if (bendOk)
            m_bendSrv->Refresh();
        const D3D12_CPU_DESCRIPTOR_HANDLE poolSrv = poolReady ? m_ldrPoolSrv : NullSrvCubeArray();
        const bool hdrPrefOk = m_hdrPrefCubeReady && m_hdrPrefCubeSrv.ptr;
        const bool hdrPrefPoolOk = poolReady && m_hdrPrefPoolReady && m_hdrPrefPoolSrv.ptr;
        const D3D12_CPU_DESCRIPTOR_HANDLE hdrCubeSrv = hdrPrefOk ? m_hdrPrefCubeSrv : NullSrvCube();
        const D3D12_CPU_DESCRIPTOR_HANDLE hdrPoolSrv = hdrPrefPoolOk ? m_hdrPrefPoolSrv : NullSrvCubeArray();
        const D3D12_CPU_DESCRIPTOR_HANDLE resolvedSrv = m_ssrHitSrv[smooth ? 1 : 0];
        const D3D12_CPU_DESCRIPTOR_HANDLE finalSrv = wantTemporal ? m_ssrHitHistSrv[curHist] : resolvedSrv;
        for (UINT pass = 0; pass < numPasses; pass++)
        {
            const bool isVox = (pass == 4);
            const D3D12_CPU_DESCRIPTOR_HANDLE base[18] = {
                useOpticRefl ? reflSrv0 : m_reflSrv[0]->cpu, useOpticRefl ? reflSrv1 : m_reflSrv[1]->cpu, m_hizSrv, m_jitterCpu, m_ssrPrevSrv, m_ldrCubeSrv,
                blur ? m_ssrBlurSrv : m_ssrPrevSrv,
                pass == 0 ? g_nullSrv : (pass == 3 || isVox) ? finalSrv : pass == 2 ? resolvedSrv : m_ssrHitSrv[0],
                useOpticGi ? m_optic1pGiSrv : (giOk ? m_giCpu : g_nullSrv), poolSrv,
                (pass >= 1) ? m_ssrDistSrv : g_nullSrv,
                (pass == 0 && bendOk) ? m_bendSrv->cpu : g_nullSrv,
                pass == 2 ? m_ssrHitHistSrv[prevHist] : g_nullSrv,
                pass == 2 ? m_ssrMetaHistSrv[prevHist] : ((pass == 3 || isVox) && wantTemporal ? m_ssrMetaHistSrv[curHist] : g_nullSrv),
                pass == 3 ? hdrCubeSrv : NullSrvCube(),
                pass == 3 ? hdrPoolSrv : NullSrvCubeArray(),
                g_nullSrv, // t16: camGiTex
                (pass == 3 && voxSpecOn) ? m_ssrVoxSrv : g_nullSrv}; // t17: voxSpecTex
            const D3D12_CPU_DESCRIPTOR_HANDLE uavs[3] = {
                pass == 0 ? m_ssrHitUav[0] : pass == 1 ? m_ssrHitUav[1] : pass == 2 ? m_ssrHitHistUav[curHist] : isVox ? m_ssrVoxUav : m_ssrNullUav,
                pass == 0 ? m_ssrDistUav : m_ssrNullDistUav,
                pass == 2 ? m_ssrMetaHistUav[curHist] : m_ssrNullUav};
            const auto dstAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + (pass * kTable + idx) * g.srvInc}; };
            for (UINT i = 0; i < 18; i++)
                g.dev->CopyDescriptorsSimple(1, dstAt(i), base[i], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (pass == 3 && camGiOk)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC csd{};
                csd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                csd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                csd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                csd.Texture2D.MipLevels = 1;
                g.dev->CreateShaderResourceView(m_giCam, &csd, dstAt(16));
            }
            if (isVox)
            {
                for (int l = 0; l < kVoxLevels; l++)
                {
                    D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
                    vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                    vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                    vd.Texture3D.MipLevels = m_vox[l] ? kVoxMips : 1;
                    g.dev->CreateShaderResourceView(m_vox[l], &vd, dstAt(18 + l));
                    vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    vd.Texture3D.MipLevels = m_voxDir[l] ? (kVoxMips - 1) : 1;
                    g.dev->CreateShaderResourceView(m_voxDir[l], &vd, dstAt(22 + l));
                    vd.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
                    vd.Texture3D.MipLevels = m_voxL1[l] ? kVoxMips : 1;
                    g.dev->CreateShaderResourceView(m_voxL1[l], &vd, dstAt(26 + l));
                    vd.Format = DXGI_FORMAT_R11G11B10_FLOAT;
                    vd.Texture3D.MipLevels = (m_voxSixReady && m_voxSix[l][0]) ? kVoxMips : 1;
                    for (int f = 0; f < 6; f++)
                        g.dev->CreateShaderResourceView((m_voxSixReady && m_voxSix[l][f]) ? m_voxSix[l][f] : nullptr, &vd, dstAt(30 + l * 6 + f));
                }
            }
            else
            {
                for (UINT l = 0; l < 4; l++)
                {
                    g.dev->CopyDescriptorsSimple(1, dstAt(18 + l), m_ssrNull3d[0], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    g.dev->CopyDescriptorsSimple(1, dstAt(22 + l), m_ssrNull3d[1], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    g.dev->CopyDescriptorsSimple(1, dstAt(26 + l), m_ssrNull3d[2], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
                for (UINT s6 = 0; s6 < 24; s6++)
                    g.dev->CopyDescriptorsSimple(1, dstAt(30 + s6), m_ssrNull3d[3], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            for (UINT u = 0; u < 3; u++)
                g.dev->CopyDescriptorsSimple(1, dstAt(54 + u), uavs[u], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        Require(useOpticRefl ? static_cast<ResourceInfo*>(reflOverride0) : m_reflSrv[0]->info, kSrvState);
        Require(useOpticRefl ? static_cast<ResourceInfo*>(reflOverride1) : m_reflSrv[1]->info, kSrvState);
        if (useOpticGi)
            Require(&m_optic1pGi, kSrvState);
        Require(&m_hiz, kSrvState);
        Require(&m_ldrCube, kSrvState);
        if (poolReady)
            Require(&m_ldrPool, kSrvState);
        if (hdrPrefOk)
            Require(&m_hdrPrefCube, kSrvState);
        if (hdrPrefPoolOk)
            Require(&m_hdrPrefPool, kSrvState);
        if (blur)
            Require(&m_ssrBlur, kSrvState);
        if (bendOk)
            Require(m_bendSrv->info, kSrvState);
        Require(&m_ssrHit[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_ssrDist, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&m_ssrHit[1], kSrvState);
        FlushBarriers();
        const int mode = MatSsrMode();
        const float scaleAll = g_giControl.active ? g_giControl.envAllScale.load() : 1.0f; // as the cube holds it (EncodeMaterialsCube)
        float k[40] = {static_cast<float>(m_reflW), static_cast<float>(m_reflH), MatSsrRough() / 100.0f, MatSsrStrength() / 100.0f,
                       mode == 2 ? 1.0f : mode == 3 ? 2.0f : 0.0f, 120.0f, nearestOnly ? 1.0f : 0.0f, static_cast<float>(MatSsrWeapon()),
                       MatSsrEdge() / 100.0f, std::max(scaleAll, 0.01f), MatSsrLightFree() ? 1.0f : 0.0f, smooth ? 1.0f : 0.0f,
                       MatSsrEnc() ? 1.0f : 0.0f, static_cast<float>(MatSsrFirst()),
                       MatSsrSky() && m_hizNearOverFar > 0 ? 1.0f : 0.0f, m_hizNearOverFar * 1.02f}; // the sky: near / w <= near / far
        memcpy(&k[16], m_matSsrBoxH, sizeof(m_matSsrBoxH)); // the box projection (the ps reads its cube's data as fragLib does)
        k[31] = giOk ? static_cast<float>(MatSsrSpecOcc()) : 0.0f; // boxH[3].w: cubemap specular occlusion mode
        k[32] = static_cast<float>(m_frame & 255ull);
        k[33] = wantTemporal ? 1.0f : 0.0f;
        k[34] = histValid ? 1.0f : 0.0f;
        k[35] = m_ssrCamSpeed;
        k[36] = bendOk ? std::min(std::max(m_ssrFrameDt, 0.0f), 0.1f) * 60.0f : 0.0f;
        k[37] = GpuOptOn() ? 1.0f : 0.0f;
        m_list->SetComputeRootSignature(m_matSsrRoot);
        m_list->SetComputeRoot32BitConstants(0, 40, k, 0);
        if (poolCbGpu)
            m_list->SetComputeRootConstantBufferView(2, poolCbGpu);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->SetPipelineState(m_matSsrCs[0]);
        m_list->Dispatch((m_reflW + 7) / 8, (m_reflH + 7) / 8, 1);
        if (smooth)
        {
            Require(&m_ssrHit[0], kSrvState);
            Require(&m_ssrDist, kSrvState);
            Require(&m_ssrHit[1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + kTable * g.srvInc});
            m_list->SetPipelineState(m_matSsrCs[1]);
            m_list->Dispatch((m_reflW + 7) / 8, (m_reflH + 7) / 8, 1);
        }
        if (wantTemporal)
        {
            Require(&m_ssrHit[smooth ? 1 : 0], kSrvState);
            Require(&m_ssrDist, kSrvState);
            Require(&m_ssrHitHist[prevHist], kSrvState);
            Require(&m_ssrMetaHist[prevHist], kSrvState);
            Require(&m_ssrHitHist[curHist], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Require(&m_ssrMetaHist[curHist], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + 2 * kTable * g.srvInc});
            m_list->SetPipelineState(m_matSsrCs[2]);
            m_list->Dispatch((m_reflW + 7) / 8, (m_reflH + 7) / 8, 1);
            m_ssrHistCur = curHist;
            m_ssrHistFrame = m_frame;
        }
        if (m_ssrDumpWanted && !nearestOnly && !useOpticRefl && m_matSsrLateFrame != m_frame) // the capture: k, the direction, the hits (<tag>_reflk.f16 ...)
        {
            TextureCore* hit = wantTemporal ? &m_ssrHitHist[curHist] : &m_ssrHit[smooth ? 1 : 0];
            Require(m_reflSrv[0]->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Require(m_reflSrv[1]->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Require(hit, D3D12_RESOURCE_STATE_COPY_SOURCE);
            FlushBarriers();
            RecordDump(m_reflSrv[0]->info->res, "reflk", 1);
            RecordDump(m_reflSrv[1]->info->res, "refldir", 1);
            RecordDump(hit->res, "ssrhit", 1);
            m_ssrDumpWanted = false;
            Require(m_reflSrv[0]->info, kSrvState);
            Require(m_reflSrv[1]->info, kSrvState);
        }
        Require(&m_ssrHit[0], kSrvState);
        Require(&m_ssrHit[1], kSrvState);
        Require(&m_ssrDist, kSrvState);
        if (wantTemporal)
        {
            Require(&m_ssrHitHist[curHist], kSrvState);
            Require(&m_ssrMetaHist[curHist], kSrvState);
        }
        if (voxSpecOn)
        {
            for (int l = 0; l < kVoxLevels; l++)
            {
                if (m_vox[l])
                    m_barriers.push_back(Transition(m_vox[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                if (m_voxDir[l])
                    m_barriers.push_back(Transition(m_voxDir[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                if (m_voxL1[l])
                    m_barriers.push_back(Transition(m_voxL1[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                if (m_voxSixReady)
                    for (int f = 0; f < 6; f++)
                        if (m_voxSix[l][f])
                            m_barriers.push_back(Transition(m_voxSix[l][f], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
            }
            Require(&m_ssrVox, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + 4 * kTable * g.srvInc});
            m_list->SetPipelineState(m_matSsrCs[3]);
            m_list->Dispatch((voxW + 7) / 8, (voxH + 7) / 8, 1);
            Require(&m_ssrVox, kSrvState);
            for (int l = 0; l < kVoxLevels; l++)
            {
                if (m_vox[l])
                    m_barriers.push_back(Transition(m_vox[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                if (m_voxDir[l])
                    m_barriers.push_back(Transition(m_voxDir[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                if (m_voxL1[l])
                    m_barriers.push_back(Transition(m_voxL1[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                if (m_voxSixReady)
                    for (int f = 0; f < 6; f++)
                        if (m_voxSix[l][f])
                            m_barriers.push_back(Transition(m_voxSix[l][f], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            }
        }
        if (camGiOk)
            m_barriers.push_back(Transition(m_giCam, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
        Require(scene->info, D3D12_RESOURCE_STATE_RENDER_TARGET);
        FlushBarriers();
        m_list->SetGraphicsRootSignature(m_matSsrRoot);
        m_list->SetPipelineState(m_matSsrPso);
        m_list->SetGraphicsRoot32BitConstants(0, 40, k, 0);
        if (poolCbGpu)
            m_list->SetGraphicsRootConstantBufferView(2, poolCbGpu);
        m_list->SetGraphicsRootDescriptorTable(1, {gpu.ptr + 3 * kTable * g.srvInc});
        const D3D12_VIEWPORT viewport = {0, 0, static_cast<float>(m_reflW), static_cast<float>(m_reflH), 0, 1};
        const D3D12_RECT scissor = {0, 0, static_cast<LONG>(m_reflW), static_cast<LONG>(m_reflH)};
        m_list->RSSetViewports(1, &viewport);
        m_list->RSSetScissorRects(1, &scissor);
        m_list->OMSetRenderTargets(1, &scene->cpu, FALSE, nullptr);
        m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_list->DrawInstanced(3, 1, 0, 0);
        if (camGiOk)
        {
            m_barriers.push_back(Transition(m_giCam, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            FlushBarriers();
        }
        RestoreListState();
        if (nearestOnly || late)
            m_stats.matSsrLateRuns++;
        else
            m_stats.matSsrRuns++;
        if (m_stats.matSsrRuns == 1)
            Log("materials SSR: first pass at frame %llu (%ux%u, %d material draws wrote the targets)", static_cast<unsigned long long>(m_frame),
                m_reflW, m_reflH, static_cast<int>(m_reflDraws));
    }
