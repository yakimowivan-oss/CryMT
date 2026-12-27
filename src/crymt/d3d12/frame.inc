// CryMT D3D12 back end, class Device: the frame texture (water SSR previous frame), the Forward+ test, the GI camera.
// Included inside the class in D3D12Backend.cpp, where this text stood.

    // The water's SSR reads the previous frame's finished scene (the GI's colour copy at SceneDone: after the particles and
    // clouds, which the scene copy Water.cfx reads is taken before; the user, 2026-11-15: "чтобы отражались particle и
    // облака"). Texels 8..10 (out[0..11]): this frame's homogeneous screen point s = (u w, v w, w, 1) - or a direction,
    // w 0 - to the previous frame's (u w, v w, w), each frame with its own jitter, in double; texel 11: 1 when the copy
    // is the last frame's, and its size. s = H A + t for H the point's offset from the camera (world), so H = (s - t)
    // A^-1; the previous view is (H + c - c') R', then its projection.
    void WaterPrevFrame(const DlssSceneInfo* info, float* out)
    {
        // The frame texture is updated at every main camera of a frame (6 at once seen on island): the frame's latest
        // camera is kept as this frame's, and moves to the previous one only when the frame changes (2026-11-15: each
        // later call took this frame's camera for the last one's and switched the previous frame off for the water).
        if (m_ssrCurFrame != m_frame)
        {
            if (m_ssrCurFrame != ~0ull)
            {
                memcpy(m_ssrPrevView, m_ssrCurView, sizeof(m_ssrPrevView));
                memcpy(m_ssrPrevProj, m_ssrCurProj, sizeof(m_ssrPrevProj));
                memcpy(m_ssrPrevCamPos, m_ssrCurCamPos, sizeof(m_ssrPrevCamPos));
                memcpy(m_ssrPrevShift, m_ssrCurShift, sizeof(m_ssrPrevShift));
                m_ssrPrevCamFrame = m_ssrCurFrame;
            }
            float dt = info->frameTime;
            if (m_ssrHavePrevTime && info->time > m_ssrPrevTime)
                dt = info->time - m_ssrPrevTime;
            m_ssrPrevTime = info->time;
            m_ssrHavePrevTime = info->time > 0.0f;
            m_ssrFrameDt = std::min(std::max(dt, 0.0f), 0.1f);
            m_ssrCurFrame = m_frame;
        }
        memcpy(m_ssrCurView, info->view, sizeof(m_ssrCurView));
        memcpy(m_ssrCurProj, info->proj, sizeof(m_ssrCurProj));
        memcpy(m_ssrCurCamPos, info->camPos, sizeof(m_ssrCurCamPos));
        m_ssrCurShift[0] = info->shiftU;
        m_ssrCurShift[1] = info->shiftV;
        const bool prevCamera = m_ssrPrevCamFrame != ~0ull && m_frame > m_ssrPrevCamFrame && (m_frame - m_ssrPrevCamFrame) <= 4;
        const double camJump = prevCamera ? CameraJump(info->view, info->camPos, m_ssrPrevView, m_ssrPrevCamPos) : 1e9;
        const double turnCos = prevCamera ? ViewTurnCos(info->view, m_ssrPrevView) : 0.0;
        m_ssrCamCut = info->reset != 0 || !prevCamera || camJump > 10.0 || turnCos < 0.7071;
        m_ssrCamSpeed = m_ssrCamCut ? 1.0f : static_cast<float>(std::min(1.0, std::max(0.0, camJump * 2.0 + (1.0 - turnCos) * 40.0)));
        // CRYMT_SSR_PREV=0: the current scene copy only, as before (A/B).
        static const bool allowed = [] {
            wchar_t v[8] = {};
            return !(GetEnvironmentVariableW(L"CRYMT_SSR_PREV", v, 8) && wcscmp(v, L"0") == 0);
        }();
        ID3D12Resource* const prevScene = prevCamera && m_giColor && m_giColorFrame == m_ssrPrevCamFrame ? m_giColor
                                        : prevCamera && m_sceneCopy && m_sceneCopyFrame == m_ssrPrevCamFrame ? m_sceneCopy
                                        : nullptr;
        m_ssrPrevOn = allowed && WaterSsrOn() && !m_hizFailed && prevScene && prevCamera && !info->reset;
        static uint64_t logged, loggedFrame = ~0ull;
        if (logged < 3 && (m_frame % 600) == 599 && loggedFrame != m_frame)
        {
            logged++;
            loggedFrame = m_frame;
            Log("water SSR previous frame at frame %llu: on %d (allowed %d, SSR %d, pyramid failed %d, GI colour %d, its frame %llu, "
                "previous camera frame %llu, reset %u; particle layer last frame %d, draws %llu)",
                static_cast<unsigned long long>(m_frame), m_ssrPrevOn ? 1 : 0, allowed ? 1 : 0, WaterSsrOn() ? 1 : 0, m_hizFailed ? 1 : 0,
                m_giColor ? 1 : 0, static_cast<unsigned long long>(m_giColorFrame), static_cast<unsigned long long>(m_ssrPrevCamFrame),
                info->reset, LastParticleLayer() ? 1 : 0, static_cast<unsigned long long>(m_partDraws));
        }
        if (m_ssrPrevOn && m_ssrPrevRes != prevScene)
        {
            if (!m_ssrPrevSrv.ptr)
                m_ssrPrevSrv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(prevScene, nullptr, m_ssrPrevSrv);
            m_ssrPrevRes = prevScene;
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        if (m_ssrPrevOn)
        {
            // This frame: the columns of (u w, v w, w) over H (rows 0..2) and t (row 3).
            double a[4][3] = {};
            const double su = info->shiftU, sv = info->shiftV;
            for (int i = 0; i < 4; i++)
            {
                double x = 0, y = 0, w = 0;
                for (int j = 0; j < 3; j++)
                {
                    const double r = i < 3 ? static_cast<double>(info->view[i * 4 + j]) : 0.0;
                    x += r * info->proj[j * 4 + 0];
                    y += r * info->proj[j * 4 + 1];
                    w += r * info->proj[j * 4 + 3];
                }
                if (i == 3)
                {
                    x = info->proj[12];
                    y = info->proj[13];
                    w = info->proj[15];
                }
                a[i][0] = 0.5 * x + (0.5 + su) * w;
                a[i][1] = -0.5 * y + (0.5 + sv) * w;
                a[i][2] = w;
            }
            // A^-1 (3x3, row-vector convention: s = H A).
            const double (&m)[4][3] = a;
            const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                               m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
            if (fabs(det) < 1e-12)
                m_ssrPrevOn = false;
            else
            {
                double inv[3][3];
                inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
                inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
                inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
                inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
                inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
                inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
                inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
                inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
                inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
                // H over s (rows 0..2) and the constant (row 3): H = s A^-1 - t A^-1.
                double h[4][3] = {};
                for (int i = 0; i < 3; i++)
                    for (int k = 0; k < 3; k++)
                        h[i][k] = inv[i][k];
                for (int k = 0; k < 3; k++)
                    h[3][k] = -(m[3][0] * inv[0][k] + m[3][1] * inv[1][k] + m[3][2] * inv[2][k]);
                // The previous view (H + c - c') R', then its projection and jitter.
                double c[3], cp[3];
                CameraPlace(info->view, info->camPos, c);
                CameraPlace(m_ssrPrevView, m_ssrPrevCamPos, cp);
                // The materials' SSR's box projection (matssr.hlsl boxH): H's rows over s and its constant, w the camera's place.
                for (int i = 0; i < 4; i++)
                {
                    for (int k = 0; k < 3; k++)
                        m_matSsrBoxH[i * 4 + k] = static_cast<float>(h[i][k]);
                    m_matSsrBoxH[i * 4 + 3] = i < 3 ? static_cast<float>(c[i]) : 0.0f;
                }
                double q[4][4] = {}; // (s, 1) -> the previous view (x, y, z, 1)
                for (int i = 0; i < 4; i++)
                {
                    for (int j = 0; j < 3; j++)
                    {
                        double v = 0;
                        for (int k = 0; k < 3; k++)
                            v += (h[i][k] + (i == 3 ? c[k] - cp[k] : 0.0)) * m_ssrPrevView[k * 4 + j];
                        q[i][j] = v;
                    }
                    q[i][3] = i == 3 ? 1.0 : 0.0;
                }
                const double pu = m_ssrPrevShift[0], pv = m_ssrPrevShift[1];
                for (int i = 0; i < 4; i++)
                {
                    double x = 0, y = 0, w = 0;
                    for (int j = 0; j < 4; j++)
                    {
                        x += q[i][j] * m_ssrPrevProj[j * 4 + 0];
                        y += q[i][j] * m_ssrPrevProj[j * 4 + 1];
                        w += q[i][j] * m_ssrPrevProj[j * 4 + 3];
                    }
                    out[i] = static_cast<float>(0.5 * x + (0.5 + pu) * w);
                    out[4 + i] = static_cast<float>(-0.5 * y + (0.5 + pv) * w);
                    out[8 + i] = static_cast<float>(w);
                }
                out[12] = 1.0f;
                static const bool partDebug = [] {
                    wchar_t v[8] = {};
                    return GetEnvironmentVariableW(L"CRYMT_SSR_PARTICLES", v, 8) && wcscmp(v, L"2") == 0;
                }();
                out[13] = LastParticleLayer() ? (partDebug ? 2.0f : 1.0f) : 0.0f;
                out[14] = static_cast<float>(m_giFullW);
                out[15] = static_cast<float>(m_giFullH);
            }
        }
    }

    void UpdateFrameTexture(const DlssSceneInfo* info)
    {
        if (!m_jitterTex)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = 16;
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            d.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSrvState, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_jitterTex))))
            {
                m_jitterTex = nullptr;
                return;
            }
            m_jitterCpu = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_jitterTex, nullptr, m_jitterCpu);
        }
        const GiSettings& s = Gi();
        float data[64] = {};
        data[0] = info->shiftU;
        data[1] = info->shiftV;
        data[2] = 0.0f; // the contact shadows' noise frame: fixed (a noise that moved per frame shimmered on a still view)
        memcpy(&data[4], info->sun, 3 * sizeof(float));
        // 2: the old contact shadows; 3: Bend's screen-space shadows (RunSss; the shader reads them in place of the sss
        // placeholder), unless their pipeline failed.
        data[7] = s.contactShadows && info->sun[3] > 0 ? (s.sss && !m_sssFailed ? 3.0f : 2.0f) : 0.0f;
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++)
            {
                float v = 0;
                for (int k = 0; k < 4; k++)
                    v += info->view[r * 4 + k] * info->proj[k * 4 + c];
                data[8 + c * 4 + r] = v;
            }
        data[24] = s.contactLength;
        data[25] = 0.5f;
        data[26] = 50.0f;
        data[27] = s.contactFoliage ? 1.0f : 0.0f;
        // Texel 7: the cube's brightness on the water; which cube (0 the voxel grid's, 1 the engine's RGBK one, 2 its HDR copy,
        // 3 + L that copy read at mip level L: the debug); the near plane; 2 when the water's SSR is on.
        const EnvView waterCube = WaterEnvCube();
        const bool engineCube = waterCube.kind != 0;
        if (m_engineCubeDumpWanted) // the capture key: the world direction to the sun, to place it in the cube's dump
            Log("capture: sun direction %.3f %.3f %.3f (found %.0f)", info->sun[0], info->sun[1], info->sun[2], info->sun[3]);
        data[28] = engineCube ? EngineCubeScale() : WaterSky();
        data[29] = waterCube.kind == 2 ? (g_giControl.envCubeMip >= 0 ? 3.0f + static_cast<float>(g_giControl.envCubeMip) : 2.0f)
                                       : static_cast<float>(waterCube.kind);
        data[30] = info->nearZ;
        data[31] = WaterSsrOn() && !m_hizFailed ? 2.0f : 0.0f;
        WaterPrevFrame(info, data + 32);
        data[48] = WaterBlurAlpha(); // texel 12.x: the water's SSR blur (its waves' roughness for the footprint)
        data[49] = static_cast<float>(g_giControl.waterTest.load()); // .y: 1 the mirrored ray as it was (A/B)
        data[50] = WaterFarSky() == 1 ? 1.0f : 0.0f;                 // .z: the far water's sky from the cube
        m_hizNearOverFar = info->farZ > 0 ? info->nearZ / info->farZ : 0.0f;
        if (info->nearZ > 0)
            m_giNearZ = info->nearZ;
        // The sun for RunSss: its clip position through the unjittered view-projection (a direction: w 0), moved by the
        // frame's jitter as the depth was drawn (the image shifted +x right, +y down: x + 2 shiftU w, y - 2 shiftV w).
        m_sssSun = info->sun[3] > 0;
        m_sssFar = info->farZ;
        m_sssTan[0] = std::fabs(info->proj[0]) > 1e-6f ? 1.0f / std::fabs(info->proj[0]) : 1.0f;
        m_sssTan[1] = std::fabs(info->proj[5]) > 1e-6f ? 1.0f / std::fabs(info->proj[5]) : 1.0f;
        if (info->weaponProjValid && std::fabs(info->weaponProj[0]) > 1e-4f && std::fabs(info->weaponProj[1]) > 1e-4f)
        {
            memcpy(m_sssWeaponProj, info->weaponProj, sizeof(m_sssWeaponProj));
            m_sssWeaponProjValid = true;
        }
        else
        {
            m_sssWeaponProj[0] = info->proj[0];
            m_sssWeaponProj[1] = info->proj[5];
            m_sssWeaponProj[2] = -40.0f / 39.97f;
            m_sssWeaponProj[3] = -1.2f / 39.97f;
            m_sssWeaponProjValid = false;
        }
        m_sssShift[0] = info->shiftU;
        m_sssShift[1] = info->shiftV;
        memcpy(m_sssView, info->view, sizeof(m_sssView));
        memcpy(m_sssProj, info->proj, sizeof(m_sssProj));
        memcpy(m_sssCamPos, info->camPos, sizeof(m_sssCamPos));
        float toSun[3] = {info->sun[0], info->sun[1], info->sun[2]};
        if (g_giControl.sssTurn != 0 || g_giControl.sssLift != 0) // tests: the sun turned (azimuth) and lifted, degrees x 10
        {
            const float az = std::atan2(toSun[1], toSun[0]) + g_giControl.sssTurn * 0.1f * 0.0174533f;
            const float el = std::asin(std::min(std::max(toSun[2], -1.0f), 1.0f)) + g_giControl.sssLift * 0.1f * 0.0174533f;
            toSun[0] = std::cos(az) * std::cos(el);
            toSun[1] = std::sin(az) * std::cos(el);
            toSun[2] = std::sin(el);
        }
        memcpy(m_sssSunWorld, toSun, sizeof(m_sssSunWorld));
        for (int c = 0; c < 4; c++)
            m_sssClip[c] = toSun[0] * data[8 + c * 4] + toSun[1] * data[9 + c * 4] + toSun[2] * data[10 + c * 4];
        m_sssClip[0] += 2 * info->shiftU * m_sssClip[3];
        m_sssClip[1] -= 2 * info->shiftV * m_sssClip[3];
        if (memcmp(data, m_frameLast, sizeof(data)) == 0)
            return;
        const UploadAlloc up = FrameUpload(256, 512);
        if (!up.cpu)
            return;
        memcpy(up.cpu, data, sizeof(data));
        m_barriers.push_back(Transition(m_jitterTex, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST));
        FlushBarriers();
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = m_jitterTex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = up.res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = up.offset;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1, 1, 256};
        NoteCopy("jitter", dst, 0, 0, 0, src, nullptr);
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        m_barriers.push_back(Transition(m_jitterTex, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
        memcpy(m_frameLast, data, sizeof(data));
    }

    // 16x1 RGBA32F structured runtime flags/parameters (CryMT_ParamsTex, 0 sampler slots, no fp16 bit-packing).
    void UpdateParamsTexture()
    {
        if (!m_paramsTex)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = 16;
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            d.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSrvState, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_paramsTex))))
            {
                m_paramsTex = nullptr;
                return;
            }
            if (!m_paramsCpu.ptr)
                m_paramsCpu = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_paramsTex, nullptr, m_paramsCpu);
            g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
            m_paramsValid = false;
        }
        const GiSettings& s = Gi();
        const bool truePbrOn = s.truePbr && EnvEngineOn() && m_hdrPrefCubeReady;
        const bool envCube2D = EnvEngineOn() && m_ldrCubeReady && (!g_giControl.active || g_giControl.envAll);
        const float envShapeWeak = static_cast<float>(4 - std::min(std::max((s.envShape + 12) / 25, 0), 4)) * 0.25f;
        const float suitScale = static_cast<float>(4 << (s.suitEnv & 3));
        const uint32_t giMask = s.on ? (((s.replaceSsao ? 1u : 0u) | static_cast<uint32_t>(s.bakedOff & 30)) | (s.particlesGi ? 32u : 0u)) : 0u;
        const float giStartM = s.on ? static_cast<float>(2 * std::min(31, std::max(0, static_cast<int>(s.terrainAoNear * 0.5f + 0.5f)))) : 0.0f;
        const float rainPhase8 = m_rainWet > 0.005f ? static_cast<float>(std::fmod(m_rainTimeSec, 8.0) / 8.0) : 0.0f;

        float data[64] = {};
        // slot 0: active, pbrLite, pbrEnvOff, specShadowOn
        data[0] = 1.0f;
        data[1] = s.pbrLite ? 1.0f : 0.0f;
        data[2] = s.pbrEnv ? 0.0f : 1.0f;
        data[3] = s.specShadow ? 1.0f : 0.0f;
        // slot 1: envSunOn, envCubeFor2D, pbrEnergyOff, pbrSmithOff
        data[4] = s.envSun ? 1.0f : 0.0f;
        data[5] = envCube2D ? 1.0f : 0.0f;
        data[6] = s.pbrEnergy ? 0.0f : 1.0f;
        data[7] = s.pbrSmith ? 0.0f : 1.0f;
        // slot 2: pbrLightFresnelOff, truePbrOn, skinPbrOn, microShadowMode (0..3)
        data[8] = s.pbrLightFresnel ? 0.0f : 1.0f;
        data[9] = truePbrOn ? 1.0f : 0.0f;
        data[10] = s.skinPbr ? 1.0f : 0.0f;
        data[11] = static_cast<float>(MicroShadowMode());
        // slot 3: envShapeWeak, suitScale, pomOld, leafAoKeepSsao
        data[12] = envShapeWeak;
        data[13] = suitScale;
        data[14] = s.pomOld ? 1.0f : 0.0f;
        data[15] = LeafAo() == 1 ? 1.0f : 0.0f;
        // slot 4: rainPuddlesOn, floraVarOn, floraWetOn, rainWet
        data[16] = RainPuddlesOn() ? 1.0f : 0.0f;
        data[17] = FloraVarOn() ? 1.0f : 0.0f;
        data[18] = FloraWetOn() ? 1.0f : 0.0f;
        data[19] = m_rainWet;
        // slot 5: rainPhase8, giControlMask, giControlStartM, matSsrOn
        const bool matSsrOn = MatSsrMode() > 0 && EnvEngineOn() && m_ldrCubeReady;
        data[20] = rainPhase8;
        data[21] = static_cast<float>(giMask);
        data[22] = giStartM;
        data[23] = matSsrOn ? 1.0f : 0.0f;
        // slot 6: skinTranslucency (0..2.0, default 0 = off), reserved x3
        data[24] = std::min(std::max(g_giControl.skinTrans.load(), 0), 200) * 0.01f;

        if (!m_paramsValid || memcmp(data, m_paramsLast, sizeof(data)) != 0)
        {
            const UploadAlloc up = FrameUpload(256, 512);
            if (!up.cpu)
                return;
            memcpy(up.cpu, data, sizeof(data));
            m_barriers.push_back(Transition(m_paramsTex, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST));
            FlushBarriers();
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = m_paramsTex;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = up.res;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = up.offset;
            src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1, 1, 256};
            NoteCopy("params", dst, 0, 0, 0, src, nullptr);
            m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            m_barriers.push_back(Transition(m_paramsTex, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
            memcpy(m_paramsLast, data, sizeof(data));
            m_paramsValid = true;
            m_stats.giCtrlUpdates++;
        }
        if (m_paramsTruePbr != truePbrOn)
        {
            m_paramsTruePbr = truePbrOn;
            m_stage[kPS].srvDirty = true;
        }
        m_paramsFrame = m_frame;
    }

    // The tone mapping (the engine page's "Тонмаппинг", CRYMT_TONEMAP 0..4; Settings.cpp kTonemapDecl): 0 the engine's
    // curve, 1 Khronos PBR Neutral, 2 AgX, 3 AgX with the punchy look, 4 ACES Filmic (Stephen Hill fit).
    static int TonemapBase()
    {
        static const int env = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_TONEMAP", v, 8) ? std::min(std::max(_wtoi(v), 0), 4) : 4; // ACES Filmic (the user, 2026-12-24)
        }();
        return env;
    }
    static int TonemapMode()
    {
        const int panel = g_giControl.tonemap;
        return panel < 0 ? TonemapBase() : std::min(std::max(panel, 0), 4);
    }
    // Mid-gray anchor scales: at gamma exposed = 0.5, each operator's full curve matches 1 - exp(-0.5) = 0.39347
    // (0.12847 linear at gamma 2.2), so switching operators or toe does not jump scene brightness.
    static float TonemapScaleFor(int mode)
    {
        static const float scale[5] = {1.0f, 0.7741f, 0.4606f, 0.8474f, 0.9465f};
        return scale[std::min(std::max(mode, 0), 4)];
    }
    // Shadow contrast / toe percent (CRYMT_TONEMAP_CURVE; the panel's "Контраст теней (Toe)"): 0% the game's curve
    // (colour only), 25% default (the user, 2026-12-24), 50/75/100% blend further into the operator's curve.
    // Backwards compatible: 0 -> 0%, 1 -> 100%, 2..100 -> percent.
    static int TonemapCurveBase()
    {
        static const int env = [] {
            wchar_t v[8] = {};
            if (!GetEnvironmentVariableW(L"CRYMT_TONEMAP_CURVE", v, 8))
                return 25; // Toe 25% (the user, 2026-12-24)
            const int n = _wtoi(v);
            if (n <= 0)
                return 0;
            if (n == 1)
                return 100;
            return std::min(std::max(n, 0), 100);
        }();
        return env;
    }
    static int TonemapCurve()
    {
        const int panel = g_giControl.tonemapCurve;
        return panel < 0 ? TonemapCurveBase() : std::min(std::max(panel, 0), 100);
    }
    static int TonemapExposureBase()
    {
        static const int env = [] {
            wchar_t v[16] = {};
            const int p = GetEnvironmentVariableW(L"CRYMT_TONEMAP_EXPOSURE", v, 16) ? _wtoi(v) : 0;
            return p >= 25 && p <= 400 ? p : 100;
        }();
        return env;
    }
    static int TonemapExposure()
    {
        const int panel = g_giControl.tonemapExposure;
        return panel > 0 ? panel : TonemapExposureBase();
    }

    void UpdateRainState()
    {
        LARGE_INTEGER now{}, freq{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        float dt = 0.0f;
        if (m_rainLastTick.QuadPart && freq.QuadPart)
            dt = std::min(std::max(static_cast<float>(now.QuadPart - m_rainLastTick.QuadPart) / static_cast<float>(freq.QuadPart), 0.0f), 0.1f);
        m_rainLastTick = now;
        m_rainTimeSec += static_cast<double>(dt);

        // Poll completed eye-roof readback (2 frames behind).
        float rbRoof = 0.0f;
        const int readSlot = (m_eyeRoofSlot + 1) % 3;
        if (m_eyeRoofReady[readSlot] && m_eyeRoofRb[readSlot])
        {
            void* p = nullptr;
            if (SUCCEEDED(m_eyeRoofRb[readSlot]->Map(0, nullptr, &p)) && p)
            {
                const uint16_t* h4 = static_cast<const uint16_t*>(p);
                rbRoof = std::min(std::max(std::max(HalfToFloat(h4[0]), HalfToFloat(h4[1])), 0.0f), 1.0f);
                D3D12_RANGE wr{0, 0};
                m_eyeRoofRb[readSlot]->Unmap(0, &wr);
            }
        }
        bool inVisArea = false;
        if (m_sssCamPos[3] > 0.5f)
        {
            const float ex = m_sssCamPos[0], ey = m_sssCamPos[1], ez = m_sssCamPos[2];
            for (uint32_t i = 0; i < m_giVisAreaCount; i++)
            {
                const float* va = m_giVisAreas[i];
                if (ex >= va[0] && ex <= va[1] && ey >= va[2] && ey <= va[3] && ez >= va[4] && ez <= va[5])
                {
                    inVisArea = true;
                    break;
                }
            }
        }
        m_eyeUnderRoof = std::max(rbRoof, inVisArea ? 1.0f : 0.0f);

        const float forceLvl = RainForceLevel();
        const bool force = forceLvl > 0.0f;
        const bool rainNow = force || (m_rainSeenFrame != ~0ull && m_frame <= m_rainSeenFrame + 8);
        if (force)
            m_rainWet = forceLvl;
        else if (rainNow)
            m_rainWet = std::min(1.0f, m_rainWet + dt * 0.6f);
        else
            m_rainWet = std::max(0.0f, m_rainWet - dt * 0.15f);

        const bool eyeExposed = rainNow && (m_eyeUnderRoof < 0.35f);
        const float visorTarget = eyeExposed ? (force ? forceLvl : 1.0f) : 0.0f;
        m_visorSpawn = eyeExposed ? 1.0f : 0.0f;
        if (m_visorWet < visorTarget)
            m_visorWet = std::min(visorTarget, m_visorWet + dt * (force ? 2.0f : 0.5f));
        else
            m_visorWet = std::max(visorTarget, m_visorWet - dt * 0.25f);
    }

    // The final HDR pass's parameters (the back end fills its CryMT_PostParamSampler slot): 4x1 RGBA32F.
    void UpdatePostParams()
    {
        UpdateRainState();
        if (!m_postParam)
        {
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
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSrvState, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_postParam))))
            {
                m_postParam = nullptr;
                return;
            }
            m_postParamSrv = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_postParam, nullptr, m_postParamSrv);
        }
        const int mode = TonemapMode();
        const int toePct = TonemapCurve();
        const float expMul = static_cast<float>(TonemapExposure()) / 100.0f;
        const float anchor = TonemapScaleFor(mode);
        const bool deband = DebandOn();
        const float visorWet = VisorRainOn() ? m_visorWet : 0.0f;
        const float invW = m_giFullW > 0 ? 1.0f / static_cast<float>(m_giFullW) : (m_sss.width > 0 ? 1.0f / static_cast<float>(m_sss.width) : 1.0f / 1920.0f);
        const float invH = m_giFullH > 0 ? 1.0f / static_cast<float>(m_giFullH) : (m_sss.height > 0 ? 1.0f / static_cast<float>(m_sss.height) : 1.0f / 1080.0f);
        const float data[16] = {
            static_cast<float>(mode), expMul, static_cast<float>(toePct) / 100.0f, 4242.0f,
            deband ? 1.0f : 0.0f, visorWet, static_cast<float>(std::fmod(m_rainTimeSec, 64.0)), 1.0f,
            m_visorSpawn, static_cast<float>(m_frame & 63u), invW, invH,
            anchor, 0.0f, 0.0f, 0.0f};
        if (!memcmp(data, m_postParamLast, sizeof(data)))
            return;
        const UploadAlloc up = FrameUpload(256, 512);
        if (!up.cpu)
            return;
        memcpy(up.cpu, data, sizeof(data));
        m_barriers.push_back(Transition(m_postParam, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST));
        FlushBarriers();
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = m_postParam;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = up.res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = up.offset;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 1, 1, 256};
        NoteCopy("postparams", dst, 0, 0, 0, src, nullptr);
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        m_barriers.push_back(Transition(m_postParam, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
        const bool modeChanged = data[0] != m_postParamLast[0] || data[1] != m_postParamLast[1] || data[2] != m_postParamLast[2] ||
                                 data[12] != m_postParamLast[12];
        memcpy(m_postParamLast, data, sizeof(data));
        if (modeChanged)
        {
            static const char* const names[5] = {"the engine's", "PBR Neutral", "AgX", "AgX punchy", "ACES Filmic"};
            Log("tone mapping: %s (toe %.0f%%, exposure x%.2f, anchor %.4f)", names[mode], data[2] * 100.0f, data[1], data[12]);
        }
    }

    bool EnsurePbrEmisPipeline()
    {
        if (m_pbrEmisPso)
            return true;
        if (m_pbrEmisFailed)
            return false;
        m_pbrEmisFailed = true;
        using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compile = compiler ? reinterpret_cast<CompileFn>(CachedCompileProc(compiler)) : nullptr;
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        if (compile && g_serializeRoot &&
            SUCCEEDED(compile(kPbrEmisBakeShader, strlen(kPbrEmisBakeShader), "CryMT_PbrEmisBake", nullptr, nullptr, "main", "cs_5_0", 1 << 15, 0, &code, &errors)))
        {
            D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = 8;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = {2, ranges};
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 2;
            rd.pParameters = params;
            ID3DBlob* blob = nullptr;
            HRESULT hr = g_serializeRoot(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
            if (SUCCEEDED(hr))
                hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                reinterpret_cast<void**>(&m_pbrEmisRoot));
            if (blob)
                blob->Release();
            if (SUCCEEDED(hr))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_pbrEmisRoot;
                pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
                hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&m_pbrEmisPso));
            }
            m_pbrEmisFailed = FAILED(hr);
            if (m_pbrEmisFailed)
            {
                m_pbrEmisPso = nullptr;
                Log("pbr emissive bake pipeline: 0x%08x", static_cast<unsigned>(hr));
            }
        }
        else
            Log("pbr emissive bake shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compile failed");
        if (code)
            code->Release();
        if (errors)
            errors->Release();
        return m_pbrEmisPso != nullptr;
    }

    void UpdatePbrParams()
    {
        const float scale = PbrEmisOn() ? (static_cast<float>(PbrEmisScale()) / 10000.0f) : 0.0f;
        const uint32_t serial = dx12::g_pbrEmisSerial.load(std::memory_order_acquire);
        if (scale == m_pbrEmisScaleLast && serial == m_pbrEmisSerialLast)
            return;
        std::vector<dx12::PbrEmisBinding*> todo;
        {
            std::lock_guard<std::mutex> guard(dx12::g_pbrLock);
            for (const auto& kv : dx12::g_pbrEmisBindings)
            {
                dx12::PbrEmisBinding* b = kv.second.get();
                if (!b->bakedRes || b->bakedScale != scale)
                    todo.push_back(b);
            }
        }
        if (todo.empty())
        {
            m_pbrEmisScaleLast = scale;
            m_pbrEmisSerialLast = serial;
            return;
        }
        bool allDone = true;
        bool didCompute = false;
        for (dx12::PbrEmisBinding* b : todo)
        {
            if (!b->hasMap)
            {
                if (!b->bakedRes)
                {
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC d{};
                    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    d.Width = 1;
                    d.Height = 1;
                    d.DepthOrArraySize = 1;
                    d.MipLevels = 1;
                    d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                    d.SampleDesc.Count = 1;
                    if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                              __uuidof(ID3D12Resource), reinterpret_cast<void**>(&b->bakedRes))))
                    {
                        b->bakedRes = nullptr;
                        allDone = false;
                        continue;
                    }
                    b->bakedState = D3D12_RESOURCE_STATE_COPY_DEST;
                    b->bakedSrv = g_srvCpu.Alloc();
                    g.dev->CreateShaderResourceView(b->bakedRes, nullptr, b->bakedSrv);
                }
                const UploadAlloc up = FrameUpload(256, 512);
                if (!up.cpu)
                {
                    allDone = false;
                    continue;
                }
                const float data[4] = {b->rawRgb[0] * scale, b->rawRgb[1] * scale, b->rawRgb[2] * scale, b->stockBrightness};
                memcpy(up.cpu, data, sizeof(data));
                if (b->bakedState != D3D12_RESOURCE_STATE_COPY_DEST)
                {
                    m_barriers.push_back(Transition(b->bakedRes, b->bakedState, D3D12_RESOURCE_STATE_COPY_DEST));
                    b->bakedState = D3D12_RESOURCE_STATE_COPY_DEST;
                }
                FlushBarriers();
                D3D12_TEXTURE_COPY_LOCATION dst{}, srcLoc{};
                dst.pResource = b->bakedRes;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                srcLoc.pResource = up.res;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint.Offset = up.offset;
                srcLoc.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 1, 256};
                NoteCopy("pbremis", dst, 0, 0, 0, srcLoc, nullptr);
                m_list->CopyTextureRegion(&dst, 0, 0, 0, &srcLoc, nullptr);
                m_barriers.push_back(Transition(b->bakedRes, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
                b->bakedState = kSrvState;
                b->bakedScale = scale;
                continue;
            }
            if (!b->srcView || !EnsurePbrEmisPipeline())
            {
                allDone = false;
                continue;
            }
            auto* src = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(b->srcView));
            src->Refresh();
            if (!src->info || !src->info->res || src->info->buffer)
            {
                allDone = false;
                continue;
            }
            const D3D12_RESOURCE_DESC sdesc = src->info->res->GetDesc();
            const UINT w0 = static_cast<UINT>(sdesc.Width);
            const UINT h0 = sdesc.Height;
            const UINT mips = std::max<UINT>(sdesc.MipLevels, 1u);
            if (!w0 || !h0)
            {
                allDone = false;
                continue;
            }
            if (!b->bakedRes)
            {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = w0;
                d.Height = h0;
                d.DepthOrArraySize = 1;
                d.MipLevels = static_cast<UINT16>(mips);
                d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                d.SampleDesc.Count = 1;
                d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          __uuidof(ID3D12Resource), reinterpret_cast<void**>(&b->bakedRes))))
                {
                    b->bakedRes = nullptr;
                    allDone = false;
                    continue;
                }
                b->bakedState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                b->bakedSrv = g_srvCpu.Alloc();
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MipLevels = mips;
                g.dev->CreateShaderResourceView(b->bakedRes, &sd, b->bakedSrv);
                b->bakedUavs.resize(mips);
                for (UINT m = 0; m < mips; m++)
                {
                    b->bakedUavs[m] = g_srvCpu.Alloc();
                    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
                    ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    ud.Texture2D.MipSlice = m;
                    g.dev->CreateUnorderedAccessView(b->bakedRes, nullptr, &ud, b->bakedUavs[m]);
                }
            }
            D3D12_CPU_DESCRIPTOR_HANDLE cpu0;
            D3D12_GPU_DESCRIPTOR_HANDLE gpu0;
            while (!m_srvRing.TryAlloc(2 * mips, cpu0, gpu0))
            {
                Submit();
                WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                PollFence();
                m_srvRing.Reclaim();
            }
            Require(src->info, kSrvState);
            if (b->bakedState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            {
                m_barriers.push_back(Transition(b->bakedRes, b->bakedState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                b->bakedState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            FlushBarriers();
            m_list->SetComputeRootSignature(m_pbrEmisRoot);
            m_list->SetPipelineState(m_pbrEmisPso);
            const float mul[4] = {b->rawRgb[0] * scale, b->rawRgb[1] * scale, b->rawRgb[2] * scale, b->stockBrightness};
            for (UINT m = 0; m < mips; m++)
            {
                const UINT mw = std::max(w0 >> m, 1u);
                const UINT mh = std::max(h0 >> m, 1u);
                const D3D12_CPU_DESCRIPTOR_HANDLE cpu{cpu0.ptr + 2 * m * g.srvInc};
                const D3D12_GPU_DESCRIPTOR_HANDLE gpu{gpu0.ptr + 2 * m * g.srvInc};
                g.dev->CopyDescriptorsSimple(1, cpu, src->cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                g.dev->CopyDescriptorsSimple(1, {cpu.ptr + g.srvInc}, b->bakedUavs[m], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                uint32_t k[8] = {};
                memcpy(k, mul, sizeof(mul));
                k[4] = mw;
                k[5] = mh;
                k[6] = m;
                m_list->SetComputeRoot32BitConstants(0, 8, k, 0);
                m_list->SetComputeRootDescriptorTable(1, gpu);
                m_list->Dispatch((mw + 7) / 8, (mh + 7) / 8, 1);
            }
            m_barriers.push_back(Transition(b->bakedRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
            b->bakedState = kSrvState;
            b->bakedScale = scale;
            didCompute = true;
        }
        FlushBarriers();
        if (didCompute)
            RestoreListState();
        if (allDone)
        {
            m_pbrEmisScaleLast = scale;
            m_pbrEmisSerialLast = serial;
        }
    }

    Srv12* StockBrSrv(float stockBr)
    {
        const float sb = std::min(std::max(stockBr, 0.05f), 2.0f);
        const int key = static_cast<int>(lroundf(sb * 1000.0f));
        auto it = m_pbrStockBrSrvs.find(key);
        if (it != m_pbrStockBrSrvs.end())
            return it->second;
        const float texel[4] = {0.0f, 0.0f, 0.0f, sb};
        D3D10_TEXTURE2D_DESC d{1, 1, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D10_USAGE_IMMUTABLE, D3D10_BIND_SHADER_RESOURCE, 0, 0};
        D3D10_SUBRESOURCE_DATA init{texel, 16, 0};
        ID3D10Texture2D* tex = nullptr;
        ID3D10ShaderResourceView* view = nullptr;
        Srv12* out = nullptr;
        if (SUCCEEDED(CreateTexture2D(&d, &init, &tex)) && tex && SUCCEEDED(CreateShaderResourceView(tex, nullptr, &view)) && view)
            out = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(view));
        if (tex)
            tex->Release();
        m_pbrStockBrSrvs[key] = out;
        return out;
    }

    static uint16_t FloatToHalf(float x)
    {
        uint32_t bits;
        memcpy(&bits, &x, sizeof(bits));
        const uint32_t sign = (bits >> 16) & 0x8000u;
        const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
        uint32_t mant = bits & 0x7FFFFFu;
        if (exp <= 0)
        {
            if (exp < -10)
                return static_cast<uint16_t>(sign);
            mant = (mant | 0x800000u) >> (1 - exp);
            return static_cast<uint16_t>(sign | ((mant + 0x1000u) >> 13));
        }
        if (exp >= 31)
            return static_cast<uint16_t>(sign | 0x7BFFu);
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | ((mant + 0x1000u) >> 13));
    }

    // Pre-integrated skin diffuse LUT (Penner & Borshukov, GPU Pro 2 / GDC 2011) using the 6-Gaussian skin
    // diffusion profile (d'Eon & Irving, GPU Gems 3): u = (N.L + 1) * 0.5, v = curvature (0..0.12 mm^-1).
    void EnsureSkinLut()
    {
        if (m_skinLutView || m_skinLutTried)
            return;
        m_skinLutTried = true;
        constexpr int kSize = 256;
        constexpr int kSteps = 512;
        constexpr float kPi = 3.14159265358979323846f;
        static constexpr float kGauss[6][4] = {
            {0.0064f, 0.233f, 0.455f, 0.649f},
            {0.0484f, 0.100f, 0.336f, 0.344f},
            {0.1870f, 0.118f, 0.198f, 0.000f},
            {0.5670f, 0.113f, 0.007f, 0.007f},
            {1.9900f, 0.358f, 0.004f, 0.000f},
            {7.4100f, 0.078f, 0.000f, 0.000f},
        };
        float invSqrt2PiV[6];
        float invTwoV[6];
        for (int i = 0; i < 6; i++)
        {
            invSqrt2PiV[i] = 1.0f / std::sqrt(2.0f * kPi * kGauss[i][0]);
            invTwoV[i] = 0.5f / kGauss[i][0];
        }
        std::vector<uint16_t> data(kSize * kSize * 4);
        std::vector<float> aSamples(kSteps);
        std::vector<float> daWeights(kSteps);
        const float dt = 2.0f / static_cast<float>(kSteps);
        for (int k = 0; k < kSteps; k++)
        {
            const float t = -1.0f + (k + 0.5f) * dt;
            aSamples[k] = kPi * t * t * t;
            daWeights[k] = 3.0f * kPi * t * t * dt;
        }
        std::vector<float> gR(kSteps), gG(kSteps), gB(kSteps);
        const uint16_t oneHalf = FloatToHalf(1.0f);
        for (int y = 0; y < kSize; y++)
        {
            const float curv = ((y + 0.5f) / static_cast<float>(kSize)) * 0.12f;
            const float r = 1.0f / std::max(curv, 1e-4f);
            float normR = 0.0f, normG = 0.0f, normB = 0.0f;
            for (int k = 0; k < kSteps; k++)
            {
                const float d = 2.0f * r * std::sin(0.5f * std::fabs(aSamples[k]));
                const float d2 = d * d;
                float sr = 0.0f, sg = 0.0f, sb = 0.0f;
                for (int i = 0; i < 6; i++)
                {
                    const float g1d = invSqrt2PiV[i] * std::exp(-d2 * invTwoV[i]);
                    sr += kGauss[i][1] * g1d;
                    sg += kGauss[i][2] * g1d;
                    sb += kGauss[i][3] * g1d;
                }
                const float w = daWeights[k];
                gR[k] = sr * w;
                gG[k] = sg * w;
                gB[k] = sb * w;
                normR += gR[k];
                normG += gG[k];
                normB += gB[k];
            }
            const float invNR = 1.0f / std::max(normR, 1e-12f);
            const float invNG = 1.0f / std::max(normG, 1e-12f);
            const float invNB = 1.0f / std::max(normB, 1e-12f);
            for (int x = 0; x < kSize; x++)
            {
                const float cosT = ((x + 0.5f) / static_cast<float>(kSize)) * 2.0f - 1.0f;
                const float theta = std::acos(std::min(std::max(cosT, -1.0f), 1.0f));
                float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f;
                for (int k = 0; k < kSteps; k++)
                {
                    const float c = std::cos(theta + aSamples[k]);
                    if (c > 0.0f)
                    {
                        sumR += c * gR[k];
                        sumG += c * gG[k];
                        sumB += c * gB[k];
                    }
                }
                const size_t idx = (static_cast<size_t>(y) * kSize + x) * 4;
                data[idx + 0] = FloatToHalf(std::min(std::max(sumR * invNR, 0.0f), 1.0f));
                data[idx + 1] = FloatToHalf(std::min(std::max(sumG * invNG, 0.0f), 1.0f));
                data[idx + 2] = FloatToHalf(std::min(std::max(sumB * invNB, 0.0f), 1.0f));
                data[idx + 3] = oneHalf;
            }
        }
        D3D10_TEXTURE2D_DESC td{kSize, kSize, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D10_USAGE_IMMUTABLE, D3D10_BIND_SHADER_RESOURCE, 0, 0};
        D3D10_SUBRESOURCE_DATA init{data.data(), kSize * 8, 0};
        ID3D10Texture2D* tex = nullptr;
        ID3D10ShaderResourceView* view = nullptr;
        if (SUCCEEDED(CreateTexture2D(&td, &init, &tex)) && tex && SUCCEEDED(CreateShaderResourceView(tex, nullptr, &view)) && view)
        {
            m_skinLutView = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(view));
            m_skinLutSrv = m_skinLutView->cpu;
            Log("skin pre-integrated LUT 256x256 ready");
        }
        if (tex)
            tex->Release();
    }

    // The Forward+ test (CRYMT_FPLUS=1 or the engine page's Num1): -1 until the panel sets it.
    static bool FPlusOn()
    {
        static const bool env = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_FPLUS", v, 8) && v[0] == L'1';
        }();
        const int panel = g_giControl.fplus;
        return panel < 0 ? env : panel > 0;
    }

    // The Forward+ test's texture (the patched fragLib's single-pass light loop reads it, Settings.cpp kFPlusDecl): the
    // frame's point lamps without shadow maps (DlssSceneInfo::fplusLamps) binned into 32-pixel screen tiles by the
    // screen rectangle of their sphere's box (the whole screen when the camera is near it or a corner is behind the
    // camera). Texel 0 (on, tiles across, down, lamps); 1 + 2k, 2 + 2k lamp k's position from the camera and 1 / radius,
    // its colour; 65 the camera; from 128 one per tile (its first index texel, its lamp count); then the indices, 4 a
    // texel. Uploaded when it changed (the rows in use).
    void UpdateFPlus(const DlssSceneInfo* info)
    {
        constexpr UINT kTexW = 1024, kTexH = 128, kTile = 32, kGrid = 128;
        if (!m_fplusTex)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = kTexW;
            d.Height = kTexH;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            d.SampleDesc.Count = 1;
            if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSrvState, nullptr, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&m_fplusTex))))
            {
                m_fplusTex = nullptr;
                return;
            }
            m_fplusCpu = g_srvCpu.Alloc();
            g.dev->CreateShaderResourceView(m_fplusTex, nullptr, m_fplusCpu);
            Log("Forward+ test texture created (%s)", FPlusOn() ? "on" : "off until Num1 on the engine page");
        }
        const UINT sw = info->fplusWidth, sh = info->fplusHeight;
        const UINT tx = (sw + kTile - 1) / kTile, ty = (sh + kTile - 1) / kTile, tiles = tx * ty;
        const UINT count = std::min<UINT>(info->fplusCount, 32);
        const bool on = FPlusOn() && tiles > 0 && tiles <= 16384;
        m_fplusStats.lamps = count;
        m_fplusStats.onScreen = m_fplusStats.litTiles = m_fplusStats.maxPerTile = m_fplusStats.indices = 0;
        if (!on)
        {
            m_fplusData.assign(kTexW * 4, 0.0f);
        }
        else
        {
            float vp[16];
            for (int r = 0; r < 4; r++)
                for (int c = 0; c < 4; c++)
                {
                    float v = 0;
                    for (int k = 0; k < 4; k++)
                        v += info->view[r * 4 + k] * info->proj[k * 4 + c];
                    vp[r * 4 + c] = v;
                }
            const float* cam = info->fplusCam;
            const float nearZ = std::max(info->nearZ, 0.05f);
            struct Rect
            {
                int x0, y0, x1, y1;
            } rects[32];
            m_fplusCount.assign(tiles, 0);
            for (UINT i = 0; i < count; i++)
            {
                const float* l = info->fplusLamps[i];
                Rect& q = rects[i];
                q = {0, 0, -1, -1};
                const float r = l[3] > 0 ? 1.0f / l[3] : 0.0f;
                if (!(r > 0))
                    continue;
                const float d[3] = {l[0] - cam[0], l[1] - cam[1], l[2] - cam[2]};
                const float reach = r + 2 * nearZ + 0.5f;
                bool full = d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < reach * reach;
                float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
                int behind = 0;
                for (int k = 0; k < 8 && !full; k++)
                {
                    const float p[3] = {l[0] + (k & 1 ? r : -r), l[1] + (k & 2 ? r : -r), l[2] + (k & 4 ? r : -r)};
                    float clip[4];
                    for (int c = 0; c < 4; c++)
                        clip[c] = p[0] * vp[c] + p[1] * vp[4 + c] + p[2] * vp[8 + c] + vp[12 + c];
                    if (clip[3] < nearZ * 0.5f)
                    {
                        behind++;
                        continue;
                    }
                    const float u = clip[0] / clip[3] * 0.5f + 0.5f, v = -clip[1] / clip[3] * 0.5f + 0.5f;
                    u0 = std::min(u0, u);
                    u1 = std::max(u1, u);
                    v0 = std::min(v0, v);
                    v1 = std::max(v1, v);
                }
                if (behind == 8)
                    continue; // the whole box behind the camera
                if (full || behind)
                {
                    u0 = v0 = 0.0f;
                    u1 = v1 = 1.0f;
                }
                // A pixel's margin (the jitter, the screen coordinate's rounding).
                u0 -= 1.0f / sw;
                v0 -= 1.0f / sh;
                u1 += 1.0f / sw;
                v1 += 1.0f / sh;
                if (u1 < 0 || v1 < 0 || u0 > 1 || v0 > 1)
                    continue;
                const auto cell = [](float f, UINT n) { return std::min(std::max(static_cast<int>(floorf(f * n)), 0), static_cast<int>(n) - 1); };
                q = {cell(u0, tx), cell(v0, ty), cell(u1, tx), cell(v1, ty)};
                m_fplusStats.onScreen++;
            }
            // At most 4 lamps a tile (the shader's slots: its loop count must not vary per pixel), the strongest at the
            // camera first; a lamp left out of a tile keeps the engine's own copy there.
            UINT order[32];
            float weight[32];
            for (UINT i = 0; i < count; i++)
            {
                const float* l = info->fplusLamps[i];
                const float d[3] = {l[0] - cam[0], l[1] - cam[1], l[2] - cam[2]};
                const float r = l[3] > 0 ? 1.0f / l[3] : 0.0f;
                weight[i] = (l[4] + l[5] + l[6]) * r * r / (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] + 1.0f);
                order[i] = i;
            }
            std::sort(order, order + count, [&](UINT a, UINT b) { return weight[a] > weight[b]; });
            for (UINT k = 0; k < count; k++)
            {
                const Rect& q = rects[order[k]];
                for (int y = q.y0; y <= q.y1; y++)
                    for (int x = q.x0; x <= q.x1; x++)
                        if (m_fplusCount[y * tx + x] < 4)
                            m_fplusCount[y * tx + x]++;
            }
            m_fplusStart.resize(tiles);
            UINT next = kGrid + tiles;
            for (UINT t = 0; t < tiles; t++)
            {
                m_fplusStart[t] = next;
                next += (m_fplusCount[t] + 3) / 4;
                if (m_fplusCount[t])
                {
                    m_fplusStats.litTiles++;
                    m_fplusStats.maxPerTile = std::max(m_fplusStats.maxPerTile, m_fplusCount[t]);
                    m_fplusStats.indices += m_fplusCount[t];
                }
            }
            if (next > kTexW * kTexH)
                return; // cannot happen: 16384 tiles + 16384 * 8 index texels fit
            const UINT rows = (next + kTexW - 1) / kTexW;
            m_fplusData.assign(static_cast<size_t>(rows) * kTexW * 4, 0.0f);
            float* o = m_fplusData.data();
            o[0] = 1.0f;
            o[1] = static_cast<float>(tx);
            o[2] = static_cast<float>(ty);
            o[3] = static_cast<float>(count);
            for (UINT i = 0; i < count; i++)
            {
                const float* l = info->fplusLamps[i];
                float* p = o + (1 + 2 * i) * 4;
                p[0] = l[0] - cam[0];
                p[1] = l[1] - cam[1];
                p[2] = l[2] - cam[2];
                p[3] = l[3];
                memcpy(p + 4, l + 4, 4 * sizeof(float));
            }
            memcpy(o + 65 * 4, cam, 4 * sizeof(float));
            for (UINT t = 0; t < tiles; t++)
            {
                o[(kGrid + t) * 4 + 0] = static_cast<float>(m_fplusStart[t]);
                o[(kGrid + t) * 4 + 1] = static_cast<float>(m_fplusCount[t]);
                m_fplusCount[t] = 0; // now the fill position
            }
            for (UINT k = 0; k < count; k++)
            {
                const Rect& q = rects[order[k]];
                for (int y = q.y0; y <= q.y1; y++)
                    for (int x = q.x0; x <= q.x1; x++)
                    {
                        const UINT t = y * tx + x;
                        if (m_fplusCount[t] < static_cast<UINT>(o[(kGrid + t) * 4 + 1]))
                            o[m_fplusStart[t] * 4 + m_fplusCount[t]++] = static_cast<float>(order[k]);
                    }
            }
        }
        if (m_fplusData == m_fplusLast)
            return;
        const UINT rows = static_cast<UINT>(m_fplusData.size() / (kTexW * 4));
        const uint64_t bytes = static_cast<uint64_t>(rows) * kTexW * 16;
        const UploadAlloc up = FrameUpload(bytes, 512);
        if (!up.cpu)
            return;
        memcpy(up.cpu, m_fplusData.data(), bytes);
        m_barriers.push_back(Transition(m_fplusTex, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST));
        FlushBarriers();
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = m_fplusTex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = up.res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = up.offset;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kTexW, rows, 1, kTexW * 16};
        NoteCopy("fplus", dst, 0, 0, 0, src, nullptr);
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        m_barriers.push_back(Transition(m_fplusTex, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
        m_fplusLast = m_fplusData;
        if (m_fplusStats.uploads++ % 1000 == 0)
            Log("Forward+ test: %s, %u lamps, %u on screen, %u of %u tiles lit, max %u a tile, %u indices, %u rows", on ? "on" : "off",
                m_fplusStats.lamps, m_fplusStats.onScreen, m_fplusStats.litTiles, tiles, m_fplusStats.maxPerTile, m_fplusStats.indices, rows);
    }

    void GiFrameCamera(const DlssSceneInfo* info)
    {
        m_pastScene = false;
        if (info && info->valid && info->sceneVp[2] > 0 && info->sceneVp[3] > 0)
        {
            m_sceneExpectW = static_cast<UINT>(info->sceneVp[2]);
            m_sceneExpectH = static_cast<UINT>(info->sceneVp[3]);
        }
        if (m_sceneCurFrame != m_frame)
        {
            Bind(m_sceneColorRtv, static_cast<Rtv12*>(nullptr));
            Bind(m_sceneDepthDsv, static_cast<Dsv12*>(nullptr));
            m_sceneVpCurValid = false;
            m_sceneCurFrame = m_frame;
        }
        if (info->valid && g_jitterPlaceholder)
            UpdateFrameTexture(info);
        if (info->valid)
        {
            UpdatePostParams();
            UpdatePbrParams();
        }
        if (info->valid && g_fplusPlaceholder)
            UpdateFPlus(info);
        g_wantPassMatrices.store(Gi().on && ((Gi().geometry && (Gi().shadowGeometry || Gi().cubeGeometry || Gi().cubeInject)) ||
                                             ((Gi().vfog || Gi().vfogVolumes) && Gi().vfogSun > 0)),
                                 std::memory_order_relaxed);
        if (info->reset) // the sun's maps of another place or level (the fog's shadows): their textures may be gone
            for (SunMap& s : m_sunMaps)
                DropSunMap(s);
        GiCamera(info);
        m_giInScene = info->valid != 0;
        if (info->reset || !info->valid)
            m_cloudCameraValid = false;
        if (info->reset)
            m_cloudMaskFrame = ~0ull;
        // A frame whose GI pass did not run leaves its draws: dropped with the first camera of the next frame. Not at
        // every camera: the engine sets the main camera again within a frame (before the z-prepass, the general pass,
        // after the water), and that dropped the z-prepass draws recorded before it - CryMT's own z-prepass draws the
        // solid geometry first - so the GI's voxels got the alpha-tested ones (foliage) and almost no ground, walls or
        // rocks (the user: holes across roads, steps; a capture: 1003 solid draws recorded a frame, 17 voxelized).
        const uint64_t frame = g_presented.load(std::memory_order_relaxed);
        if (frame != m_voxDrawsFrame)
        {
            m_voxDraws.clear();
            m_voxCameraCopies.clear();
            m_voxDrawsFrame = frame;
        }
    }

    // The main camera of the frame being drawn (stream order: before its draws), for the GI pass.
    void GiCamera(const DlssSceneInfo* info)
    {
        if (info->valid)
        {
            memcpy(m_giView, info->view, sizeof(m_giView));
            memcpy(m_giProj, info->proj, sizeof(m_giProj));
            memcpy(m_giCamPos, info->camPos, sizeof(m_giCamPos));
            m_giOceanLevel = info->oceanLevel;
            m_giFrameTime = info->frameTime;
            m_giTime = info->time;
            m_giOceanParamsValid = info->oceanParamsValid;
            if (info->oceanParamsValid)
            {
                memcpy(m_giOceanParams0, info->oceanParams0, sizeof(m_giOceanParams0));
                memcpy(m_giOceanParams1, info->oceanParams1, sizeof(m_giOceanParams1));
            }
            const uint32_t sc = info->waterSplashCount > 8u ? 8u : info->waterSplashCount;
            if (sc)
            {
                memcpy(m_giSplashes, info->waterSplashes, sc * 4 * sizeof(float));
                memcpy(m_giSplashZ, info->waterSplashZ, sc * sizeof(float));
            }
            m_giSplashCount = sc;
            m_giNearWaterZ = info->nearWaterZ;
            m_giNearWaterFlow[0] = info->nearWaterFlow[0];
            m_giNearWaterFlow[1] = info->nearWaterFlow[1];
            m_giNearWaterValid = info->nearWaterValid != 0;
            memcpy(m_giActorPos, info->actorPos, sizeof(m_giActorPos));
            m_giActorPosValid = info->actorPosValid != 0;
            if (info->farZ > 1.0f)
                m_giFarZ = info->farZ;
            m_giShift[0] = info->shiftU;
            m_giShift[1] = info->shiftV;
            m_giHaveCamera = true;
        }
    }

    // Full-size pixels per GI texel each way: 2 up to about 0.65 million GI texels (1920x1080 gives 0.52), else 4
    // (5120x1440: 0.46 instead of 1.84; the trace cost 3 ms of GPU there at half size). CRYMT_GI_SCALE=2 or 4 forces it.
    static UINT GiScale(UINT width, UINT height)
    {
        static const int forced = [] {
            wchar_t text[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_GI_SCALE", text, 8) ? _wtoi(text) : 0;
        }();
        if (forced == 2 || forced == 4)
            return static_cast<UINT>(forced);
        return (width / 2) * (height / 2) <= 650000 ? 2 : 4;
    }
