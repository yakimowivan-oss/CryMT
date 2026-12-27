// SPDX-License-Identifier: GPL-3.0-only
// Volumetric clouds inside SkyHDR (clean-room adaptation of CryMT-VolumetricClouds-v22.patch).
// Supports:
//  - Modded materials with %CRYMT_VOLUMETRIC_CLOUDS (11 Material Editor sliders have priority in Auto mode).
//  - Stock vanilla SkyHDR without editing sky.mtl / level.pak (16x1 RGBA32F table supplies preset params).
//  - Lightweight 16-step detail=0 pass inside m_engineCubePass (no history / no SV_Target1).
//  - Zero-cost [branch] bypass when clouds are OFF.
    struct CloudSurface
    {
        Rtv12* rtv = nullptr;
        Srv12* srv = nullptr;

        void Drop()
        {
            if (srv) srv->Release();
            if (rtv) rtv->Release();
            srv = nullptr;
            rtv = nullptr;
        }
    };

    struct CloudPreset
    {
        bool enabled;
        float coverage;
        float baseHeight;
        float thickness;
        float density;
        float windSpeed;
        float scale;
        float steps;
        float light;
        float ambient;
        float temporal;
        float rim;
    };

    CloudSurface m_cloudPair[2];
    Srv12* m_cloudParams = nullptr;
    Srv12* m_cloudCubeParams = nullptr;
    Srv12* m_cloudNoiseView = nullptr;
    bool m_cloudNoiseTried = false;
    D3D12_CPU_DESCRIPTOR_HANDLE m_cloudNoiseWrapSampler{};
    Srv12* m_cloudParamSrvNow = nullptr;
    Srv12* m_cloudRead = nullptr;
    Rtv12* m_cloudWrite = nullptr;
    Rtv12* m_cloudSceneRtv = nullptr;
    UINT m_cloudW = 0, m_cloudH = 0, m_cloudIndex = 0;
    uint64_t m_cloudFrame = ~0ull, m_cloudMaskFrame = ~0ull;
    float m_cloudRows[12]{}, m_cloudEye[3]{}, m_cloudTime = 0.0f;
    float m_cloudWind[2]{}, m_cloudWindOffset[2]{}, m_cloudWindDelta[2]{};
    float m_cloudSunTrans = 1.0f;
    uint64_t m_cloudSunTransFrame = ~0ull;
    bool m_cloudCameraValid = false;
    bool m_cloudDrawing = false;
    bool m_cloudCubeActive = false;
    bool m_cloudPassNamed = false;
    bool m_cloudReuse = false;
    unsigned m_cloudMaskLogged = 0;
    uint64_t m_cloudDraws = 0, m_cloudCubeDraws = 0, m_cloudDistSkipped = 0;
    uint64_t m_cloudCubeFrame = ~0ull;
    UINT m_cloudCubeW = 0, m_cloudCubeH = 0;
    uint32_t m_cloudCubeParamHash = 0;
    static inline std::atomic<bool> g_cloudSawMaterialFlag{false};
    static inline std::atomic<bool> g_cloudShaderSeen{false};

    static constexpr UINT kCloudFrameTexels = 16;

    static int CloudEnvInt(const char* name, int fallback)
    {
        char v[32] = {};
        if (!GetEnvironmentVariableA(name, v, sizeof(v)) || !v[0])
            return fallback;
        return atoi(v);
    }

    static float CloudEnvFloat(const char* name, float fallback)
    {
        char v[32] = {};
        if (!GetEnvironmentVariableA(name, v, sizeof(v)) || !v[0])
            return fallback;
        return static_cast<float>(atof(v));
    }

    static int CloudsBaseMode()
    {
        static const int env = [] {
            char v[32] = {};
            if (!GetEnvironmentVariableA("CRYMT_CLOUDS", v, sizeof(v)) || !v[0])
                return -1;
            return std::clamp(atoi(v), 0, 2);
        }();
        if (env >= 0)
            return env;
        return (GiBase().on || g_cloudSawMaterialFlag.load(std::memory_order_relaxed)) ? 1 : 0;
    }

    static int CloudsMode()
    {
        const int live = g_giControl.clouds.load(std::memory_order_relaxed);
        if (live >= 0)
            return std::clamp(live, 0, 2);
        return CloudsBaseMode();
    }

    static int CloudQualityBase()
    {
        static const int env = std::clamp(CloudEnvInt("CRYMT_CLOUDS_QUALITY", 0), 0, 2);
        return env;
    }

    static int CloudQualityMode()
    {
        const int live = g_giControl.cloudQuality.load(std::memory_order_relaxed);
        if (live >= 0)
            return std::clamp(live, 0, 2);
        return CloudQualityBase();
    }

    static float CloudQualityZenithSteps(int q)
    {
        return q <= 0 ? 32.0f : (q >= 2 ? 64.0f : 48.0f);
    }

    static bool CloudLutBase()
    {
        static const bool env = CloudEnvInt("CRYMT_CLOUDS_LUT", 1) != 0;
        return env;
    }

    static bool CloudLutEnabled()
    {
        const int live = g_giControl.cloudLut.load(std::memory_order_relaxed);
        if (live >= 0)
            return live != 0;
        return CloudLutBase();
    }

    static bool CloudFullFrame()
    {
        const int live = g_giControl.cloudFull.load(std::memory_order_relaxed);
        if (live >= 0)
            return live != 0;
        static const int env = CloudEnvInt("CRYMT_CLOUDS_FULL", 0);
        return env != 0;
    }

    static bool CloudHideVanillaEnabled()
    {
        const int live = g_giControl.cloudHideVanilla.load(std::memory_order_relaxed);
        if (live >= 0)
            return live != 0;
        static const int env = CloudEnvInt("CRYMT_CLOUDS_HIDEVANILLA", 1);
        return env != 0;
    }

    static std::string CloudLevelKey(const char* folder)
    {
        std::string s = folder ? folder : "";
        for (char& ch : s)
            ch = (ch == '\\') ? '/' : static_cast<char>(tolower(static_cast<unsigned char>(ch)));
        while (!s.empty() && s.back() == '/')
            s.pop_back();
        const size_t slash = s.find_last_of('/');
        if (slash != std::string::npos)
            s = s.substr(slash + 1);
        return s;
    }

    static CloudPreset CloudPresetForLevel(const char* folder)
    {
        const std::string key = CloudLevelKey(folder);
        if (key == "core")
            return {false, 0.0f, 1400.0f, 2800.0f, 0.0f, 0.0f, 0.83f, 48.0f, 0.74f, 0.80f, 1.0f, 1.0f};
        if (key == "island")
            return {true, 0.45f, 1650.0f, 2600.0f, 2.60f, 11.0f, 0.85f, 48.0f, 0.78f, 0.82f, 1.0f, 1.00f};
        if (key == "village")
            return {true, 0.48f, 1600.0f, 2700.0f, 2.70f, 12.0f, 0.84f, 48.0f, 0.76f, 0.80f, 1.0f, 1.00f};
        if (key == "tank")
            return {true, 0.43f, 1750.0f, 2500.0f, 2.50f, 10.0f, 0.88f, 48.0f, 0.78f, 0.82f, 1.0f, 1.00f};
        if (key == "harbor")
            return {true, 0.62f, 1350.0f, 2900.0f, 3.00f, 15.0f, 0.82f, 48.0f, 0.72f, 0.78f, 1.0f, 0.95f};
        if (key == "rescue")
            return {true, 0.60f, 1400.0f, 2800.0f, 2.90f, 14.0f, 0.83f, 48.0f, 0.73f, 0.80f, 1.0f, 0.95f};
        if (key == "mine")
            return {true, 0.66f, 1300.0f, 3000.0f, 3.10f, 15.0f, 0.80f, 48.0f, 0.70f, 0.76f, 1.0f, 0.90f};
        if (key == "ascension")
            return {true, 0.58f, 1800.0f, 2800.0f, 2.80f, 16.0f, 0.86f, 48.0f, 0.76f, 0.82f, 1.0f, 1.00f};
        if (key == "ice")
            return {true, 0.78f, 1050.0f, 2600.0f, 3.40f, 19.0f, 0.78f, 48.0f, 0.62f, 0.85f, 1.0f, 0.80f};
        if (key == "sphere")
            return {true, 0.76f, 1100.0f, 2700.0f, 3.30f, 18.0f, 0.78f, 48.0f, 0.64f, 0.84f, 1.0f, 0.80f};
        if (key == "fleet")
            return {true, 0.82f, 1000.0f, 3400.0f, 3.80f, 28.0f, 0.74f, 48.0f, 0.55f, 0.72f, 1.0f, 0.75f};
        return {true, 0.55f, 1450.0f, 2800.0f, 2.85f, 13.5f, 0.83f, 48.0f, 0.74f, 0.80f, 1.0f, 1.00f};
    }

    static inline std::string g_cloudLevelName;
    static inline std::mutex g_cloudLevelLock;

    static void SetCloudLevelName(const char* folder)
    {
        std::lock_guard<std::mutex> guard(g_cloudLevelLock);
        g_cloudLevelName = CloudLevelKey(folder);
        g_cloudSawMaterialFlag.store(false, std::memory_order_relaxed);
    }

    static std::string GetCloudLevelName()
    {
        std::lock_guard<std::mutex> guard(g_cloudLevelLock);
        return g_cloudLevelName;
    }

    static CloudPreset EffectiveCloudParams(bool* outOverrideMat = nullptr)
    {
        const int mode = CloudsMode();
        const std::string level = GetCloudLevelName();
        CloudPreset p = CloudPresetForLevel(level.c_str());
        if (mode == 0)
        {
            p.enabled = false;
            if (outOverrideMat) *outOverrideMat = false;
            return p;
        }
        bool overrideMat = (mode == 2);
        if (mode == 2)
            p.enabled = true;
        p.steps = CloudQualityZenithSteps(CloudQualityMode());
        const int dbgSteps = g_giControl.cloudSteps.load(std::memory_order_relaxed);
        if (dbgSteps >= 16)
            p.steps = static_cast<float>(std::clamp(dbgSteps, 16, 128));
        const float cov = g_giControl.cloudCoverage.load(std::memory_order_relaxed);
        const float base = g_giControl.cloudBase.load(std::memory_order_relaxed);
        const float thick = g_giControl.cloudThick.load(std::memory_order_relaxed);
        const float dens = g_giControl.cloudDensity.load(std::memory_order_relaxed);
        const float light = g_giControl.cloudLight.load(std::memory_order_relaxed);
        const float wind = g_giControl.cloudWind.load(std::memory_order_relaxed);
        if (cov >= 0.0f) { p.coverage = std::clamp(cov, 0.0f, 1.0f); overrideMat = true; }
        if (base >= 0.0f) { p.baseHeight = std::clamp(base, 200.0f, 6000.0f); overrideMat = true; }
        if (thick >= 0.0f) { p.thickness = std::clamp(thick, 200.0f, 7000.0f); overrideMat = true; }
        if (dens >= 0.0f) { p.density = std::clamp(dens, 0.0f, 8.0f); overrideMat = true; }
        if (light >= 0.0f) { p.light = std::clamp(light, 0.0f, 3.0f); overrideMat = true; }
        if (wind >= 0.0f) { p.windSpeed = std::clamp(wind, 0.0f, 80.0f); overrideMat = true; }
        if (outOverrideMat) *outOverrideMat = overrideMat;
        return p;
    }

    static bool ShouldHideVanillaClouds()
    {
        if (!CloudHideVanillaEnabled() || !g_cloudShaderSeen.load(std::memory_order_relaxed))
            return false;
        const CloudPreset p = EffectiveCloudParams();
        return p.enabled && p.coverage > 0.001f && p.density > 0.001f;
    }

    // Small CPU mirror of the shader's weather/shape noise to estimate global sun attenuation for RunGlobalFogRays.
    static float CloudFracCpu(float x) { return x - std::floor(x); }
    static float CloudLerpCpu(float a, float b, float t) { return a + (b - a) * t; }
    static float CloudSmoothCpu(float e0, float e1, float x)
    {
        const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }
    static float CloudHashCpu(float n)
    {
        float a = CloudFracCpu(n * 0.1031f);
        a *= a + 33.33f;
        return CloudFracCpu(a * (a + a));
    }
    static float CloudNoiseCpu(float x, float y, float z)
    {
        const float cx = std::floor(x), cy = std::floor(y), cz = std::floor(z);
        float fx = x - cx, fy = y - cy, fz = z - cz;
        fx = fx * fx * (3.0f - 2.0f * fx);
        fy = fy * fy * (3.0f - 2.0f * fy);
        fz = fz * fz * (3.0f - 2.0f * fz);
        const float base = cx + cy * 157.0f + cz * 113.0f;
        const float a00 = CloudHashCpu(base), a10 = CloudHashCpu(base + 1.0f);
        const float a01 = CloudHashCpu(base + 157.0f), a11 = CloudHashCpu(base + 158.0f);
        const float b00 = CloudHashCpu(base + 113.0f), b10 = CloudHashCpu(base + 114.0f);
        const float b01 = CloudHashCpu(base + 270.0f), b11 = CloudHashCpu(base + 271.0f);
        const float n00 = CloudLerpCpu(a00, b00, fz), n10 = CloudLerpCpu(a10, b10, fz);
        const float n01 = CloudLerpCpu(a01, b01, fz), n11 = CloudLerpCpu(a11, b11, fz);
        return CloudLerpCpu(CloudLerpCpu(n00, n01, fy), CloudLerpCpu(n10, n11, fy), fx);
    }
    static float CloudShapeCpu(float x, float y, float z)
    {
        return 0.71f * CloudNoiseCpu(x, y, z) +
               0.29f * CloudNoiseCpu(y * 2.13f + 19.37f, -x * 2.13f + 19.37f, z * 2.13f + 19.37f);
    }

    float CloudSunTransmission()
    {
        const CloudPreset p = EffectiveCloudParams();
        if (!p.enabled || p.coverage <= 0.001f || p.density <= 0.001f || m_giSun[3] < 0.5f)
            return 1.0f;
        if (m_cloudSunTransFrame == m_frame)
            return m_cloudSunTrans;
        m_cloudSunTransFrame = m_frame;
        const float sunZ = m_giSun[2];
        if (sunZ <= 0.03f)
        {
            m_cloudSunTrans = 1.0f;
            return 1.0f;
        }
        const float t0 = std::max((p.baseHeight - m_giCamPos[2]) / sunZ, 0.0f);
        const float t1 = std::max((p.baseHeight + p.thickness - m_giCamPos[2]) / sunZ, t0);
        if (t1 <= t0 + 1.0f)
        {
            m_cloudSunTrans = 1.0f;
            return 1.0f;
        }
        const float windOffX = m_cloudWindOffset[0] * p.windSpeed;
        const float windOffY = m_cloudWindOffset[1] * p.windSpeed;
        const float ext = p.density * 0.001f;
        const float invScale = 1.0f / std::max(p.scale, 0.2f);
        float avgVis = 0.0f;
        static constexpr float kOff[5][2] = {{0.0f, 0.0f}, {900.0f, 0.0f}, {-900.0f, 0.0f}, {0.0f, 900.0f}, {0.0f, -900.0f}};
        const float dt = (t1 - t0) / 10.0f;
        for (int r = 0; r < 5; ++r)
        {
            float tau = 0.0f;
            for (int s = 0; s < 10; ++s)
            {
                const float t = t0 + (static_cast<float>(s) + 0.5f) * dt;
                const float px = m_giCamPos[0] + kOff[r][0] + m_giSun[0] * t;
                const float py = m_giCamPos[1] + kOff[r][1] + m_giSun[1] * t;
                const float pz = m_giCamPos[2] + sunZ * t;
                const float h = (pz - p.baseHeight) / p.thickness;
                if (h <= 0.0f || h >= 1.0f) continue;
                const float wx = (px - windOffX * (1.0f + 0.08f * h)) * invScale;
                const float wy = (py - windOffY * (1.0f + 0.08f * h)) * invScale;
                const float weather = CloudShapeCpu(wx * (1.0f / 5300.0f) + 0.33f, wy * (1.0f / 5300.0f) - 0.07f, 2.08f);
                const float cover = CloudSmoothCpu(0.0f, 0.32f, weather + p.coverage - 0.97f);
                if (cover < 0.01f) continue;
                const float qx = wx * (1.0f / 1350.0f) + h * 0.24f;
                const float qy = wy * (1.0f / 1350.0f) - h * 0.10f;
                const float qz = h * 1.70f + 0.19f;
                const float mass = 0.77f * CloudShapeCpu(qx, qy, qz) +
                                   0.23f * CloudNoiseCpu(qz * 4.12f + 7.5f, qx * 4.12f + 0.6f, qy * 4.12f + 9.4f);
                const float top = CloudLerpCpu(0.30f, 0.99f, cover) * CloudLerpCpu(0.56f, 1.0f, CloudSmoothCpu(0.23f, 0.73f, mass));
                const float baseFloor = std::clamp(0.012f + (0.55f - weather) * 0.055f + (1.0f - cover) * 0.025f, 0.004f, 0.085f);
                const float profile = CloudSmoothCpu(baseFloor, baseFloor + 0.082f, h) * (1.0f - CloudSmoothCpu(top * 0.56f, top, h));
                if (profile < 0.002f) continue;
                const float body = mass - CloudLerpCpu(0.59f, 0.32f, cover) - (1.0f - profile) * 0.22f;
                if (body <= 0.0f) continue;
                tau += CloudSmoothCpu(0.0f, 0.24f, body) * profile * cover * ext * dt;
            }
            avgVis += std::exp(-tau) * 0.78f + std::exp(-tau * 0.30f) * 0.22f;
        }
        m_cloudSunTrans = std::clamp(avgVis * 0.2f, 0.2f, 1.0f);
        return m_cloudSunTrans;
    }

    void UpdateCloudWind(float dt, float* packed)
    {
        float wind[2]{};
        if (!zpass::ReadSceneWind(wind))
            wind[0] = wind[1] = 0.0f;
        const float strength = std::max(std::hypot(wind[0], wind[1]), 6.0f);
        const bool reset = m_cloudFrame == ~0ull || !std::isfinite(dt) || dt < 0.0f;
        const float step = reset ? 0.0f : std::min(dt, 0.25f);
        const float response = reset ? 1.0f : -std::expm1(-5.0f * step);
        for (int i = 0; i < 2; ++i)
        {
            m_cloudWind[i] += (wind[i] / strength - m_cloudWind[i]) * response;
            const float previous = m_cloudWindOffset[i];
            m_cloudWindOffset[i] += m_cloudWind[i] * step;
            m_cloudWindDelta[i] = m_cloudWindOffset[i] - previous;
            packed[i] = m_cloudWindOffset[i];
            packed[i + 2] = m_cloudWindDelta[i];
        }
    }

    bool EnsureCloudParamTex(Srv12*& target)
    {
        if (target)
            return true;
        D3D10_TEXTURE2D_DESC td{};
        td.Width = kCloudFrameTexels;
        td.Height = 1;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.Usage = D3D10_USAGE_DEFAULT;
        td.BindFlags = D3D10_BIND_SHADER_RESOURCE;
        ID3D10Texture2D* tex = nullptr;
        ID3D10ShaderResourceView* srv = nullptr;
        if (SUCCEEDED(CreateTexture2D(&td, nullptr, &tex)))
        {
            CreateShaderResourceView(tex, nullptr, &srv);
            tex->Release();
        }
        if (!srv)
            return false;
        target = static_cast<Srv12*>(srv);
        return true;
    }

    bool EnsureCloudTargets(UINT w, UINT h)
    {
        if (m_cloudW == w && m_cloudH == h && m_cloudParams)
            return true;
        D3D10_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.Usage = D3D10_USAGE_DEFAULT;
        td.BindFlags = D3D10_BIND_RENDER_TARGET | D3D10_BIND_SHADER_RESOURCE;

        CloudSurface pair[2]{};
        for (auto& side : pair)
        {
            ID3D10Texture2D* tex = nullptr;
            ID3D10RenderTargetView* rtv = nullptr;
            ID3D10ShaderResourceView* srv = nullptr;
            if (SUCCEEDED(CreateTexture2D(&td, nullptr, &tex)))
            {
                if (SUCCEEDED(CreateRenderTargetView(tex, nullptr, &rtv)))
                    CreateShaderResourceView(tex, nullptr, &srv);
                tex->Release();
            }
            side.rtv = static_cast<Rtv12*>(rtv);
            side.srv = static_cast<Srv12*>(srv);
            if (!srv)
            {
                for (auto& x : pair) x.Drop();
                return false;
            }
        }
        if (!EnsureCloudParamTex(m_cloudParams))
        {
            for (auto& x : pair) x.Drop();
            return false;
        }
        m_cloudRead = nullptr;
        m_cloudWrite = nullptr;
        Bind(m_cloudSceneRtv, static_cast<Rtv12*>(nullptr));
        for (int i = 0; i < 2; ++i)
        {
            m_cloudPair[i].Drop();
            m_cloudPair[i] = pair[i];
        }
        m_cloudW = w;
        m_cloudH = h;
        m_cloudCameraValid = false;
        m_cloudMaskFrame = ~0ull;
        Log("SkyHDR: cloud reprojection, %ux%u RGBA16F ping-pong", w, h);
        return true;
    }

    void EnsureCloudNoiseLut()
    {
        if (m_cloudNoiseView || m_cloudNoiseTried)
            return;
        m_cloudNoiseTried = true;
        constexpr UINT kN = 128;
        std::vector<uint8_t> lut(static_cast<size_t>(kN) * kN * kN);
        for (UINT z = 0; z < kN; ++z)
        {
            const float sz = static_cast<float>(z < 64 ? static_cast<int>(z) : static_cast<int>(z) - 128);
            for (UINT y = 0; y < kN; ++y)
            {
                const float sy = static_cast<float>(y < 64 ? static_cast<int>(y) : static_cast<int>(y) - 128);
                const size_t row = (static_cast<size_t>(z) * kN + y) * kN;
                for (UINT x = 0; x < kN; ++x)
                {
                    const float sx = static_cast<float>(x < 64 ? static_cast<int>(x) : static_cast<int>(x) - 128);
                    const float h = CloudHashCpu(sx + sy * 157.0f + sz * 113.0f);
                    lut[row + x] = static_cast<uint8_t>(std::clamp(static_cast<int>(lroundf(h * 255.0f)), 0, 255));
                }
            }
        }
        D3D10_TEXTURE3D_DESC td{};
        td.Width = td.Height = td.Depth = kN;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8_UNORM;
        td.Usage = D3D10_USAGE_IMMUTABLE;
        td.BindFlags = D3D10_BIND_SHADER_RESOURCE;
        D3D10_SUBRESOURCE_DATA init{lut.data(), kN, kN * kN};
        ID3D10Texture3D* tex = nullptr;
        ID3D10ShaderResourceView* view = nullptr;
        if (SUCCEEDED(CreateTexture3D(&td, &init, &tex)) && tex)
        {
            if (SUCCEEDED(CreateShaderResourceView(tex, nullptr, &view)) && view)
            {
                m_cloudNoiseView = static_cast<Srv12*>(static_cast<ID3D10ShaderResourceView1*>(view));
                Log("SkyHDR: 128^3 R8 cloud noise LUT ready (2.0 MB)");
            }
            tex->Release();
        }
    }

    static void PackCloudPreset(float* data, const CloudPreset& p, bool overrideMat, bool fullFrame, bool isCubePass, uint64_t frameIdx = 0, bool lutActive = false)
    {
        data[36] = p.coverage;
        data[37] = p.baseHeight;
        data[38] = p.thickness;
        data[39] = p.density;
        data[40] = p.windSpeed;
        data[41] = p.scale;
        data[42] = isCubePass ? 16.0f : p.steps;
        data[43] = isCubePass ? 0.0f : 1.0f; // detailScale
        data[44] = p.light;
        data[45] = p.ambient;
        data[46] = (fullFrame || isCubePass) ? 0.0f : p.temporal;
        data[47] = p.rim;
        data[48] = overrideMat ? 1.0f : 0.0f;
        data[49] = fullFrame ? 1.0f : 0.0f;
        data[50] = isCubePass ? 1.0f : 0.0f;
        data[51] = isCubePass ? 0.0f : 1.0f; // veilScale
        const int q = CloudQualityMode();
        const int dbgSteps = g_giControl.cloudSteps.load(std::memory_order_relaxed);
        data[52] = (fullFrame || isCubePass) ? 0.0f : static_cast<float>((frameIdx >> 2) & 3ull); // 4-refresh IGN cycle
        data[53] = (!isCubePass && dbgSteps >= 16) ? static_cast<float>(std::clamp(dbgSteps, 16, 128)) : 0.0f; // cloudsteps override
        data[54] = isCubePass ? 1.0f : (CloudQualityZenithSteps(q) / 48.0f); // quality scale for modded materials
        data[55] = lutActive ? 1.0f : 0.0f;
    }

    void CloudProjection(float* out) const
    {
        for (int r = 0; r < 3; ++r)
        {
            float x = 0, y = 0, w = 0;
            for (int j = 0; j < 3; ++j)
            {
                const float v = m_giView[r * 4 + j];
                x += v * m_giProj[j * 4];
                y += v * m_giProj[j * 4 + 1];
                w += v * m_giProj[j * 4 + 3];
            }
            out[r] = 0.5f * x + (0.5f + m_giShift[0]) * w;
            out[4 + r] = -0.5f * y + (0.5f + m_giShift[1]) * w;
            out[8 + r] = w;
        }
    }

    bool CloudMainView(const TextureCore* t) const
    {
        if (!t || !m_giInScene || m_pastScene || m_engineCubePass || m_glowList)
            return false;
        if (t->width < 64 || t->height < 64)
            return false;
        if (CryMTIsEditor() && (t->width < 640 || t->height < 360))
            return false;
        return m_numViewports == 1 && m_viewports[0].TopLeftX == 0 && m_viewports[0].TopLeftY == 0 &&
               m_viewports[0].Width == t->width && m_viewports[0].Height == t->height &&
               (!m_sceneExpectW || (m_sceneExpectW == t->width && m_sceneExpectH == t->height));
    }

    bool HasCloudViews() const
    {
        return m_ps && (m_ps->cloudFrameSlot >= 0 || m_ps->cloudMaskSlot >= 0 || m_ps->cloudNoiseSlot >= 0);
    }

    void BeginCloudDraw()
    {
        m_cloudRead = nullptr;
        m_cloudWrite = nullptr;
        m_cloudParamSrvNow = nullptr;
        m_cloudCubeActive = false;
        if (!HasCloudViews())
            return;
        m_stage[kPS].srvDirty = true;
        m_stage[kPS].srvTableValid = false;
        if (!m_rtv[0] || !m_rtv[0]->info || m_rtv[0]->info->buffer)
            return;
        const auto* t = static_cast<const TextureCore*>(m_rtv[0]->info);

        if (m_ps->cloudMaskSlot >= 0)
        {
            const bool compatible = !m_engineCubePass && m_numViewports == 1 &&
                                    (m_ps->cloudMaskPost || (m_cloudSceneRtv && m_rtv[0]->info == m_cloudSceneRtv->info));
            if (compatible && m_cloudMaskFrame == m_frame && m_cloudPair[m_cloudIndex].srv)
                m_cloudRead = m_cloudPair[m_cloudIndex].srv;
            const bool isFog = m_ps->vfogSlot >= 0;
            const unsigned role = m_ps->cloudMaskPost ? 2 : (isFog ? 1 : 0);
            const unsigned bit = 1u << (role * 2 + (m_cloudRead ? 1 : 0));
            if (!m_engineCubePass && !(m_cloudMaskLogged & bit))
            {
                m_cloudMaskLogged |= bit;
                Log("SkyHDR cloud mask: %s, frame %llu, sky frame %llu, target %ux%u, %s",
                    m_ps->cloudMaskPost ? "shafts" : (isFog ? "fog" : "stars"),
                    static_cast<unsigned long long>(m_frame), static_cast<unsigned long long>(m_cloudMaskFrame),
                    t->width, t->height, m_cloudRead ? "bound" : "unavailable");
            }
            return;
        }

        // PIX marker for exact GPU timing A/B (OFF vs 1/4 vs Full frame).
        g_cloudShaderSeen.store(true, std::memory_order_relaxed);
        if (!m_cloudPassNamed)
        {
            PassName(m_engineCubePass ? "CryMT SkyHDR cube" : "CryMT SkyHDR");
            m_cloudPassNamed = true;
        }

        if (m_ps->cloudMaterialFlag)
            g_cloudSawMaterialFlag.store(true, std::memory_order_relaxed);
        bool overrideMat = false;
        const CloudPreset preset = EffectiveCloudParams(&overrideMat);
        if (!preset.enabled)
            return;
        const bool wantLut = CloudLutEnabled();
        if (wantLut)
            EnsureCloudNoiseLut();
        const bool lutActive = wantLut && m_cloudNoiseView != nullptr;

        if (m_engineCubePass)
        {
            if (static_cast<UINT>(m_ps->cloudFrameSlot) >= kTableSrvs || static_cast<UINT>(m_ps->cloudHistorySlot) >= kTableSrvs)
                return;
            if (!EnsureCloudParamTex(m_cloudCubeParams))
                return;
            float data[kCloudFrameTexels * 4]{};
            data[0] = static_cast<float>(t->width);
            data[1] = static_cast<float>(t->height);
            data[2] = 0.0f;
            data[3] = 7492.0f;
            data[7] = -1.0f; // no history
            data[32] = m_cloudWindOffset[0];
            data[33] = m_cloudWindOffset[1];
            PackCloudPreset(data, preset, overrideMat, true, true, 0, lutActive);
            uint32_t ph = 2166136261u;
            const auto* pb = reinterpret_cast<const uint8_t*>(data + 36);
            for (size_t i = 0; i < 20 * sizeof(float); ++i)
                ph = (ph ^ pb[i]) * 16777619u;
            if (m_cloudCubeFrame != m_frame || m_cloudCubeW != t->width || m_cloudCubeH != t->height || m_cloudCubeParamHash != ph)
            {
                UpdateSubresource(m_cloudCubeParams->resource, 0, nullptr, data, sizeof(data), sizeof(data));
                m_cloudCubeFrame = m_frame;
                m_cloudCubeW = t->width;
                m_cloudCubeH = t->height;
                m_cloudCubeParamHash = ph;
            }
            m_cloudParamSrvNow = m_cloudCubeParams;
            m_cloudCubeActive = true;
            m_cloudCubeDraws++;
            return;
        }

        if (!CloudMainView(t))
            return;
        if (!m_ps->writesTarget1 || m_rtv[1] || !m_dsv || !m_dsv->info || m_dsv->info->buffer ||
            static_cast<UINT>(m_ps->cloudFrameSlot) >= kTableSrvs || static_cast<UINT>(m_ps->cloudHistorySlot) >= kTableSrvs ||
            !IsMainSceneHdrTarget(t, static_cast<const TextureCore*>(m_dsv->info), m_sceneExpectW, m_sceneExpectH) ||
            !m_giHaveCamera || !EnsureCloudTargets(t->width, t->height))
            return;

        const bool fullFrame = CloudFullFrame();
        if (m_cloudFrame != m_frame)
        {
            float data[kCloudFrameTexels * 4]{};
            float* rows = data + 8;
            CloudProjection(rows);
            const float dt = m_giTime - m_cloudTime;
            bool valid = !fullFrame && m_cloudCameraValid && m_cloudFrame + 1 == m_frame &&
                         m_cloudSceneRtv && m_cloudSceneRtv->info == t && dt >= 0.0f && dt < 0.25f;
            float moved = 0.0f, turn = 0.0f;
            for (int i = 0; i < 3; ++i)
            {
                data[4 + i] = m_giCamPos[i] - m_cloudEye[i];
                moved += data[4 + i] * data[4 + i];
                turn += m_cloudRows[8 + i] * rows[8 + i];
            }
            valid = valid && moved < 2500.0f && turn > 0.88f;
            data[0] = static_cast<float>(t->width);
            data[1] = static_cast<float>(t->height);
            data[2] = static_cast<float>(m_frame & 3);
            data[3] = 7492.0f;
            data[7] = valid ? dt : -1.0f;
            memcpy(data + 20, m_cloudRows, sizeof(m_cloudRows));
            UpdateCloudWind(dt, data + 32);
            PackCloudPreset(data, preset, overrideMat, fullFrame, false, m_frame, lutActive);
            memcpy(m_cloudRows, rows, sizeof(m_cloudRows));
            memcpy(m_cloudEye, m_giCamPos, sizeof(m_cloudEye));
            m_cloudTime = m_giTime;
            m_cloudIndex ^= 1;
            Bind(m_cloudSceneRtv, m_rtv[0]);
            m_cloudFrame = m_frame;
            m_cloudReuse = valid;
            m_cloudCameraValid = false; // Commit in AfterDraw.
            UpdateSubresource(m_cloudParams->resource, 0, nullptr, data, sizeof(data), sizeof(data));
            const FLOAT clear[4]{};
            ClearRenderTargetView(m_cloudPair[m_cloudIndex].rtv, clear);
        }
        if (!m_cloudSceneRtv || m_cloudSceneRtv->info != t)
            return;
        m_cloudWrite = m_cloudPair[m_cloudIndex].rtv;
        m_cloudParamSrvNow = m_cloudParams;
        if (m_cloudReuse && !fullFrame)
            m_cloudRead = m_cloudPair[m_cloudIndex ^ 1].srv;
        m_cloudWrite->info->outputBound++;
        Bind(m_rtv[1], m_cloudWrite);
        m_omDirty = m_psoDirty = true;
        m_cloudDrawing = true;
        m_cloudDraws++;
    }

    void EndCloudDraw()
    {
        if (m_cloudDrawing)
        {
            if (m_rtv[1] == m_cloudWrite && m_cloudWrite)
            {
                m_cloudWrite->info->outputBound--;
                Bind(m_rtv[1], static_cast<Rtv12*>(nullptr));
                m_omDirty = m_psoDirty = true;
            }
            m_cloudDrawing = false;
        }
        m_cloudCubeActive = false;
        m_cloudParamSrvNow = nullptr;
        if (m_cloudPassNamed)
        {
            PassNameEnd();
            m_cloudPassNamed = false;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE CloudDescriptor(int slot, D3D12_CPU_DESCRIPTOR_HANDLE fallback)
    {
        if (slot == m_ps->cloudFrameSlot)
            return m_cloudParamSrvNow ? m_cloudParamSrvNow->cpu : g_nullSrv;
        if (slot == m_ps->cloudHistorySlot || slot == m_ps->cloudMaskSlot)
            return m_cloudRead ? m_cloudRead->cpu : g_nullSrv;
        if (slot == m_ps->cloudNoiseSlot)
            return (m_cloudParamSrvNow && m_cloudNoiseView) ? m_cloudNoiseView->cpu : VfogNull3d();
        return fallback;
    }
