// CryMT D3D12 back end: Device: init, command lists, submission, pipelines, applying the state.
// Included in D3D12Backend.cpp, where this text stood.
// What a resource's GetDevice gives: the device the engine holds (D3DLayer's wrapper), not this back end. D3DX10 takes the
// device from a texture: the save thumbnail's resize (CryRenderD3D10+0xdbfda, on main in a sync) called this back end's
// CopySubresourceRegion directly while the stream thread recorded into the same command list - the driver crashed
// (nvwgf2umx+0x6dbaf5, 2026-11-12 15:51 and 19:24) or the GPU hung (driver resets at saves). Through the wrapper the
// calls are recorded into the command stream in order, as the engine's own calls in the same function are.
ID3D10Device* DeviceInterface()
{
    if (ID3D10Device* pub = ::D3DLayerPublicDevice())
    {
        pub->AddRef();
        return pub;
    }
    g_device->AddRef();
    return g_device;
}

void SubmitMain()
{
    g_device->Submit();
}

void PollDone()
{
    std::lock_guard<std::recursive_mutex> guard(g.lock);
    Retire();
}

bool Device::Init()
{
    m_frameRing.Init(64u << 20);
    m_srvRing.Init(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1000000);
    m_samplerHeap.Init(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048);
    m_samplerHeap.size = 2048 - kTableSamplers; // a table's 16-entry root range stays inside the heap
    m_zeroCb = CreateBufferResource(D3D12_HEAP_TYPE_UPLOAD, 65536, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!m_frameRing.res || !m_srvRing.heap || !m_samplerHeap.heap || !m_zeroCb)
        return false;
    memset(MapWhole(m_zeroCb), 0, 65536);
    m_nullRtv = g_rtvCpu.Alloc();
    D3D12_RENDER_TARGET_VIEW_DESC nullRtv{};
    nullRtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nullRtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g.dev->CreateRenderTargetView(nullptr, &nullRtv, m_nullRtv);
    m_barriers.reserve(64);
    D3D12_QUERY_HEAP_DESC stamps{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * kListStamps, 0};
    g.dev->CreateQueryHeap(&stamps, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&m_listStampHeap));
    m_listStampReadback = CreateBufferResource(D3D12_HEAP_TYPE_READBACK, 2 * kListStamps * sizeof(uint64_t), D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_QUERY_HEAP_DESC giStamps{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kGiStamps * kGiStampRuns, 0};
    g.dev->CreateQueryHeap(&giStamps, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&m_giStampHeap));
    m_giStampReadback = CreateBufferResource(D3D12_HEAP_TYPE_READBACK, kGiStamps * kGiStampRuns * sizeof(uint64_t), D3D12_RESOURCE_STATE_COPY_DEST);
    if (m_giStampHeap && m_giStampReadback)
    {
        void* p = nullptr;
        m_giStampReadback->Map(0, nullptr, &p);
        m_giStamps = static_cast<const uint64_t*>(p);
    }
    if (m_listStampHeap && m_listStampReadback)
    {
        void* p = nullptr;
        m_listStampReadback->Map(0, nullptr, &p);
        m_listStamps = static_cast<const uint64_t*>(p);
    }
    if (m_passNamesOn && GetEnvironmentVariableW(L"CRYMT_GPUPASSES", nullptr, 0))
    {
        D3D12_QUERY_HEAP_DESC passStamps{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kPassStamps * kPassRing, 0};
        g.dev->CreateQueryHeap(&passStamps, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&m_passStampHeap));
        m_passStampReadback = CreateBufferResource(D3D12_HEAP_TYPE_READBACK, kPassStamps * kPassRing * sizeof(uint64_t), D3D12_RESOURCE_STATE_COPY_DEST);
        if (m_passStampHeap && m_passStampReadback)
        {
            void* p = nullptr;
            m_passStampReadback->Map(0, nullptr, &p);
            m_passStampCpu = static_cast<const uint64_t*>(p);
            m_passStampsOn = m_passStampCpu != nullptr;
        }
        Log("GPU time per pass: %s", m_passStampsOn ? "on" : "failed");
    }
    m_alloc = m_allocs.Get();
    if (FAILED(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                        reinterpret_cast<void**>(&m_list))))
        return false;
    m_list->Close();
    m_allocs.Put(m_alloc, 0);
    BeginList();
    // CRYMT_GITEST: a magenta 1x1 GI texture with full weight in place of the placeholder, to check the path into the
    // shaders' ambient term.
    if (GetEnvironmentVariableW(L"CRYMT_GITEST", nullptr, 0))
    {
        static const uint16_t kMagenta[4] = {0x4400, 0, 0x4400, 0x3C00}; // half floats 4, 0, 4, 1: HDR magenta over the sun
        D3D10_TEXTURE2D_DESC td{};
        td.Width = td.Height = 1;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D10_USAGE_DEFAULT;
        td.BindFlags = D3D10_BIND_SHADER_RESOURCE;
        const D3D10_SUBRESOURCE_DATA data{kMagenta, 8, 8};
        ID3D10Texture2D* tex = nullptr;
        ID3D10ShaderResourceView* srv = nullptr;
        if (SUCCEEDED(CreateTexture2D(&td, &data, &tex)) && SUCCEEDED(CreateShaderResourceView(tex, nullptr, &srv)))
        {
            m_giSrv = static_cast<Srv12*>(srv);
            m_giCpu = m_giSrv->cpu;
        }
        Log("GI test texture: %s", m_giSrv ? "ready" : "failed");
    }
    return true;
}

void Device::BeginList()
{
    if (g.deviceLost.load(std::memory_order_acquire))
        return;
    m_alloc = m_allocs.Get();
    const HRESULT resetHr = m_list->Reset(m_alloc, nullptr);
    if (FAILED(resetHr))
    {
        g.deviceLost.store(true, std::memory_order_release);
        if (!m_removedLogged)
        {
            Log("BeginList: command list Reset failed %08lx (device removed %08lx)", static_cast<unsigned long>(resetHr),
                static_cast<unsigned long>(g.dev->GetDeviceRemovedReason()));
            m_removedLogged = true;
            LogDred();
        }
        return;
    }
    RestoreListState();
    for (const std::wstring& name : m_passNames)
        m_list->BeginEvent(0, name.c_str(), static_cast<UINT>((name.size() + 1) * sizeof(wchar_t)));
    m_drawsSinceSubmit = 0;
    if (m_listStamps)
        m_list->EndQuery(m_listStampHeap, D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(g_mainSerial % kListStamps) * 2);
    PassStamp(PassLabel());
}

// Everything the list needs set again: after a reset, or after Streamline recorded into it.
void Device::RestoreListState()
{
    ID3D12DescriptorHeap* heaps[] = {m_srvRing.heap, m_samplerHeap.heap};
    m_list->SetDescriptorHeaps(2, heaps);
    m_list->SetGraphicsRootSignature(g.root);
    m_psoDirty = true;
    m_psoApplied = nullptr;
    m_topologyDirty = m_omDirty = m_viewportDirty = m_scissorDirty = m_blendFactorDirty = m_stencilRefDirty = true;
    m_opticOmApplied = m_opticDepthApplied = 0;
    m_optic1pLitApplied = false;
    memset(m_vbApplied, 0, sizeof(m_vbApplied));
    m_vbAppliedEnd = 0;
    m_ibApplied = {};
    for (StageState& st : m_stage)
    {
        memset(st.cbApplied, 0, sizeof(st.cbApplied));
        st.srvDirty = st.samplerDirty = true;
        st.envAllBound = st.envSub0Bound = st.truePbrHdrBound = false;
        st.waterFluidState = 0;
        st.srvApplied = st.samplerApplied = 0;
        st.srvTable = {};
        st.srvTableValid = false;
    }
}

void Device::PassName(const char* text)
{
    if (g.deviceLost.load(std::memory_order_acquire))
        return;
    // CryMT.cpp before the frame's first Scaleform draw (the HUD): SMAA 1x on the scene's frame now (no debugger mark).
    if (!strcmp(text, "CryMT HUD"))
    {
        m_hudMarkFrame = m_frame; // a frame with the HUD (the editor: game mode), for CRYMT_CAPTURE_STREAM_HUD
        RunSmaa(m_sceneBackbuffer, true);
        return;
    }
    // CryMT.cpp EnvBoxUpdate every flush, before the scene: the box projection's data against this frame's camera, written
    // at once into the materials' cubes' last levels' alpha (RunCubeBoxData; again after each encode).
    if (!strncmp(text, "CryMT env box ", 14))
    {
        EnvPoolPacket pkt{};
        m_stats.envBoxMarks++;
        const uint32_t seq = static_cast<uint32_t>(strtoul(text + 14, nullptr, 10));
        const char* eMark = strstr(text + 14, " e");
        const uint32_t epoch = eMark ? static_cast<uint32_t>(strtoul(eMark + 2, nullptr, 10)) : m_envPoolEpoch;
        if (CryMTEnvBox(seq, &pkt))
        {
            if (epoch != 0 && epoch != m_envPoolEpoch)
            {
                m_envPoolEpoch = epoch;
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
                m_activeFwdSlot = 0;
            }
            m_envPoolPkt = pkt;
            const int wantSlot = (pkt.activeFwdSlot >= 0 && pkt.activeFwdSlot < kEnvPoolSlots) ? pkt.activeFwdSlot : 0;
            if (wantSlot != m_activeFwdSlot && m_poolSlotReady[wantSlot])
                SyncActiveForwardCube(wantSlot);
            if (EnvEngineOn())
                RunCubeBoxData();
        }
        else
            m_stats.envBoxLost++;
        return;
    }
    // CryMT.cpp GpuBatchList around the top scene's glow lists.
    if (!strcmp(text, "CryMT glow") || !strcmp(text, "CryMT glow end"))
    {
        m_glowList = !text[10];
        if (m_glowList)
            PostLogStart();
        return;
    }
    // CryMT.cpp EnvCubeUpdate marks the engine's cube render in stream order (with or without pass names).
    // "CryMT engine cube q<seq>[ fresh] f<face>" (or legacy), "... end" (the HDR copy takes it).
    const char* cubeRest = strncmp(text, "CryMT engine cube", 17) == 0 ? text + 17 : nullptr;
    const bool cubeIsEnd = cubeRest && !strcmp(cubeRest, " end");
    uint32_t cubeDrawSeq = 0;
    const char* cubeAfterQ = cubeRest;
    if (cubeRest && !cubeIsEnd && cubeRest[0] == ' ' && cubeRest[1] == 'q' && cubeRest[2] >= '0' && cubeRest[2] <= '9')
    {
        char* afterQ = nullptr;
        cubeDrawSeq = static_cast<uint32_t>(strtoul(cubeRest + 2, &afterQ, 10));
        cubeAfterQ = afterQ;
    }
    const char* cubeF = (cubeAfterQ && !cubeIsEnd) ? strrchr(cubeAfterQ, 'f') : nullptr;
    const int cubeFace = cubeF && cubeF > cubeAfterQ && cubeF[-1] == ' ' && cubeF[1] >= '0' && cubeF[1] <= '5' && !cubeF[2] ? cubeF[1] - '0' : -1;
    const size_t cubeBase = (cubeAfterQ && !cubeIsEnd) ? (cubeFace >= 0 ? static_cast<size_t>(cubeF - 1 - cubeAfterQ) : strlen(cubeAfterQ)) : 0;
    const bool cubeFreshMark = cubeAfterQ && !cubeIsEnd && cubeBase == 6 && !strncmp(cubeAfterQ, " fresh", 6);
    if (cubeRest && (cubeIsEnd || cubeBase == 0 || cubeFreshMark))
    {
        const bool end = cubeIsEnd;
        if (!end)
        {
            m_engineCubeFresh = cubeFreshMark;
            m_engineCubeLastFace = -1;
            m_engineCubeFace = cubeFace;
            m_engineCubeDrawRes = nullptr;
            (void)EngineCube();
            m_cubeDrawInfo = {};
            if (cubeDrawSeq > 0)
                CryMTEnvCubeDrawInfo(cubeDrawSeq, &m_cubeDrawInfo);
        }
        m_engineCubePass = !end;
        m_psoDirty = true; // its culling (EngineCubeCull)
        m_stage[kPS].srvDirty = true; // ... and the screen's GI left out of it (EngineCubeOwnLight)
        // The cube's slice the render ended in, for the face number its start mark gave: the culling per face goes by the
        // slice (EngineCubeSlice).
        if (end && m_engineCubeFace >= 0 && m_engineCubeLastFace >= 0)
        {
            if (g_cubeSliceOfMark[m_engineCubeFace] != m_engineCubeLastFace)
                g_cubeSliceLearned++;
            g_cubeSliceOfMark[m_engineCubeFace] = m_engineCubeLastFace;
        }
        if (end && m_engineCubeLastFace >= 0 && (EngineCubeOn() || EnvEngineOn()))
        {
            const int drawSlot = (m_cubeDrawInfo.slot >= 0 && m_cubeDrawInfo.slot < kEnvPoolSlots) ? m_cubeDrawInfo.slot : 0;
            PassName("CryMT cube HDR");
            RunCubeUpdate(m_engineCubeLastFace, m_engineCubeFresh, drawSlot);
            PassNameEnd();
        }
        // The face's solid draws into the GI's geometry levels now, while their buffers hold what the face drew.
        if (end && !m_cubeDraws.empty())
        {
            RunVoxelGeometry(m_cubeToWorld, 1, true);
            RestoreListState();
        }
        // The surfaces the face shows (its depth and colour) into the levels, outside the camera's view.
        if (!end)
        {
            m_cubeFaceNoted = false;
            RunCubeGi();
        }
        else if (m_cubeFaceNoted)
        {
            PassName("CryMT GI cube inject");
            RunCubeInject();
            PassNameEnd();
            RestoreListState();
        }
        return;
    }
    if (!m_passNamesOn)
        return;
    std::wstring name(text, text + strlen(text)); // ASCII
    m_list->BeginEvent(0, name.c_str(), static_cast<UINT>((name.size() + 1) * sizeof(wchar_t)));
    m_passNames.push_back(std::move(name));
    PassStamp(PassLabel());
}

void Device::PassNameEnd()
{
    if (g.deviceLost.load(std::memory_order_acquire))
        return;
    if (!m_passNamesOn || m_passNames.empty())
        return;
    m_passLastEnded = std::string(m_passNames.back().begin(), m_passNames.back().end());
    m_passNames.pop_back();
    m_list->EndEvent();
    PassStamp(PassLabel());
}

void Device::Submit()
{
    std::lock_guard<std::recursive_mutex> guard(g.lock);
    if (g.deviceLost.load(std::memory_order_acquire))
    {
        m_barriers.clear();
        return;
    }
    SplitQueries(true);
    FlushBarriers();
    if (m_listStamps)
    {
        const UINT first = static_cast<UINT>(g_mainSerial % kListStamps) * 2;
        m_list->EndQuery(m_listStampHeap, D3D12_QUERY_TYPE_TIMESTAMP, first + 1);
        m_list->ResolveQueryData(m_listStampHeap, D3D12_QUERY_TYPE_TIMESTAMP, first, 2, m_listStampReadback, first * sizeof(uint64_t));
    }
    PassStampsSubmit();
    for (size_t i = 0; i < m_passNames.size(); i++)
        m_list->EndEvent();
    const HRESULT closed = m_list->Close();
    if (FAILED(closed))
        LogLimited("close", "main list Close failed %08lx", static_cast<unsigned long>(closed));
    ExecuteUploads();
    ID3D12CommandList* lists[] = {m_list};
    g.queue->ExecuteCommandLists(1, lists);
    const uint64_t fence = SignalQueue();
    if (!m_removedLogged && g.dev->GetDeviceRemovedReason() != S_OK)
    {
        Log("device removed: %08lx (after main list %llu)", static_cast<unsigned long>(g.dev->GetDeviceRemovedReason()),
            static_cast<unsigned long long>(g_mainSerial));
        m_removedLogged = true;
        g.deviceLost.store(true, std::memory_order_release);
        LogDred();
    }
    g_inFlight.push_back({g_mainSerial, fence});
    for (ReplayHold& h : g_replayHolds)
        if (h.from == g_mainSerial)
            h.fence = fence;
    m_allocs.Put(m_alloc, fence);
    m_frameRing.Mark(fence);
    m_srvRing.Mark(fence);
    g_mainSerial++;
    if (++m_srvCacheSerial == 0)
    {
        memset(m_srvCacheTags, 0, sizeof(m_srvCacheTags));
        m_srvCacheSerial = 1;
    }
    Retire();
    if (m_listStamps)
    {
        const uint64_t done = g_doneSerial.load(std::memory_order_acquire);
        if (done > m_stampedSerial + kListStamps)
            m_stampedSerial = done - kListStamps; // overwritten before being read
        for (; m_stampedSerial < done; m_stampedSerial++)
        {
            const uint64_t* s = m_listStamps + ((m_stampedSerial + 1) % kListStamps) * 2;
            if (s[1] > s[0])
            {
                m_stats.gpuTicks += s[1] - s[0];
                m_stats.gpuLists++;
            }
        }
    }
    PassStampsRead();
    RunDeferred();
    m_frameRing.Reclaim();
    m_srvRing.Reclaim();
    g_initRing.Reclaim();
    if (!g.deviceLost.load(std::memory_order_acquire))
    {
        BeginList();
        PoisonBlocks();
        SplitQueries(false);
    }
    m_stats.submissions++;
    DrainDebugMessages();
}

void Device::WaitIdle()
{
    DropVoxDraws(); // what their hold keeps must go too (swap chain buffers before a resize)
    if (g.deviceLost.load(std::memory_order_acquire))
    {
        std::lock_guard<std::recursive_mutex> guard(g.lock);
        if (g_streamBindActive)
            SweepStreamHeld(false);
        Retire();
        RunDeferred();
        return;
    }
    Submit();
    WaitFence(g.signaled);
    std::lock_guard<std::recursive_mutex> guard(g.lock);
    if (g_streamBindActive)
        SweepStreamHeld(false);
    Retire();
    RunDeferred();
}

void Device::ClearState()
{
    for (StageState& st : m_stage)
    {
        for (auto& cb : st.cb)
            Bind(cb, static_cast<Buffer12*>(nullptr));
        for (UINT i = 0; i < st.srvEnd; i++)
            Bind(st.srv[i], static_cast<Srv12*>(nullptr));
        st.srvBoundMask = 0;
        for (auto& smp : st.sampler)
            Bind(smp, static_cast<Sampler12*>(nullptr));
        st.srvDirty = st.samplerDirty = true;
        st.srvTableValid = false;
    }
    Bind(m_vs, static_cast<VS12*>(nullptr));
    Bind(m_gs, static_cast<GS12*>(nullptr));
    Bind(m_ps, static_cast<PS12*>(nullptr));
    Bind(m_layout, static_cast<Layout12*>(nullptr));
    for (VertexBinding& vb : m_vb)
        Bind(vb.buffer, static_cast<Buffer12*>(nullptr));
    Bind(m_ib, static_cast<Buffer12*>(nullptr));
    OMSetRenderTargets(0, nullptr, nullptr);
    Bind(m_blend, static_cast<Blend12*>(nullptr));
    Bind(m_depth, static_cast<Depth12*>(nullptr));
    Bind(m_raster, static_cast<Raster12*>(nullptr));
    m_topology = D3D10_PRIMITIVE_TOPOLOGY_UNDEFINED;
    m_sampleMask = 0xFFFFFFFF;
    for (float& f : m_blendFactor)
        f = 1.0f;
    m_stencilRef = 0;
    m_numViewports = m_numScissors = 0;
    m_psoDirty = m_topologyDirty = m_viewportDirty = m_scissorDirty = m_blendFactorDirty = m_stencilRefDirty = true;
}

void Device::SyncStreamBindMode(bool want)
{
    if (want == g_streamBindActive)
        return;
    const auto visit = [want](auto* p) {
        if (!p)
            return;
        if (want)
        {
            if (!p->streamHeld)
            {
                p->streamHeld = true;
                g_streamHeld.push_back({static_cast<IUnknown*>(p), static_cast<StreamHold*>(p)});
            }
            else
                p->Release();
            p->streamBinds++;
            p->streamEpoch = g_streamEpoch;
        }
        else
        {
            p->AddRef();
            p->streamBinds--;
        }
    };
    for (StageState& st : m_stage)
    {
        for (Buffer12* p : st.cb)
            visit(p);
        for (UINT i = 0; i < st.srvEnd; i++)
            visit(st.srv[i]);
        for (Sampler12* p : st.sampler)
            visit(p);
    }
    visit(m_vs);
    visit(m_gs);
    visit(m_ps);
    visit(m_layout);
    for (VertexBinding& vb : m_vb)
        visit(vb.buffer);
    visit(m_ib);
    for (Rtv12* p : m_rtv)
        visit(p);
    visit(m_dsv);
    visit(m_blend);
    visit(m_depth);
    visit(m_raster);
    visit(m_shadowMaskRtv);
    visit(m_sceneColorRtv);
    visit(m_sceneDepthDsv);
    for (SunMap& s : m_sunMaps)
        visit(s.view);
    g_streamBindActive = want;
    if (!want)
        SweepStreamHeld(false);
}

ID3D12PipelineState* Device::Pso(bool indexed)
{
    PsoKey k;
    memset(&k, 0, sizeof(k));
    k.vs = m_vs->Id();
    k.gs = m_gs ? m_gs->Id() : 0;
    k.ps = m_ps ? m_ps->Id() : 0;
    k.layout = m_layout ? m_layout->Id() : 0;
    k.blend = m_blend ? m_blend->Id() : 0;
    k.depth = m_depth ? m_depth->Id() : 0;
    const int cubeCull = m_engineCubePass ? EngineCubeCullFor(m_engineCubeFace) : 0;
    k.raster = (m_raster ? m_raster->Id() : 0) | static_cast<uint32_t>(cubeCull) << 28;
    k.sampleMask = m_sampleMask;
    UINT numRtv = 0;
    for (UINT i = 0; i < 8; i++)
        if (m_rtv[i])
        {
            numRtv = i + 1;
            k.rtv[i] = m_rtv[i]->format;
        }
    k.dsv = m_dsv ? m_dsv->format : DXGI_FORMAT_UNKNOWN;
    UINT samples = 1, quality = 0;
    if (numRtv && m_rtv[0])
        samples = m_rtv[0]->samples, quality = m_rtv[0]->quality;
    else if (m_dsv)
        samples = m_dsv->samples, quality = m_dsv->quality;
    if (m_opticOmMode == 1)
    {
        numRtv = 1;
        k.rtv[0] = m_optic1pColor.format;
        for (UINT i = 1; i < 8; i++)
            k.rtv[i] = DXGI_FORMAT_UNKNOWN;
        k.dsv = m_optic1pDsvFmt;
        samples = 1;
        quality = 0;
    }
    else if (m_opticOmMode == 2)
    {
        k.dsv = m_optic1pDsvFmt;
    }
    else if (m_opticOmMode == 3)
    {
        numRtv = 0;
        for (UINT i = 0; i < 8; i++)
            k.rtv[i] = DXGI_FORMAT_UNKNOWN;
        k.dsv = m_optic1pDsvFmt;
        samples = 1;
        quality = 0;
    }
    else if (m_opticOmMode == 4)
    {
        numRtv = 5;
        k.rtv[0] = m_optic1pColor.format;
        k.rtv[1] = DXGI_FORMAT_UNKNOWN;
        k.rtv[2] = DXGI_FORMAT_UNKNOWN;
        k.rtv[3] = m_optic1pRefl[0].format;
        k.rtv[4] = m_optic1pRefl[1].format;
        for (UINT i = 5; i < 8; i++)
            k.rtv[i] = DXGI_FORMAT_UNKNOWN;
        k.dsv = m_optic1pDsvFmt;
        samples = 1;
        quality = 0;
    }
    k.numRtv = static_cast<uint8_t>(numRtv);
    k.samples = static_cast<uint8_t>(samples);
    k.quality = static_cast<uint8_t>(quality);
    k.topologyType = static_cast<uint8_t>(TopologyType(m_topology));
    k.stripCut = StripTopology(m_topology) ? (m_ibFormat == DXGI_FORMAT_R32_UINT ? 2 : 1) : 0;
    k.riverStencil = RiverStencilMask();
    k.optic1pDepth = m_opticDepthMode;

    // A level load (PipelinesForLevel) bumps the epoch: the map starts over, so every pipeline drawn on the new level is
    // looked up in the store once and noted for it (a pipeline the previous level made would not be).
    const uint32_t epoch = g_psoEpoch.load(std::memory_order_relaxed);
    if (epoch != m_psoEpoch)
    {
        m_psos.clear();
        m_psoEpoch = epoch;
    }
    const bool opt2 = g_giControl.cpuOpt2.load(std::memory_order_relaxed) != 0;
    const uint64_t psoHash = opt2 ? PsoKeyHash64(k) : 0;
    if (opt2)
    {
        const size_t i0 = static_cast<size_t>(psoHash) & (kPsoFastSlots - 1);
        const size_t i1 = (i0 + 1) & (kPsoFastSlots - 1);
        if (m_psoFast[i0].epoch == epoch && m_psoFast[i0].key == k)
            return m_psoFast[i0].pso;
        if (m_psoFast[i1].epoch == epoch && m_psoFast[i1].key == k)
            return m_psoFast[i1].pso;
    }
    const auto putFast = [&](ID3D12PipelineState* res) {
        if (!opt2)
            return;
        const size_t i0 = static_cast<size_t>(psoHash) & (kPsoFastSlots - 1);
        const size_t i1 = (i0 + 1) & (kPsoFastSlots - 1);
        const size_t dst = m_psoFast[i0].epoch != epoch ? i0 : m_psoFast[i1].epoch != epoch ? i1 : i0;
        m_psoFast[dst] = {epoch, k, res};
    };
    const auto found = m_psos.find(k);
    if (found != m_psos.end())
    {
        putFast(found->second);
        return found->second;
    }

    // The description by content: the name pipelines are recorded and created ahead under.
    PsoRecipe r;
    memset(&r, 0, sizeof(r));
    r.vs = m_vs->contentHash;
    r.gs = m_gs ? m_gs->contentHash : 0;
    r.ps = m_ps ? m_ps->contentHash : 0;
    r.layout = m_layout ? m_layout->contentHash : 0;
    SetBlend(r.blend, m_blend ? m_blend->d12 : Blend12From(kDefaultBlend));
    if (m_ps && m_ps->fogRaysComposite)
    {
        auto& fog = r.blend.RenderTarget[0];
        fog.BlendEnable = TRUE;
        fog.SrcBlend = D3D12_BLEND_ONE;
        fog.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        fog.BlendOp = D3D12_BLEND_OP_ADD;
    }
    if (numRtv >= 2 && k.rtv[0] == DXGI_FORMAT_R16G16B16A16_FLOAT && k.rtv[1] == DXGI_FORMAT_R16_FLOAT)
    {
        // DLSS's bias mask (BindBiasMask) beside the scene's colour: blended as the colour, red only.
        r.blend.IndependentBlendEnable = TRUE;
        r.blend.RenderTarget[1] = r.blend.RenderTarget[0];
        r.blend.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
        if (numRtv >= 3 && k.rtv[2] == DXGI_FORMAT_R16_FLOAT)
        {
            // The particle layer (BindParticleLayer): the nearest depth kept.
            D3D12_RENDER_TARGET_BLEND_DESC& p = r.blend.RenderTarget[2];
            p = {};
            p.BlendEnable = TRUE;
            p.SrcBlend = p.DestBlend = p.SrcBlendAlpha = p.DestBlendAlpha = D3D12_BLEND_ONE;
            p.BlendOp = p.BlendOpAlpha = D3D12_BLEND_OP_MIN;
            p.LogicOp = D3D12_LOGIC_OP_NOOP;
            p.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
        }
    }
    else if (numRtv >= 2 && k.rtv[0] == DXGI_FORMAT_R16G16B16A16_FLOAT && k.rtv[1] == DXGI_FORMAT_R16G16B16A16_FLOAT &&
             (m_vs->motionBlur || (m_ps && m_ps->cloudFrameSlot >= 0)))
    {
        // Both exact object motion and the SkyHDR history need an unblended second target.
        r.blend.IndependentBlendEnable = TRUE;
        r.blend.RenderTarget[1] = r.blend.RenderTarget[0];
        r.blend.RenderTarget[1].BlendEnable = FALSE;
        r.blend.RenderTarget[1].LogicOpEnable = FALSE;
        r.blend.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    if (numRtv >= 5 && k.rtv[1] == DXGI_FORMAT_UNKNOWN && k.rtv[2] == DXGI_FORMAT_UNKNOWN &&
        k.rtv[3] == DXGI_FORMAT_R16G16B16A16_FLOAT && k.rtv[4] == DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        // The materials' reflection targets (BindReflTargets): written as they are; for additive multi-light HumanSkin
        // passes (ONE + ONE on RT0), accumulate extra-light linear specular in RT3 and mask RT4 to keep base-pass albedo.
        const D3D12_RENDER_TARGET_BLEND_DESC first = r.blend.RenderTarget[0];
        const bool skinAdd = m_ps && m_ps->isSkin && first.BlendEnable &&
                             first.BlendOp == D3D12_BLEND_OP_ADD && first.DestBlend == D3D12_BLEND_ONE;
        r.blend.IndependentBlendEnable = TRUE;
        for (int i = 1; i < 8; i++)
        {
            r.blend.RenderTarget[i] = first;
            r.blend.RenderTarget[i].LogicOpEnable = FALSE;
            if (skinAdd && i == 3)
            {
                r.blend.RenderTarget[i].BlendEnable = TRUE;
                r.blend.RenderTarget[i].SrcBlend = first.SrcBlend;
                r.blend.RenderTarget[i].DestBlend = D3D12_BLEND_ONE;
                r.blend.RenderTarget[i].BlendOp = D3D12_BLEND_OP_ADD;
                r.blend.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
                r.blend.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ONE;
                r.blend.RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_ADD;
                r.blend.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            }
            else if (skinAdd && i == 4)
            {
                r.blend.RenderTarget[i].BlendEnable = FALSE;
                r.blend.RenderTarget[i].RenderTargetWriteMask = 0;
            }
            else
            {
                r.blend.RenderTarget[i].BlendEnable = FALSE;
                r.blend.RenderTarget[i].RenderTargetWriteMask = (i == 3 || i == 4) ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;
            }
        }
    }
    r.sampleMask = m_sampleMask;
    r.raster = m_raster ? m_raster->d12 : Raster12From(kDefaultRaster); // no padding
    if (cubeCull == 1)
        r.raster.CullMode = D3D12_CULL_MODE_NONE;
    else if (cubeCull == 2 && r.raster.CullMode != D3D12_CULL_MODE_NONE)
        r.raster.CullMode = r.raster.CullMode == D3D12_CULL_MODE_BACK ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK;
    SetDepth(r.depth, m_depth ? m_depth->d12 : Depth12From(kDefaultDepth));
    if (!m_dsv)
        r.depth.DepthEnable = r.depth.StencilEnable = FALSE;
    else if (k.optic1pDepth == 1)
    {
        r.depth.DepthEnable = TRUE;
        r.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        r.depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    }
    else if (k.optic1pDepth == 2)
    {
        r.depth.DepthEnable = TRUE;
        r.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        r.depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    }
    else if (k.riverStencil)
    {
        r.depth.StencilEnable = TRUE;
        r.depth.StencilReadMask = k.riverStencil;
        r.depth.StencilWriteMask = k.riverStencil;
        r.depth.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_NOT_EQUAL};
        r.depth.BackFace = r.depth.FrontFace;
    }
    r.stripCut = k.stripCut == 2   ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF
                 : k.stripCut == 1 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF
                                   : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    r.topologyType = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(k.topologyType);
    r.numRtv = numRtv;
    for (UINT i = 0; i < numRtv; i++)
        r.rtv[i] = k.rtv[i];
    r.dsv = k.dsv;
    r.samples = {samples, quality};
    const PsoName name = NameOf(r);
    if (g_asyncPipelines && indexed && r.depth.DepthEnable && r.numRtv > 0)
    {
        const std::vector<uint8_t>* code[3] = {&m_vs->code, m_gs ? &m_gs->code : nullptr, m_ps ? &m_ps->code : nullptr};
        bool pending = false;
        ID3D12PipelineState* ready = TakePipelineAsync(name, r, code, m_layout ? &m_layout->elements : nullptr, pending);
        if (pending)
        {
            m_psoPending = true;
            return nullptr;
        }
        if (ready)
            m_stats.psoCreated++;
        m_psos.emplace(k, ready);
        putFast(ready);
        return ready;
    }
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceCounter(&t0);
    ID3D12PipelineState* pso = TakePipeline(name);
    HRESULT hr = S_OK;
    if (!pso)
    {
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC d = DescOf(r, &m_vs->code, m_gs ? &m_gs->code : nullptr, m_ps ? &m_ps->code : nullptr,
                                                            m_layout ? &m_layout->elements : nullptr);
        hr = g.dev->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
        if (FAILED(hr))
            pso = nullptr;
        const std::vector<uint8_t>* code[3] = {&m_vs->code, m_gs ? &m_gs->code : nullptr, m_ps ? &m_ps->code : nullptr};
        PublishPipeline(name, r, pso, code, m_layout ? &m_layout->elements : nullptr);
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    m_stats.psoMs += (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
    // Pipelines created here (not ahead by the workers) stall the stream thread: when, for matching with slow frames.
    if ((t1.QuadPart - t0.QuadPart) * 1000 > freq.QuadPart / 10)
        Log("pipeline at draw: qpc %lld, %.2f ms", static_cast<long long>(t0.QuadPart), (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart);
    if (FAILED(hr))
    {
        m_stats.psoFailed++;
        char keyA[48], keyB[48];
        snprintf(keyA, sizeof(keyA), "pso%lx_%u_%u", static_cast<unsigned long>(hr), k.vs, k.ps);
        snprintf(keyB, sizeof(keyB), "psoD%lx_%u_%u", static_cast<unsigned long>(hr), k.vs, k.ps);
        LogLimited(keyA, "CreateGraphicsPipelineState failed %08lx: vs %u gs %u ps %u layout %u rtv %u fmt0 %d dsv %d topo %d cut %u smp %u/%u",
                   static_cast<unsigned long>(hr), k.vs, k.gs, k.ps, k.layout, numRtv, k.rtv[0], k.dsv, k.topologyType, k.stripCut, samples, quality);
        std::string elems;
        if (m_layout)
        {
            const size_t n = std::min<size_t>(m_layout->elements.size(), 8);
            for (size_t i = 0; i < n; i++)
            {
                const auto& e = m_layout->elements[i];
                char b[48];
                snprintf(b, sizeof(b), "%s%s%u:%d@%u", i ? "," : "", e.SemanticName ? e.SemanticName : "?", e.SemanticIndex,
                         static_cast<int>(e.Format), e.InputSlot);
                elems += b;
            }
        }
        LogLimited(keyB,
                   "  pso detail: vs(b=%zu cb=%x srv=%u smp=%u) ps(b=%zu cb=%x srv=%u smp=%u t1=%d) lay(%zu:%s) bld(ind=%d en0=%d s=%d d=%d op=%d m=%x) dep(en=%d fn=%d st=%d) rst(f=%d c=%d) rtvSmp=%u dsvSmp=%u",
                   m_vs->code.size(), m_vs->cbMask, m_vs->srvEnd, m_vs->samplerEnd,
                   m_ps ? m_ps->code.size() : 0, m_ps ? m_ps->cbMask : 0u, m_ps ? m_ps->srvEnd : 0u, m_ps ? m_ps->samplerEnd : 0u,
                   m_ps && m_ps->writesTarget1 ? 1 : 0,
                   m_layout ? m_layout->elements.size() : 0, elems.c_str(),
                   r.blend.IndependentBlendEnable ? 1 : 0, r.blend.RenderTarget[0].BlendEnable ? 1 : 0,
                   static_cast<int>(r.blend.RenderTarget[0].SrcBlend), static_cast<int>(r.blend.RenderTarget[0].DestBlend),
                   static_cast<int>(r.blend.RenderTarget[0].BlendOp), r.blend.RenderTarget[0].RenderTargetWriteMask,
                   r.depth.DepthEnable ? 1 : 0, static_cast<int>(r.depth.DepthFunc), r.depth.StencilEnable ? 1 : 0,
                   static_cast<int>(r.raster.FillMode), static_cast<int>(r.raster.CullMode),
                   m_rtv[0] ? m_rtv[0]->samples : 0u, m_dsv ? m_dsv->samples : 0u);
        DrainDebugMessages();
        pso = nullptr;
    }
    else
        m_stats.psoCreated++;
    m_psos.emplace(k, pso);
    putFast(pso);
    return pso;
}

// A submission while applying (a ring ran out) starts a new list with nothing set, so applying starts over.
bool Device::Apply(bool indexed)
{
    EndCloudDraw(); // also covers a previous draw skipped by a pending pipeline
    for (int attempt = 0; attempt < 3; attempt++)
    {
        const uint64_t serial = g_mainSerial;
        if (!ApplyOnce(indexed))
        {
            EndCloudDraw();
            return false;
        }
        if (serial == g_mainSerial)
            return true;
    }
    return true;
}

bool Device::ApplyOnce(bool indexed)
{
    if (g.deviceLost.load(std::memory_order_acquire))
        return false;
    if (m_ps && m_ps->fogSlot[5] >= 0 && m_giInScene)
    {
        if (const float* sky = PsFogConstant(5, 12))
        {
            if (std::isfinite(sky[0]) && std::isfinite(sky[1]) && std::isfinite(sky[2]) &&
                sky[0] >= 0.0f && sky[1] >= 0.0f && sky[2] >= 0.0f &&
                sky[0] < 1e4f && sky[1] < 1e4f && sky[2] < 1e4f)
            {
                m_giSkyColor[0] = sky[0];
                m_giSkyColor[1] = sky[1];
                m_giSkyColor[2] = sky[2];
                m_giSkyValid = true;
            }
        }
    }
    // The first draw of a frame that reads the GI placeholder (the general pass, after the z-prepass) runs the GI pass.
    // Only inside the scene: a pass after the scene was handed over (SceneDone) that reads it would otherwise run it with
    // its own depth and the old camera, and the next frame's scene would get that GI, a frame late.
    // Also only with the scene's depth buffer (the one bound when the last scene was handed over): passes before the
    // scene that read it too (the water reflection renders the scene from a mirrored camera, not every frame) would
    // run it with their own depth, and the scene would get that GI (zero or garbage: GI flickering from frame to frame).
    if (Gi().on && GiSolidFill() && !m_engineCubePass && m_giLastRun != m_giFrame && m_ps && PsUsesGiPlaceholder())
    {
        if (!m_giInScene)
            m_stats.giLateReads++;
        else
        {
            auto* rt = m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<TextureCore*>(m_rtv[0]->info) : nullptr;
            auto* ds = m_dsv && m_dsv->info && !m_dsv->info->buffer ? static_cast<TextureCore*>(m_dsv->info) : nullptr;
            const bool vpMatchesRt = !m_numViewports || (rt && static_cast<UINT>(m_vp10[0].Width) == rt->width && static_cast<UINT>(m_vp10[0].Height) == rt->height);
            if (rt && ds && vpMatchesRt && (!m_giHist[0] || rt->width != m_giFullW || rt->height != m_giFullH || !SceneColourLike(rt) || ds != m_giSceneDepth) &&
                !(::CryMTIsEditor() && g_screenWidth.load() >= 640 && g_screenHeight.load() >= 360 && (rt->width < 640 || rt->height < 360)) &&
                IsMainSceneHdrTarget(rt, ds, m_sceneExpectW, m_sceneExpectH))
            {
                if (EnsureGi(rt->width, rt->height, rt->format))
                {
                    m_giSceneDepth = ds;
                    if (rt != m_giSceneColor)
                    {
                        m_giSceneColorPrev = m_giSceneColor;
                        m_giSceneColor = rt;
                    }
                }
            }
            const bool giVpOk = !m_numViewports || (static_cast<UINT>(m_vp10[0].Width) == m_giFullW && static_cast<UINT>(m_vp10[0].Height) == m_giFullH);
            const bool giZReady = !m_zTarget || m_zTargetFrame == m_frame || m_zTargetFrame + 4 < m_frame;
            if (!m_giHist[0] || (m_giSceneDepth && (!m_dsv || m_dsv->info != m_giSceneDepth || !m_rtv[0] || !SceneColourLike(m_rtv[0]->info))))
                m_stats.giOtherDepth++;
            else if (!giVpOk || !giZReady)
            {
                m_stats.giOtherDepth++;
                LogLimited("giearly", "GI deferred: vp %d,%d %ux%u (need %ux%u), zTargetFrame %llu frame %llu",
                           m_numViewports ? m_vp10[0].TopLeftX : 0, m_numViewports ? m_vp10[0].TopLeftY : 0,
                           m_numViewports ? m_vp10[0].Width : 0u, m_numViewports ? m_vp10[0].Height : 0u,
                           m_giFullW, m_giFullH, static_cast<unsigned long long>(m_zTargetFrame), static_cast<unsigned long long>(m_frame));
            }
            else
            {
                PassName("CryMT GI");
                RunGi();
                PassNameEnd();
            }
        }
    }
    if (!m_engineCubePass && (m_paramsFrame != m_frame || !m_paramsValid))
        UpdateParamsTexture();
    // Bend's screen-space shadows: made once a frame, before the first draw reading them after the frame's z-prepass
    // (the deferred shadow pass). fragLib's materials read them too, some before the z-prepass (they get none): the
    // first such draw took the frame's turn and found no depth (0 frames made).
    // The water's depth pyramid: once a frame, before the first draw reading it (the ocean), after the z-prepass.
    if (m_ps && g_hizPlaceholder && m_hizTriedFrame != m_frame && m_zTargetFrame == m_frame && PsReads(g_hizPlaceholder))
    {
        m_hizTriedFrame = m_frame;
        if (WaterSsrOn())
        {
            PassName("CryMT HiZ");
            RunHiz();
            PassNameEnd();
        }
    }
    // The blur pyramid for the water's SSR when the materials' pass has not made it this frame (its own once a frame).
    if (m_ps && g_ssrBlurPlaceholder && m_ssrBlurFrame != m_frame && m_ssrPrevOn && m_ssrPrevRes && WaterBlurLevel() > 0 && PsReads(g_ssrBlurPlaceholder))
    {
        PassName("CryMT SSR blur");
        RunSsrBlur();
        PassNameEnd();
    }
    if (m_ps && m_ps->fogSlot[4] >= 0)
        NoteSsaoParams();
    // The deferred shadow pass (patched ShadowMaskGen; not the water, which reads the same frame texture) draws into the
    // screen's shadow mask: kept for GTAO. Its red is the sun's, or where the sun is not drawn (a room) the first lamp's.
    if (m_ps && m_ps->shadowMask && m_rtv[0] && m_rtv[0]->samples == 1)
    {
        if (m_ps->sunMask)
            m_maskSunFrame = m_frame;
        if (m_rtv[0] != m_shadowMaskRtv)
        {
            Bind(m_shadowMaskRtv, m_rtv[0]);
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                const auto* t = static_cast<const TextureCore*>(m_rtv[0]->info);
                Log("sun shadow mask: %ux%u format %d", t->width, t->height, static_cast<int>(m_rtv[0]->format));
            }
        }
    }
    if (m_ps && m_sssTriedFrame != m_frame && m_zTargetFrame == m_frame &&
        (m_ps->sssSlot >= 0 || (g_sssPlaceholder && PsReads(g_sssPlaceholder))))
    {
        m_sssTriedFrame = m_frame;
        if ((Gi().contactShadows && Gi().sss && m_sssSun) || LocalCsOn() || m_rainWet > 0.005f || RainForceOn() || MicroShadowOn())
        {
            PassName("CryMT SSS");
            RunSss();
            PassNameEnd();
            m_stage[kPS].srvDirty = true;
        }
    }
    // The materials' SSR: once a frame, before the scene's fog pass (the opaque scene is done), when they wrote their
    // reflection targets this frame and the fog draws into the scene's colour (not a cube face's).
    if (m_ps && m_ps->vfogSlot >= 0 && m_matSsrTriedFrame != m_frame && m_reflFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
        m_rtv[0]->info == m_reflScene &&
        m_rtv[0]->format == DXGI_FORMAT_R16G16B16A16_FLOAT && static_cast<const TextureCore*>(m_rtv[0]->info)->width == m_reflW &&
        static_cast<const TextureCore*>(m_rtv[0]->info)->height == m_reflH)
    {
        m_matSsrTriedFrame = m_frame;
        if (SkinSsssActive() && m_reflRtv[0] && m_reflRtv[1])
        {
            PassName("CryMT Skin SSSS");
            RunSkinSsss(false, nullptr, nullptr, nullptr, {}, {}, m_reflRtv[0]->cpu, m_reflRtv[1]->cpu, nullptr, {}, MatSsrMode() > 0);
            PassNameEnd();
        }
        if (MatSsrMode() > 0)
        {
            if (!m_opticSeen1P)
                m_opticMatSsrBefore1P = true;
            PassName("CryMT materials SSR");
            RunMatSsr();
            PassNameEnd();
        }
        // Cleared: what draws after this writes there (the weapon, the wet layer) takes the late pass alone.
        static const FLOAT kZero[4] = {};
        ClearRenderTargetView(m_reflRtv[0], kZero);
        ClearRenderTargetView(m_reflRtv[1], kZero);
    }
    // The GI in the fog: once a frame, before the scene's fog pass (the patched FogPass: its pixel shader declares
    // CryMT_VFogSampler). The engine's post-process code binds the pass's textures itself: what it leaves in that slot
    // is logged (the first few times), as the pass without CryMT's back end reads it.
    if (m_ps && m_ps->vfogSlot >= 0 && m_vfogTriedFrame != m_frame)
    {
        static int logged = 0;
        if (logged < 6)
        {
            logged++;
            const Srv12* v = m_ps->vfogSlot < static_cast<int>(kTableSrvs) ? m_stage[kPS].srv[m_ps->vfogSlot] : nullptr;
            const auto* t = v && v->info && !v->info->buffer ? static_cast<const TextureCore*>(v->info) : nullptr;
            Log("volumetric fog: fog pass draw, slot t%d holds %s %ux%ux%u dim %d fmt %d; target %ux%u (scene %ux%u)", m_ps->vfogSlot,
                !v ? "nothing" : v->info == g_vfogPlaceholder ? "the placeholder" : "another texture", t ? t->width : 0, t ? t->height : 0,
                t ? t->depthOrArray : 0, t ? static_cast<int>(t->dim) : -1, t ? static_cast<int>(t->format) : -1,
                m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<const TextureCore*>(m_rtv[0]->info)->width : 0,
                m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<const TextureCore*>(m_rtv[0]->info)->height : 0, m_giFullW, m_giFullH);
        }
        PassName("CryMT VFog");
        RunVfog();
        PassNameEnd();
    }
    if (m_ps && m_ps->fogVolSlot >= 0)
    {
        m_stats.vfogVolDraws++;
        if (m_vfogLocalFrame != m_frame && !m_engineCubePass)
        {
            PassName("CryMT FogVolLight");
            RunVfog(true);
            PassNameEnd();
        }
    }
    if (m_ps && static_cast<UINT>(m_ps->fogRaysSlot) < kTableSrvs)
    {
        PassName("CryMT FogVolume rays");
        m_fogRaysActive = RunFogRays();
        PassNameEnd();
        m_stage[kPS].srvDirty = true;
    }
    if (m_ps && m_ps->waterShadowSlot >= 0)
    {
        m_stats.waterShadowDraws++;
        if (m_waterShadowTriedFrame != m_frame && !m_engineCubePass)
        {
            PassName("CryMT WaterShadow");
            RunWaterShadow();
            PassNameEnd();
            m_stage[kPS].srvDirty = true;
        }
    }
    if (m_ps && m_ps->postParamSlot >= 0 && m_ps->baseMapSlot >= 0 && m_ps->baseMapSlot < static_cast<int>(kTableSrvs) &&
        m_ps->baseMapSlot != m_ps->postParamSlot && WeaponDofOn() && m_wpnDofFrame != m_frame && m_sssHwFrame == m_frame && m_sssHwTex &&
        !m_engineCubePass)
    {
        Srv12* s0 = m_stage[kPS].srv[m_ps->baseMapSlot];
        TextureCore* sceneSrc = s0 && s0->info && !s0->info->buffer ? static_cast<TextureCore*>(s0->info) : nullptr;
        bool sceneIsOutput = false;
        if (sceneSrc)
        {
            for (UINT i = 0; i < 8; i++)
                if (m_rtv[i] && m_rtv[i]->info == sceneSrc)
                    sceneIsOutput = true;
        }
        if (sceneSrc && !sceneIsOutput && sceneSrc->format == DXGI_FORMAT_R16G16B16A16_FLOAT && sceneSrc->width == m_sssHwTex->width &&
            sceneSrc->height == m_sssHwTex->height)
        {
            PassName("CryMT WeaponDOF");
            RunWeaponDof(sceneSrc, m_sssHwTex);
            PassNameEnd();
            m_stage[kPS].srvDirty = true;
        }
    }
    if (m_ps && m_ps->rainPass)
        m_rainSeenFrame = m_frame;
    if ((m_ps && m_ps->waterFluidSlot >= 0) || (m_vs && m_vs->waterFluidSlot >= 0))
    {
        m_stats.waterFluidDraws++;
        if (m_waterFluidTriedFrame != m_frame && !m_engineCubePass)
        {
            if (m_zTargetFrame != m_frame)
                m_stats.waterFluidEarlyZ++;
            else
            {
                PassName("CryMT WaterFluid");
                RunWaterFluid();
                PassNameEnd();
            }
        }
    }
    if (m_ps && m_ps->riverFluidSlot >= 0)
    {
        m_riverFluidDraws++;
        const bool wantRiverLayer = Gi().on && Gi().waterFluid > 0 && m_giNearWaterValid && !m_engineCubePass &&
                                    (m_giOceanLevel <= -1e5f || std::fabs(m_giNearWaterZ - m_giOceanLevel) > 1.0f);
        if (wantRiverLayer)
        {
            if (m_riverFluidTriedFrame != m_frame && m_zTargetFrame == m_frame)
            {
                PassName("CryMT RiverFluid");
                RunRiverFluid();
                PassNameEnd();
            }
        }
        else if (m_waterFluidTriedFrame != m_frame && !m_engineCubePass)
        {
            if (m_zTargetFrame != m_frame)
                m_stats.waterFluidEarlyZ++;
            else
            {
                PassName("CryMT WaterFluid");
                RunWaterFluid();
                PassNameEnd();
            }
        }
    }
    if (!m_vs || m_topology == D3D10_PRIMITIVE_TOPOLOGY_UNDEFINED)
    {
        m_stats.skippedDraws++;
        return false;
    }
    if (m_ps && m_ps->isDistanceClouds && ShouldHideVanillaClouds())
    {
        m_cloudDistSkipped++;
        return false;
    }
    uint8_t wantOpticOm = 0, wantOpticDepth = 0;
    const bool opticSep = OpticSepActive();
    const bool opticZPass1P = opticSep && m_dsv && m_dsv->info && !m_dsv->info->buffer &&
                              m_numViewports > 0 && m_viewports[0].MaxDepth <= 0.15f &&
                              ((m_rtv[0] && m_rtv[0]->format == DXGI_FORMAT_R32_FLOAT) ||
                               (!m_rtv[0] && m_sceneDepthDsv && m_dsv == m_sceneDepthDsv));
    if (opticZPass1P)
    {
        const auto* szTex = (m_rtv[0] && m_rtv[0]->info && !m_rtv[0]->info->buffer)
                                ? static_cast<const TextureCore*>(m_rtv[0]->info)
                                : static_cast<const TextureCore*>(m_dsv->info);
        ClearOptic1pDepthIfNeeded(szTex->width, szTex->height, m_dsv->format);
        if (m_optic1pDepth.res)
        {
            wantOpticOm = 3;
            wantOpticDepth = 0;
            m_optic1pZPassFrame = m_frame;
            m_opticZPassRedir++;
            m_stats.opticZPassSkipped++;
        }
        else
        {
            m_opticZPassSkipped++;
            m_stats.opticZPassSkipped++;
            return false;
        }
    }
    TextureCore* opticRt = nullptr;
    if (!opticZPass1P && !m_engineCubePass && !m_pastScene && !m_glowList && !(m_vs && m_vs->motionBlur) && m_rtv[0] && m_rtv[0]->info &&
        !m_rtv[0]->info->buffer)
    {
        auto* cand = static_cast<TextureCore*>(m_rtv[0]->info);
        if (cand->format == DXGI_FORMAT_R16G16B16A16_FLOAT && cand->samples == 1 && cand->width >= 640 && cand->height >= 360 &&
            (SceneColourLike(cand) || (m_sceneColorRtv && cand == m_sceneColorRtv->info) ||
             (m_giFullW && cand->width == m_giFullW && cand->height == m_giFullH)))
            opticRt = cand;
    }
    const bool opticIsScope = opticRt && m_ps && m_ps->isOpticScope;
    const bool opticIs1P = opticRt && m_dsv && m_numViewports > 0 && m_viewports[0].MaxDepth <= 0.15f;
    if (opticIsScope)
    {
        const float vpMaxD = m_numViewports > 0 ? m_viewports[0].MaxDepth : 1.0f;
        const bool isBlended = m_blend && m_blend->d12.RenderTarget[0].BlendEnable;
        m_opticLastSeenFrame = m_frame;
        m_opticScopeDrawsFrame++;
        m_stats.opticScopeDraws++;
        if (opticSep && m_opticCopyFrame != m_frame)
        {
            CaptureOpticWorldCopy(opticRt);
            if (m_optic1pHasDrawsFrame == m_frame && m_optic1pCompositedFrame != m_frame)
            {
                Dsv12* worldDsv = (m_dsv && m_dsv->info && !m_dsv->info->buffer) ? m_dsv : m_sceneDepthDsv;
                CompositeOptic1P(m_rtv[0], worldDsv);
            }
        }
        const bool copyOk = m_opticCopyFrame == m_frame && m_opticWorldTex.res && m_opticWorldSrv.ptr &&
                            g_giControl.opticCopy.load(std::memory_order_relaxed) != 0;
        if (copyOk)
            m_stage[kPS].srvDirty = true;
        if (m_opticTraceActive && m_opticTrace.size() < 2048)
        {
            const Srv12* zv = m_ps->opticZoomSlot >= 0 && m_ps->opticZoomSlot < static_cast<int>(kTableSrvs)
                                  ? m_stage[kPS].srv[m_ps->opticZoomSlot]
                                  : nullptr;
            char buf[160];
            snprintf(buf, sizeof(buf), " OpticScope(vpMaxD=%.2f,blend=%d,zoomSlot=t%d,zoomSrc=%p,copyOk=%d)",
                     vpMaxD, isBlended ? 1 : 0, m_ps->opticZoomSlot,
                     zv ? static_cast<const void*>(zv->info) : nullptr, copyOk ? 1 : 0);
            m_opticTrace += buf;
        }
    }
    if (!opticZPass1P && opticSep && opticIs1P && m_dsv->info && !m_dsv->info->buffer)
    {
        const bool isBlended = m_blend && m_blend->d12.RenderTarget[0].BlendEnable;
        const bool isTransp1P = isBlended || (m_ps && (m_ps->isGlass || m_ps->refractive) && !m_ps->isOpticScope);
        if (!opticIsScope && m_optic1pCompositedFrame != m_frame)
        {
            ClearOptic1pDepthIfNeeded(opticRt->width, opticRt->height, m_dsv->format);
            ClearOptic1pColorIfNeeded(opticRt);
            if (m_optic1pLitFrame != m_frame && m_optic1pZPassFrame == m_frame)
            {
                PassName("CryMT Optic1P Lighting");
                RunOptic1pLighting();
                PassNameEnd();
            }
            const bool isSkinAdd = isBlended && m_ps && m_ps->isSkin &&
                                   m_blend->d12.RenderTarget[0].BlendOp == D3D12_BLEND_OP_ADD &&
                                   m_blend->d12.RenderTarget[0].DestBlend == D3D12_BLEND_ONE;
            const bool want1pRefl = m_ps && m_ps->reflOut && (MatSsrMode() > 0 || SkinSsssActive()) &&
                                    (m_ps->wetLayer || !isBlended || isSkinAdd);
            if (want1pRefl)
                ClearOptic1pReflIfNeeded(opticRt);
            if (m_optic1pColor.res && m_optic1pDepth.res)
            {
                if (want1pRefl && m_optic1pRefl[0].res && m_optic1pRefl[1].res)
                {
                    wantOpticOm = 4;
                    m_optic1pReflHasDrawsFrame = m_frame;
                }
                else
                {
                    wantOpticOm = 1;
                }
                wantOpticDepth = isTransp1P ? 2 : 1;
                m_optic1pHasDrawsFrame = m_frame;
                m_optic1pRedirDraws++;
            }
        }
        else if ((opticIsScope || m_optic1pCompositedFrame == m_frame) && m_optic1pDepthClearedFrame == m_frame && m_optic1pDepth.res)
        {
            wantOpticOm = 2;
            wantOpticDepth = opticIsScope ? (isBlended ? 2 : 1) : (isTransp1P ? 2 : 1);
            m_optic1pPostDraws++;
        }
    }
    if (wantOpticOm != 3 && m_ps && m_rtv[0] && m_rtv[0]->format == DXGI_FORMAT_R32_FLOAT && m_dsv)
    {
        m_stats.zpassDraws++;
        if (m_ps->writesTarget1)
            m_stats.zpassTarget1++;
    }
    if (wantOpticOm != 3 && m_ps && m_ps->writesTarget1 && m_rtv[0] && !m_rtv[1] && m_rtv[0]->format == DXGI_FORMAT_R32_FLOAT && m_rtv[0]->samples == 1)
        BindFoliageMask();
    // The patched object motion blur pass (exact object motion in SV_Target1) into its own target: its colour target is
    // RGBA16F of the scene's size too, so before the bias mask's test.
    if (wantOpticOm != 3 && m_ps && m_ps->writesTarget1 && m_vs && m_vs->motionBlur && m_rtv[0] && !m_rtv[1] && m_rtv[0]->format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        m_rtv[0]->samples == 1)
        BindObjectMotion();
    // Water and particles (the patched pixel shaders write DLSS's bias mask in SV_Target1) into the scene's colour.
    if (wantOpticOm != 1 && wantOpticOm != 4 && wantOpticOm != 3 && m_ps && m_ps->cloudFrameSlot < 0 && m_ps->writesTarget1 && (!m_ps->writesTarget2 || m_ps->particleLayer) && !(m_vs && m_vs->motionBlur) && m_rtv[0] && !m_rtv[1] &&
        m_rtv[0]->format == DXGI_FORMAT_R16G16B16A16_FLOAT && m_rtv[0]->samples == 1 && m_foliageW &&
        static_cast<const TextureCore*>(m_rtv[0]->info)->width == m_foliageW && static_cast<const TextureCore*>(m_rtv[0]->info)->height == m_foliageH)
        BindBiasMask();
    // The particles' layer for the water's SSR (SV_Target2) beside the bias mask.
    if (wantOpticOm != 1 && wantOpticOm != 4 && wantOpticOm != 3 && m_ps && m_ps->particleLayer && m_biasRtv && m_rtv[1] == m_biasRtv && !m_rtv[2])
        BindParticleLayer();
    // The materials' reflection targets (their SSR, SV_Target3 and 4) beside the scene's colour, for opaque draws and
    // additive multi-light HumanSkin passes; any other draw: off again.
    const bool isWorldBlended = m_blend && m_blend->d12.RenderTarget[0].BlendEnable;
    const bool isWorldSkinAdd = isWorldBlended && m_ps && m_ps->isSkin &&
                                m_blend->d12.RenderTarget[0].BlendOp == D3D12_BLEND_OP_ADD &&
                                m_blend->d12.RenderTarget[0].DestBlend == D3D12_BLEND_ONE;
    if (wantOpticOm != 1 && wantOpticOm != 4 && wantOpticOm != 3 && m_ps && m_ps->reflOut && !m_engineCubePass && m_rtv[0] && !m_rtv[1] && !m_rtv[2] && m_rtv[0]->format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        m_rtv[0]->samples == 1 && m_foliageW && static_cast<const TextureCore*>(m_rtv[0]->info)->width == m_foliageW &&
        static_cast<const TextureCore*>(m_rtv[0]->info)->height == m_foliageH && (m_ps->wetLayer || !isWorldBlended || isWorldSkinAdd) &&
        (MatSsrMode() > 0 || SkinSsssActive()))
        BindReflTargets();
    else if (wantOpticOm == 1 || wantOpticOm == 4 || wantOpticOm == 3)
    {
        UnbindReflTargets();
    }
    else
    {
        // The materials drawn after the main pass (the first-person weapon and hands, the wet layer): their own pass
        // once they are done, at the first other draw into the same scene target.
        if (m_reflLateFrame == m_frame && m_matSsrLateFrame != m_frame && m_rtv[0] && m_rtv[0]->info == m_reflScene &&
            !m_engineCubePass && (MatSsrMode() > 0 || SkinSsssActive()))
        {
            m_matSsrLateFrame = m_frame;
            if (SkinSsssActive() && m_reflRtv[0] && m_reflRtv[1])
            {
                TextureCore* hwTex = (m_dsv && m_dsv->info && !m_dsv->info->buffer) ? static_cast<TextureCore*>(m_dsv->info) : m_sssHwTex;
                PassName("CryMT Skin SSSS (late)");
                RunSkinSsss(true, nullptr, nullptr, nullptr, {}, {}, m_reflRtv[0]->cpu, m_reflRtv[1]->cpu, hwTex, {}, MatSsrMode() > 0);
                PassNameEnd();
            }
            if (MatSsrMode() > 0)
            {
                PassName("CryMT materials SSR (late)");
                RunMatSsr(false, true); // the targets hold only what was drawn after the main pass (cleared there)
                PassNameEnd();
            }
        }
        UnbindReflTargets();
    }
    if (m_giInScene && !m_pastScene && !m_engineCubePass && !m_glowList && !(m_vs && m_vs->motionBlur) && m_rtv[0] && m_dsv)
    {
        const auto* c = m_rtv[0]->info && !m_rtv[0]->info->buffer ? static_cast<const TextureCore*>(m_rtv[0]->info) : nullptr;
        const auto* d = m_dsv->info && !m_dsv->info->buffer ? static_cast<const TextureCore*>(m_dsv->info) : nullptr;
        if (IsMainSceneHdrTarget(c, d, m_sceneExpectW, m_sceneExpectH))
        {
            const bool accept = m_sceneExpectW != 0 || !m_sceneColorRtv ||
                                (c->width * c->height >= static_cast<const TextureCore*>(m_sceneColorRtv->info)->width *
                                                             static_cast<const TextureCore*>(m_sceneColorRtv->info)->height);
            if (accept)
            {
                if (m_sceneColorRtv != m_rtv[0])
                    Bind(m_sceneColorRtv, m_rtv[0]);
                if (m_sceneDepthDsv != m_dsv)
                    Bind(m_sceneDepthDsv, m_dsv);
                if (m_numViewports > 0 && static_cast<UINT>(m_vp10[0].Width) == c->width && static_cast<UINT>(m_vp10[0].Height) == c->height &&
                    m_vp10[0].TopLeftX >= 0 && m_vp10[0].TopLeftY >= 0 &&
                    static_cast<UINT>(m_vp10[0].TopLeftX) + m_vp10[0].Width <= d->width &&
                    static_cast<UINT>(m_vp10[0].TopLeftY) + m_vp10[0].Height <= d->height)
                {
                    m_sceneVpCur = m_vp10[0];
                    m_sceneVpCurValid = true;
                }
            }
        }
    }
    if (!m_cloudDrawing && HasCloudViews())
        BeginCloudDraw();
    if (m_glowList && m_rtv[0])
    {
        m_glowTarget = m_rtv[0]->info;
        m_glowTargetFrame = m_frame;
    }
    if (m_pastScene && m_rtv[0] && m_rtv[0]->info == m_doneColour)
    {
        m_note.lateDraws++;
        if (m_dsv)
            m_note.late3D++;
    }
    if (opticRt)
    {
        if (m_ps && m_ps->vfogSlot >= 0)
        {
            if (!m_opticSeen1P)
                m_opticFogBefore1P = true;
            else
                m_opticFogAfter1P = true;
            if (m_opticTraceActive && m_opticTrace.size() < 2048)
            {
                char buf[64];
                snprintf(buf, sizeof(buf), " FogPass(after1P=%d)", m_opticSeen1P ? 1 : 0);
                m_opticTrace += buf;
            }
        }
        if (m_dsv)
        {
            const float vpMaxD = m_numViewports > 0 ? m_viewports[0].MaxDepth : 1.0f;
            const bool is1P = m_numViewports > 0 && vpMaxD < 0.5f;
            const bool isBlended = m_blend && m_blend->d12.RenderTarget[0].BlendEnable;
            const bool zWrite = !m_depth || m_depth->d12.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO;
            if (is1P)
            {
                if (!m_opticSeen1P)
                {
                    m_opticSeen1P = true;
                    m_opticLastWas1P = true;
                    m_opticTransitions++;
                    if (m_opticTraceActive && m_opticTrace.size() < 2048)
                    {
                        char buf[128];
                        snprintf(buf, sizeof(buf), " first1P(vpMaxD=%.2f,blend=%d,ps=%016llx,redir=%d)",
                                 vpMaxD, isBlended ? 1 : 0, static_cast<unsigned long long>(m_ps ? m_ps->contentHash : 0), (wantOpticOm == 1 || wantOpticOm == 4) ? 1 : 0);
                        m_opticTrace += buf;
                    }
                }
                else if (!m_opticLastWas1P)
                {
                    m_opticLastWas1P = true;
                    m_opticTransitions++;
                    if (m_opticTraceActive && m_opticTrace.size() < 2048)
                    {
                        char buf[96];
                        snprintf(buf, sizeof(buf), " ->1P(ps=%016llx,blend=%d)",
                                 static_cast<unsigned long long>(m_ps ? m_ps->contentHash : 0), isBlended ? 1 : 0);
                        m_opticTrace += buf;
                    }
                }
                m_optic1PDraws++;
            }
            else
            {
                if (!m_opticSeen1P)
                    m_opticWorldBefore1P++;
                else
                {
                    if (m_opticLastWas1P)
                    {
                        m_opticLastWas1P = false;
                        m_opticTransitions++;
                        if (m_opticTraceActive && m_opticTrace.size() < 2048)
                        {
                            char buf[112];
                            snprintf(buf, sizeof(buf), " ->WorldAfter1P(blend=%d,zWrite=%d,ps=%016llx)",
                                     isBlended ? 1 : 0, zWrite ? 1 : 0, static_cast<unsigned long long>(m_ps ? m_ps->contentHash : 0));
                            m_opticTrace += buf;
                        }
                    }
                    if (isBlended)
                        m_opticWorldTranspAfter1P++;
                    else
                        m_opticWorldOpaqueAfter1P++;
                }
            }
        }
    }
    m_opticOmMode = wantOpticOm;
    m_opticDepthMode = wantOpticDepth;
    if (m_opticOmMode != m_opticOmApplied)
    {
        m_omDirty = true;
        m_psoDirty = true;
    }
    if (m_opticDepthMode != m_opticDepthApplied)
        m_psoDirty = true;
    const bool wantOptic1pLit = (wantOpticOm == 1 || wantOpticOm == 2 || wantOpticOm == 4) && m_optic1pLitFrame == m_frame &&
                                m_optic1pGi.res && m_optic1pShadow.res && m_optic1pSss.res;
    if (wantOptic1pLit != m_optic1pLitApplied)
        m_stage[kPS].srvDirty = true;
    const uint8_t riverStencil = RiverStencilMask();
    if (riverStencil && m_dsv && (m_riverStencilClearFrame != m_frame || m_riverStencilClearDsv != m_dsv->info))
        ClearRiverStencilBits();
    if (m_psoDirty)
    {
        m_psoPending = false;
        ID3D12PipelineState* pso = Pso(indexed);
        m_psoValid = pso != nullptr;
        if (pso && pso != m_psoApplied)
        {
            m_list->SetPipelineState(pso);
            m_psoApplied = pso;
            m_stats.psoSwitches++;
        }
        m_psoDirty = m_psoPending; // asked again at the next draw while its pipeline is being created
    }
    if (!m_psoValid)
    {
        m_stats.skippedDraws++;
        return false;
    }
    if (m_topologyDirty)
    {
        m_list->IASetPrimitiveTopology(static_cast<D3D12_PRIMITIVE_TOPOLOGY>(m_topology));
        m_topologyDirty = false;
    }

    // Output: states every draw (copies and clears move them), bindings when changed.
    UINT numRtv = 0;
    if (m_opticOmMode == 1)
    {
        numRtv = 1;
        Require(&m_optic1pColor, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Require(&m_optic1pDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (m_omDirty)
        {
            m_list->OMSetRenderTargets(1, &m_optic1pColorRtv, FALSE, &m_optic1pDepthDsv);
            m_omDirty = false;
        }
    }
    else if (m_opticOmMode == 2)
    {
        for (UINT i = 0; i < 8; i++)
            if (m_rtv[i])
            {
                numRtv = i + 1;
                Require(m_rtv[i]->info, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
        Require(&m_optic1pDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (m_omDirty)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv[8];
            for (UINT i = 0; i < numRtv; i++)
                rtv[i] = m_rtv[i] ? m_rtv[i]->cpu : m_nullRtv;
            m_list->OMSetRenderTargets(numRtv, numRtv ? rtv : nullptr, FALSE, &m_optic1pDepthDsv);
            m_omDirty = false;
        }
    }
    else if (m_opticOmMode == 3)
    {
        numRtv = 0;
        Require(&m_optic1pDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (m_omDirty)
        {
            m_list->OMSetRenderTargets(0, nullptr, FALSE, &m_optic1pDepthDsv);
            m_omDirty = false;
        }
    }
    else if (m_opticOmMode == 4)
    {
        numRtv = 5;
        Require(&m_optic1pColor, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Require(&m_optic1pRefl[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
        Require(&m_optic1pRefl[1], D3D12_RESOURCE_STATE_RENDER_TARGET);
        Require(&m_optic1pDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (m_omDirty)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv[5] = {m_optic1pColorRtv, m_nullRtv, m_nullRtv, m_optic1pReflRtv[0], m_optic1pReflRtv[1]};
            m_list->OMSetRenderTargets(5, rtv, FALSE, &m_optic1pDepthDsv);
            m_omDirty = false;
        }
    }
    else
    {
        for (UINT i = 0; i < 8; i++)
            if (m_rtv[i])
            {
                numRtv = i + 1;
                Require(m_rtv[i]->info, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
        if (m_dsv)
            Require(m_dsv->info, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (m_omDirty)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv[8];
            for (UINT i = 0; i < numRtv; i++)
                rtv[i] = m_rtv[i] ? m_rtv[i]->cpu : m_nullRtv;
            m_list->OMSetRenderTargets(numRtv, numRtv ? rtv : nullptr, FALSE, m_dsv ? &m_dsv->cpu : nullptr);
            m_omDirty = false;
        }
    }
    m_opticOmApplied = m_opticOmMode;
    m_opticDepthApplied = m_opticDepthMode;

    // Vertex and index buffers: views compared with the applied ones (dynamic buffers rename under the same binding).
    const UINT vbEnd = m_layout ? m_layout->slotEnd : 0;
    const UINT vbScan = std::max(vbEnd, m_vbAppliedEnd);
    UINT first = 16, last = 0;
    for (UINT i = 0; i < vbScan; i++)
    {
        D3D12_VERTEX_BUFFER_VIEW v{};
        if (i < vbEnd)
            if (Buffer12* b = m_vb[i].buffer)
            {
                v.BufferLocation = b->Gpu() + m_vb[i].offset;
                v.SizeInBytes = b->desc.ByteWidth > m_vb[i].offset ? b->desc.ByteWidth - m_vb[i].offset : 0;
                v.StrideInBytes = m_vb[i].stride;
                MarkRead(b);
            }
        if (memcmp(&v, &m_vbApplied[i], sizeof(v)) != 0)
        {
            m_vbApplied[i] = v;
            first = std::min(first, i);
            last = i + 1;
        }
    }
    if (first < last)
        m_list->IASetVertexBuffers(first, last - first, &m_vbApplied[first]);
    m_vbAppliedEnd = vbEnd;
    if (indexed)
    {
        D3D12_INDEX_BUFFER_VIEW v{};
        if (m_ib)
        {
            v.BufferLocation = m_ib->Gpu() + m_ibOffset;
            v.SizeInBytes = m_ib->desc.ByteWidth > m_ibOffset ? m_ib->desc.ByteWidth - m_ibOffset : 0;
            v.Format = m_ibFormat;
            MarkRead(m_ib);
        }
        if (memcmp(&v, &m_ibApplied, sizeof(v)) != 0)
        {
            m_ibApplied = v;
            m_list->IASetIndexBuffer(&v);
        }
    }

    ApplyStage(kVS, m_vs->cbMask, m_vs->srvEnd, m_vs->samplerEnd);
    if (m_gs)
        ApplyStage(kGS, m_gs->cbMask, m_gs->srvEnd, m_gs->samplerEnd);
    if (m_ps)
    {
        ApplyStage(kPS, m_ps->cbMask, m_ps->srvEnd, m_ps->samplerEnd);
        m_optic1pLitApplied = wantOptic1pLit;
    }

    if (m_viewportDirty && m_numViewports)
    {
        m_list->RSSetViewports(m_numViewports, m_viewports);
        m_viewportDirty = false;
    }
    if (m_scissorDirty)
    {
        D3D12_RECT rects[16];
        const bool scissor = m_raster && m_raster->desc.ScissorEnable;
        const UINT n = std::max(1u, m_numViewports);
        for (UINT i = 0; i < n; i++)
            rects[i] = scissor && i < m_numScissors ? m_scissors[i] : D3D12_RECT{0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX};
        m_list->RSSetScissorRects(n, rects);
        m_scissorDirty = false;
    }
    if (m_blendFactorDirty)
    {
        m_list->OMSetBlendFactor(m_blendFactor);
        m_blendFactorDirty = false;
    }
    if (riverStencil)
    {
        m_list->OMSetStencilRef(static_cast<UINT>(riverStencil));
        m_stencilRefDirty = true;
    }
    else if (m_stencilRefDirty)
    {
        m_list->OMSetStencilRef(m_stencilRef);
        m_stencilRefDirty = false;
    }
    FlushBarriers();
    if (m_postLog)
        PostLogDraw();
    if (g_giControl.decalLog.load(std::memory_order_relaxed))
        DecalLogDraw();
    return true;
}

void Device::ApplyStage(Stage s, uint32_t cbMask, UINT srvEnd, UINT samplerEnd)
{
    StageState& st = m_stage[s];
    for (uint32_t mask = cbMask; mask;)
    {
        const UINT i = static_cast<UINT>(__builtin_ctz(mask));
        mask &= mask - 1;
        if (i >= kRootCbSlots[s])
        {
            LogLimited("cbslot", "stage %d uses constant buffer slot %u beyond the root signature", s, i);
            continue;
        }
        Buffer12* b = st.cb[i];
        const D3D12_GPU_VIRTUAL_ADDRESS va = b ? b->Gpu() : m_zeroCb->GetGPUVirtualAddress();
        if (b)
            MarkRead(b);
        if (va != st.cbApplied[i])
        {
            m_list->SetGraphicsRootConstantBufferView(kRootCb[s] + i, va);
            st.cbApplied[i] = va;
        }
    }

    const bool opt2 = g_giControl.cpuOpt2.load(std::memory_order_relaxed) != 0;
    if (s == kPS && Gi().truePbr != m_truePbrLast)
    {
        m_truePbrLast = Gi().truePbr;
        st.srvDirty = true;
        st.srvTableValid = false;
        m_srvCacheSerial++;
    }
    if (srvEnd > kTableSrvs)
    {
        LogLimited("srvslot", "stage %d uses texture slot %u beyond the root signature", s, srvEnd - 1);
        srvEnd = kTableSrvs;
    }
    const auto isBoundOutput = [&](const ResourceInfo* info) {
        if (!info)
            return false;
        if (m_dsv && m_dsv->info == info)
            return true;
        for (UINT i = 0; i < 8; i++)
            if (m_rtv[i] && m_rtv[i]->info == info)
                return true;
        return false;
    };
    const bool waterFluidActiveNow = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                     m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOutSrv.ptr;
    const bool riverFluidActiveNow = m_riverFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                     m_rtv[0]->info == m_riverFluidTarget && m_riverFluidOutSrv.ptr;
    const uint8_t curWaterFluidState = static_cast<uint8_t>((waterFluidActiveNow ? 1u : 0u) | (riverFluidActiveNow ? 2u : 0u));
    // All srvDirty triggers MUST run BEFORE resolving pbrView / useTruePbrHdrCube / envSub / pbrEmisCpu.
    if (s == kVS && m_vs && m_vs->waterFluidSlot >= 0)
        st.srvDirty = true;
    if (s == kPS && m_ps)
    {
        if (m_ps->foamSlot >= 0 || m_ps->foamSecSlot >= 0)
        {
            st.srvDirty = true;
            st.srvTableValid = false;
        }
        else if ((m_ps->waterFluidSlot >= 0 || m_ps->riverFluidSlot >= 0) && st.waterFluidState != curWaterFluidState)
        {
            st.srvDirty = true;
            st.srvTableValid = false;
        }
    }
    if (!st.srvDirty)
    {
        if (opt2)
        {
            const uint32_t endMask = srvEnd >= 32 ? ~0u : ((1u << srvEnd) - 1u);
            for (uint32_t mask = st.srvBoundMask & endMask; mask; mask &= mask - 1)
            {
                const Srv12* v = st.srv[static_cast<UINT>(__builtin_ctz(mask))];
                if (v && v->info->buffer)
                {
                    const auto* b = static_cast<const Buffer12*>(v->info);
                    if (b->Dynamic() && v->generation != b->generation)
                    {
                        st.srvDirty = true;
                        break;
                    }
                }
            }
        }
        else
        {
            for (UINT i = 0; i < srvEnd; i++)
                if (const Srv12* v = st.srv[i]; v && v->info->buffer)
                {
                    const auto* b = static_cast<const Buffer12*>(v->info);
                    if (b->Dynamic() && v->generation != b->generation)
                    {
                        st.srvDirty = true;
                        break;
                    }
                }
        }
    }
    // Check True PBR HDR cube cache validity BEFORE resolving pbrView so invalidation re-resolves _ra.dds on the same draw.
    const bool paramsBound = !m_engineCubePass && m_paramsCpu.ptr != 0;
    if (s == kPS && !st.srvDirty && st.truePbrHdrBound)
    {
        const bool stillValid = m_ps && EnvEngineOn() && m_hdrPrefCubeReady && !isBoundOutput(&m_hdrPrefCube) && paramsBound &&
                                (m_ps->isSkin ? false
                                              : ((!m_ps->refractive || m_ps->isGlass) && !m_ps->noEnv && Gi().truePbr && m_paramsTruePbr));
        if (!stillValid)
        {
            st.srvDirty = true;
            st.truePbrHdrBound = false;
        }
    }
    // Resolve .pbr _ra.dds and stockBrightness before env cube selection so True PBR v2 uses linear HDR m_hdrPrefCube.
    Srv12* pbrView = nullptr;
    float pbrStockBr = 0.5f;
    if (s == kPS && st.srvDirty && m_ps && (m_ps->pbrSlot >= 0 || m_ps->pbrEmisSlot >= 0 || g_pbrPlaceholder) && m_ps->diffuseSlot >= 0 &&
        m_ps->diffuseSlot < static_cast<int>(kTableSrvs) && st.srv[m_ps->diffuseSlot] && PbrFilesOn())
    {
        ResourceInfo* diffInfo = st.srv[m_ps->diffuseSlot]->info;
        if (m_ps->isSkin)
        {
            if (ID3D10ShaderResourceView* raw = diffInfo->pbrSkinView.load(std::memory_order_acquire))
            {
                pbrView = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(PbrFilesMode() == 2 && g_pbrDebugView ? g_pbrDebugView : raw));
                pbrStockBr = diffInfo->pbrSkinStockBrightness.load(std::memory_order_acquire);
            }
        }
        else if (m_ps->isGlass)
        {
            if (opt2)
            {
                if (ID3D10ShaderResourceView* raw = diffInfo->pbrGlassView.load(std::memory_order_acquire))
                {
                    pbrView = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(PbrFilesMode() == 2 && g_pbrDebugView ? g_pbrDebugView : raw));
                    pbrStockBr = diffInfo->pbrGlassStockBrightness.load(std::memory_order_acquire);
                }
            }
            else
            {
                if (g_pbrSerial.load(std::memory_order_acquire) != m_pbrViewsSerial)
                {
                    std::lock_guard<std::mutex> guard(g_pbrLock);
                    m_pbrViews = g_pbrViews;
                    m_pbrGlassViews = g_pbrGlassViews;
                    m_pbrViewsSerial = g_pbrSerial.load(std::memory_order_relaxed);
                }
                const auto it = m_pbrGlassViews.find(diffInfo);
                if (it != m_pbrGlassViews.end())
                {
                    pbrView = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(PbrFilesMode() == 2 && g_pbrDebugView ? g_pbrDebugView : it->second));
                    pbrStockBr = diffInfo->pbrGlassStockBrightness.load(std::memory_order_acquire);
                }
            }
        }
        else if (g_pbrCount.load(std::memory_order_relaxed))
        {
            if (opt2)
            {
                if (ID3D10ShaderResourceView* raw = diffInfo->pbrView.load(std::memory_order_acquire))
                {
                    pbrView = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(PbrFilesMode() == 2 && g_pbrDebugView ? g_pbrDebugView : raw));
                    pbrStockBr = diffInfo->pbrStockBrightness.load(std::memory_order_acquire);
                }
            }
            else
            {
                if (g_pbrSerial.load(std::memory_order_acquire) != m_pbrViewsSerial)
                {
                    std::lock_guard<std::mutex> guard(g_pbrLock);
                    m_pbrViews = g_pbrViews;
                    m_pbrGlassViews = g_pbrGlassViews;
                    m_pbrViewsSerial = g_pbrSerial.load(std::memory_order_relaxed);
                }
                const auto it = m_pbrViews.find(diffInfo);
                if (it != m_pbrViews.end())
                {
                    pbrView = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(PbrFilesMode() == 2 && g_pbrDebugView ? g_pbrDebugView : it->second));
                    pbrStockBr = diffInfo->pbrStockBrightness.load(std::memory_order_acquire);
                }
            }
        }
    }
    if (pbrView && !isBoundOutput(pbrView->info))
    {
        pbrView->Refresh();
        Require(pbrView->info, kSrvState);
        g_pbrBinds++;
    }
    else
        pbrView = nullptr;
    // HumanSkin 2007+ keeps each material's authored environment texture (e.g. beach_blur.dds) for cRim only;
    // never replace it with the linear HDR IBL cubemap.
    const bool useSkinHdrCube = false;
    const bool useTruePbrHdrCube = s == kPS && (st.srvDirty
        ? (useSkinHdrCube ||
           ((pbrView != nullptr) && m_ps && !m_ps->isSkin && (!m_ps->refractive || m_ps->isGlass) && !m_ps->noEnv &&
            Gi().truePbr && EnvEngineOn() && m_hdrPrefCubeReady && !isBoundOutput(&m_hdrPrefCube) &&
            paramsBound && m_paramsTruePbr))
        : st.truePbrHdrBound);
    if (s == kPS && st.srvDirty)
        st.truePbrHdrBound = useTruePbrHdrCube;
    if (useTruePbrHdrCube)
    {
        m_stats.truePbrHdrCubeDraws++;
        if (m_ps && m_ps->isGlass)
            m_stats.glassTruePbrDraws++;
        if (m_ps && !m_ps->isSkin && st.srv[0] && st.srv[2])
            LogLimited("tpbrfmt", "True PBR v2 SRV formats: diffuse t0 fmt=%d, gloss t2 fmt=%d",
                       static_cast<int>(st.srv[0]->d12.Format), static_cast<int>(st.srv[2]->d12.Format));
    }
    EnvView envSub[2] = {};
    EnvView envAll;
    const bool allowEnvAll = ((!m_ps->refractive || (m_ps->isGlass && EnvEngineOn())) && !m_ps->noEnv) || m_ps->isSkin;
    if (s == kPS && m_ps && (m_ps->wetLayer || useTruePbrHdrCube || ((!g_giControl.active || g_giControl.envAll) && allowEnvAll)))
    {
        if (useTruePbrHdrCube)
        {
            envAll.info = &m_hdrPrefCube;
            envAll.cpu = m_hdrPrefCubeSrv;
        }
        else if (EnvEngineOn() && m_ldrCubeReady)
        {
            envAll.info = &m_ldrCube;
            envAll.cpu = m_ldrCubeSrv;
        }
        else if (EnvOn() && m_envReady)
        {
            envAll.info = m_envCubeAll->info;
            envAll.cpu = m_envCubeAll->cpu;
        }
        if (isBoundOutput(envAll.info))
            envAll = {};
    }
    EnvView waterEnv = s == kPS && m_ps && (st.srvDirty || m_ps->waterEnvSamplerSlot >= 0) ? WaterEnvCube() : EnvView{};
    if (isBoundOutput(waterEnv.info))
        waterEnv = {};
    if (s == kPS && m_ps && st.srvDirty)
    {
        for (int k = 0; k < 2; k++)
            if (const int slot = k ? m_ps->env2DSlot : m_ps->envCubeSlot; slot >= 0 && slot < static_cast<int>(kTableSrvs) && st.srv[slot])
            {
                const EnvView sub = EnvSubstitute(slot, useTruePbrHdrCube);
                if (sub.info && !isBoundOutput(sub.info))
                {
                    envSub[k] = sub;
                    Require(sub.info, kSrvState);
                    m_envBinds++;
                    if (k == 1)
                        m_env2DBinds++;
                }
            }
        st.envAllBound = (envAll.info != nullptr);
        st.envSub0Bound = (envSub[0].info != nullptr);
    }
    const auto visitSrv = [&](UINT i, Srv12* v) {
        if (v->info->buffer)
        {
            MarkRead(static_cast<Buffer12*>(v->info));
            return;
        }
        if (!isBoundOutput(v->info))
            Require(v->info, kSrvState);
        if (m_pastScene && v->info == m_doneColour)
            m_note.colourReads++;
        if (m_pastScene && v->info != m_doneColour)
            for (uint32_t c = 0; c < m_preCopyCount; c++)
                if (m_preCopies[c] == v->info)
                {
                    m_note.copyReads++;
                    if (CopyLog() && m_preCopyReads[c].size() < 600)
                    {
                        char text[200];
                        snprintf(text, sizeof(text), "\n    read by [%s] stage %d slot %u ps %016llx", CurrentPass().c_str(), static_cast<int>(s), i,
                                 static_cast<unsigned long long>(m_ps ? m_ps->contentHash : 0));
                        m_preCopyReads[c] += text;
                    }
                }
        // Before the hand-over, a full-size draw that only copies a scene-sized colour into another one (a plain
        // copy shader): a copy of the jittered scene. Other passes reading the scene (the water into the scene
        // itself) are not copies: DLSS's picture must not replace what they made.
        if (!m_pastScene && s == kPS && m_rtv[0] && m_rtv[0]->info != v->info && LikeSceneColour(v->info) &&
            LikeSceneColour(m_rtv[0]->info) && m_ps && m_ps->plainCopy)
            NotePreCopy(m_rtv[0]->info, "copy shader");
        // The half-size copy of the glow target the halos are made from (glow.inc), drawn before the hand-over.
        if (s == kPS && m_glowTargetFrame == m_frame && v->info == m_glowTarget && !m_pastScene && m_rtv[0] && m_rtv[0]->info != v->info)
            NoteGlowCopy(static_cast<TextureCore*>(m_rtv[0]->info));
        if (s == kPS && envAll.info && v->info == g_envPlaceholder)
            Require(envAll.info, kSrvState);
        if (s == kPS && waterEnv.info && v->info == g_waterEnvPlaceholder)
            Require(waterEnv.info, kSrvState);
        if (s == kPS && m_foliageSrv && v->info == g_foliagePlaceholder && !isBoundOutput(m_foliageSrv->info))
            Require(m_foliageSrv->info, kSrvState);
        if (s == kPS && v->info == g_sssPlaceholder && m_sssFrame == m_frame && !isBoundOutput(&m_sss))
            Require(&m_sss, kSrvState);
        if (s == kPS && m_ps && m_ps->sssSlot >= 0 && m_sssFrame == m_frame && m_sss.res && !isBoundOutput(&m_sss))
            Require(&m_sss, kSrvState);
        if (s == kPS && v->info == g_hizPlaceholder && m_hizFrame == m_frame && !isBoundOutput(&m_hiz))
            Require(&m_hiz, kSrvState);
        if (s == kPS && v->info == g_ssrPartPlaceholder && m_ssrPrevOn && LastParticleLayer() && !isBoundOutput(LastParticleLayer()->info))
            Require(LastParticleLayer()->info, kSrvState);
        if (s == kPS && v->info == g_ssrBlurPlaceholder && m_ssrBlurFrame == m_frame && m_ssrBlur.res && !isBoundOutput(&m_ssrBlur))
            Require(&m_ssrBlur, kSrvState);
        if (s == kPS && g_pbrHqCount.load(std::memory_order_relaxed) && PbrFilesOn() && m_ps &&
            static_cast<int>(i) != m_ps->pbrSlot && static_cast<int>(i) != m_ps->pbrEmisSlot &&
            static_cast<int>(i) != m_ps->skinLutSlot && static_cast<int>(i) != m_ps->paramsSlot &&
            static_cast<int>(i) != m_ps->waterShadowSlot && static_cast<int>(i) != m_ps->fplusSlot &&
            static_cast<int>(i) != m_ps->sssSlot)
        {
            if (ID3D10ShaderResourceView* hq = v->info->pbrHqView.load(std::memory_order_acquire))
            {
                auto* hqs = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(hq));
                if (hqs && hqs->info && !isBoundOutput(hqs->info))
                {
                    hqs->Refresh();
                    Require(hqs->info, kSrvState);
                }
            }
        }
    };
    if (opt2)
    {
        const uint32_t endMask = srvEnd >= 32 ? ~0u : ((1u << srvEnd) - 1u);
        for (uint32_t mask = st.srvBoundMask & endMask; mask; mask &= mask - 1)
        {
            const UINT i = static_cast<UINT>(__builtin_ctz(mask));
            visitSrv(i, st.srv[i]);
        }
    }
    else
    {
        for (UINT i = 0; i < srvEnd; i++)
            if (Srv12* v = st.srv[i])
                visitSrv(i, v);
    }
    if (s == kPS && m_giSrv && !isBoundOutput(m_giSrv->info))
        Require(m_giSrv->info, kSrvState);
    if (s == kPS && m_ps && static_cast<UINT>(m_ps->fogRaysSlot) < kTableSrvs && m_fogRaysActive && m_fogRays.res && !isBoundOutput(&m_fogRays))
        Require(&m_fogRays, kSrvState);
    if (s == kPS && m_ps && static_cast<UINT>(m_ps->globalFogRaysSlot) < kTableSrvs && m_globalFogRaysFrame == m_frame &&
        m_rtv[0] && m_rtv[0]->info == m_vfogTarget && m_globalFogRays.res && !isBoundOutput(&m_globalFogRays))
        Require(&m_globalFogRays, kSrvState);
    if (s == kPS && m_ps && m_ps->waterShadowSlot >= 0 && m_waterShadowFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
        m_rtv[0]->info == m_waterShadowTarget && m_waterShadow.res && !isBoundOutput(&m_waterShadow))
        Require(&m_waterShadow, kSrvState);
    const bool cloudViews = s == kPS && HasCloudViews();
    if (cloudViews)
    {
        if (m_cloudRead) Require(m_cloudRead->info, kSrvState);
        if (m_cloudParamSrvNow) Require(m_cloudParamSrvNow->info, kSrvState);
        if (m_cloudParamSrvNow && m_cloudNoiseView && m_cloudNoiseView->info) Require(m_cloudNoiseView->info, kSrvState);
    }
    const int wfSlot = s == kPS && m_ps ? m_ps->waterFluidSlot : (s == kVS && m_vs ? m_vs->waterFluidSlot : -1);
    if (wfSlot >= 0)
    {
        if (m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
            m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOut.res && !isBoundOutput(&m_waterFluidOut))
            Require(&m_waterFluidOut, kSrvState);
    }
    if (s == kPS && m_ps && m_ps->riverFluidSlot >= 0)
    {
        const bool riverValid = m_riverFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                m_rtv[0]->info == m_riverFluidTarget && m_riverFluidOut.res && !isBoundOutput(&m_riverFluidOut);
        const bool oceanValid = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOut.res && !isBoundOutput(&m_waterFluidOut);
        if (riverValid)
            Require(&m_riverFluidOut, kSrvState);
        else if (oceanValid)
            Require(&m_waterFluidOut, kSrvState);
    }
    Srv12* waterFoamLaceSrv = nullptr;
    Srv12* waterFoamBubSrv = nullptr;
    if (s == kPS && st.srvDirty)
        st.waterFluidState = curWaterFluidState;
    if (s == kPS && st.srvDirty && m_ps && waterFluidActiveNow)
    {
        if (m_ps->foamSlot >= 0 && m_waterFoamLaceView)
        {
            auto* fs = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(m_waterFoamLaceView));
            if (fs && fs->info && !isBoundOutput(fs->info))
            {
                fs->Refresh();
                Require(fs->info, kSrvState);
                waterFoamLaceSrv = fs;
            }
        }
        if (m_ps->foamSecSlot >= 0 && m_waterFoamBubblesView)
        {
            auto* fs = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(m_waterFoamBubblesView));
            if (fs && fs->info && !isBoundOutput(fs->info))
            {
                fs->Refresh();
                Require(fs->info, kSrvState);
                waterFoamBubSrv = fs;
            }
        }
        if (waterFoamLaceSrv || waterFoamBubSrv)
        {
            static bool loggedFoamBind = false;
            if (!loggedFoamBind)
            {
                loggedFoamBind = true;
                Log("water foam bound: foamSlot=%d (%s) foamSecSlot=%d (%s)", m_ps->foamSlot,
                    waterFoamLaceSrv ? "lace" : "stock", m_ps->foamSecSlot, waterFoamBubSrv ? "bubbles" : "stock");
            }
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE pbrEmisCpu = g_nullSrv;
    if (s == kPS && st.srvDirty && m_ps && m_ps->pbrEmisSlot >= 0 && m_ps->diffuseSlot >= 0 &&
        m_ps->diffuseSlot < static_cast<int>(kTableSrvs) && st.srv[m_ps->diffuseSlot])
    {
        const PbrEmisBinding* eb = g_pbrEmisCount.load(std::memory_order_relaxed) && PbrEmisOn()
                                       ? st.srv[m_ps->diffuseSlot]->info->pbrEmis.load(std::memory_order_acquire)
                                       : nullptr;
        if (eb && eb->bakedRes && eb->bakedSrv.ptr && eb->bakedScale >= 0.0f)
        {
            pbrEmisCpu = eb->bakedSrv;
            g_pbrEmisBinds++;
        }
        else if (pbrView != nullptr)
        {
            if (Srv12* sb = StockBrSrv(pbrStockBr))
                pbrEmisCpu = sb->cpu;
        }
    }
    if (s == kPS && st.srvDirty && m_ps && m_ps->skinLutSlot >= 0)
    {
        EnsureSkinLut();
        if (m_skinLutView && !isBoundOutput(m_skinLutView->info))
            Require(m_skinLutView->info, kSrvState);
    }
    if (s == kPS && m_ps && m_ps->postParamSlot >= 0 && m_ps->baseMapSlot >= 0 && m_ps->baseMapSlot != m_ps->postParamSlot &&
        WeaponDofOn() && m_wpnDofFrame == m_frame && m_wpnDofTex.res && !isBoundOutput(&m_wpnDofTex))
        Require(&m_wpnDofTex, kSrvState);
    const bool opticSub = s == kPS && m_ps && m_ps->isOpticScope && m_ps->opticZoomSlot >= 0 &&
                          static_cast<UINT>(m_ps->opticZoomSlot) < kTableSrvs && !m_engineCubePass &&
                          g_giControl.opticCopy.load(std::memory_order_relaxed) != 0 &&
                          m_opticCopyFrame == m_frame && m_opticWorldTex.res && m_opticWorldSrv.ptr &&
                          !isBoundOutput(&m_opticWorldTex);
    if (opticSub)
        Require(&m_opticWorldTex, kSrvState);
    const bool optic1pLit = s == kPS && (m_opticOmMode == 1 || m_opticOmMode == 2 || m_opticOmMode == 4) &&
                            m_optic1pLitFrame == m_frame && m_optic1pGi.res && m_optic1pShadow.res && m_optic1pSss.res;
    if (optic1pLit)
    {
        Require(&m_optic1pGi, kSrvState);
        Require(&m_optic1pShadow, kSrvState);
        Require(&m_optic1pSss, kSrvState);
    }
    // The table always holds all bound views (and the GI slot), so a later shader reading further slots finds them.
    if (srvEnd && st.srvDirty)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE src[kTableSrvs];
        const auto fillBound = [&](UINT i, Srv12* v) {
            v->Refresh();
            D3D12_CPU_DESCRIPTOR_HANDLE h = isBoundOutput(v->info) ? g_nullSrv : v->cpu;
            if (s == kPS && v->info == g_giPlaceholder && m_engineCubePass && EngineCubeOwnLight())
            {
                if (m_cubeGiFrame == m_frame && m_cubeGiSrv.ptr)
                    h = m_cubeGiSrv; // else the placeholder
            }
            else if (s == kPS && optic1pLit && v->info == g_giPlaceholder)
            {
                h = m_optic1pGiSrv;
            }
            else if (s == kPS && m_giCpu.ptr && v->info == g_giPlaceholder)
            {
                if (m_giSrv || m_giRunFrame + 2 >= m_frame)
                    h = m_giCpu; // not a pass of long ago (frames without a main camera: the binoculars' frozen GTAO)
                else
                    m_giBindStale++; // the GI log (2026-11-21: never in Sandbox X's pulsing GI)
            }
            if (s == kPS && optic1pLit && m_shadowMaskRtv && v->info == m_shadowMaskRtv->info)
                h = m_optic1pShadowSrv;
            if (s == kPS && !m_engineCubePass && m_paramsCpu.ptr && v->info == g_paramsPlaceholder)
                h = m_paramsCpu;
            if (s == kPS && m_jitterCpu.ptr && v->info == g_jitterPlaceholder)
                h = m_jitterCpu;
            if (s == kPS && m_fplusCpu.ptr && v->info == g_fplusPlaceholder)
                h = m_fplusCpu;
            if (envSub[0].info && static_cast<int>(i) == m_ps->envCubeSlot)
                h = envSub[0].cpu;
            if (envAll.info && v->info == g_envPlaceholder)
                h = envAll.cpu;
            if (waterEnv.info && v->info == g_waterEnvPlaceholder)
                h = waterEnv.cpu;
            if (envSub[1].info && static_cast<int>(i) == m_ps->env2DSlot)
                h = envSub[1].cpu;
            if (pbrView && v->info == g_pbrPlaceholder && static_cast<int>(i) != m_ps->pbrEmisSlot)
                h = pbrView->cpu;
            if (s == kPS && m_foliageSrv && v->info == g_foliagePlaceholder && !isBoundOutput(m_foliageSrv->info))
                h = m_foliageSrv->cpu;
            if (s == kPS && v->info == g_sssPlaceholder && optic1pLit)
                h = m_optic1pSssSrv;
            else if (s == kPS && v->info == g_sssPlaceholder && m_sssFrame == m_frame && !isBoundOutput(&m_sss))
                h = m_sssSrv;
            if (s == kPS && v->info == g_hizPlaceholder && m_hizFrame == m_frame && !isBoundOutput(&m_hiz))
                h = m_hizSrv;
            if (s == kPS && v->info == g_ssrPartPlaceholder && m_ssrPrevOn && LastParticleLayer() && !isBoundOutput(LastParticleLayer()->info))
                h = LastParticleLayer()->cpu;
            if (s == kPS && v->info == g_ssrBlurPlaceholder && m_ssrBlurFrame == m_frame && m_ssrBlurSrv.ptr && !isBoundOutput(&m_ssrBlur))
                h = m_ssrBlurSrv;
            if (s == kPS && v->info == g_ssrPrevPlaceholder && m_ssrPrevOn && m_ssrPrevRes && m_ssrPrevSrv.ptr)
            {
                h = m_ssrPrevSrv;
                if (m_ssrPrevBinds++ == 0)
                    Log("water SSR: the previous frame's scene bound (frame %llu)", static_cast<unsigned long long>(m_frame));
            }
            if (s == kPS && m_pvolBuilt && m_pvolCpu.ptr && v->info == g_pvolPlaceholder && Gi().on &&
                (!m_ps || !m_ps->particleLayer || Gi().particlesGi))
                h = m_pvolCpu;
            if (s == kPS && g_pbrHqCount.load(std::memory_order_relaxed) && PbrFilesOn() && m_ps &&
                static_cast<int>(i) != m_ps->pbrSlot && static_cast<int>(i) != m_ps->pbrEmisSlot &&
                static_cast<int>(i) != m_ps->skinLutSlot && static_cast<int>(i) != m_ps->paramsSlot &&
                static_cast<int>(i) != m_ps->waterShadowSlot && static_cast<int>(i) != m_ps->fplusSlot &&
                static_cast<int>(i) != m_ps->sssSlot)
            {
                if (ID3D10ShaderResourceView* hq = v->info->pbrHqView.load(std::memory_order_acquire))
                {
                    auto* hqs = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(hq));
                    if (hqs && hqs->info && !isBoundOutput(hqs->info))
                    {
                        hqs->Refresh();
                        h = hqs->cpu;
                    }
                }
            }
            src[i] = h;
        };
        if (opt2)
        {
            for (UINT i = 0; i < kTableSrvs; i++)
                src[i] = g_nullSrv;
            for (uint32_t mask = st.srvBoundMask; mask; mask &= mask - 1)
            {
                const UINT i = static_cast<UINT>(__builtin_ctz(mask));
                fillBound(i, st.srv[i]);
            }
            if (s == kPS && m_ps)
            {
                if (cloudViews)
                    for (int slot : {m_ps->cloudFrameSlot, m_ps->cloudHistorySlot, m_ps->cloudMaskSlot, m_ps->cloudNoiseSlot})
                        if (static_cast<UINT>(slot) < kTableSrvs)
                            src[slot] = CloudDescriptor(slot, src[slot]);
                if (static_cast<UINT>(m_ps->postParamSlot) < kTableSrvs)
                    src[m_ps->postParamSlot] = m_postParamSrv.ptr ? m_postParamSrv : g_nullSrv;
                if (m_ps->postParamSlot >= 0 && m_ps->baseMapSlot >= 0 && m_ps->baseMapSlot != m_ps->postParamSlot &&
                    WeaponDofOn() && m_wpnDofFrame == m_frame && m_wpnDofSrv.ptr && st.srv[m_ps->baseMapSlot] &&
                    st.srv[m_ps->baseMapSlot]->info == m_wpnDofSrc && !isBoundOutput(&m_wpnDofTex))
                    src[m_ps->baseMapSlot] = m_wpnDofSrv;
                if (static_cast<UINT>(m_ps->paramsSlot) < kTableSrvs)
                    src[m_ps->paramsSlot] = (!m_engineCubePass && m_paramsCpu.ptr) ? m_paramsCpu : g_nullSrv;
                if (static_cast<UINT>(m_ps->fplusSlot) < kTableSrvs)
                    src[m_ps->fplusSlot] = m_fplusCpu.ptr ? m_fplusCpu : g_nullSrv;
                if (static_cast<UINT>(m_ps->sssSlot) < kTableSrvs)
                    src[m_ps->sssSlot] = optic1pLit ? m_optic1pSssSrv
                        : ((m_sssFrame == m_frame && !isBoundOutput(&m_sss) && m_sssSrv.ptr) ? m_sssSrv : g_nullSrv);
                if (static_cast<UINT>(m_ps->pbrSlot) < kTableSrvs)
                    src[m_ps->pbrSlot] = pbrView ? pbrView->cpu : g_nullSrv;
                if (static_cast<UINT>(m_ps->pbrEmisSlot) < kTableSrvs)
                    src[m_ps->pbrEmisSlot] = pbrEmisCpu;
                if (static_cast<UINT>(m_ps->skinLutSlot) < kTableSrvs)
                    src[m_ps->skinLutSlot] = m_skinLutSrv.ptr ? m_skinLutSrv : g_nullSrv;
                if (m_ps->vfogSlot >= 0)
                {
                    const bool valid = m_vfogFrame == m_frame && m_rtv[0] && m_rtv[0]->info == m_vfogTarget && m_vfogParamSrv.ptr;
                    if (static_cast<UINT>(m_ps->vfogSlot) < kTableSrvs)
                        src[m_ps->vfogSlot] = valid ? m_vfogSrv : VfogNull3d();
                    if (static_cast<UINT>(m_ps->vfogParamSlot) < kTableSrvs)
                        src[m_ps->vfogParamSlot] = valid ? m_vfogParamSrv : g_nullSrv;
                }
                if (static_cast<UINT>(m_ps->globalFogRaysSlot) < kTableSrvs)
                {
                    const bool valid = m_globalFogRaysFrame == m_frame && m_rtv[0] && m_rtv[0]->info == m_vfogTarget && m_globalFogRaysSrv.ptr;
                    src[m_ps->globalFogRaysSlot] = valid ? m_globalFogRaysSrv : g_nullSrv;
                }
                if (m_ps->fogVolSlot >= 0)
                {
                    const bool valid = m_vfogLocalFrame == m_frame && m_rtv[0] && m_rtv[0]->info == m_vfogLocalTarget && m_vfogParamSrv.ptr;
                    if (static_cast<UINT>(m_ps->fogVolSlot) < kTableSrvs)
                        src[m_ps->fogVolSlot] = valid ? m_vfogLocalSrv : VfogNull3d();
                    if (static_cast<UINT>(m_ps->vfogParamSlot) < kTableSrvs)
                        src[m_ps->vfogParamSlot] = valid ? m_vfogParamSrv : g_nullSrv;
                }
                if (static_cast<UINT>(m_ps->fogRaysSlot) < kTableSrvs)
                    src[m_ps->fogRaysSlot] = m_fogRaysActive ? m_fogRaysSrv : g_nullSrv;
                if (m_ps->waterShadowSlot >= 0 && static_cast<UINT>(m_ps->waterShadowSlot) < kTableSrvs)
                {
                    const bool valid = m_waterShadowFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                       m_rtv[0]->info == m_waterShadowTarget && m_waterShadowSrv.ptr;
                    src[m_ps->waterShadowSlot] = valid ? m_waterShadowSrv : g_nullSrv;
                }
                if (static_cast<UINT>(m_ps->waterFluidSlot) < kTableSrvs)
                {
                    const bool valid = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                       m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOutSrv.ptr;
                    if (!valid && !m_engineCubePass && m_rtv[0] && SceneColourLike(m_rtv[0]->info) &&
                        Gi().on && Gi().waterFluid > 0 && m_zTargetFrame == m_frame)
                        m_stats.waterFluidNullBinds++;
                    src[m_ps->waterFluidSlot] = valid ? m_waterFluidOutSrv : g_nullSrv;
                }
                if (m_ps->riverFluidSlot >= 0 && static_cast<UINT>(m_ps->riverFluidSlot) < kTableSrvs)
                {
                    const bool riverValid = m_riverFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                            m_rtv[0]->info == m_riverFluidTarget && m_riverFluidOutSrv.ptr;
                    const bool oceanValid = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                            m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOutSrv.ptr;
                    src[m_ps->riverFluidSlot] = riverValid ? m_riverFluidOutSrv : (oceanValid ? m_waterFluidOutSrv : g_nullSrv);
                }
                if (waterFoamLaceSrv && static_cast<UINT>(m_ps->foamSlot) < kTableSrvs)
                    src[m_ps->foamSlot] = waterFoamLaceSrv->cpu;
                if (waterFoamBubSrv && static_cast<UINT>(m_ps->foamSecSlot) < kTableSrvs)
                    src[m_ps->foamSecSlot] = waterFoamBubSrv->cpu;
                if (opticSub)
                {
                    src[m_ps->opticZoomSlot] = m_opticWorldSrv;
                    m_opticScopeSubstFrame++;
                    m_stats.opticScopeSubst++;
                }
            }
            if (s == kVS && m_vs && m_vs->waterFluidSlot >= 0 && static_cast<UINT>(m_vs->waterFluidSlot) < kTableSrvs)
            {
                const bool valid = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                   m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOutSrv.ptr;
                src[m_vs->waterFluidSlot] = valid ? m_waterFluidOutSrv : g_nullSrv;
            }
            const uint64_t cpuEpoch64 = g_srvCpuEpoch.load(std::memory_order_relaxed);
            if (st.srvTableValid && st.srvTableEpoch == cpuEpoch64 && memcmp(src, st.srvTableSrc, sizeof(src)) == 0)
            {
                st.srvDirty = false;
                m_stats.srvTablesReused++;
                m_stats.srvTablesSame++;
            }
            else
            {
                uint64_t h = 1469598103934665603ull;
                for (UINT i = 0; i < kTableSrvs; i++)
                    h = (h ^ src[i].ptr) * 0x9E3779B97F4A7C15ull;
                h ^= h >> 32;
                const uint64_t stamp = (static_cast<uint64_t>(m_srvCacheSerial) << 32) | static_cast<uint32_t>(cpuEpoch64);
                const size_t base = static_cast<size_t>(h) & (kSrvCacheSlots - 1);
                D3D12_GPU_DESCRIPTOR_HANDLE hitGpu{};
                for (size_t p = 0; p < 2; p++)
                {
                    const size_t idx = (base + p) & (kSrvCacheSlots - 1);
                    if (m_srvCacheTags[idx].stamp == stamp && m_srvCacheTags[idx].hash == h &&
                        memcmp(m_srvCacheKeys[idx], src, sizeof(src)) == 0)
                    {
                        hitGpu = m_srvCacheTags[idx].gpu;
                        break;
                    }
                }
                if (hitGpu.ptr)
                {
                    if (st.srvTable.ptr != hitGpu.ptr)
                    {
                        m_list->SetGraphicsRootDescriptorTable(kRootSrv[s], hitGpu);
                        st.srvTable = hitGpu;
                        st.srvApplied = kTableSrvs;
                    }
                    else
                        m_stats.srvTablesSame++;
                    memcpy(st.srvTableSrc, src, sizeof(src));
                    st.srvTableEpoch = cpuEpoch64;
                    st.srvTableValid = true;
                    st.srvDirty = false;
                    m_stats.srvTablesReused++;
                }
                else
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
                    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
                    if (!m_srvRing.TryAlloc(kTableSrvs, cpu, gpu))
                    {
                        PollFence();
                        m_srvRing.Reclaim();
                        while (!m_srvRing.TryAlloc(kTableSrvs, cpu, gpu))
                        {
                            Submit();
                            WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                            PollFence();
                            m_srvRing.Reclaim();
                        }
                    }
                    const UINT count = kTableSrvs;
                    g.dev->CopyDescriptors(1, &cpu, &count, kTableSrvs, src, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    m_list->SetGraphicsRootDescriptorTable(kRootSrv[s], gpu);
                    st.srvTable = gpu;
                    memcpy(st.srvTableSrc, src, sizeof(src));
                    const uint64_t curEpoch64 = g_srvCpuEpoch.load(std::memory_order_relaxed);
                    st.srvTableEpoch = curEpoch64;
                    st.srvTableValid = true;
                    st.srvApplied = kTableSrvs;
                    st.srvDirty = false;
                    m_stats.srvTables++;
                    const uint64_t curStamp = (static_cast<uint64_t>(m_srvCacheSerial) << 32) | static_cast<uint32_t>(curEpoch64);
                    size_t evict = (base + (m_stats.srvTables & 1)) & (kSrvCacheSlots - 1);
                    for (size_t p = 0; p < 2; p++)
                    {
                        const size_t idx = (base + p) & (kSrvCacheSlots - 1);
                        if (m_srvCacheTags[idx].stamp != curStamp)
                        {
                            evict = idx;
                            break;
                        }
                    }
                    m_srvCacheTags[evict] = {curStamp, h, gpu};
                    memcpy(m_srvCacheKeys[evict], src, sizeof(src));
                }
            }
        }
        else
        {
            for (UINT i = 0; i < kTableSrvs; i++)
            {
                if (Srv12* v = st.srv[i])
                    fillBound(i, v);
                else
                    src[i] = g_nullSrv;
                if (cloudViews)
                    src[i] = CloudDescriptor(static_cast<int>(i), src[i]);
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->postParamSlot)
                    src[i] = m_postParamSrv.ptr ? m_postParamSrv : g_nullSrv;
                if (s == kPS && m_ps && m_ps->postParamSlot >= 0 && m_ps->baseMapSlot >= 0 && m_ps->baseMapSlot != m_ps->postParamSlot &&
                    static_cast<int>(i) == m_ps->baseMapSlot && WeaponDofOn() && m_wpnDofFrame == m_frame && m_wpnDofSrv.ptr &&
                    st.srv[m_ps->baseMapSlot] && st.srv[m_ps->baseMapSlot]->info == m_wpnDofSrc && !isBoundOutput(&m_wpnDofTex))
                    src[m_ps->baseMapSlot] = m_wpnDofSrv;
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->paramsSlot)
                    src[i] = (!m_engineCubePass && m_paramsCpu.ptr) ? m_paramsCpu : g_nullSrv;
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->fplusSlot)
                    src[i] = m_fplusCpu.ptr ? m_fplusCpu : g_nullSrv;
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->sssSlot)
                    src[i] = optic1pLit ? m_optic1pSssSrv
                        : ((m_sssFrame == m_frame && !isBoundOutput(&m_sss) && m_sssSrv.ptr) ? m_sssSrv : g_nullSrv);
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->pbrSlot)
                    src[i] = pbrView ? pbrView->cpu : g_nullSrv;
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->pbrEmisSlot)
                    src[i] = pbrEmisCpu;
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->skinLutSlot)
                    src[i] = m_skinLutSrv.ptr ? m_skinLutSrv : g_nullSrv;
                if (s == kPS && m_ps && m_ps->vfogSlot >= 0 && (static_cast<int>(i) == m_ps->vfogSlot || static_cast<int>(i) == m_ps->vfogParamSlot))
                {
                    const bool valid = m_vfogFrame == m_frame && m_rtv[0] && m_rtv[0]->info == m_vfogTarget && m_vfogParamSrv.ptr;
                    if (static_cast<int>(i) == m_ps->vfogSlot)
                        src[i] = valid ? m_vfogSrv : VfogNull3d();
                    else
                        src[i] = valid ? m_vfogParamSrv : g_nullSrv;
                }
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->globalFogRaysSlot)
                {
                    const bool valid = m_globalFogRaysFrame == m_frame && m_rtv[0] && m_rtv[0]->info == m_vfogTarget && m_globalFogRaysSrv.ptr;
                    src[i] = valid ? m_globalFogRaysSrv : g_nullSrv;
                }
                if (s == kPS && m_ps && m_ps->fogVolSlot >= 0 && (static_cast<int>(i) == m_ps->fogVolSlot || static_cast<int>(i) == m_ps->vfogParamSlot))
                {
                    const bool valid = m_vfogLocalFrame == m_frame && m_rtv[0] && m_rtv[0]->info == m_vfogLocalTarget && m_vfogParamSrv.ptr;
                    if (static_cast<int>(i) == m_ps->fogVolSlot)
                        src[i] = valid ? m_vfogLocalSrv : VfogNull3d();
                    else
                        src[i] = valid ? m_vfogParamSrv : g_nullSrv;
                }
                if (s == kPS && m_ps && static_cast<int>(i) == m_ps->fogRaysSlot)
                    src[i] = m_fogRaysActive ? m_fogRaysSrv : g_nullSrv;
                if (s == kPS && m_ps && m_ps->waterShadowSlot >= 0 && static_cast<int>(i) == m_ps->waterShadowSlot)
                {
                    const bool valid = m_waterShadowFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                       m_rtv[0]->info == m_waterShadowTarget && m_waterShadowSrv.ptr;
                    src[i] = valid ? m_waterShadowSrv : g_nullSrv;
                }
                if (wfSlot >= 0 && static_cast<int>(i) == wfSlot)
                {
                    const bool valid = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                       m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOutSrv.ptr;
                    if (!valid && !m_engineCubePass && m_rtv[0] && SceneColourLike(m_rtv[0]->info) &&
                        Gi().on && Gi().waterFluid > 0 && m_zTargetFrame == m_frame)
                        m_stats.waterFluidNullBinds++;
                    src[i] = valid ? m_waterFluidOutSrv : g_nullSrv;
                }
                if (s == kPS && m_ps && m_ps->riverFluidSlot >= 0 && static_cast<int>(i) == m_ps->riverFluidSlot)
                {
                    const bool riverValid = m_riverFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                            m_rtv[0]->info == m_riverFluidTarget && m_riverFluidOutSrv.ptr;
                    const bool oceanValid = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                                            m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOutSrv.ptr;
                    src[i] = riverValid ? m_riverFluidOutSrv : (oceanValid ? m_waterFluidOutSrv : g_nullSrv);
                }
                if (waterFoamLaceSrv && static_cast<int>(i) == m_ps->foamSlot)
                    src[i] = waterFoamLaceSrv->cpu;
                if (waterFoamBubSrv && static_cast<int>(i) == m_ps->foamSecSlot)
                    src[i] = waterFoamBubSrv->cpu;
            }
            if (opticSub)
            {
                src[m_ps->opticZoomSlot] = m_opticWorldSrv;
                m_opticScopeSubstFrame++;
                m_stats.opticScopeSubst++;
            }
            const uint64_t epoch = g_srvCpuEpoch.load(std::memory_order_relaxed);
            if (g_giControl.cpuOpt.load(std::memory_order_relaxed) && st.srvTableValid && st.srvTableEpoch == epoch &&
                memcmp(src, st.srvTableSrc, sizeof(src)) == 0)
            {
                st.srvDirty = false;
                m_stats.srvTablesReused++;
            }
            else
            {
                D3D12_CPU_DESCRIPTOR_HANDLE cpu;
                D3D12_GPU_DESCRIPTOR_HANDLE gpu;
                if (!m_srvRing.TryAlloc(kTableSrvs, cpu, gpu))
                {
                    PollFence();
                    m_srvRing.Reclaim();
                    while (!m_srvRing.TryAlloc(kTableSrvs, cpu, gpu))
                    {
                        Submit();
                        WaitFence(m_srvRing.OldestFence() ? m_srvRing.OldestFence() : g.signaled);
                        PollFence();
                        m_srvRing.Reclaim();
                    }
                }
                const UINT count = kTableSrvs;
                g.dev->CopyDescriptors(1, &cpu, &count, kTableSrvs, src, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                m_list->SetGraphicsRootDescriptorTable(kRootSrv[s], gpu);
                st.srvTable = gpu;
                memcpy(st.srvTableSrc, src, sizeof(src));
                st.srvTableEpoch = g_srvCpuEpoch.load(std::memory_order_relaxed);
                st.srvTableValid = true;
                st.srvApplied = kTableSrvs;
                st.srvDirty = false;
                m_stats.srvTables++;
            }
        }
    }

    samplerEnd = std::min(samplerEnd, kTableSamplers);
    // The water reading CryMT's cube: its sampler is a trilinear clamp of ours (the engine's state for the placeholder was
    // point: the reflection came out in steps on calm water, and the mips need a linear blend).
    const int waterSampler = waterEnv.info && m_ps && m_ps->waterEnvSamplerSlot >= 0 && m_ps->waterEnvSamplerSlot < static_cast<int>(samplerEnd)
                                 ? m_ps->waterEnvSamplerSlot : -1;
    const int envSampler = (envAll.info || st.envAllBound) && s == kPS && m_ps && m_ps->envSamplerSlot >= 0 &&
                           m_ps->envSamplerSlot < static_cast<int>(samplerEnd)
                               ? m_ps->envSamplerSlot : -1;
    const int envCubeSampler = (envSub[0].info || st.envSub0Bound) && s == kPS && m_ps && m_ps->envCubeSamplerSlot >= 0 &&
                               m_ps->envCubeSamplerSlot < static_cast<int>(samplerEnd)
                                   ? m_ps->envCubeSamplerSlot : -1;
    const bool wfActive = m_waterFluidFrame == m_frame && !m_engineCubePass && m_rtv[0] &&
                          m_rtv[0]->info == m_waterFluidTarget && m_waterFluidOutSrv.ptr;
    const bool rfActive = !m_engineCubePass &&
                          ((m_riverFluidFrame == m_frame && m_rtv[0] && m_rtv[0]->info == m_riverFluidTarget && m_riverFluidOutSrv.ptr) ||
                           wfActive);
    const int wfSamplerRaw = s == kPS && m_ps ? m_ps->waterFluidSamplerSlot
                                              : (s == kVS && m_vs ? m_vs->waterFluidSamplerSlot : -1);
    const int wfSampler = wfActive && wfSamplerRaw >= 0 && wfSamplerRaw < static_cast<int>(samplerEnd) ? wfSamplerRaw : -1;
    const int rfSampler = (rfActive && s == kPS && m_ps && m_ps->riverFluidSamplerSlot >= 0 &&
                           m_ps->riverFluidSamplerSlot < static_cast<int>(samplerEnd))
                              ? m_ps->riverFluidSamplerSlot : -1;
    const int foamSampler = (wfActive && s == kPS && m_ps && m_waterFoamLaceView &&
                             m_ps->foamSamplerSlot >= 0 && m_ps->foamSamplerSlot < static_cast<int>(samplerEnd))
                                ? m_ps->foamSamplerSlot : -1;
    const int foamSecSampler = (wfActive && s == kPS && m_ps && m_waterFoamBubblesView &&
                                m_ps->foamSecSamplerSlot >= 0 && m_ps->foamSecSamplerSlot < static_cast<int>(samplerEnd))
                                   ? m_ps->foamSecSamplerSlot : -1;
    const int cloudNoiseSampler = (s == kPS && m_ps && m_cloudParamSrvNow && m_cloudNoiseView &&
                                   m_ps->cloudNoiseSamplerSlot >= 0 && m_ps->cloudNoiseSamplerSlot < static_cast<int>(samplerEnd))
                                      ? m_ps->cloudNoiseSamplerSlot : -1;
    if (s == kPS && m_ps && (m_ps->foamSamplerSlot >= 0 || m_ps->foamSecSamplerSlot >= 0))
        st.samplerDirty = true;
    if (waterSampler >= 0 || envSampler >= 0 || envCubeSampler >= 0 || wfSampler >= 0 || rfSampler >= 0 || foamSampler >= 0 || foamSecSampler >= 0 || cloudNoiseSampler >= 0)
    {
        st.samplerDirty = true;
        if (cloudNoiseSampler >= 0 && !m_cloudNoiseWrapSampler.ptr)
        {
            m_cloudNoiseWrapSampler = g_samplerCpu.Alloc();
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            sd.MaxAnisotropy = 1;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sd.MaxLOD = 0.0f;
            g.dev->CreateSampler(&sd, m_cloudNoiseWrapSampler);
        }
        if ((waterSampler >= 0 || envSampler >= 0 || envCubeSampler >= 0 || wfSampler >= 0 || rfSampler >= 0) && !m_trilinearClamp.ptr)
        {
            m_trilinearClamp = g_samplerCpu.Alloc();
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sd.MaxAnisotropy = 1;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            g.dev->CreateSampler(&sd, m_trilinearClamp);
        }
        if (envSampler >= 0)
        {
            static uint64_t seenEnvSamp[16] = {};
            static int seenEnvSampCount = 0;
            const int origF = st.sampler[envSampler] ? static_cast<int>(st.sampler[envSampler]->desc.Filter) : -1;
            const uint64_t pairKey = (static_cast<uint64_t>(static_cast<uint32_t>(envSampler)) << 32) | static_cast<uint32_t>(origF);
            bool found = false;
            for (int i = 0; i < seenEnvSampCount; i++)
                if (seenEnvSamp[i] == pairKey)
                    found = true;
            if (!found && seenEnvSampCount < 16)
            {
                seenEnvSamp[seenEnvSampCount++] = pairKey;
                Log("env PS sampler slot %d: engine filter=%d -> forced D3D12_FILTER_MIN_MAG_MIP_LINEAR (%d)",
                    envSampler, origF, static_cast<int>(D3D12_FILTER_MIN_MAG_MIP_LINEAR));
            }
        }
        if (envCubeSampler >= 0)
        {
            static uint64_t seenEnvCubeSamp[16] = {};
            static int seenEnvCubeSampCount = 0;
            const int origF = st.sampler[envCubeSampler] ? static_cast<int>(st.sampler[envCubeSampler]->desc.Filter) : -1;
            const uint64_t pairKey = (static_cast<uint64_t>(static_cast<uint32_t>(envCubeSampler)) << 32) | static_cast<uint32_t>(origF);
            bool found = false;
            for (int i = 0; i < seenEnvCubeSampCount; i++)
                if (seenEnvCubeSamp[i] == pairKey)
                    found = true;
            if (!found && seenEnvCubeSampCount < 16)
            {
                seenEnvCubeSamp[seenEnvCubeSampCount++] = pairKey;
                Log("env cube PS sampler slot %d: engine filter=%d -> forced D3D12_FILTER_MIN_MAG_MIP_LINEAR (%d)",
                    envCubeSampler, origF, static_cast<int>(D3D12_FILTER_MIN_MAG_MIP_LINEAR));
            }
        }
        if ((foamSampler >= 0 || foamSecSampler >= 0) && !m_trilinearWrap.ptr)
        {
            m_trilinearWrap = g_samplerCpu.Alloc();
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = D3D12_FILTER_ANISOTROPIC;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            sd.MaxAnisotropy = 8;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            g.dev->CreateSampler(&sd, m_trilinearWrap);
        }
        if (wfSampler >= 0 && s == kVS)
        {
            static bool loggedWfVsSamp = false;
            if (!loggedWfVsSamp)
            {
                loggedWfVsSamp = true;
                const int origF = st.sampler[wfSampler] ? static_cast<int>(st.sampler[wfSampler]->desc.Filter) : -1;
                Log("water fluid VS sampler slot %d: engine filter=%d -> forced D3D12_FILTER_MIN_MAG_MIP_LINEAR (%d)",
                    wfSampler, origF, static_cast<int>(D3D12_FILTER_MIN_MAG_MIP_LINEAR));
            }
        }
        if (wfSampler >= 0 && s == kPS)
        {
            static bool loggedWfPsSamp = false;
            if (!loggedWfPsSamp)
            {
                loggedWfPsSamp = true;
                const int origF = st.sampler[wfSampler] ? static_cast<int>(st.sampler[wfSampler]->desc.Filter) : -1;
                Log("water fluid PS sampler slot %d: engine filter=%d -> forced D3D12_FILTER_MIN_MAG_MIP_LINEAR (%d)",
                    wfSampler, origF, static_cast<int>(D3D12_FILTER_MIN_MAG_MIP_LINEAR));
            }
        }
    }
    if (samplerEnd && (st.samplerDirty || samplerEnd > st.samplerApplied))
    {
        SamplerKey key;
        memset(&key, 0, sizeof(key));
        key.count = samplerEnd;
        for (UINT i = 0; i < samplerEnd; i++)
            key.ids[i] = st.sampler[i] ? st.sampler[i]->Id() : 0;
        if (waterSampler >= 0)
            key.ids[waterSampler] = 0xFFFFFFF0u; // m_trilinearClamp
        if (envSampler >= 0)
            key.ids[envSampler] = 0xFFFFFFF0u; // m_trilinearClamp
        if (envCubeSampler >= 0)
            key.ids[envCubeSampler] = 0xFFFFFFF0u; // m_trilinearClamp
        if (wfSampler >= 0)
            key.ids[wfSampler] = 0xFFFFFFF0u; // m_trilinearClamp
        if (rfSampler >= 0)
            key.ids[rfSampler] = 0xFFFFFFF0u; // m_trilinearClamp
        if (foamSampler >= 0)
            key.ids[foamSampler] = 0xFFFFFFF1u; // m_trilinearWrap
        if (foamSecSampler >= 0)
            key.ids[foamSecSampler] = 0xFFFFFFF1u; // m_trilinearWrap
        if (cloudNoiseSampler >= 0)
            key.ids[cloudNoiseSampler] = 0xFFFFFFF2u; // m_cloudNoiseWrapSampler
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        const auto found = m_samplerTables.find(key);
        if (found != m_samplerTables.end())
            gpu = found->second;
        else
        {
            // Tables hold just the samplers the shader reads; the heap holds 2048, so tables are cached for good.
            D3D12_CPU_DESCRIPTOR_HANDLE cpu;
            if (!m_samplerHeap.TryAlloc(samplerEnd, cpu, gpu))
            {
                // Full: start over once the GPU no longer reads any table.
                WaitIdle();
                m_samplerHeap.head = m_samplerHeap.tail = 0;
                m_samplerTables.clear();
                m_stats.samplerResets++;
                m_samplerHeap.TryAlloc(samplerEnd, cpu, gpu);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE src[kTableSamplers];
            for (UINT i = 0; i < samplerEnd; i++)
                src[i] = st.sampler[i] ? st.sampler[i]->cpu : g_defaultSampler;
            if (waterSampler >= 0)
                src[waterSampler] = m_trilinearClamp;
            if (envSampler >= 0)
                src[envSampler] = m_trilinearClamp;
            if (envCubeSampler >= 0)
                src[envCubeSampler] = m_trilinearClamp;
            if (wfSampler >= 0)
                src[wfSampler] = m_trilinearClamp;
            if (rfSampler >= 0)
                src[rfSampler] = m_trilinearClamp;
            if (foamSampler >= 0)
                src[foamSampler] = m_trilinearWrap;
            if (foamSecSampler >= 0)
                src[foamSecSampler] = m_trilinearWrap;
            if (cloudNoiseSampler >= 0)
                src[cloudNoiseSampler] = m_cloudNoiseWrapSampler;
            const UINT count = samplerEnd;
            g.dev->CopyDescriptors(1, &cpu, &count, samplerEnd, src, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            m_samplerTables.emplace(key, gpu);
            m_stats.samplerTables++;
        }
        m_list->SetGraphicsRootDescriptorTable(kRootSampler[s], gpu);
        st.samplerApplied = samplerEnd;
        st.samplerDirty = (waterSampler >= 0 || envSampler >= 0 || envCubeSampler >= 0 || wfSampler >= 0 || rfSampler >= 0 || foamSampler >= 0 || foamSecSampler >= 0 || cloudNoiseSampler >= 0);
    }
}

