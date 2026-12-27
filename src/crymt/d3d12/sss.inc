// CryMT D3D12 back end, class Device: Bend's screen-space shadows.
// Included inside the class in D3D12Backend.cpp, where this text stood.

    // Bend's screen-space shadows (BendSss.h): compiled with the sample counts asked for; root: 20 constants (b0) and
    // a table of t0 the depth, t1 the foliage mask, t2 the hardware depth (the first-person view), u0 the result.
    // The rays' lengths in pixels by the picture's height (Bend's 60 at 1080, so the same share of the screen everywhere); the
    // first-person view's second pass 3 times as long (a weapon a hand's breadth from the eye covers hundreds of pixels:
    // the hands under it stayed lit past 60; the user, 2026-11-25). A height's change compiles them anew.
    bool EnsureSssPipeline(UINT height)
    {
        const int want[2] = {std::min(std::max(static_cast<int>(Gi().sssSamples * height / 1080.0f + 0.5f), 16), 256),
                             std::min(std::max(static_cast<int>(1.5f * Gi().sssSamples * height / 1080.0f + 0.5f), 32), 224)}; // every second pixel: 3 times as far
        if (m_sssPso && (want[0] != m_sssCount[0] || want[1] != m_sssCount[1]))
        {
            for (ID3D12PipelineState** p : {&m_sssPso, &m_sssPsoFirst})
            {
                if (*p)
                    DeferRelease(*p);
                *p = nullptr;
            }
        }
        if (m_sssPso || m_sssFailed)
            return m_sssPso != nullptr;
        m_sssFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code[3] = {};
        for (int i = 0; i < 3; i++)
        {
            char samples[16];
            snprintf(samples, sizeof(samples), "%d", want[i < 2 ? i : 0]);
            const D3D_SHADER_MACRO macros[] = {{"SAMPLE_COUNT", samples}, {"FIRST_PERSON", i == 1 ? "1" : "0"}, {"SAMPLE_STEP", i == 1 ? "2" : "1"}, {nullptr, nullptr}};
            const char* entry = i == 2 ? "skinBlur" : "main";
            ID3DBlob* errors = nullptr;
            const HRESULT hr = compile(kBendSssShader, strlen(kBendSssShader), "CryMT_BendSss", macros, nullptr, entry, "cs_5_0", 1 << 15 /* OPTIMIZATION_LEVEL3 */, 0,
                                       &code[i], &errors);
            if (FAILED(hr))
            {
                Log("screen-space shadows shader (%s): %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                for (int j = 0; j <= i; j++)
                    if (code[j])
                        code[j]->Release();
                if (errors)
                    errors->Release();
                return false;
            }
            if (errors)
                errors->Release();
        }
        HRESULT hr = S_OK;
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 4}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 21; // CrySss (bend_sss.hlsl)
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        if (!m_sssRoot)
            hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr) && !m_sssRoot)
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_sssRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();
        for (int i = 0; i < 3; i++)
        {
            if (SUCCEEDED(hr) && (i < 2 || !m_sssSkinBlurPso))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_sssRoot;
                pd.CS = {code[i]->GetBufferPointer(), code[i]->GetBufferSize()};
                ID3D12PipelineState** target = i == 0 ? &m_sssPso : i == 1 ? &m_sssPsoFirst : &m_sssSkinBlurPso;
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(target));
            }
            code[i]->Release();
            if (i < 2)
                m_sssCount[i] = want[i];
        }
        m_sssFailed = FAILED(hr);
        Log("screen-space shadows pipeline: %s (%d samples, the first-person view %d, every second pixel)", SUCCEEDED(hr) ? "ready" : "failed", want[0], want[1]);
        return SUCCEEDED(hr);
    }

    bool EnsureNearSssPipeline()
    {
        if (m_nearTracePso && m_nearTempPso && m_nearAtrousPso)
            return true;
        if (m_nearSssFailed)
            return false;
        m_nearSssFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        static const char* const kEntries[3] = {"nearTrace", "nearTemporal", "nearAtrous"};
        ID3DBlob* code[3] = {};
        for (int i = 0; i < 3; i++)
        {
            ID3DBlob* errors = nullptr;
            const HRESULT hr = compile(kNearSssShader, strlen(kNearSssShader), "CryMT_NearSss", nullptr, nullptr,
                                       kEntries[i], "cs_5_0", 1 << 15, 0, &code[i], &errors);
            if (FAILED(hr))
            {
                Log("NearCS shader (%s): %s", kEntries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
                for (int j = 0; j <= i; j++)
                    if (code[j])
                        code[j]->Release();
                if (errors)
                    errors->Release();
                return false;
            }
            if (errors)
                errors->Release();
        }
        D3D12_DESCRIPTOR_RANGE ranges[2] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 9, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 9}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor = {0, 0}; // NearSssC (b0)
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_STATIC_SAMPLER_DESC samps[2]{};
        samps[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samps[0].AddressU = samps[0].AddressV = samps[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[0].ShaderRegister = 0;
        samps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        samps[1] = samps[0];
        samps[1].AddressU = samps[1].AddressV = samps[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        rd.NumStaticSamplers = 2;
        rd.pStaticSamplers = samps;
        ID3DBlob* blob = nullptr;
        ID3DBlob* rootErrors = nullptr;
        HRESULT hr = S_OK;
        if (!m_nearSssRoot)
            hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rootErrors);
        if (SUCCEEDED(hr) && !m_nearSssRoot)
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_nearSssRoot));
        if (blob)
            blob->Release();
        if (rootErrors)
            rootErrors->Release();
        ID3D12PipelineState** targets[3] = {&m_nearTracePso, &m_nearTempPso, &m_nearAtrousPso};
        for (int i = 0; i < 3; i++)
        {
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_nearSssRoot;
                pd.CS = {code[i]->GetBufferPointer(), code[i]->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(targets[i]));
            }
            code[i]->Release();
        }
        m_nearSssFailed = FAILED(hr);
        Log("NearCS pipeline: %s", SUCCEEDED(hr) ? "ready" : "failed");
        return SUCCEEDED(hr);
    }

    bool EnsureNearTex(TextureCore& t, D3D12_CPU_DESCRIPTOR_HANDLE& srv, D3D12_CPU_DESCRIPTOR_HANDLE& uav,
                       UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES initState)
    {
        if (t.res && t.width == w && t.height == h && t.format == fmt)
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
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initState, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.res))))
        {
            t.res = nullptr;
            t.width = t.height = 0;
            return false;
        }
        t.width = w;
        t.height = h;
        t.format = fmt;
        t.samples = 1;
        t.state = initState;
        if (!srv.ptr)
            srv = g_srvCpu.Alloc();
        if (!uav.ptr)
            uav = g_srvCpu.Alloc();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = fmt;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(t.res, &sd, srv);
        g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = fmt;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g.dev->CreateUnorderedAccessView(t.res, nullptr, &ud, uav);
        return true;
    }

    bool EnsureSssTmpTex(UINT w, UINT h)
    {
        if (m_sssTmp.res && m_sssTmp.width == w && m_sssTmp.height == h)
            return true;
        DeferRelease(m_sssTmp.res);
        m_sssTmp.res = nullptr;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_sssTmp.res))))
        {
            m_sssTmp.res = nullptr;
            m_sssTmp.width = m_sssTmp.height = 0;
            return false;
        }
        m_sssTmp.width = w;
        m_sssTmp.height = h;
        m_sssTmp.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        m_sssTmp.samples = 1;
        m_sssTmp.state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (!m_sssTmpSrv.ptr)
            m_sssTmpSrv = g_srvCpu.Alloc();
        g.dev->CreateShaderResourceView(m_sssTmp.res, nullptr, m_sssTmpSrv);
        return true;
    }

    void RunNearSss(TextureCore* z, Srv12* foliage, TextureCore* hw, TextureCore* bendOut, UINT w, UINT h, int mode, bool sunOn, bool only1P = false)
    {
        if (!hw || !EnsureNearSssPipeline())
            return;
        TextureCore* const histTex = only1P ? m_optic1pNearHist : m_nearHist;
        D3D12_CPU_DESCRIPTOR_HANDLE* const histSrv = only1P ? m_optic1pNearHistSrv : m_nearHistSrv;
        D3D12_CPU_DESCRIPTOR_HANDLE* const histUav = only1P ? m_optic1pNearHistUav : m_nearHistUav;
        const bool resized = !histTex[0].res || histTex[0].width != w || histTex[0].height != h;
        if (!EnsureNearTex(m_nearRaw, m_nearRawSrv, m_nearRawUav, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            !EnsureNearTex(histTex[0], histSrv[0], histUav[0], w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
            !EnsureNearTex(histTex[1], histSrv[1], histUav[1], w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
            !EnsureNearTex(m_nearPing[0], m_nearPingSrv[0], m_nearPingUav[0], w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            !EnsureNearTex(m_nearPing[1], m_nearPingSrv[1], m_nearPingUav[1], w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            !EnsureSssTmpTex(w, h))
            return;
        if (resized)
        {
            if (only1P)
                m_optic1pNearHistFrame = ~0ull;
            else
                m_nearHistValid = false;
        }

        const bool resetHist = only1P
            ? ((m_optic1pNearHistFrame == ~0ull) || (m_optic1pNearHistFrame + 1 != m_frame) ||
               CameraJump(m_sssView, m_sssCamPos, m_optic1pNearPrevView, m_optic1pNearPrevCamPos) > 5.0 ||
               ViewTurnCos(m_sssView, m_optic1pNearPrevView) < 0.7071)
            : (!m_sssHavePrev || !m_nearHistValid ||
               CameraJump(m_sssView, m_sssCamPos, m_sssPrevView, m_sssPrevCamPos) > 5.0 ||
               ViewTurnCos(m_sssView, m_sssPrevView) < 0.7071);
        float reproj[16] = {};
        if (!only1P && !resetHist)
            ReprojDouble(m_sssView, m_sssCamPos, m_sssPrevView, m_sssPrevCamPos, m_sssPrevProj, reproj);

        // Sun direction in RH view space (-Z forward), matching frame.inc row-vector convention.
        float sv[3] = {};
        for (int c = 0; c < 3; c++)
            sv[c] = m_sssSunWorld[0] * m_sssView[c] + m_sssSunWorld[1] * m_sssView[4 + c] + m_sssSunWorld[2] * m_sssView[8 + c];
        const float svLen = std::sqrt(sv[0] * sv[0] + sv[1] * sv[1] + sv[2] * sv[2]);
        if (svLen > 1e-6f)
        {
            sv[0] /= svLen;
            sv[1] /= svLen;
            sv[2] /= svLen;
        }

        // Camera-to-world basis (exact translation from m_sssCamPos when available).
        float toWorld[16] = {};
        RigidInverse(m_sssView, toWorld);
        const float eye[3] = {
            m_sssCamPos[3] > 0.5f ? m_sssCamPos[0] : toWorld[12],
            m_sssCamPos[3] > 0.5f ? m_sssCamPos[1] : toWorld[13],
            m_sssCamPos[3] > 0.5f ? m_sssCamPos[2] : toWorld[14]};

        // Select up to 3 local lights: slot 0 = player flashlight (if present), plus up to 2 brightest nearby lights.
        const bool localCsOn = LocalCsOn();
        int picked[3] = {-1, -1, -1};
        int pickedCount = 0;
        if (localCsOn && m_giLampCount > 0)
        {
            const float fwd[3] = {-m_sssView[2], -m_sssView[6], -m_sssView[10]};
            int flashIdx = -1;
            float bestFlash = 0.0f;
            for (uint32_t i = 0; i < m_giLampCount; i++)
            {
                const float* L = m_giLamps[i];
                if (L[7] <= 0.1f)
                    continue; // omni or very wide cone
                const float dx = L[0] - eye[0], dy = L[1] - eye[1], dz = L[2] - eye[2];
                const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d >= 2.5f)
                    continue;
                const float dl = std::sqrt(L[8] * L[8] + L[9] * L[9] + L[10] * L[10]);
                const float dotF = dl > 1e-4f ? (L[8] * fwd[0] + L[9] * fwd[1] + L[10] * fwd[2]) / dl : 0.0f;
                const float luma = 0.2126f * L[4] + 0.7152f * L[5] + 0.0722f * L[6];
                if (dotF > 0.5f && luma > bestFlash)
                {
                    bestFlash = luma;
                    flashIdx = static_cast<int>(i);
                }
            }
            if (flashIdx >= 0)
                picked[pickedCount++] = flashIdx;

            while (pickedCount < 3)
            {
                int bestIdx = -1;
                float bestScore = 0.0f;
                for (uint32_t i = 0; i < m_giLampCount; i++)
                {
                    const int ii = static_cast<int>(i);
                    if (ii == picked[0] || ii == picked[1] || ii == picked[2])
                        continue;
                    const float* L = m_giLamps[i];
                    const float rad = std::max(L[3], 0.1f);
                    const float dx = L[0] - eye[0], dy = L[1] - eye[1], dz = L[2] - eye[2];
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d > rad * 1.4f + 12.0f)
                        continue;
                    const float luma = 0.2126f * L[4] + 0.7152f * L[5] + 0.0722f * L[6];
                    const float falloff = std::max(0.0f, 1.0f - d / (rad * 1.4f + 12.0f));
                    const float score = luma * falloff / std::max(d, 1.5f);
                    if (score > bestScore)
                    {
                        bestScore = score;
                        bestIdx = ii;
                    }
                }
                if (bestIdx < 0)
                    break;
                picked[pickedCount++] = bestIdx;
            }
        }

        const int curIdx = only1P ? m_optic1pNearHistIdx : m_nearHistIdx;
        const int prevIdx = curIdx ^ 1;
        const float farM = m_sssFar > 0.0f ? m_sssFar : 1000.0f;
        const bool haveRoof = !only1P && m_voxRoof != nullptr && m_voxValid;
        const float vs0 = Gi().voxelSize;
        const float invGrid0 = haveRoof && vs0 > 1e-4f ? 1.0f / (vs0 * static_cast<float>(kVoxN)) : 0.0f;
        const uint32_t visCnt = std::min<uint32_t>(m_giVisAreaCount, 4u);

        struct NearSssCB
        {
            int32_t size[2];
            float invSize[2];
            float worldProj[4];
            float weaponProj[4];
            float sunView[4];
            float params[4];
            float prevParams[4];
            float reproj[16];
            float voxRoofParams[4];
            float voxGridMin0[4];
            float voxGridMax0[4];
            float viewToWorldX[4];
            float viewToWorldY[4];
            float viewToWorldZ[4];
            float localPosRad[3][4];
            float localDirCos[3][4];
            float localMeta[4];
            float visBoxMin[4][4];
            float visBoxMax[4][4];
            float aoParams[4];
        };
        NearSssCB cb{};
        cb.size[0] = static_cast<int32_t>(w);
        cb.size[1] = static_cast<int32_t>(h);
        cb.invSize[0] = 1.0f / static_cast<float>(w);
        cb.invSize[1] = 1.0f / static_cast<float>(h);
        cb.worldProj[0] = m_sssProj[0];
        cb.worldProj[1] = m_sssProj[5];
        cb.worldProj[2] = m_sssProj[10];
        cb.worldProj[3] = m_sssProj[14];
        memcpy(cb.weaponProj, m_sssWeaponProj, sizeof(cb.weaponProj));
        cb.sunView[0] = sv[0];
        cb.sunView[1] = sv[1];
        cb.sunView[2] = sv[2];
        cb.sunView[3] = farM;
        cb.params[0] = NearCsStrength();
        cb.params[1] = NearCsRadius();
        cb.params[2] = m_sssShift[0];
        cb.params[3] = m_sssShift[1];
        cb.prevParams[0] = only1P ? m_optic1pNearPrevShift[0] : m_sssPrevShift[0];
        cb.prevParams[1] = only1P ? m_optic1pNearPrevShift[1] : m_sssPrevShift[1];
        cb.prevParams[2] = static_cast<float>(m_frame & 1023u);
        memcpy(cb.reproj, reproj, sizeof(cb.reproj));
        cb.voxRoofParams[0] = eye[0];
        cb.voxRoofParams[1] = eye[1];
        cb.voxRoofParams[2] = eye[2];
        cb.voxRoofParams[3] = invGrid0;
        for (int a = 0; a < 3; a++)
        {
            cb.voxGridMin0[a] = (static_cast<float>(m_voxGrid[0][a]) + 3.0f) * vs0;
            cb.voxGridMax0[a] = (static_cast<float>(m_voxGrid[0][a] + kVoxN) - 3.0f) * vs0;
        }
        const UINT aoScale = Gi().gtaoFull ? 1u : 2u;
        const UINT aoW = (w + aoScale - 1u) / aoScale;
        const UINT aoH = (h + aoScale - 1u) / aoScale;
        const bool haveAo = !only1P && Gi().on && Gi().replaceSsao && Gi().gtao > 0 && m_giFullW == w && m_giFullH == h &&
                            m_aoHist[m_aoCur] && m_aoHistState[m_aoCur] == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const bool prevObjMvOk = !only1P && g_objectMotion && m_objMvSrv && m_objMvSrv->info &&
                                 m_objMvFrame != ~0ull && m_objMvFrame + 1 == m_frame &&
                                 m_objMvW == w && m_objMvH == h;
        cb.voxGridMin0[3] = haveAo ? (Gi().gtao * GtaoAmount()) : 0.0f;
        cb.voxGridMax0[3] = (haveAo && m_giLastRun != m_giFrame && !resetHist) ? 1.0f : 0.0f;
        cb.aoParams[0] = static_cast<float>(aoW);
        cb.aoParams[1] = static_cast<float>(aoH);
        cb.aoParams[2] = static_cast<float>(aoScale);
        cb.aoParams[3] = prevObjMvOk ? std::max(m_objMvShutter, 1e-3f) : 0.0f;
        cb.viewToWorldX[0] = toWorld[0];
        cb.viewToWorldX[1] = toWorld[4];
        cb.viewToWorldX[2] = toWorld[8];
        cb.viewToWorldX[3] = eye[0];
        cb.viewToWorldY[0] = toWorld[1];
        cb.viewToWorldY[1] = toWorld[5];
        cb.viewToWorldY[2] = toWorld[9];
        cb.viewToWorldY[3] = eye[1];
        cb.viewToWorldZ[0] = toWorld[2];
        cb.viewToWorldZ[1] = toWorld[6];
        cb.viewToWorldZ[2] = toWorld[10];
        cb.viewToWorldZ[3] = eye[2];
        for (int i = 0; i < pickedCount; i++)
        {
            const float* L = m_giLamps[picked[i]];
            const float dx = L[0] - eye[0], dy = L[1] - eye[1], dz = L[2] - eye[2];
            for (int c = 0; c < 3; c++)
                cb.localPosRad[i][c] = dx * m_sssView[c] + dy * m_sssView[4 + c] + dz * m_sssView[8 + c];
            cb.localPosRad[i][3] = std::max(L[3], 0.1f);
            float ld[3] = {};
            for (int c = 0; c < 3; c++)
                ld[c] = L[8] * m_sssView[c] + L[9] * m_sssView[4 + c] + L[10] * m_sssView[8 + c];
            const float ldLen = std::sqrt(ld[0] * ld[0] + ld[1] * ld[1] + ld[2] * ld[2]);
            if (ldLen > 1e-5f)
            {
                ld[0] /= ldLen;
                ld[1] /= ldLen;
                ld[2] /= ldLen;
            }
            cb.localDirCos[i][0] = ld[0];
            cb.localDirCos[i][1] = ld[1];
            cb.localDirCos[i][2] = ld[2];
            cb.localDirCos[i][3] = L[7];
        }
        cb.localMeta[0] = static_cast<float>(pickedCount);
        cb.localMeta[1] = localCsOn ? 1.0f : 0.0f;
        cb.localMeta[2] = sunOn ? 1.0f : 0.0f;
        cb.localMeta[3] = static_cast<float>(visCnt);
        for (uint32_t i = 0; i < visCnt; i++)
        {
            const float* va = m_giVisAreas[i];
            cb.visBoxMin[i][0] = va[0];
            cb.visBoxMin[i][1] = va[2];
            cb.visBoxMin[i][2] = va[4];
            cb.visBoxMax[i][0] = va[1];
            cb.visBoxMax[i][1] = va[3];
            cb.visBoxMax[i][2] = va[5];
        }

        const UINT cbSize = (sizeof(NearSssCB) + 255u) & ~255u;
        const uint32_t only1pFlag = only1P ? 16u : 0u;
        const int atrousPasses = only1P ? 1 : 2;
        const int numPasses = (mode == 2) ? 2 : (2 + atrousPasses); // trace + (raw) OR trace + temporal + atrous
        const UploadAlloc cbUp = FrameUpload(cbSize * static_cast<UINT>(numPasses), 256);
        if (!cbUp.cpu)
            return;
        auto writeCb = [&](int passIdx, uint32_t flags) -> D3D12_GPU_VIRTUAL_ADDRESS {
            uint8_t* dst = static_cast<uint8_t*>(cbUp.cpu) + static_cast<size_t>(passIdx) * cbSize;
            memcpy(&cb.prevParams[3], &flags, sizeof(flags));
            memcpy(dst, &cb, sizeof(cb));
            return cbUp.res->GetGPUVirtualAddress() + cbUp.offset + static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(passIdx) * cbSize;
        };

        // Copy raw Bend SSS into m_sssTmp so finalPass reads it via SRV (no R8G8B8A8_UNORM UAV load requirement).
        Require(bendOut, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Require(&m_sssTmp, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        m_list->CopyResource(m_sssTmp.res, bendOut->res);
        if (prevObjMvOk)
        {
            m_objMvSrv->Refresh();
            Require(m_objMvSrv->info, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        Require(hw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_sssTmp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(bendOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (haveRoof)
            m_barriers.push_back(Transition(m_voxRoof, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));

        D3D12_CPU_DESCRIPTOR_HANDLE descCpu;
        D3D12_GPU_DESCRIPTOR_HANDLE descGpu;
        while (!m_srvRing.TryAlloc(12 * numPasses, descCpu, descGpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC zsd{};
        zsd.Format = DXGI_FORMAT_R32_FLOAT;
        zsd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        zsd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        zsd.Texture2D.MipLevels = 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC hsd = zsd;
        hsd.Format = DepthSrvFormat(hw->format);
        D3D12_SHADER_RESOURCE_VIEW_DESC rsd{};
        rsd.Format = DXGI_FORMAT_R8_UNORM;
        rsd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        rsd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rsd.Texture3D.MipLevels = 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC aosd{};
        aosd.Format = DXGI_FORMAT_R16G16_FLOAT;
        aosd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        aosd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        aosd.Texture2D.MipLevels = 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC bud{};
        bud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        bud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        if (foliage)
            foliage->Refresh();

        const auto fillTable = [&](int passIdx, D3D12_CPU_DESCRIPTOR_HANDLE t3, D3D12_CPU_DESCRIPTOR_HANDLE t4,
                                   D3D12_CPU_DESCRIPTOR_HANDLE t5, D3D12_CPU_DESCRIPTOR_HANDLE u0,
                                   D3D12_CPU_DESCRIPTOR_HANDLE u1) -> D3D12_GPU_DESCRIPTOR_HANDLE {
            const D3D12_CPU_DESCRIPTOR_HANDLE c{descCpu.ptr + static_cast<SIZE_T>(passIdx * 12) * g.srvInc};
            const D3D12_GPU_DESCRIPTOR_HANDLE gp{descGpu.ptr + static_cast<SIZE_T>(passIdx * 12) * g.srvInc};
            if (z && z->res)
                g.dev->CreateShaderResourceView(z->res, &zsd, c);
            else
                g.dev->CopyDescriptorsSimple(1, c, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {c.ptr + g.srvInc}, foliage ? foliage->cpu : g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CreateShaderResourceView(hw->res, &hsd, {c.ptr + 2 * g.srvInc});
            g.dev->CopyDescriptorsSimple(1, {c.ptr + 3 * g.srvInc}, t3, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {c.ptr + 4 * g.srvInc}, t4, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {c.ptr + 5 * g.srvInc}, t5, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CreateShaderResourceView(haveRoof ? m_voxRoof : nullptr, &rsd, {c.ptr + 6 * g.srvInc});
            if (haveAo)
                g.dev->CreateShaderResourceView(m_aoHist[m_aoCur], &aosd, {c.ptr + 7 * g.srvInc});
            else
                g.dev->CopyDescriptorsSimple(1, {c.ptr + 7 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {c.ptr + 8 * g.srvInc}, prevObjMvOk ? m_objMvSrv->cpu : g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {c.ptr + 9 * g.srvInc}, u0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CopyDescriptorsSimple(1, {c.ptr + 10 * g.srvInc}, u1, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.dev->CreateUnorderedAccessView(bendOut->res, nullptr, &bud, {c.ptr + 11 * g.srvInc});
            return gp;
        };

        const UINT gx = (w + 7) / 8, gy = (h + 7) / 8;
        m_list->SetComputeRootSignature(m_nearSssRoot);

        // 1. nearTrace -> m_nearRaw
        Require(&m_nearRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Require(&histTex[curIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        m_list->SetPipelineState(m_nearTracePso);
        m_list->SetComputeRootConstantBufferView(0, writeCb(0, only1pFlag));
        m_list->SetComputeRootDescriptorTable(1, fillTable(0, g_nullSrv, g_nullSrv, g_nullSrv, m_nearRawUav, histUav[curIdx]));
        m_list->Dispatch(gx, gy, 1);

        if (mode == 2)
        {
            // Raw NearCS (no denoiser): copy NearRaw -> BendOut directly with 4..6m blend + roofMask.
            Require(&m_nearRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&m_nearPing[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Require(&histTex[prevIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetPipelineState(m_nearAtrousPso);
            m_list->SetComputeRootConstantBufferView(0, writeCb(1, 2u | 4u | only1pFlag));
            m_list->SetComputeRootDescriptorTable(1, fillTable(1, m_nearRawSrv, g_nullSrv, m_sssTmpSrv, m_nearPingUav[0], histUav[prevIdx]));
            m_list->Dispatch(gx, gy, 1);
        }
        else
        {
            // 2. nearTemporal: m_nearRaw + histTex[prevIdx] -> histTex[curIdx] + m_nearPing[0]
            Require(&m_nearRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&histTex[prevIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&histTex[curIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Require(&m_nearPing[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            FlushBarriers();
            m_list->SetPipelineState(m_nearTempPso);
            m_list->SetComputeRootConstantBufferView(0, writeCb(1, (resetHist ? 8u : 1u) | only1pFlag));
            m_list->SetComputeRootDescriptorTable(1, fillTable(1, m_nearRawSrv, histSrv[prevIdx], g_nullSrv, m_nearPingUav[0], histUav[curIdx]));
            m_list->Dispatch(gx, gy, 1);

            // 3. Fast 2-pass A-Trous (step 1 -> 2, final pass writes bendOut RGBA8; 1 pass for only1P since step 2 is skipped)
            Require(&histTex[curIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Require(&histTex[prevIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            static const int kSteps[2] = {1, 2};
            m_list->SetPipelineState(m_nearAtrousPso);
            for (int p = 0; p < atrousPasses; p++)
            {
                const int srcP = p & 1;
                const int dstP = srcP ^ 1;
                const bool finalP = (p == atrousPasses - 1);
                Require(&m_nearPing[srcP], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(&m_nearPing[dstP], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                m_list->SetComputeRootConstantBufferView(0, writeCb(2 + p, (finalP ? 2u : 0u) | (static_cast<uint32_t>(kSteps[p]) << 8) | only1pFlag));
                m_list->SetComputeRootDescriptorTable(
                    1, fillTable(2 + p, m_nearPingSrv[srcP], histSrv[curIdx], finalP ? m_sssTmpSrv : g_nullSrv,
                                 m_nearPingUav[dstP], histUav[prevIdx]));
                m_list->Dispatch(gx, gy, 1);
            }
            if (only1P)
            {
                m_optic1pNearHistIdx = prevIdx;
                m_optic1pNearHistFrame = m_frame;
            }
            else
            {
                m_nearHistIdx = prevIdx;
                m_nearHistValid = true;
            }
        }

        if (haveRoof)
            m_barriers.push_back(Transition(m_voxRoof, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));

        if (only1P)
        {
            memcpy(m_optic1pNearPrevView, m_sssView, sizeof(m_optic1pNearPrevView));
            memcpy(m_optic1pNearPrevCamPos, m_sssCamPos, sizeof(m_optic1pNearPrevCamPos));
            m_optic1pNearPrevShift[0] = m_sssShift[0];
            m_optic1pNearPrevShift[1] = m_sssShift[1];
        }
        else
        {
            memcpy(m_sssPrevView, m_sssView, sizeof(m_sssPrevView));
            memcpy(m_sssPrevProj, m_sssProj, sizeof(m_sssPrevProj));
            memcpy(m_sssPrevCamPos, m_sssCamPos, sizeof(m_sssPrevCamPos));
            m_sssPrevShift[0] = m_sssShift[0];
            m_sssPrevShift[1] = m_sssShift[1];
            m_sssHavePrev = true;
            m_stats.nearSssRuns++;
        }
    }

    // Bend's screen-space shadows for the sun from the frame's z-prepass depth (its R32F target: view depth / far), before
    // the deferred shadow pass reads them: 1 to 8 dispatches by the sun's place on screen (Bend::BuildDispatchList), each
    // 64-pixel run of a line towards the sun sharing its depth samples. The depth goes in as 1 / linear depth (BendSss.h).
    void RunSss()
    {
        TextureCore* z = m_zTargetFrame == m_frame ? m_zTarget : nullptr;
        if (!z || !z->res || z->samples != 1 || !z->width || !z->height)
        {
            m_stats.sssNoDepth++;
            return;
        }
        const UINT w = z->width, h = z->height;
        if (!EnsureSssPipeline(h))
            return;
        if (!m_sss.res || m_sss.width != w || m_sss.height != h || m_sss.format != DXGI_FORMAT_R8G8B8A8_UNORM)
        {
            DeferRelease(m_sss.res);
            m_sss.res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_sss.res))))
            {
                m_sss.res = nullptr;
                m_sss.width = m_sss.height = 0;
                return;
            }
            m_sss.width = w;
            m_sss.height = h;
            m_sss.format = DXGI_FORMAT_R8G8B8A8_UNORM;
            m_sss.samples = 1;
            m_sss.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!m_sssSrv.ptr)
                m_sssSrv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_sss.res, nullptr, m_sssSrv);
            Log("screen-space shadows %ux%u (RGBA8)", w, h);
        }
        TextureCore* const bendOut = &m_sss;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(5, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        const GiSettings& s = Gi();
        // The scene's depth buffer bound for the deferred shadow pass (stencil): the first-person view lies under 0.1.
        TextureCore* hw = m_dsv ? static_cast<TextureCore*>(m_dsv->info) : nullptr;
        if (hw && (hw->width < w || hw->height < h || hw->samples != 1 || !hw->res))
            hw = nullptr;
        if (hw)
        {
            m_sssHwTex = hw;
            m_sssHwFrame = m_frame;
        }
        // The foliage mask: whether grass and leaves cast (CRYMT_CONTACTFOLIAGE=0: they do not); skin (HumanSkin's
        // z-prepass marks it 0.3) receives none (the user, 2026-11-15: for now) - so bound whenever it was written.
        Srv12* foliage = m_foliageSrv && m_foliageFrame == m_frame ? m_foliageSrv : nullptr;
        Require(z, kSrvState);
        if (foliage)
            Require(foliage->info, kSrvState);
        if (hw)
            Require(hw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(bendOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(z->res, &sd, cpu);
        if (foliage)
            foliage->Refresh();
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, foliage ? foliage->cpu : g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (hw)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC hd = sd;
            hd.Format = DepthSrvFormat(hw->format);
            g.dev->CreateShaderResourceView(hw->res, &hd, {cpu.ptr + 2 * g.srvInc});
        }
        else
            g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 3 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g.dev->CreateUnorderedAccessView(bendOut->res, nullptr, &ud, {cpu.ptr + 4 * g.srvInc});

        float clip[4] = {m_sssClip[0], m_sssClip[1], m_sssClip[2], m_sssClip[3]};
        int size[2] = {static_cast<int>(w), static_cast<int>(h)}, lo[2] = {0, 0};
        Bend::DispatchList list = Bend::BuildDispatchList(clip, size, lo, size, false, 64);
        list.LightCoordinate_Shader[2] = 0; // the depth is 1 / linear depth: the sun, at infinity, at 0
        uint32_t k[21] = {};
        const auto put = [&k](int i, float v) { memcpy(&k[i], &v, sizeof(v)); };
        for (int i = 0; i < 4; i++)
            put(i, list.LightCoordinate_Shader[i]);
        k[6] = w;
        k[7] = h;
        put(8, s.sssThickness);
        put(9, g_giControl.sssPlanar ? s.sssEdge : -s.sssEdge);
        put(10, s.sssContrast);
        put(11, m_sssFar > 0 ? m_sssFar : 1000.0f);
        put(12, s.sssReach);
        put(13, foliage && !s.contactFoliage ? 0.0f : 1.0f);
        put(16, m_sssTan[0]);
        put(17, m_sssTan[1]);
        put(18, g_giControl.sssFacet >= 0 ? g_giControl.sssFacet / 1000.0f : s.sssFacet);
        put(19, g_giControl.sssFacetFirst >= 0 ? g_giControl.sssFacetFirst / 1000.0f : s.sssFacetFirst); // the first-person view's facing
        put(14, s.sssNear);
        put(15, hw ? s.sssWeaponThickness : s.sssThickness); // the null view reads 0: all "first-person" without the buffer
        // The old contact shadows on the first-person view (1) and skin and eyes (2) in place of these (CRYMT_SSS_OLDNEAR, the AO
        // page's "Тени на руках, оружии, лицах"): their pixels marked; the first-person view then needs no second pass.
        // When NearCS is active (nearcs 1/2), it replaces both the old 12-step fallback and Bend's 1P second pass:
        // bit 4 enables the soft foliage profile in bend_sss.hlsl; bit 8 tells bend_sss.hlsl that NearCS handles 1P.
        const bool runBendSun = s.contactShadows && s.sss && m_sssSun;
        const int nearCsMode = NearCsMode();
        const int oldNear = SssOldNear();
        const int effOldNear = (nearCsMode > 0) ? 0 : (hw ? oldNear : (oldNear & ~1));
        const uint32_t sssFlags = static_cast<uint32_t>(effOldNear) |
                                  (SssFoliageOn() ? 4u : 0u) |
                                  ((nearCsMode > 0 && hw) ? 8u : 0u);
        k[20] = sssFlags;
        const bool second = runBendSun && (nearCsMode == 0) && hw && m_sssPsoFirst && g_giControl.sssFirst && !(effOldNear & 1);
        if (second)
            put(15, s.sssWeaponThickness + 16.0f);
        if (runBendSun)
        {
            m_list->SetComputeRootSignature(m_sssRoot);
            m_list->SetPipelineState(m_sssPso);
            m_list->SetComputeRootDescriptorTable(1, gpu);
            for (int i = 0; i < list.DispatchCount; i++)
            {
                const Bend::DispatchData& d = list.Dispatch[i];
                memcpy(&k[4], d.WaveOffset_Shader, 2 * sizeof(int));
                m_list->SetComputeRoot32BitConstants(0, 21, k, 0);
                m_list->Dispatch(d.WaveCount[0], d.WaveCount[1], d.WaveCount[2]);
            }
            // The first-person view's pixels again with the longer rays (the depth buffer tells them; groups without any leave at once).
            if (second)
            {
                put(15, s.sssWeaponThickness);
                D3D12_RESOURCE_BARRIER uav{};
                uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav.UAV.pResource = bendOut->res;
                m_list->ResourceBarrier(1, &uav);
                m_list->SetPipelineState(m_sssPsoFirst);
                for (int i = 0; i < list.DispatchCount; i++)
                {
                    const Bend::DispatchData& d = list.Dispatch[i];
                    memcpy(&k[4], d.WaveOffset_Shader, 2 * sizeof(int));
                    m_list->SetComputeRoot32BitConstants(0, 21, k, 0);
                    m_list->Dispatch(d.WaveCount[0], d.WaveCount[1], d.WaveCount[2]);
                }
            }
        }
        else
        {
            D3D12_CPU_DESCRIPTOR_HANDLE clrCpu;
            D3D12_GPU_DESCRIPTOR_HANDLE clrGpu;
            while (!m_srvRing.TryAlloc(1, clrCpu, clrGpu))
            {
                Submit();
                WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                PollFence();
                m_srvRing.Reclaim();
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = g_srvCpu.Alloc();
            g.dev->CreateUnorderedAccessView(bendOut->res, nullptr, &ud, uavCpu);
            g.dev->CreateUnorderedAccessView(bendOut->res, nullptr, &ud, clrCpu);
            const FLOAT zero[4] = {};
            m_list->ClearUnorderedAccessViewFloat(clrGpu, uavCpu, bendOut->res, zero, 0, nullptr);
            g_srvCpu.Free(uavCpu);
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = bendOut->res;
            m_list->ResourceBarrier(1, &uav);
        }
        const bool needNearForStage2 = LocalCsOn() || m_rainWet > 0.005f || RainForceOn() || MicroShadowOn();
        if (hw && (nearCsMode > 0 || needNearForStage2))
        {
            PassName("CryMT NearCS");
            RunNearSss(z, foliage, hw, bendOut, w, h, nearCsMode > 0 ? nearCsMode : 1, runBendSun && nearCsMode > 0);
            PassNameEnd();
        }
        // Optional 2-px cross-bilateral filter strictly on skin pixels when Bend SSS shades skin directly (OldNear bit 2 off, NearCS off).
        if (runBendSun && nearCsMode == 0 && !(oldNear & 2) && foliage && m_sssSkinBlurPso)
        {
            if (!m_sssTmp.res || m_sssTmp.width != w || m_sssTmp.height != h || m_sssTmp.format != DXGI_FORMAT_R8G8B8A8_UNORM)
            {
                DeferRelease(m_sssTmp.res);
                m_sssTmp.res = nullptr;
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = w;
                d.Height = h;
                d.DepthOrArraySize = 1;
                d.MipLevels = 1;
                d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                d.SampleDesc.Count = 1;
                if (SUCCEEDED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                             __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_sssTmp.res))))
                {
                    m_sssTmp.width = w;
                    m_sssTmp.height = h;
                    m_sssTmp.format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    m_sssTmp.samples = 1;
                    m_sssTmp.state = D3D12_RESOURCE_STATE_COPY_DEST;
                    if (!m_sssTmpSrv.ptr)
                        m_sssTmpSrv = g_srvCpu.Alloc();
                    g.dev->CreateShaderResourceView(m_sssTmp.res, nullptr, m_sssTmpSrv);
                }
                else
                {
                    m_sssTmp.res = nullptr;
                    m_sssTmp.width = m_sssTmp.height = 0;
                }
            }
            if (m_sssTmp.res)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE bCpu;
                D3D12_GPU_DESCRIPTOR_HANDLE bGpu;
                while (!m_srvRing.TryAlloc(5, bCpu, bGpu))
                {
                    Submit();
                    WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                    PollFence();
                    m_srvRing.Reclaim();
                }
                Require(bendOut, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Require(&m_sssTmp, D3D12_RESOURCE_STATE_COPY_DEST);
                FlushBarriers();
                m_list->CopyResource(m_sssTmp.res, bendOut->res);
                Require(&m_sssTmp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Require(bendOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                FlushBarriers();
                g.dev->CreateShaderResourceView(z->res, &sd, bCpu);
                g.dev->CopyDescriptorsSimple(1, {bCpu.ptr + g.srvInc}, foliage->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                g.dev->CopyDescriptorsSimple(1, {bCpu.ptr + 2 * g.srvInc}, m_sssTmpSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                if (hw)
                {
                    D3D12_SHADER_RESOURCE_VIEW_DESC hd = sd;
                    hd.Format = DepthSrvFormat(hw->format);
                    g.dev->CreateShaderResourceView(hw->res, &hd, {bCpu.ptr + 3 * g.srvInc});
                }
                else
                    g.dev->CopyDescriptorsSimple(1, {bCpu.ptr + 3 * g.srvInc}, g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                g.dev->CreateUnorderedAccessView(bendOut->res, nullptr, &ud, {bCpu.ptr + 4 * g.srvInc});
                m_list->SetComputeRootSignature(m_sssRoot);
                m_list->SetPipelineState(m_sssSkinBlurPso);
                m_list->SetComputeRoot32BitConstants(0, 21, k, 0);
                m_list->SetComputeRootDescriptorTable(1, bGpu);
                m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
            }
        }
        if (m_giDumpWanted) // the capture key: the result as logs\play\<tag>_sss.pgm, the foliage mask as <tag>_foliage.pgm
        {
            Require(&m_sss, D3D12_RESOURCE_STATE_COPY_SOURCE);
            if (foliage)
                Require(foliage->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
            FlushBarriers();
            RecordDump(m_sss.res, "sss", 4);
            if (foliage)
                RecordDump(foliage->info->res, "foliage", 4);
            if (m_engineCube) // the engine's environment cube: <tag>_envcube<face>.ppm (+x -x +y -y +z -z)
            {
                Require(m_engineCube->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
                FlushBarriers();
                static const char* const faces[6] = {"envcube0", "envcube1", "envcube2", "envcube3", "envcube4", "envcube5"};
                for (UINT face = 0; face < 6; face++)
                    RecordDump(m_engineCube->info->res, faces[face], 6, face);
            }
        }
        RestoreListState();
        m_sssFrame = m_frame;
        m_stats.sssRuns++;
        m_stats.sssDispatches += list.DispatchCount;
        static int logged;
        if (logged++ < 3)
            Log("screen-space shadows: sun at %.1f, %.1f px (w %+.0f), %d dispatches, far %.1f m, %ux%u", list.LightCoordinate_Shader[0],
                list.LightCoordinate_Shader[1], list.LightCoordinate_Shader[3], list.DispatchCount, m_sssFar, w, h);
    }

    bool EnsureWeaponDofPipeline()
    {
        if (m_wpnDofPso && m_wpnDofRoot)
            return true;
        if (m_wpnDofFailed)
            return false;
        m_wpnDofFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        if (!compile || !g_serializeRoot)
            return false;
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        HRESULT hr = compile(kWeaponDofShader, strlen(kWeaponDofShader), "CryMT_WeaponDof", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &code, &errors);
        if (FAILED(hr))
        {
            Log("WeaponDOF shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
            if (errors)
                errors->Release();
            if (code)
                code->Release();
            return false;
        }
        if (errors)
            errors->Release();
        D3D12_DESCRIPTOR_RANGE ranges[2] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 12;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = params;
        ID3DBlob* blob = nullptr;
        if (!m_wpnDofRoot)
            hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
        if (SUCCEEDED(hr) && !m_wpnDofRoot)
            hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                            reinterpret_cast<void**>(&m_wpnDofRoot));
        if (blob)
            blob->Release();
        if (SUCCEEDED(hr))
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_wpnDofRoot;
            pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_wpnDofPso));
        }
        code->Release();
        m_wpnDofFailed = FAILED(hr);
        Log("WeaponDOF pipeline: %s", SUCCEEDED(hr) ? "ready" : "failed");
        return SUCCEEDED(hr);
    }

    void RunWeaponDof(TextureCore* srcColor, TextureCore* hw)
    {
        if (!srcColor || !srcColor->res || !hw || !hw->res || srcColor->samples != 1 || hw->samples != 1)
            return;
        const UINT w = srcColor->width, h = srcColor->height;
        if (hw->width < w || hw->height < h || !EnsureWeaponDofPipeline())
            return;
        if (!EnsureNearTex(m_wpnDofTex, m_wpnDofSrv, m_wpnDofUav, w, h, srcColor->format, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
            return;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        while (!m_srvRing.TryAlloc(3, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        Require(srcColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(hw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Require(&m_wpnDofTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FlushBarriers();

        D3D12_SHADER_RESOURCE_VIEW_DESC csd{};
        csd.Format = srcColor->format;
        csd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        csd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        csd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(srcColor->res, &csd, cpu);
        D3D12_SHADER_RESOURCE_VIEW_DESC hsd = csd;
        hsd.Format = DepthSrvFormat(hw->format);
        g.dev->CreateShaderResourceView(hw->res, &hsd, {cpu.ptr + g.srvInc});
        g.dev->CopyDescriptorsSimple(1, {cpu.ptr + 2 * g.srvInc}, m_wpnDofUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        uint32_t k[12] = {};
        const auto put = [&k](int i, float v) { memcpy(&k[i], &v, sizeof(v)); };
        k[0] = w;
        k[1] = h;
        put(2, 1.0f / static_cast<float>(w));
        put(3, 1.0f / static_cast<float>(h));
        for (int i = 0; i < 4; i++)
            put(4 + i, m_sssWeaponProj[i]);
        put(8, 1.0f);  // strength
        put(9, 0.28f); // focus dist (m)
        put(10, 0.09f); // near dist (m)
        put(11, 3.5f); // max radius (px)

        static int wpnDofLogged = 0;
        if (wpnDofLogged < 2)
        {
            wpnDofLogged++;
            const auto* rt0 = m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<const TextureCore*>(m_rtv[0]->info) : nullptr;
            Log("WeaponDOF run: postParamSlot=%d baseMapSlot=%d srvEnd=%u src=%ux%u fmt=%d hw=%ux%u fmt=%d rtv0=%ux%u fmt=%d weaponProj=%.3f %.3f %.3f %.3f",
                m_ps ? m_ps->postParamSlot : -1, m_ps ? m_ps->baseMapSlot : -1, m_ps ? m_ps->srvEnd : 0u,
                srcColor->width, srcColor->height, static_cast<int>(srcColor->format),
                hw->width, hw->height, static_cast<int>(hw->format),
                rt0 ? rt0->width : 0u, rt0 ? rt0->height : 0u, rt0 ? static_cast<int>(rt0->format) : -1,
                m_sssWeaponProj[0], m_sssWeaponProj[1], m_sssWeaponProj[2], m_sssWeaponProj[3]);
        }

        m_list->SetComputeRootSignature(m_wpnDofRoot);
        m_list->SetPipelineState(m_wpnDofPso);
        m_list->SetComputeRoot32BitConstants(0, 12, k, 0);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        if (m_giDumpWanted)
        {
            Require(srcColor, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Require(&m_wpnDofTex, D3D12_RESOURCE_STATE_COPY_SOURCE);
            FlushBarriers();
            RecordDump(srcColor->res, "wpndof_in", 0);
            RecordDump(m_wpnDofTex.res, "wpndof_out", 0);
        }
        Require(&m_wpnDofTex, kSrvState);
        Require(srcColor, kSrvState);
        FlushBarriers();
        RestoreListState();
        m_wpnDofFrame = m_frame;
        m_wpnDofSrc = srcColor;
    }
