// CryMT D3D12 back end, class Device: the GI pass (RunGi).
// Included inside the class in D3D12Backend.cpp, where this text stood.

    bool PsReads(const ResourceInfo* placeholder) const
    {
        const StageState& st = m_stage[kPS];
        for (UINT i = 0; i < m_ps->srvEnd && i < kTableSrvs; i++)
            if (st.srv[i] && st.srv[i]->info == placeholder)
                return true;
        return false;
    }

    // GTAO's radius grows by itself every this many metres (CRYMT_GI_GTAOFAR, 0 not: the engine's SSAO 8).
    static int GtaoFarBase()
    {
        static const int env = [] {
            wchar_t v[16] = {};
            return GetEnvironmentVariableW(L"CRYMT_GI_GTAOFAR", v, 16) ? std::min(std::max(_wtoi(v), 0), 1000) : 8;
        }();
        return env;
    }
    // GTAO's occlusion stream (CRYMT_CAPTURE_STREAM_AO=1 with the frame stream on, crymt_gictl stream 1): per GTAO pass its
    // accumulated occlusion (half or full size, x 255) appended to logs\play\<tag>_aostream.raw: per frame the world frame,
    // width and height (uint32) and the bytes. For measuring its boiling in motion without the scene's textures.
    struct AoStream
    {
        int on = -1;
        int mode = 0; // 0 R16G16F: x (GTAO); 1 RGBA16F: the GI's share (a - 2 x the flags) (CRYMT_CAPTURE_STREAM_GI=1: <tag>_gifullstream.raw)
        FILE* file = nullptr;
        UINT width = 0, height = 0;
        ID3D12Resource* buffers[kFramesInFlight] = {};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[kFramesInFlight] = {};
        UINT sizes[kFramesInFlight][2] = {};
        uint32_t worldFrames[kFramesInFlight] = {};
        bool filled[kFramesInFlight] = {};
    } m_aoStream, m_giFullStream;
    static float HalfToFloat(uint16_t h)
    {
        const uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 31, mant = h & 1023;
        uint32_t bits;
        if (exp == 0)
            return (sign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mant), -24);
        if (exp == 31)
            bits = sign | 0x7F800000u | (mant << 13);
        else
            bits = sign | ((exp + 112) << 23) | (mant << 13);
        float v;
        memcpy(&v, &bits, 4);
        return v;
    }
    void StreamAoWrite(AoStream& s, size_t slot)
    {
        s.filled[slot] = false;
        const UINT w = s.sizes[slot][0], h = s.sizes[slot][1];
        if (!s.file)
        {
            if (fopen_s(&s.file, AoStreamPath(s.mode ? "_gifullstream.raw" : "_aostream.raw").c_str(), "wb") != 0 || !s.file)
            {
                s.on = 0;
                return;
            }
        }
        void* p = nullptr;
        if (FAILED(s.buffers[slot]->Map(0, nullptr, &p)) || !p)
            return;
        std::vector<uint8_t> out(static_cast<size_t>(w) * h);
        for (UINT y = 0; y < h; y++)
        {
            const auto* row = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(p) + static_cast<size_t>(y) * s.footprints[slot].Footprint.RowPitch);
            for (UINT x = 0; x < w; x++)
            {
                float v = s.mode ? HalfToFloat(row[x * 4 + 3]) : HalfToFloat(row[x * 2]);
                if (s.mode)
                    v -= 2.0f * std::floor(v * 0.5f); // the share without the flags
                out[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(std::min(std::max(v, 0.0f), 1.0f) * 255.0f + 0.5f);
            }
        }
        s.buffers[slot]->Unmap(0, nullptr);
        const uint32_t head[3] = {s.worldFrames[slot], w, h};
        fwrite(head, 4, 3, s.file);
        fwrite(out.data(), 1, out.size(), s.file);
        fflush(s.file);
    }
    // After GTAO's passes: `ao` (R16G16F, x the occlusion) in NON_PIXEL_SHADER_RESOURCE, its top-left w x h; or (mode 1) the
    // full-size GI in UNORDERED_ACCESS.
    void StreamAo(ID3D12Resource* ao, UINT w, UINT h, int mode = 0)
    {
        AoStream& s = mode ? m_giFullStream : m_aoStream;
        if (s.on < 0)
        {
            wchar_t v[8] = {};
            s.mode = mode;
            s.on = GetEnvironmentVariableW(mode ? L"CRYMT_CAPTURE_STREAM_GI" : L"CRYMT_CAPTURE_STREAM_AO", v, 8) && wcscmp(v, L"0") != 0 ? 1 : 0;
        }
        if (s.on != 1 || g_giControl.stream == 0)
            return;
        const size_t slot = m_frame % kFramesInFlight; // done by now: the wait at the end of the present kFramesInFlight - 1 frames ago
        if (s.filled[slot])
            StreamAoWrite(s, slot);
        D3D12_RESOURCE_DESC rd = ao->GetDesc();
        rd.Width = w;
        rd.Height = h;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        g.dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        if (s.buffers[slot] && s.buffers[slot]->GetDesc().Width < total)
        {
            s.buffers[slot]->Release();
            s.buffers[slot] = nullptr;
        }
        if (!s.buffers[slot])
            s.buffers[slot] = CreateBufferResource(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!s.buffers[slot])
            return;
        s.footprints[slot] = fp;
        s.sizes[slot][0] = w;
        s.sizes[slot][1] = h;
        const D3D12_RESOURCE_STATES state = mode ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        D3D12_RESOURCE_BARRIER b = Transition(ao, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        m_list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = s.buffers[slot];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = ao;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box = {0, 0, 0, w, h, 1};
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        m_list->ResourceBarrier(1, &b);
        s.worldFrames[slot] = static_cast<uint32_t>(::CryMTWorldFrame());
        s.filled[slot] = true;
    }

    // The level's SSAO amount (time of day's, r_SSAO_amount; NoteSsaoParams) times GTAO's strength (CRYMT_GI_GTAOTOD=0: not).
    float GtaoAmount() const
    {
        static const bool on = [] {
            wchar_t v[8] = {};
            return !(GetEnvironmentVariableW(L"CRYMT_GI_GTAOTOD", v, 8) && wcscmp(v, L"0") == 0);
        }();
        if (!on || !g_giControl.gtaoTod)
            return 1.0f;
        if (m_ssaoFrame != ~0ull && m_ssaoFrame + 60 >= m_frame)
            return std::min(std::max(m_ssaoParams[0], 0.0f), 4.0f);
        // The engine's SSAO pass off (the vegetation's "GTAO alone"): the time of day's multiplier (r_SSAO_amount taken as 1).
        const float tod = g_giControl.todSsao;
        return tod >= 0 ? std::min(tod, 4.0f) : 1.0f;
    }
    // Leaves' ambient occlusion (the panel's "Затенение листвы"): 0 GTAO, 1 the engine's SSAO (default: the game's look in
    // foliage, the user 2026-11-26: GTAO flat in leaves against the SSAO), 2 GTAO without its weakening there.
    static int LeafAo() { return g_giControl.leafAo >= 0 ? std::min(g_giControl.leafAo.load(), 3) : Gi().leafAo; }
    // GTAO's weakening on leaves (GTAO mode): in the sun's shadow (CRYMT_GI_LEAFSHADE, percent; 20 until 2026-11-26) and far away
    // (CRYMT_GI_LEAFFAR, percent at the far end; 35).
    static int LeafShade() { return g_giControl.leafShade >= 0 ? g_giControl.leafShade.load() : Gi().leafShade; }
    static int LeafFar() { return g_giControl.leafFar >= 0 ? g_giControl.leafFar.load() : Gi().leafFar; }
    static int GtaoFarFrom() { return g_giControl.gtaoFarFrom >= 0 ? g_giControl.gtaoFarFrom.load() : Gi().gtaoFarFrom; }
    // The GI filter's history by the 3x3's distances (CRYMT_GI_HISTRANGE=1 / crymt_gictl gihistrange 1; off by default: walking
    // 2026-11-26 it cut the GI's change at leaf edges by 1-2 % only, the rest is their geometry moving).
    static bool GiHistRange()
    {
        static const bool env = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_GI_HISTRANGE", v, 8) && wcscmp(v, L"0") != 0; // off: 1-2 % less change at leaf edges only
        }();
        return g_giControl.giHistRange >= 0 ? g_giControl.giHistRange != 0 : env;
    }
    // Tree crowns' GI and GTAO across their leaves (GiSettings::leafLoose; the AO page's "Листва: GI по кроне").
    // The old contact shadows on the first-person view (1) and on skin and eyes (2) in place of SSS (GiSettings::sssOldNear).
    static int SssOldNear() { return g_giControl.sssOldNear >= 0 ? g_giControl.sssOldNear.load() : Gi().sssOldNear; }
    static int NearCsMode() { return g_giControl.nearCs >= 0 ? std::min(std::max(g_giControl.nearCs.load(), 0), 2) : Gi().nearCs; }
    static float NearCsStrength() { return static_cast<float>(g_giControl.nearCsStr >= 0 ? g_giControl.nearCsStr.load() : Gi().nearCsStr) * 0.01f; }
    static float NearCsRadius() { return static_cast<float>(g_giControl.nearCsRad >= 0 ? g_giControl.nearCsRad.load() : Gi().nearCsRad) * 0.01f; }
    static int MicroShadowMode() { return g_giControl.microShadow >= 0 ? g_giControl.microShadow.load() : Gi().microShadow; }
static bool MicroShadowOn() { return MicroShadowMode() > 0; }
    static bool SssFoliageOn() { return g_giControl.sssFoliage >= 0 ? g_giControl.sssFoliage != 0 : Gi().sssFoliage; }
    static bool RainPuddlesOn() { return g_giControl.rainPuddles >= 0 ? g_giControl.rainPuddles != 0 : Gi().rainPuddles; }
    static float RainForceLevel()
    {
        const int v = g_giControl.rainForce.load();
        if (v < 0)
            return Gi().rainForce ? 1.0f : 0.0f;
        if (v == 0)
            return 0.0f;
        return v == 1 ? 1.0f : std::min(static_cast<float>(v) / 100.0f, 1.0f);
    }
    static bool RainForceOn() { return RainForceLevel() > 0.0f; }
    static bool LocalCsOn() { return g_giControl.localCs >= 0 ? g_giControl.localCs != 0 : Gi().localCs; }
    static bool DebandOn() { return g_giControl.deband >= 0 ? g_giControl.deband != 0 : Gi().deband; }
    static bool FloraVarOn() { return g_giControl.floraVar >= 0 ? g_giControl.floraVar != 0 : Gi().floraVar; }
    static bool FloraWetOn() { return g_giControl.floraWet >= 0 ? g_giControl.floraWet != 0 : Gi().floraWet; }
    static bool VisorRainOn() { return g_giControl.visorRain >= 0 ? g_giControl.visorRain != 0 : Gi().visorRain; }
    static bool WeaponDofOn() { return g_giControl.weaponDof >= 0 ? g_giControl.weaponDof != 0 : Gi().weaponDof; }
    static int GiLeafLoose() { return g_giControl.giLeafLoose >= 0 ? g_giControl.giLeafLoose.load() : Gi().leafLoose; }
    static int GiLeafTemporal() { return g_giControl.giLeafTemporal >= 0 ? g_giControl.giLeafTemporal.load() : Gi().leafTemporal; }
    static int GtaoLeafLoose() { return g_giControl.gtaoLeafLoose >= 0 ? g_giControl.gtaoLeafLoose.load() : Gi().gtaoLeafLoose; }
    static int LeafBoost() { return g_giControl.leafBoost >= 0 ? g_giControl.leafBoost.load() : Gi().leafBoost; }
    static int LeafCrown() { return g_giControl.leafCrown >= 0 ? g_giControl.leafCrown.load() : Gi().leafCrown; }
    // Grass blades as GTAO's occluders, percent (CRYMT_GI_GRASSAO; the panel 0, 25, 50, 75, 100).
    static int GrassOcclusion() { return g_giControl.grassAo >= 0 ? std::min(g_giControl.grassAo.load(), 100) : Gi().grassOcclusion; }
    static bool GrassOccludes() { return GrassOcclusion() > 0; }
    static int GtaoFarStrength() { return g_giControl.gtaoFarStrength >= 0 ? g_giControl.gtaoFarStrength.load() : Gi().gtaoFarStrength; }
    static int GtaoFar() { return g_giControl.gtaoFar >= 0 ? g_giControl.gtaoFar.load() : GtaoFarBase(); }

    bool PsUsesGiPlaceholder() const
    {
        const StageState& st = m_stage[kPS];
        for (UINT i = 0; i < m_ps->srvEnd && i < kTableSrvs; i++)
            if (st.srv[i] && st.srv[i]->info == g_giPlaceholder)
                return true;
        return false;
    }

    static DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT f)
    {
        switch (f)
        {
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
        default: return f;
        }
    }

    static bool GiStreamOn(); // present.inc (GiStream)
    void RecordGiStream(ID3D12Resource* gi, ID3D12Resource* dist);

    void RunGi()
    {
        m_giLastRun = m_giFrame;
        m_giRunFrame = m_frame;
        m_note.gi = 1;
        if (!m_dsv || !m_giHaveCamera || !EnsureGiPipeline())
            return;
        TextureCore* depth = SceneDepth(static_cast<TextureCore*>(m_dsv->info), m_giFullW, m_giFullH);
        if (!depth)
            return;
        const int prev = m_giCur, cur = m_giCur ^ 1;
        Require(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        m_barriers.push_back(Transition(m_giHist[cur], m_giHistState[cur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        const bool cones = Gi().voxelMix > 0 && Gi().voxelMix < 4 && m_voxValid; // 4: the grid only (cost)
        if (cones)
            for (int l = 0; l < kVoxLevels; l++)
            {
                m_barriers.push_back(Transition(m_vox[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                m_barriers.push_back(Transition(m_voxDir[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                m_barriers.push_back(Transition(m_voxL1[l], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                for (int f = 0; f < 6 && m_voxSixReady; f++)
                    m_barriers.push_back(Transition(m_voxSix[l][f], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
            }
        if (cones)
            m_barriers.push_back(Transition(m_voxRoof, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
        // GI v2: this frame's probe atlases written (u0 light and states, u1 distances), last frame's read (t2, t1).
        const bool probesOn = cones && Gi().probes > 0 && m_giPsoProbes && EnsureProbes();
        ID3D12Resource* const probeCur = probesOn ? m_probeAtlas[m_probeCur] : nullptr;
        ID3D12Resource* const probePrev = probesOn ? m_probeAtlas[m_probeCur ^ 1] : nullptr;
        ID3D12Resource* const probeDepthCur = probesOn ? m_probeDepth[m_probeCur] : nullptr;
        ID3D12Resource* const probeDepthPrev = probesOn ? m_probeDepth[m_probeCur ^ 1] : nullptr;
        if (probesOn)
            for (int i = 0; i < 2; i++)
            {
                const D3D12_RESOURCE_STATES want = i == m_probeCur ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (m_probeAtlasState[i] != want)
                {
                    m_barriers.push_back(Transition(m_probeAtlas[i], m_probeAtlasState[i], want));
                    m_barriers.push_back(Transition(m_probeDepth[i], m_probeAtlasState[i], want));
                }
                m_probeAtlasState[i] = want;
            }
        FlushBarriers();
        // History reprojection & world eye computed early so ProbeOrigin hysteresis uses the exact same eye as the shader.
        float toWorld[16], reproj[16];
        RigidInverse(m_giView, toWorld);
        const float probeEye[3] = {toWorld[12], toWorld[13], toWorld[14]};
        if (!m_probeOriginValid || m_giReset)
        {
            for (int c = 0; c < kProbeCascades; c++)
            {
                const float sp = 0.5f * static_cast<float>(1 << c);
                for (int a = 0; a < 3; a++)
                {
                    const int halfN = (a == 2) ? 8 : 16;
                    m_probeOrigin[c][a] = static_cast<int>(floorf(probeEye[a] / sp)) - halfN;
                }
            }
            m_probeOriginValid = true;
        }
        else
        {
            for (int c = 0; c < kProbeCascades; c++)
            {
                const float sp = 0.5f * static_cast<float>(1 << c);
                for (int a = 0; a < 3; a++)
                {
                    const int halfN = (a == 2) ? 8 : 16;
                    const float center = (static_cast<float>(m_probeOrigin[c][a] + halfN) + 0.5f) * sp;
                    if (fabsf(probeEye[a] - center) > 0.56f * sp)
                        m_probeOrigin[c][a] = static_cast<int>(floorf(probeEye[a] / sp)) - halfN;
                }
            }
        }
        // The VisAreas near the camera for the trace (t11, VisInside): uploaded before the descriptors and any state.
        constexpr UINT kProbeOptionsIdx = 1 + 16 * 10;     // [161]: GI v2's options (kGiShader kProbeOptions)
        constexpr UINT kProbeOriginIdx = kProbeOptionsIdx + 1; // [162..166]: 5 cascades' probe origins
        constexpr UINT kVisFloat4s = kProbeOriginIdx + 5;
        const UploadAlloc visUp = FrameUpload(kVisFloat4s * 16, 256);
        if (visUp.cpu)
        {
            auto* f = reinterpret_cast<float*>(visUp.cpu);
            memset(f, 0, kVisFloat4s * 16);
            f[0] = static_cast<float>(m_giVisAreaCount);
            f[1] = Gi().roomLight ? 1.0f : 0.0f; // [0].y: the cones from inside a room take no light from outside its box
            f[2] = static_cast<float>(ConeDirMode()); // [0].z: the cells' light, 0 one colour, 1 L1, 2 six directions
            // [0].w: GI v2 on, its bounce light's factor, + 100 when it gives the light only (method 2: the cones keep the
            // occlusion); negative without the visibility test (CRYMT_GI_PROBEVIS=0)
            f[3] = probesOn ? (std::max(Gi().probeStrength, 1e-4f) + (Gi().probes == 2 ? 100.0f : 0.0f)) * (Gi().probeVisibility ? 1.0f : -1.0f)
                            : 0.0f;
            for (uint32_t k = 0; k < m_giVisAreaCount; k++)
                memcpy(f + 4 + k * 40, m_giVisAreas[k], sizeof(m_giVisAreas[k]));
            f[kProbeOptionsIdx * 4 + 0] = (Gi().probeFast ? 1.0f : 0.0f) + (g_giControl.giTest & 1 ? 2.0f : 0.0f) + // [161].x: the probes'
                                          (GiHistRange() ? 4.0f : 0.0f) + // + 4: the GI's history by the distances around (filter)
                                          (g_giControl.giOpt != 0 ? 8.0f : 0.0f) + (m_probeWakeFrames > 0 ? 16.0f : 0.0f) +
                                          32.0f * GiLeafTemporal() + 32768.0f * GiLeafLoose() + // + 32 x the leaves' history %, + 2^15 x
                                          524288.0f * GtaoLeafLoose(); // the filter's tolerance among leaves, + 2^19 x GTAO blur's
                                                                        // faster response (probes), + 2 frozen (diagnosis)
            f[kProbeOptionsIdx * 4 + 1] = Gi().skyOcclusion ? 1.0f : 0.0f; // [161].y: the cones' occlusion from the sky only
            f[kProbeOptionsIdx * 4 + 2] = Gi().cellAxes ? 1.0f : 0.0f;     // [161].z: the cones' surface test by the cell read
            f[kProbeOptionsIdx * 4 + 3] = Gi().gtaoHistoryWeight;          // [161].w: GTAO's history weight (gtaoBlur)
            for (int c = 0; c < kProbeCascades; c++)
                for (int a = 0; a < 3; a++)
                    f[(kProbeOriginIdx + c) * 4 + a] = static_cast<float>(m_probeOrigin[c][a]);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        // Three tables of 6: trace (depth, colour, -, raw out, -, -), filter (depth, raw, previous GI, new GI out,
        // distance out, previous distance) and upsample (depth, new GI, -, full-size out, distances, -).
        const UINT aoTables = 24 + kGiVoxTable + 1; // (+1: u3 probeMatch) then three tables of 6 for the GTAO passes, the particles' volume, the
                                                // environment maps and GI v2's probes (aoTables + 30)
        while (!m_srvRing.TryAlloc(aoTables + 36, cpu, gpu))
        {
            Submit();
            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
            PollFence();
            m_srvRing.Reclaim();
        }
        const auto at = [&](int i) { return D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + i * g.srvInc}; };
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DepthSrvFormat(depth->format);
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g.dev->CreateShaderResourceView(depth->res, &sd, at(0));
        g.dev->CreateShaderResourceView(m_giColor, nullptr, at(1));
        g.dev->CreateShaderResourceView(m_giHist[prev], nullptr, at(2));
        g.dev->CreateUnorderedAccessView(m_giRaw, nullptr, nullptr, at(3));
        g.dev->CreateUnorderedAccessView(m_giDist[cur], nullptr, nullptr, at(4));
        g.dev->CreateUnorderedAccessView(m_giDist[prev], nullptr, nullptr, at(5));
        g.dev->CreateShaderResourceView(depth->res, &sd, at(6));
        g.dev->CreateShaderResourceView(m_giRaw, nullptr, at(7));
        g.dev->CreateShaderResourceView(m_giHist[prev], nullptr, at(8));
        g.dev->CreateUnorderedAccessView(m_giHist[cur], nullptr, nullptr, at(9));
        g.dev->CreateUnorderedAccessView(m_giDist[cur], nullptr, nullptr, at(10));
        g.dev->CreateUnorderedAccessView(m_giDist[prev], nullptr, nullptr, at(11));
        g.dev->CreateShaderResourceView(depth->res, &sd, at(12));
        g.dev->CreateShaderResourceView(m_giHist[cur], nullptr, at(13));
        g.dev->CreateShaderResourceView(m_giCam ? m_giCam : m_giHist[cur], nullptr, at(14)); // t2: the camera's GI
        g.dev->CreateUnorderedAccessView(m_giFull, nullptr, nullptr, at(15));
        g.dev->CreateUnorderedAccessView(m_giDist[cur], nullptr, nullptr, at(16));
        g.dev->CreateUnorderedAccessView(m_giDist[prev], nullptr, nullptr, at(17));
        // Fourth table: the camera pass (u0 its 1x1 texture; the rest as the trace's).
        g.dev->CreateShaderResourceView(depth->res, &sd, at(18));
        g.dev->CreateShaderResourceView(m_giColor, nullptr, at(19));
        g.dev->CreateShaderResourceView(m_giHist[prev], nullptr, at(20));
        g.dev->CreateUnorderedAccessView(m_giCam ? m_giCam : m_giRaw, nullptr, nullptr, at(21));
        g.dev->CreateUnorderedAccessView(m_giDist[cur], nullptr, nullptr, at(22));
        g.dev->CreateUnorderedAccessView(m_giDist[prev], nullptr, nullptr, at(23));
        for (int l = 0; l < kVoxLevels; l++)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.Texture3D.MipLevels = cones ? kVoxMips : 1;
            g.dev->CreateShaderResourceView(cones ? m_vox[l] : nullptr, &vd, at(24 + l));
            vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            vd.Texture3D.MipLevels = cones ? kVoxMips - 1 : 1;
            g.dev->CreateShaderResourceView(cones ? m_voxDir[l] : nullptr, &vd, at(24 + kVoxLevels + l));
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC bd{};
        bd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        bd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        bd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        bd.Buffer.FirstElement = visUp.cpu ? visUp.offset / 16 : 0;
        bd.Buffer.NumElements = kVisFloat4s;
        g.dev->CreateShaderResourceView(visUp.cpu ? visUp.res : nullptr, &bd, at(24 + 2 * kVoxLevels));
        D3D12_SHADER_RESOURCE_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R8_UNORM;
        rv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        rv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rv.Texture3D.MipLevels = 1;
        g.dev->CreateShaderResourceView(cones ? m_voxRoof : nullptr, &rv, at(24 + 2 * kVoxLevels + 1));
        for (int l = 0; l < kVoxLevels; l++) // t13..t16: the levels' light direction (CRYMT_GI_DIRLIGHT 1)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC ld{};
            ld.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
            ld.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            ld.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            ld.Texture3D.MipLevels = cones ? kVoxMips : 1;
            g.dev->CreateShaderResourceView(cones ? m_voxL1[l] : nullptr, &ld, at(24 + 2 * kVoxLevels + 2 + l));
            ld.Format = DXGI_FORMAT_R11G11B10_FLOAT; // t17..t40: the six directions, level-major (CRYMT_GI_DIRLIGHT 2)
            ld.Texture3D.MipLevels = cones && m_voxSixReady ? kVoxMips : 1;
            for (int f = 0; f < 6; f++)
                g.dev->CreateShaderResourceView(cones && m_voxSixReady ? m_voxSix[l][f] : nullptr, &ld, at(24 + 3 * kVoxLevels + 2 + l * 6 + f));
        }
        {
            // t41, t42: GI v2's atlases written this frame (read by the trace); the probes' table: (depth, last frame's
            // distances, last frame's light, this frame's light out, distances out, -).
            D3D12_SHADER_RESOURCE_VIEW_DESC pd{};
            pd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            pd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            pd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            pd.Texture2D.MipLevels = 1;
            D3D12_SHADER_RESOURCE_VIEW_DESC pdd = pd;
            pdd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            g.dev->CreateShaderResourceView(probeCur, &pd, at(24 + kGiVoxTable - 4));
            g.dev->CreateShaderResourceView(probeDepthCur, &pdd, at(24 + kGiVoxTable - 3));
            // t43: the foliage mask for the GI trace/filter and GTAO blur (null: none)
            const bool foliageOk = m_foliageSrv && m_foliageFrame == m_frame && m_foliageW == m_giFullW && m_foliageH == m_giFullH;
            if (foliageOk)
            {
                m_foliageSrv->Refresh();
                Require(m_foliageSrv->info, kSrvState);
            }
            g.dev->CopyDescriptorsSimple(1, at(24 + kGiVoxTable - 2), foliageOk ? m_foliageSrv->cpu : g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            // t44: the bent vegetation's screen move of this frame's z-prepass (GTAO's history follows it; null: none)
            m_giBendOk = m_bendSrv && m_bendSrv->info && m_bendFrame == m_frame && m_bendW == m_giFullW && m_bendH == m_giFullH;
            if (m_giBendOk)
            {
                m_bendSrv->Refresh();
                Require(m_bendSrv->info, kSrvState);
            }
            g.dev->CopyDescriptorsSimple(1, at(24 + kGiVoxTable - 1), m_giBendOk ? m_bendSrv->cpu : g_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            // u3 after the second table's textures: probeMatch (a null view with probes off)
            D3D12_UNORDERED_ACCESS_VIEW_DESC md{};
            md.Format = DXGI_FORMAT_R32_UINT;
            md.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            md.Buffer.NumElements = 16;
            g.dev->CreateUnorderedAccessView(probesOn ? m_probeMatch : nullptr, nullptr, &md, at(24 + kGiVoxTable));
            const int bp = static_cast<int>(aoTables) + 30;
            g.dev->CreateShaderResourceView(depth->res, &sd, at(bp));
            g.dev->CreateShaderResourceView(probeDepthPrev, &pdd, at(bp + 1));
            g.dev->CreateShaderResourceView(probePrev, &pd, at(bp + 2));
            g.dev->CreateUnorderedAccessView(probeCur ? probeCur : m_giRaw, nullptr, nullptr, at(bp + 3));
            g.dev->CreateUnorderedAccessView(probeDepthCur ? probeDepthCur : m_giRaw, nullptr, nullptr, at(bp + 4));
            g.dev->CreateUnorderedAccessView(m_giDist[prev], nullptr, nullptr, at(bp + 5));
        }
        // GTAO: (depth, foliage mask, -, -, raw out, -), (depth, raw, previous history, current history out, -, -),
        // (depth, current history, -, full-size GI, -, -).
        const int aoCur = m_aoCur ^ 1, aoPrev = m_aoCur;
        {
            const int b0 = static_cast<int>(aoTables);
            for (int i = 0; i < 3; i++)
                g.dev->CreateShaderResourceView(depth->res, &sd, at(b0 + i));
            if (m_foliageSrv && m_foliageFrame == m_frame && m_foliageW == m_giFullW && m_foliageH == m_giFullH)
                g.dev->CreateShaderResourceView(m_foliageSrv->info->res, nullptr, at(b0 + 1));
            else
                NullSrv(at(b0 + 1));
            const auto* mask = m_shadowMaskRtv ? static_cast<const TextureCore*>(m_shadowMaskRtv->info) : nullptr;
            // Without the sun in it this frame (a room: a lamp's red, or no mask at all while a flickering lamp is off) it reads
            // as all in the sun's shadow.
            if (mask && mask->width == m_giFullW && mask->height == m_giFullH)
            {
                constexpr UINT one = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
                const bool sunless = g_giControl.maskSun && m_maskSunFrame != m_frame;
                D3D12_SHADER_RESOURCE_VIEW_DESC md{};
                md.Format = m_shadowMaskRtv->format;
                md.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                md.Shader4ComponentMapping = sunless ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(one, one, one, one) : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                md.Texture2D.MipLevels = 1;
                g.dev->CreateShaderResourceView(m_shadowMaskRtv->info->res, &md, at(b0 + 2));
            }
            else
                NullSrv(at(b0 + 2));
            for (int i = 3; i < 6; i++)
                g.dev->CreateUnorderedAccessView(m_aoRaw, nullptr, nullptr, at(b0 + i));
            const int b1 = b0 + 6;
            g.dev->CreateShaderResourceView(depth->res, &sd, at(b1));
            g.dev->CreateShaderResourceView(m_aoRaw, nullptr, at(b1 + 1));
            g.dev->CreateShaderResourceView(m_aoHist[aoPrev], nullptr, at(b1 + 2));
            for (int i = 3; i < 6; i++)
                g.dev->CreateUnorderedAccessView(m_aoHist[aoCur], nullptr, nullptr, at(b1 + i));
            const int b2 = b0 + 12;
            g.dev->CreateShaderResourceView(depth->res, &sd, at(b2));
            g.dev->CreateShaderResourceView(m_aoHist[aoCur], nullptr, at(b2 + 1));
            if (m_foliageSrv && m_foliageFrame == m_frame && m_foliageW == m_giFullW && m_foliageH == m_giFullH)
                g.dev->CreateShaderResourceView(m_foliageSrv->info->res, nullptr, at(b2 + 2)); // the foliage mask
            else
                NullSrv(at(b2 + 2));
            for (int i = 3; i < 6; i++)
                g.dev->CreateUnorderedAccessView(m_giFull, nullptr, nullptr, at(b2 + i));
            // The particles' occlusion volume: (depth, -, -, atlas out, -, -).
            const int b3 = b0 + 18;
            for (int i = 0; i < 3; i++)
                g.dev->CreateShaderResourceView(depth->res, &sd, at(b3 + i));
            for (int i = 3; i < 6; i++)
                if (m_pvol)
                    g.dev->CreateUnorderedAccessView(m_pvol, nullptr, nullptr, at(b3 + i));
                else
                    g.dev->CreateUnorderedAccessView(m_giFull, nullptr, nullptr, at(b3 + i));
            // The environment maps: (depth, the previous frame's colour, -, atlas out, -, -).
            const int b4 = b0 + 24;
            g.dev->CreateShaderResourceView(depth->res, &sd, at(b4));
            g.dev->CreateShaderResourceView(m_giColor, nullptr, at(b4 + 1));
            const bool env = EnvOn() && EnsureEnvTargets();
            g.dev->CreateShaderResourceView(env ? m_envAtlas[m_envCur ^ 1] : m_giHist[prev], nullptr, at(b4 + 2));
            for (int i = 3; i < 6; i++)
                g.dev->CreateUnorderedAccessView(env ? m_envAtlas[m_envCur] : m_giFull, nullptr, nullptr, at(b4 + i));
        }
        m_giEye[0] = toWorld[12];
        m_giEye[1] = toWorld[13];
        m_giEye[2] = toWorld[14];
        const bool resetBefore = m_giReset;
        const double jump = CameraJump(m_giView, m_giCamPos, m_giPrevView, m_giPrevCamPos);
        if (jump > 10.0)
            m_giReset = true;
        // CRYMT_GILOG=1 (diagnosis 2026-11-21, the editor's game mode: the GI's shading pulsed on the road): one line per GI
        // pass to logs\mt\gi_log.txt: the world frame (as the frame stream's ids), the GI frame, the camera's place and view
        // axis, the jump measure, a history reset (j: the jump, o: another cause) and the time of day.
        if (FILE* giLogFile = GiLogFile())
        {
            fprintf(giLogFile, "f %llu gi %llu flush %u cam %.4f %.4f %.4f view %.5f %.5f %.5f jump %.4f reset %s tod %.4f presents %llu stale %u "
                               "sun %.4f %.4f %.4f %.0f col %.3f %.3f %.3f lamps %u color %p depth %p\n",
                    static_cast<unsigned long long>(::CryMTWorldFrame()), static_cast<unsigned long long>(m_giFrame), ::CryMTTopFlush(),
                    m_giCamPos[0], m_giCamPos[1], m_giCamPos[2], m_giView[2], m_giView[6], m_giView[10], jump,
                    jump > 10.0 ? "j" : resetBefore ? "o" : "-", g_giControl.timeOfDay.load(), static_cast<unsigned long long>(m_frame),
                    m_giBindStale, m_giSun[0], m_giSun[1], m_giSun[2], m_giSun[3], m_giSun[4], m_giSun[5], m_giSun[6], m_giLampCount,
                    static_cast<const void*>(m_giSceneColor), static_cast<const void*>(m_giSceneDepth));
            m_giBindStale = 0;
            if ((m_giFrame & 63) == 0)
                fflush(giLogFile);
        }
        if (m_giReset)
        {
            memcpy(m_giPrevView, m_giView, sizeof(m_giPrevView));
            memcpy(m_giPrevProj, m_giProj, sizeof(m_giPrevProj));
            memcpy(m_giPrevCamPos, m_giCamPos, sizeof(m_giPrevCamPos));
        }
        ReprojDouble(m_giView, m_giCamPos, m_giPrevView, m_giPrevCamPos, m_giPrevProj, reproj);
        const GiSettings& s = Gi();
        const uint32_t frameBits = static_cast<uint32_t>(g_giControl.giTest & 2 ? 5 : m_giFrame & 1023) |
                                   (LeafAo() == 1 ? (1u << 10) : 0u) |
                                   (static_cast<uint32_t>((s.pbrLite ? 1 : 0) + (s.pbrEnv ? 0 : 2) + (s.specShadow ? 4 : 0) + (s.envSun ? 8 : 0) +
                                                          (EnvEngineOn() && m_ldrCubeReady && (!g_giControl.active || g_giControl.envAll) ? 16 : 0)) << 11) |
                                   (static_cast<uint32_t>(4 - std::min(std::max((s.envShape + 12) / 25, 0), 4)) << 16) |
                                   (static_cast<uint32_t>(s.suitEnv & 3) << 19) |
                                   (static_cast<uint32_t>((s.pbrEnergy ? 0 : 1) + (s.pbrSmith ? 0 : 2) + (s.pbrLightFresnel ? 0 : 4)) << 21) |
                                   ((s.truePbr && EnvEngineOn() && m_hdrPrefCubeReady) ? (1u << 24) : 0u) | (s.skinPbr ? (1u << 25) : 0u) |
                                   (MicroShadowOn() ? (1u << 26) : 0u);
        const uint32_t optionBits = (s.fixedNoise ? 1u : 0u) | (s.nearest ? 2u : 0u) | (s.farProbes && s.probes > 0 ? 4u : 0u) |
                                    (s.narrowNormals ? 8u : 0u) | (cones && s.weaponGi && m_giCam && m_giPsoCamera ? 16u : 0u) |
                                    (s.pomOld ? 0u : 32u) | (s.mipOpacity >= 4 ? 64u : 0u) | (s.roofCells ? 128u : 0u) |
                                    (s.thinFix ? 256u : 0u) | (s.replaceSsao ? 512u : 0u) | (s.gtaoHistory ? 1024u : 0u) |
                                    (static_cast<uint32_t>(s.bakedOff & 30) << 10) | (s.gtaoFull ? 32768u : 0u) |
                                    (static_cast<uint32_t>(std::min(31, std::max(0, static_cast<int>(s.terrainAoNear * 0.5f + 0.5f)))) << 16) |
                                    (s.particlesGi ? (1u << 21) : 0u) | (s.gtaoNoFoliage ? (1u << 22) : 0u) |
                                    (s.gtaoFoliageShade ? (1u << 23) : 0u) |
                                    (g_giControl.probeLeak != 0 ? (1u << 24) : 0u) |
                                    (g_giControl.giLeafNorm != 0 ? (1u << 25) : 0u) |
                                    (g_giControl.probeInit != 0 ? (1u << 26) : 0u) |
                                    (g_giControl.probeHiRes0.load() != 0 ? (1u << 27) : 0u) |
                                    (g_giControl.voxCascFix.load() != 0 ? (1u << 28) : 0u) |
                                    (g_giControl.giNormBilat.load() != 0 ? (1u << 29) : 0u);
        float c[kGiConstants] = {static_cast<float>(m_giFullW), static_cast<float>(m_giFullH), static_cast<float>(m_giW), static_cast<float>(m_giH),
                                 1.0f / m_giProj[0], 1.0f / m_giProj[5], m_giProj[10], m_giProj[14],
                                 0.0f, m_bendScale, (m_giBendOk && g_giControl.giBend != 0) ? 1.0f : 0.0f, m_giReset ? 0.0f : s.temporal,
                                 s.maxDistance, 0.0f, s.debug, 0.0f}; // + reproj, motionParams 0
        memcpy(&c[13], &frameBits, sizeof(frameBits));
        memcpy(&c[15], &optionBits, sizeof(optionBits));
        memcpy(c + 16, reproj, sizeof(reproj));
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 4; i++)
                c[36 + j * 4 + i] = toWorld[i * 4 + j];
        const float voxel[8] = {static_cast<float>(m_voxGrid[0][0]), static_cast<float>(m_voxGrid[0][1]), static_cast<float>(m_voxGrid[0][2]),
                                static_cast<float>(kVoxN), s.voxelSize, cones ? s.voxelMix : 0.0f, s.voxelReach, s.voxelStrength};
        memcpy(c + 48, voxel, sizeof(voxel));
        c[56] = s.voxelOcclusion;
        c[57] = s.coneLift;
        c[58] = s.coneStart;
        c[59] = s.nearOcclusion;
        c[60] = s.occFar;
        c[32] = s.gtaoRadius;      // motionParams.x: GTAO radius (m)
        c[33] = s.gtao * GtaoAmount(); // motionParams.y: GTAO strength (0 off)
        c[34] = s.ambientFloor;    // motionParams.z
        c[35] = s.outdoorStrength; // motionParams.w
        c[61] = s.occStrength;

        memcpy(m_giPrevView, m_giView, sizeof(m_giPrevView));
        memcpy(m_giPrevProj, m_giProj, sizeof(m_giPrevProj));
        memcpy(m_giPrevCamPos, m_giCamPos, sizeof(m_giPrevCamPos));
        memcpy(m_giPrevToWorld, toWorld, sizeof(m_giPrevToWorld));
        const UINT groupsX = (m_giW + 7) / 8, groupsY = (m_giH + 7) / 8;
        m_list->SetComputeRootSignature(m_giRoot);
        m_list->SetComputeRoot32BitConstants(0, kGiConstants, c, 0);
        m_list->SetPipelineState(m_giPso);
        m_list->SetComputeRootDescriptorTable(1, gpu);
        m_list->SetComputeRootDescriptorTable(2, {gpu.ptr + 24 * g.srvInc});
        // The slot's last run is long done: its times into the statistics, then this run's stamps.
        if (m_giStamps && m_giStampRun >= kGiStampRuns)
        {
            const uint64_t* t = m_giStamps + (m_giStampRun % kGiStampRuns) * kGiStamps;
            bool ordered = true;
            for (UINT i = 1; i < kGiStamps; i++)
                ordered = ordered && t[i] >= t[i - 1];
            if (ordered && t[kGiStamps - 1] > t[0])
            {
                for (UINT i = 0; i + 1 < kGiStamps; i++)
                    m_stats.giStampTicks[i] += t[i + 1] - t[i];
                m_stats.giStampRuns++;
            }
        }
        GiStamp(0);
        D3D12_RESOURCE_BARRIER distances{};
        distances.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // last frame's distance writes before this frame's reads
        m_list->ResourceBarrier(1, &distances);
        if (probesOn)
        {
            // GI v2: a group a probe slot (128 x 128 = kProbeN's 16384), then the atlas for the trace to read (t41).
            PassName("CryMT GI probes"); // its own GPU time in the census (CRYMT_GPUPASSES)
            m_list->SetPipelineState(m_giPsoProbes);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + (aoTables + 30) * g.srvInc});
            m_list->Dispatch(128, 128, kProbeCascades); // z: the cascade
            PassNameEnd();
            D3D12_RESOURCE_BARRIER toRead[3] = {Transition(probeCur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                                Transition(probeDepthCur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                                {}};
            toRead[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // probeMatch: the ratio set and the sums cleared before the trace
            toRead[2].UAV.pResource = m_probeMatch;
            m_list->ResourceBarrier(3, toRead);
            if (m_giDumpWanted) // crymt_capture: both atlases as they are (<tag>_probes.raw, <tag>_probedist.raw)
            {
                D3D12_RESOURCE_BARRIER toCopy[2] = {Transition(probeCur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                                    Transition(probeDepthCur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE)};
                m_list->ResourceBarrier(2, toCopy);
                RecordDump(probeCur, "probes", 11);
                RecordDump(probeDepthCur, "probedist", 11);
                for (D3D12_RESOURCE_BARRIER& b : toCopy)
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                m_list->ResourceBarrier(2, toCopy);
            }
            m_probeAtlasState[m_probeCur] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            m_probeCur ^= 1;
            if (m_probeWakeFrames > 0)
                m_probeWakeFrames--;
            m_stats.giProbeRuns++;
            m_list->SetPipelineState(m_giPso);
            m_list->SetComputeRootDescriptorTable(1, gpu);
        }
        m_list->Dispatch(groupsX, groupsY, 1);
        const bool weapon = cones && s.weaponGi && m_giCam && m_giPsoCamera;
        if (weapon)
        {
            m_list->SetPipelineState(m_giPsoCamera);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + 18 * g.srvInc});
            m_list->Dispatch(1, 1, 1);
            // Copy texel (7, 0) (eye roof / VisArea) into a 3-frame ring readback buffer (no GPU stall).
            const int rbSlot = m_eyeRoofSlot;
            if (!m_eyeRoofRb[rbSlot])
                m_eyeRoofRb[rbSlot] = CreateBufferResource(D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
            if (m_eyeRoofRb[rbSlot])
            {
                D3D12_RESOURCE_BARRIER toSrc = Transition(m_giCam, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                m_list->ResourceBarrier(1, &toSrc);
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = m_eyeRoofRb[rbSlot];
                dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1, 1, 256};
                src.pResource = m_giCam;
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_BOX box{7, 0, 0, 8, 1, 1};
                m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                D3D12_RESOURCE_BARRIER toUav = Transition(m_giCam, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                m_list->ResourceBarrier(1, &toUav);
                m_eyeRoofReady[rbSlot] = true;
                m_eyeRoofSlot = (rbSlot + 1) % 3;
            }
        }
        GiStamp(1);
        // Environment maps from the grid, every 4th frame: the atlas into the cube's faces and the 2D map.
        if (cones && EnvOn() && m_envPso && m_envAtlas[0] && (m_giFrame & 3) == 0)
        {
            ID3D12Resource* cur = m_envAtlas[m_envCur];
            ID3D12Resource* other = m_envAtlas[m_envCur ^ 1];
            m_list->SetPipelineState(m_envPso);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + (aoTables + 24) * g.srvInc});
            const bool keys = g_giControl.active;
            const float scales[2] = {keys ? g_giControl.envOwnScale.load() : 1.0f, keys ? g_giControl.envAllScale.load() : 1.0f};
            m_list->SetComputeRoot32BitConstants(0, 2, scales, 16);
            m_list->Dispatch(kEnvSize * 13 / 8, kEnvSize / 8, 1);
            m_list->SetComputeRoot32BitConstants(0, 2, c + 16, 16); // the reprojection the later passes read
            D3D12_RESOURCE_BARRIER toCopy = Transition(cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            m_list->ResourceBarrier(1, &toCopy);
            Require(m_envCube->info, D3D12_RESOURCE_STATE_COPY_DEST);
            Require(m_env2D->info, D3D12_RESOURCE_STATE_COPY_DEST);
            Require(m_envCubeAll->info, D3D12_RESOURCE_STATE_COPY_DEST);
            FlushBarriers();
            // Squares 13..18 the materials' cube, 19 their 2D map, 20..25 the cube for every material (each with its
            // strength; 0..12 are the pass's history).
            for (UINT f = 0; f < 13; f++)
            {
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = f < 6 ? m_envCube->info->res : f == 6 ? m_env2D->info->res : m_envCubeAll->info->res;
                dst.Type = src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = f < 6 ? f : f == 6 ? 0 : f - 7; // one mip
                src.pResource = cur;
                const UINT sq = 13 + f;
                const D3D12_BOX box{sq * kEnvSize, 0, 0, (sq + 1) * kEnvSize, kEnvSize, 1};
                NoteCopy("voxel view", dst, 0, 0, 0, src, &box);
                m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            }
            // This run's atlas is read by the next; the previous one is written then.
            D3D12_RESOURCE_BARRIER swap[2] = {Transition(cur, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                              Transition(other, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
            m_list->ResourceBarrier(2, swap);
            m_envCur ^= 1;
            m_envReady = true;
        }
        D3D12_RESOURCE_BARRIER rawRead = Transition(m_giRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        m_list->ResourceBarrier(1, &rawRead);
        m_list->SetPipelineState(m_giPsoFilter);
        m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + 6 * g.srvInc});
        m_list->Dispatch(groupsX, groupsY, 1);
        GiStamp(2);
        if (GiStreamOn())
            RecordGiStream(m_giHist[cur], m_giDist[cur]); // both writable here (UAV), as after it
        if (m_giDumpWanted)
        {
            D3D12_RESOURCE_BARRIER b = Transition(m_giRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            m_list->ResourceBarrier(1, &b);
            RecordDump(m_giRaw, "raw", 2);
            m_barriers.push_back(Transition(m_giRaw, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        }
        else
            m_barriers.push_back(Transition(m_giRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        if (s.upsample && m_giPsoUpsample)
        {
            // The filter's GI and distances, read by the full-size pass.
            D3D12_RESOURCE_BARRIER b[3] = {Transition(m_giHist[cur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState),
                                           Transition(m_giFull, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS), {}};
            b[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            m_list->ResourceBarrier(3, b);
            if (m_giCam)
            {
                D3D12_RESOURCE_BARRIER cam = Transition(m_giCam, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                m_list->ResourceBarrier(1, &cam);
            }
            FlushBarriers(); // the foliage mask (t43) readable
            m_list->SetPipelineState(m_giPsoUpsample);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + 12 * g.srvInc});
            m_list->Dispatch((m_giFullW + 7) / 8, (m_giFullH + 7) / 8, 1);
            if (s.replaceSsao && s.gtao > 0 && m_aoPso && m_aoBlurPso && m_aoApplyPso && m_aoRaw && m_aoHist[0] && m_aoHist[1])
            {
                // GTAO: half-size occlusion; its blur blended with the previous frame's (the history, reprojected);
                // then the factor on the full-size GI just written.
                const UINT aoScale = s.gtaoFull ? 1 : 2;
                const UINT aoW = (m_giFullW + aoScale - 1) / aoScale, aoH = (m_giFullH + aoScale - 1) / aoScale;
                if (m_foliageSrv && m_foliageW == m_giFullW && m_foliageH == m_giFullH)
                    Require(m_foliageSrv->info, kSrvState);
                if (m_shadowMaskRtv && static_cast<const TextureCore*>(m_shadowMaskRtv->info)->width == m_giFullW &&
                    static_cast<const TextureCore*>(m_shadowMaskRtv->info)->height == m_giFullH)
                    Require(m_shadowMaskRtv->info, kSrvState);
                FlushBarriers();
                PassName("CryMT GTAO"); // its own GPU time in the census (CRYMT_GPUPASSES)
                std::vector<D3D12_RESOURCE_BARRIER> pre;
                if (m_aoHistState[aoCur] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    pre.push_back(Transition(m_aoHist[aoCur], m_aoHistState[aoCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                if (m_aoHistState[aoPrev] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                    pre.push_back(Transition(m_aoHist[aoPrev], m_aoHistState[aoPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
                if (!pre.empty())
                    m_list->ResourceBarrier(static_cast<UINT>(pre.size()), pre.data());
                m_aoHistState[aoCur] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                m_aoHistState[aoPrev] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                m_list->SetPipelineState(m_aoPso);
                m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + aoTables * g.srvInc});
                // motionParams.z for this pass: the radius' growth per metre (CRYMT_GI_GTAOFAR)
                const float gtaoFar = GtaoFar() > 0 ? 1.0f / static_cast<float>(GtaoFar()) : 0.0f;
                m_list->SetComputeRoot32BitConstants(0, 1, &gtaoFar, 34);
                // motionParams.w for this pass: 1 grass occludes, + 2 x the far part's strength (percent), + 512 the leaves' mode x 1,
                // + 2048 x the leaves' occlusion (percent), + 2^19 x the leaves' crown radius (x 0.1 GTAO's; 0 GTAO's horizons)
                const uint32_t gtaoBits = (GrassOccludes() ? 1u : 0u) + 2u * static_cast<uint32_t>(std::max(GtaoFarStrength(), 0)) +
                                          512u * static_cast<uint32_t>(std::max(LeafAo(), 0)) + 2048u * static_cast<uint32_t>(std::max(LeafBoost(), 0)) +
                                          524288u * static_cast<uint32_t>(std::max(LeafCrown(), 0));
                m_list->SetComputeRoot32BitConstants(0, 1, &gtaoBits, 35);
                // motionParams.y for this pass: the leaves' factors (percent) in the sun's shadow + 128 x far away; GTAO in full: none
                // GTAO in full on leaves (2): none; GTAO alone (3): none in the shade, the far one kept (a far forest 13 % darker than
                // the SSAO's with none, village 2026-11-26).
                const int mode = LeafAo();
                // + 16384 x the metres from which the far weakenings count (0..127) + 2^21 x the grass's occlusion in quarters (0..4)
                const uint32_t leafBits = static_cast<uint32_t>((mode >= 2 ? 100 : std::max(LeafShade(), 0)) +
                                                                128 * (mode == 2 ? 100 : std::max(LeafFar(), 0)) +
                                                                16384 * std::min(std::max(GtaoFarFrom(), 0), 127) +
                                                                2097152 * std::max((GrassOcclusion() + 12) / 25, 0));
                m_list->SetComputeRoot32BitConstants(0, 1, &leafBits, 33);
                m_list->Dispatch((aoW + 7) / 8, (aoH + 7) / 8, 1);
                m_list->SetComputeRoot32BitConstants(0, 1, &c[33], 33); // the strength again for the passes after
                D3D12_RESOURCE_BARRIER rawToRead = Transition(m_aoRaw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                m_list->ResourceBarrier(1, &rawToRead);
                m_list->SetPipelineState(m_aoBlurPso);
                m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + (aoTables + 6) * g.srvInc});
                // motionParams for the blur: z the bent vegetation's move to this frame (t44), w 1 with it
                const float blurParams[4] = {g_giControl.gtaoRange != 0 ? 1.0f : 0.0f, (g_giControl.gtaoClamp > 0 ? g_giControl.gtaoClamp.load() : 15) * 0.1f, m_bendScale,
                                             m_giBendOk ? 1.0f : 0.0f};
                m_list->SetComputeRoot32BitConstants(0, 4, blurParams, 32); // x: the history by the distances around, y: its clamp
                m_list->Dispatch((aoW + 7) / 8, (aoH + 7) / 8, 1);
                D3D12_RESOURCE_BARRIER apply[2] = {Transition(m_aoHist[aoCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE), {}};
                apply[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                apply[1].UAV.pResource = m_giFull;
                m_list->ResourceBarrier(2, apply);
                m_aoHistState[aoCur] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                m_list->SetComputeRoot32BitConstants(0, 1, &c[33], 33); // the strength again
                m_list->SetPipelineState(m_aoApplyPso);
                m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + (aoTables + 12) * g.srvInc});
                // motionParams.z for this pass: the leaves' factor (< 4) + 4 x floor(the grass's x 100)
                const float leafGi = g_giControl.foliageGi >= 0 ? g_giControl.foliageGi / 100.0f : s.foliageGi;
                const float leafBounce = g_giControl.foliageBounce >= 0 ? g_giControl.foliageBounce / 100.0f : s.foliageBounce;
                const float foliageGi = std::min(leafGi, 3.99f) + 4.0f * std::floor(std::min(std::max(s.grassGi, 0.0f), 10.0f) * 100.0f + 0.5f) +
                                        4096.0f * std::floor(std::min(std::max(leafBounce, 0.0f), 3.0f) * 100.0f + 0.5f);
                const float scatter = std::min(std::max(g_giControl.foliageScatter >= 0 ? g_giControl.foliageScatter / 100.0f : s.foliageScatter, 0.0f), 0.95f);
                m_list->SetComputeRoot32BitConstants(0, 1, &scatter, 32);
                m_list->SetComputeRoot32BitConstants(0, 1, &foliageGi, 34);
                const float leafMode = static_cast<float>(LeafAo());
                m_list->SetComputeRoot32BitConstants(0, 1, &leafMode, 35); // motionParams.w: the leaves' AO mode
                m_list->Dispatch((m_giFullW + 7) / 8, (m_giFullH + 7) / 8, 1);
                PassNameEnd();
                m_barriers.push_back(Transition(m_aoRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                m_aoCur = aoCur;
                StreamAo(m_aoHist[aoCur], aoW, aoH);
            }
            StreamAo(m_giFull, m_giFullW, m_giFullH, 1); // CRYMT_CAPTURE_STREAM_GI (tests)
            // Write dynamic rain & flora flags control texel (1, 0) into m_giFull (while still in UAV state).
            {
                const float rainFlags = static_cast<float>((RainPuddlesOn() ? 1 : 0) | (FloraVarOn() ? 2 : 0) | (FloraWetOn() ? 4 : 0) | ((MicroShadowMode() & 3) << 3));
                const float rainPhase8 = static_cast<float>(std::fmod(m_rainTimeSec, 8.0) / 8.0);
                const float rainVals[4] = {m_rainWet, rainPhase8, rainFlags, 1.0f};
                D3D12_CPU_DESCRIPTOR_HANDLE rcpu{};
                D3D12_GPU_DESCRIPTOR_HANDLE rgpu{};
                if (m_srvRing.TryAlloc(1, rcpu, rgpu))
                {
                    const D3D12_CPU_DESCRIPTOR_HANDLE cpuUav = g_srvCpu.Alloc();
                    g.dev->CreateUnorderedAccessView(m_giFull, nullptr, nullptr, cpuUav);
                    g.dev->CreateUnorderedAccessView(m_giFull, nullptr, nullptr, rcpu);
                    const D3D12_RECT rect1{1, 0, 2, 1};
                    D3D12_RESOURCE_BARRIER uavB{};
                    uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavB.UAV.pResource = m_giFull;
                    m_list->ResourceBarrier(1, &uavB);
                    m_list->ClearUnorderedAccessViewFloat(rgpu, cpuUav, m_giFull, rainVals, 1, &rect1);
                    g_srvCpu.Free(cpuUav);
                    memcpy(m_giRainCtrlLast, rainVals, sizeof(rainVals));
                }
            }
            if (m_giDumpWanted)
            {
                if (m_shadowMaskRtv)
                {
                    Require(m_shadowMaskRtv->info, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    FlushBarriers();
                    RecordDump(m_shadowMaskRtv->info->res, "shadowmask", 5);
                }
                D3D12_RESOURCE_BARRIER b = Transition(m_giFull, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                m_list->ResourceBarrier(1, &b);
                RecordDump(m_giFull, "gi", 1);
                m_barriers.push_back(Transition(m_giFull, D3D12_RESOURCE_STATE_COPY_SOURCE, kSrvState));
                // This frame's distances at the GI's size (<tag>_dist.r32): the GI by distance (tools\prof\gi_by_distance.py).
                b = Transition(m_giDist[cur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                m_list->ResourceBarrier(1, &b);
                RecordDump(m_giDist[cur], "dist", 10);
                b = Transition(m_giDist[cur], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                m_list->ResourceBarrier(1, &b);
            }
            else
                m_barriers.push_back(Transition(m_giFull, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
            m_giDumpWanted = false;
            if (m_giCam)
                m_barriers.push_back(Transition(m_giCam, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            m_giCpu = m_giFullSrv;
        }
        else
        {
            m_barriers.push_back(Transition(m_giHist[cur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
            m_giCpu = m_giHistSrv[cur];
        }
        m_giHistState[cur] = kSrvState;
        m_giCur = cur;
        m_giFullZeroed = false;
        m_giCtrlFrame = m_frame;
        m_giCtrlTruePbr = (m_giCpu.ptr == m_giFullSrv.ptr) && s.truePbr && EnvEngineOn() && m_hdrPrefCubeReady;
        m_giCtrlLast[0] = -1.0f;
        GiStamp(3);
        if (cones && (s.particlesGi || s.vfog) && m_pvol && m_pvolPso)
        {
            // The particles' occlusion volume around the camera, from the grid (its parameters in reproj's rows); also
            // for the GI in the fog (RunVfog), with the particles' own GI off.
            FlushBarriers();
            float pc[kGiConstants];
            memcpy(pc, c, sizeof(pc));
            pc[16] = s.particleCell;
            pc[17] = static_cast<float>(kPvolX);
            pc[18] = static_cast<float>(kPvolY);
            pc[19] = static_cast<float>(kPvolZ);
            pc[20] = static_cast<float>(kPvolTiles);
            pc[21] = s.particleFineCell;
            pc[22] = static_cast<float>(m_giFrame & 1); // the fine volume one frame, the coarse the next
            pc[24] = m_giSun[0];
            pc[25] = m_giSun[1];
            pc[26] = m_giSun[2];
            pc[27] = m_giSun[3] > 0 ? 1.0f : 0.0f; // towards the sun, found
            pc[28] = s.particleOutdoor;
            pc[29] = s.particleMax;
            pc[30] = s.particleTint;
            D3D12_RESOURCE_BARRIER b = Transition(m_pvol, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_list->ResourceBarrier(1, &b);
            m_list->SetComputeRoot32BitConstants(0, kGiConstants, pc, 0);
            m_list->SetPipelineState(m_pvolPso);
            m_list->SetComputeRootDescriptorTable(1, {gpu.ptr + (aoTables + 18) * g.srvInc});
            m_list->Dispatch((kPvolX * kPvolTiles + 7) / 8, (kPvolY * ((kPvolZ + kPvolTiles - 1) / kPvolTiles) + 7) / 8, 1);
            m_barriers.push_back(Transition(m_pvol, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
            m_pvolBuilt = true;
            m_pvolFrame = m_frame;
        }
        if (cones)
            for (int l = 0; l < kVoxLevels; l++)
            {
                m_barriers.push_back(Transition(m_voxDir[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                if (!s.voxels)
                {
                    m_barriers.push_back(Transition(m_vox[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                    m_barriers.push_back(Transition(m_voxL1[l], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                    for (int f = 0; f < 6 && m_voxSixReady; f++)
                        m_barriers.push_back(Transition(m_voxSix[l][f], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                }
            }
        if (cones)
            m_barriers.push_back(Transition(m_voxRoof, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        if (s.voxels)
        {
            PassName("CryMT GI voxels");
            RunVoxelUpdate(depth, sd, toWorld, reproj, cones, probeCur, probeDepthCur);
            PassNameEnd();
        }
        else
            GiStamp(4);
        // Where the ocean comes in the z-prepass (decides how the voxels' depth can leave it out), now and then.
        if (m_firstWaterZ > 0 && (m_giFrame % 600) == 0)
            Log("z-prepass at frame %llu: %d draws recorded, the ocean's first is #%d", static_cast<unsigned long long>(m_giFrame), m_zDraws, m_firstWaterZ);
        // CRYMT_ZDRAWLOG=1: the z-prepass draws of every frame (logs\mt\crymt_zdraws.txt at the stats): objects culled wrongly
        // for one frame (the coverage buffer's race) show as a one-frame dip on a still camera.
        static const bool zlog = [] {
            wchar_t v[4] = {};
            return GetEnvironmentVariableW(L"CRYMT_ZDRAWLOG", v, 4) && v[0] == L'1';
        }();
        if (zlog && g_zDrawLog.size() < 200000)
            g_zDrawLog.push_back({static_cast<uint32_t>(::CryMTWorldFrame()), static_cast<uint32_t>(m_zDraws)});
        m_zDraws = 0;
        m_firstWaterZ = -1;
        GiStamp(5);
        if (m_giStamps)
        {
            const UINT first = static_cast<UINT>(m_giStampRun % kGiStampRuns) * kGiStamps;
            m_list->ResolveQueryData(m_giStampHeap, D3D12_QUERY_TYPE_TIMESTAMP, first, kGiStamps, m_giStampReadback, first * sizeof(uint64_t));
            m_giStampRun++;
        }
        m_giReset = false;
        m_stats.giPasses++;
        RestoreListState();
    }

    void RunGiControlOnly()
    {
        if (m_giSrv || !m_rtv[0] || !m_rtv[0]->info || m_rtv[0]->info->buffer)
            return;
        ID3D12Resource* tex = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE srv{};
        if (m_giFull && m_giFullSrv.ptr)
        {
            tex = m_giFull;
            srv = m_giFullSrv;
        }
        else
        {
            const auto* rt = static_cast<const TextureCore*>(m_rtv[0]->info);
            if (!SceneColourLike(m_rtv[0]->info) || rt->width < 64 || rt->height < 64)
                return;
            if (!m_giCtrl || m_giCtrlW != rt->width || m_giCtrlH != rt->height)
            {
                DeferRelease(m_giCtrl);
                m_giCtrl = nullptr;
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d.Width = rt->width;
                d.Height = rt->height;
                d.DepthOrArraySize = 1;
                d.MipLevels = 1;
                d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                d.SampleDesc.Count = 1;
                d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSrvState, nullptr,
                                                          __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_giCtrl))))
                {
                    m_giCtrl = nullptr;
                    m_giCtrlW = m_giCtrlH = 0;
                    return;
                }
                if (!m_giCtrlSrv.ptr)
                    m_giCtrlSrv = g_srvCpu.Alloc();
                g.dev->CreateShaderResourceView(m_giCtrl, nullptr, m_giCtrlSrv);
                g_srvCpuEpoch.fetch_add(1, std::memory_order_relaxed);
                m_giCtrlW = rt->width;
                m_giCtrlH = rt->height;
                m_giFullZeroed = false;
                m_giCtrlLast[0] = -1.0f;
            }
            tex = m_giCtrl;
            srv = m_giCtrlSrv;
        }

        const GiSettings& s = Gi();
        const bool truePbrOn = s.truePbr && EnvEngineOn() && m_hdrPrefCubeReady;
        const uint32_t envShapeBits = static_cast<uint32_t>(4 - std::min(std::max((s.envShape + 12) / 25, 0), 4));
        const uint32_t suitBits = static_cast<uint32_t>(s.suitEnv & 3);
        const uint32_t pbrLow = static_cast<uint32_t>((s.pbrLite ? 1 : 0) + (s.pbrEnv ? 0 : 2) + (s.specShadow ? 4 : 0) + (s.envSun ? 8 : 0) +
                                                      (EnvEngineOn() && m_ldrCubeReady && (!g_giControl.active || g_giControl.envAll) ? 16 : 0));
        const uint32_t pbrMid = static_cast<uint32_t>((s.pbrEnergy ? 0 : 1) + (s.pbrSmith ? 0 : 2) + (s.pbrLightFresnel ? 0 : 4));
        const uint32_t pbrHi = (truePbrOn ? 1u : 0u) | (s.skinPbr ? 2u : 0u) | (MicroShadowOn() ? 4u : 0u);
        const uint32_t pbrFlags = pbrLow | (pbrMid << 5) | (pbrHi << 8);
        const float ctrlVals[4] = {
            static_cast<float>(envShapeBits) * 0.25f + 2.0f * static_cast<float>(suitBits),
            (s.pomOld ? 0.0f : 1.0f) + 2.0f * (LeafAo() == 1 ? 1.0f : 0.0f),
            static_cast<float>(pbrFlags),
            0.0f
        };

        const float rainFlags = static_cast<float>((RainPuddlesOn() ? 1 : 0) | (FloraVarOn() ? 2 : 0) | (FloraWetOn() ? 4 : 0) | ((MicroShadowMode() & 3) << 3));
        const float rainPhase8 = m_rainWet > 0.005f ? static_cast<float>(std::fmod(m_rainTimeSec, 8.0) / 8.0) : 0.0f;
        const float rainVals[4] = {m_rainWet, rainPhase8, rainFlags, 1.0f};
        const bool needRainCtrl = !m_giFullZeroed || memcmp(rainVals, m_giRainCtrlLast, sizeof(rainVals)) != 0;
        if (!m_giFullZeroed || memcmp(ctrlVals, m_giCtrlLast, sizeof(ctrlVals)) != 0 || needRainCtrl)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rcpu{};
            D3D12_GPU_DESCRIPTOR_HANDLE rgpu{};
            if (!m_srvRing.TryAlloc(1, rcpu, rgpu))
            {
                PollFence();
                m_srvRing.Reclaim();
                while (!m_srvRing.TryAlloc(1, rcpu, rgpu))
                {
                    Submit();
                    WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                    PollFence();
                    m_srvRing.Reclaim();
                }
            }
            m_barriers.push_back(Transition(tex, kSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            FlushBarriers();
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_srvCpu.Alloc();
            g.dev->CreateUnorderedAccessView(tex, nullptr, nullptr, cpu);
            g.dev->CreateUnorderedAccessView(tex, nullptr, nullptr, rcpu);
            if (!m_giFullZeroed)
            {
                const FLOAT zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                m_list->ClearUnorderedAccessViewFloat(rgpu, cpu, tex, zero, 0, nullptr);
                D3D12_RESOURCE_BARRIER uav{};
                uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav.UAV.pResource = tex;
                m_list->ResourceBarrier(1, &uav);
                m_giFullZeroed = true;
            }
            const D3D12_RECT rect0{0, 0, 1, 1};
            m_list->ClearUnorderedAccessViewFloat(rgpu, cpu, tex, ctrlVals, 1, &rect0);
            const D3D12_RECT rect1{1, 0, 2, 1};
            m_list->ClearUnorderedAccessViewFloat(rgpu, cpu, tex, rainVals, 1, &rect1);
            g_srvCpu.Free(cpu);
            m_barriers.push_back(Transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrvState));
            FlushBarriers();
            memcpy(m_giCtrlLast, ctrlVals, sizeof(ctrlVals));
            memcpy(m_giRainCtrlLast, rainVals, sizeof(rainVals));
            m_stats.giCtrlUpdates++;
        }

        m_giCpu = srv;
        m_giCtrlFrame = m_frame;
        m_giCtrlTruePbr = truePbrOn;
    }
