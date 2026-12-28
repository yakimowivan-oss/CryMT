// CryMT D3D12 back end, class Device: the in-game panel (Num/).
// Included inside the class in D3D12Backend.cpp, where this text stood.

    // The panel (CRYMT_GI_KEYS=1, the launcher's in-game keys): tabs of live settings drawn with GDI (Consolas, bold,
    // about 1/60 of the screen height) into a texture when they change, at the left, centred in height. Num/ shows or
    // hides it, Num7 / Num9 the tab, Num8 / Num2 the row, Num4 / Num6 its value -/+ (held: repeats), Num5 its default;
    // Num+ / Num- move the time of day on any tab (CryMT.cpp). A value off its default (the ini's, CryMT's) is orange
    // with a star. One PanelItem per setting: its value an int in lo..hi (toggles 0..1, lists index `names`, scales
    // count steps of `scale`); get / def / set read and write g_giControl (set runs on main, on the keys;
    // GiApplyControl applies the values at present).
    struct PanelItem
    {
        int tab;
        const char* label; // "русский|English"
        int lo, hi, step;
        bool wrap;                // lists and toggles go round, scales stop at their ends
        const char* const* names; // per value "русский|English", or null: the value times `scale` by `format`
        float scale;
        const char* format;
        int (*get)();
        int (*def)();
        void (*set)(int);
        bool mark;                         // highlighted off its default (not the time of day)
        std::string (*text)(bool ru);      // its own text, or null
        bool debugOnly = false;            // shown only when CRYMT_PANEL_DEBUG=1
    };
    static constexpr int kPanelTabs = 8;
    static bool PanelDebugOn()
    {
        static const bool on = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"CRYMT_PANEL_DEBUG", v, 8) && wcscmp(v, L"0") != 0;
        }();
        return on;
    }
    static std::string PanelLang(const char* s, bool ru)
    {
        const char* bar = strchr(s, '|');
        return !bar ? std::string(s) : ru ? std::string(s, bar - s) : std::string(bar + 1);
    }
    // The index of the value nearest v in a row's list of values.
    static int PanelNearest(const int* values, int count, int v)
    {
        int best = 0;
        for (int i = 1; i < count; i++)
            if (abs(values[i] - v) < abs(values[best] - v))
                best = i;
        return best;
    }
    static bool PanelRussian()
    {
        static const bool ru = [] {
            wchar_t v[16] = {};
            if (GetEnvironmentVariableW(L"CRYMT_LANG", v, 16))
            {
                if (_wcsicmp(v, L"ru") == 0)
                    return true;
                if (_wcsicmp(v, L"en") == 0)
                    return false;
            }
            return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN;
        }();
        return ru;
    }
    static const char* PanelTabName(int t)
    {
        static const char* const names[kPanelTabs] = {"GI|GI", "AO|AO", "Воксели|Voxels", "Отражения|Reflections",
                                                      "PBR|PBR", "Вода|Water", "Движок|Engine", "Небо|Sky"};
        return names[t];
    }
    static bool EnvDefaultOn() { return EnvModeBase() == 1; }
    static int BaseParticleOut()
    {
        static const int values[5] = {50, 70, 100, 150, 200};
        const int pct = static_cast<int>(GiBase().particleOutdoor * 100.0f + 0.5f);
        int best = 0;
        for (int i = 1; i < 5; i++)
            if (abs(values[i] - pct) < abs(values[best] - pct))
                best = i;
        return best;
    }
    // The screen-space shadows' reach on the panel (metres): the list's entry nearest a value.
    static constexpr int kSssReaches[6] = {100, 200, 500, 1000, 2000, 4000};
    static constexpr float kSssWeaponThick[5] = {0.005f, 0.02f, 0.05f, 0.1f, 0.2f}; // the panel's list for the weapon and hands
    static constexpr int kGiNears[4] = {30, 40, 50, 62}; // the panel's "GI at full strength up to" (metres; 62: the field's top)
    // The AO page's "Накопление GTAO" index for the ini / environment value: 0 off, 1 0.5, 2 0.7, 3 0.9 (the nearest).
    static int GtaoHistoryIndex(const GiSettings& s)
    {
        if (!s.gtaoHistory)
            return 0;
        return s.gtaoHistoryWeight < 0.6f ? 1 : s.gtaoHistoryWeight < 0.8f ? 2 : 3;
    }
    static int GiNearIndex(float metres)
    {
        int best = 0;
        for (int i = 1; i < 4; i++)
            if (fabsf(static_cast<float>(kGiNears[i]) - metres) < fabsf(static_cast<float>(kGiNears[best]) - metres))
                best = i;
        return best;
    }
    static int SssWeaponIndex(float t)
    {
        int best = 0;
        for (int i = 1; i < 5; i++)
            if (fabsf(kSssWeaponThick[i] - t) < fabsf(kSssWeaponThick[best] - t))
                best = i;
        return best;
    }
    static int SssReachIndex(float metres)
    {
        int best = 0;
        for (int i = 1; i < 6; i++)
            if (fabsf(kSssReaches[i] - metres) < fabsf(kSssReaches[best] - metres))
                best = i;
        return best;
    }
    static const std::vector<PanelItem>& PanelItems()
    {
        static const char* const cloudModeNames[] = {"ВЫКЛ (ВАНИЛЬ)|OFF (VANILLA)", "АВТО (УРОВЕНЬ / МОД)|AUTO (LEVEL / MOD)", "РУЧНОЙ|MANUAL"};
        static const char* const cloudQualityNames[] = {"СРЕДНЕЕ (32-64)|MEDIUM (32-64)", "ВЫСОКОЕ (48-96)|HIGH (48-96)", "УЛЬТРА (64-128)|ULTRA (64-128)"};
        static const char* const cloudNoiseNames[] = {"ПРОЦЕДУРНЫЙ (ЭТАЛОН)|PROCEDURAL (REF)", "3D LUT 128^3 (БЫСТРО)|3D LUT 128^3 (FAST)"};
        static const char* const cloudReprojNames[] = {"1/4 КАДРА (БЫСТРО)|1/4 FRAME (FAST)", "ПОЛНЫЙ КАДР|FULL FRAME"};
        static const char* const cloudVanillaNames[] = {"ОСТАВИТЬ|KEEP", "АВТО-СКРЫТИЕ|AUTO-HIDE"};
        static const char* const fullOpacity[] = {"КАК В ИГРЕ (БЛЕДНЕЮТ)|AS THE GAME (PALE)", "ИСПРАВЛЕНО|FIXED"};
        static const char* const onOff[] = {"ВЫКЛ|OFF", "ВКЛ|ON"};
        static const char* const glowAaModes[] = {"ВЫКЛ|OFF", "ТЕМПОРАЛЬНЫЙ (КЛАМП)|TEMPORAL (CLAMPED)", "ПРОСТРАНСТВЕННЫЙ (БЕЗ ШЛЕЙФОВ)|SPATIAL (NO TRAILS)"};
        static const char* const nearShadows[] = {"SSS ВЕЗДЕ|SSS EVERYWHERE", "1P СТАРЫЕ, МИР SSS|1P OLD, WORLD SSS",
                                                  "1P И ЛИЦА СТАРЫЕ|1P & FACES OLD"};
        static const char* const nearCsModes[] = {"12 ШАГОВ (СТАРЫЕ)|OLD, 12 STEPS", "NEARCS + ДЕНОЙЗЕР|NEARCS + DENOISER",
                                                  "NEARCS (БЕЗ ФИЛЬТРА)|NEARCS (RAW)"};
        static const char* const microShadowModes[4] = {
            "ВЫКЛ|OFF",
            "МИКРО + GTAO|MICRO + GTAO",
            "1P GI ОБЁРТКА (БЕЗОП.)|1P GI WRAP (SAFE)",
            "1P GI ОБЁРТКА (ИСХ.)|1P GI WRAP (RAW)"
        };
        static const char* const nearCsStrs[] = {"50%", "75%", "100%", "125%", "150%"};
        static const int nearCsStrVals[5] = {50, 75, 100, 125, 150};
        static const char* const ao[] = {"SSAO ИГРЫ|GAME'S SSAO", "GTAO"};
        static const char* const leafAo[] = {"GTAO, СЛАБЕЕ НА ЛИСТВЕ|GTAO, WEAKER ON LEAVES", "SSAO ИГРЫ|GAME'S SSAO", "GTAO ЦЕЛИКОМ НА ЛИСТВЕ|GTAO IN FULL ON LEAVES",
                                             "ТОЛЬКО GTAO (SSAO ВЫКЛ)|GTAO ALONE (SSAO OFF)"};
        static const char* const farStr[] = {"50%", "60%", "75%", "100%"};
        static const int farStrs[4] = {50, 60, 75, 100};
        static const char* const gtao1pRadNames[] = {"20 мм|20 mm", "32 мм|32 mm", "50 мм|50 mm", "80 мм|80 mm"};
        static const int gtao1pRadVals[4] = {20, 32, 50, 80};
        static const char* const gtao1pStrNames[] = {"ВЫКЛ|OFF", "65%", "85%", "95%", "110%"};
        static const int gtao1pStrVals[5] = {0, 65, 85, 95, 110};
        static const char* const leafScatter[] = {"ВЫКЛ|OFF", "0.3", "0.6", "0.8"};
        static const char* const crown[] = {"ВЫКЛ (ГОРИЗОНТЫ GTAO)|OFF (GTAO'S HORIZONS)", "РАДИУС 1.0|RADIUS 1.0", "РАДИУС 1.5|RADIUS 1.5", "РАДИУС 2.0|RADIUS 2.0", "РАДИУС 2.5|RADIUS 2.5"};
        static const int crowns[5] = {0, 10, 15, 20, 25};
        static const char* const leafBoost[] = {"70%", "85%", "100%", "115%", "130%"};
        static const int leafBoosts[5] = {70, 85, 100, 115, 130};
        static const char* const grassOcc[] = {"ВЫКЛ|OFF", "25%", "50%", "75%", "100%"};
        static const int grassOccs[5] = {0, 25, 50, 75, 100};
        static const int leafScatters[4] = {0, 30, 60, 80};
        static const char* const gtaoAcc[] = {"ВЫКЛ|OFF", "0.5", "0.7", "0.9"};
        static const char* const contact[] = {"ВЫКЛ|OFF", "СТАРЫЕ, 12 ШАГОВ|OLD, 12 STEPS", "SSS (BEND)"};
        static const char* const sssReach[] = {"100 М|100 M", "200 М|200 M", "500 М|500 M", "1000 М|1000 M", "2000 М|2000 M", "4000 М|4000 M"};
        static const char* const sssWeapon[] = {"КАК МИР|AS THE WORLD", "+2%", "+5%", "+10%", "+20%"}; // a second window, the darker
        static const char* const outdoor[] = {"50%", "70%", "100%", "150%", "200%"};
        static const char* const view[] = {"ВЫКЛ|OFF", "КАРКАС|WIRE", "СПЛОШНОЙ|SOLID"};
        static const char* const probeViewNames[] = {"ВЫКЛ|OFF", "КАСКАД 0 (0.5 М)|CASCADE 0 (0.5 M)", "КАСКАД 1 (1 М)|CASCADE 1 (1 M)",
                                                     "КАСКАД 2 (2 М)|CASCADE 2 (2 M)", "КАСКАД 3 (4 М)|CASCADE 3 (4 M)", "КАСКАД 4 (8 М)|CASCADE 4 (8 M)",
                                                     "ДИСТАНЦИИ (К0)|DISTANCES (C0)"};
        static const char* const geometry[] = {"ВЫКЛ|OFF", "ВКЛ|ON", "ВКЛ + ЛИСТВА|ON + FOLIAGE"};
        static const char* const cellLight[] = {"ОДИН ЦВЕТ|ONE COLOUR", "6 НАПРАВЛЕНИЙ|6 DIRECTIONS"};
        static const char* const pct5[] = {"0%", "25%", "50%", "75%", "100%"};
        static const char* const suitEnv[] = {"x4", "x8", "x16", "x32"};
        static const char* const waterFarSky[] = {"С ЭКРАНА|SCREEN", "КУБКАРТА|CUBE MAP"};
        static const char* const waterBlur[] = {"ВЫКЛ|OFF", "СЛАБОЕ|LOW", "СРЕДНЕЕ|MEDIUM", "СИЛЬНОЕ|HIGH"};
        static const char* const waterFluidModes[] = {"ВЫКЛ|OFF", "ВКЛ|ON", "СИЛЬНЕЕ|STRONG", "ОТЛ: ПРЕПЯТСТВИЯ|DBG: OBSTACLES",
                                                       "ОТЛ: ВОЛНЫ/ВИХРИ|DBG: WAVES/FLOW", "ОТЛ: ПЕНА|DBG: FOAM"};
        static const char* const waterFluidSeaNames[] = {"АВТО (УРОВЕНЬ)|AUTO (LEVEL)", "ШТИЛЬ|CALM", "ВЕТЕР|WINDY", "ШТОРМ|STORM"};
        static const char* const waterFluidSurfNames[] = {"ВЫКЛ|OFF", "ЛЁГКИЙ|LIGHT", "НОРМА|NORMAL", "СИЛЬНЫЙ|STRONG"};
        static const char* const riverStyleNames[] = {"ВАНИЛЬ (АВТОРСКИЙ)|VANILLA (AUTHOR)", "БАЛАНС|BALANCED", "ОКЕАН (БИРЮЗА)|OCEAN (TURQUOISE)"};
        static const char* const waterFluidRangeNames[] = {"32 м|32 m", "48 м|48 m", "64 м|64 m", "96 м|96 m", "128 м|128 m"};
        static const char* const waterFluidStrNames[] = {"50%", "100%", "150%", "200%"};
        static const int waterFluidStrValues[4] = {50, 100, 150, 200};
        static const char* const waterFluidFoamNames[] = {"0%", "50%", "100%", "150%", "200%"};
        static const int waterFluidFoamValues[5] = {0, 50, 100, 150, 200};
        static const char* const waterFluidDampNames[] = {"ДОЛГИЕ|LONG", "НОРМА|NORMAL", "БЫСТРЫЕ|FAST"};
        static const char* const forceRainNames[] = {"ВЫКЛ|OFF", "50%", "100%"};
        static const char* const matSsr[] = {"ВЫКЛ|OFF", "ВКЛ|ON", "ОТЛАДКА (ПОПАДАНИЯ)|DEBUG (HITS)", "ОТЛАДКА ОРУЖИЯ|DEBUG (WEAPON)"};
        static const char* const matSsrRough[] = {"0.3", "0.4", "0.5", "0.6", "0.7", "0.8"};
        static const char* const matSsrEdge[] = {"5%", "10%", "15%", "20%", "25%"};
        static const char* const matSsrEnc[] = {"КАК НА ЭКРАНЕ|AS ON SCREEN", "КАК У КУБКАРТЫ|AS THE CUBE MAP"};
        static const char* const matSsrFirst[] = {"КАК НА ЭКРАНЕ|AS ON SCREEN", "КАК У КУБКАРТЫ|AS THE CUBE MAP", "ФИЗИЧНО (Б)|PHYSICAL (B)", "Б С ПОДЪЁМОМ|B, LIFTED"};
        static const char* const matSsrWeapon[] = {"ВЫКЛ|OFF", "ТОЧНО (ЧТО НА ЭКРАНЕ)|EXACT (ON SCREEN)", "ЭКРАН КАК ЗОНД|SCREEN AS PROBE"};
        static const char* const specShadow[] = {"КАК В ИГРЕ (5%)|GAME'S (5%)", "НЕТ|NONE"};
        static const char* const envSun[] = {"ВИДНО|SHOWN", "СКРЫТО|HIDDEN"};
        static const char* const env[] = {"КАРТЫ ИГРЫ|GAME'S MAPS", "ВОКСЕЛЬНЫЙ КУБ|VOXEL CUBE", "КУБ ДВИЖКА|ENGINE CUBE"};
        static const char* const water[] = {"ПЛАНАРНОЕ|PLANAR", "КУБКАРТА|CUBE MAP", "SSR + КУБКАРТА|SSR + CUBE MAP"};
        static const char* const waterSource[] = {"ВОКСЕЛИ|VOXELS", "ДВИЖОК|ENGINE"};
        static const char* const cubeCull[] = {"КАК В ДВИЖКЕ|ENGINE'S", "НЕТ|NONE", "ОБРАТНОЕ|INVERTED", "ПО ГРАНЯМ|PER FACE"};
        static const char* const cubeMip[] = {"АВТО|AUTO", "0", "1", "2", "3", "4", "5", "6", "7", "8"};
        static const char* const cubeBlend[] = {"ВЫКЛ|OFF", "50%", "25%"};
        static const char* const cubeSize[] = {"64", "128", "256", "512"};
        static const char* const cubeRoomDist[] = {"10% (КАК В ИГРЕ)|10% (GAME'S)", "20%", "30%", "50%", "100%"};
        static const char* const giNear[] = {"30 М (ДО 75)|30 M (TO 75)", "40 М (ДО 100)|40 M (TO 100)", "50 М (ДО 125)|50 M (TO 125)",
                                             "62 М (ДО 155)|62 M (TO 155)"};
        static const char* const giMethod[] = {"СТАНДАРТ (КОНУСЫ)|STANDARD (CONES)", "МАКСИМУМ (ПРОБЫ + КОНУСЫ)|MAXIMUM (PROBES + CONES)"};
        static const char* const cubePicture[] = {"Num4/6: СНЯТЬ|Num4/6: TAKE", "Num4/6: СНЯТЬ|Num4/6: TAKE"};
        static const char* const cubeRate[] = {"АВТО|AUTO", "КАЖДЫЙ КАДР|EVERY FRAME", "РАЗ В 2 КАДРА|EVERY 2ND FRAME", "РАЗ В 3 КАДРА|EVERY 3RD FRAME",
                                               "РАЗ В 4 КАДРА|EVERY 4TH FRAME", "РАЗ В 6 КАДРОВ|EVERY 6TH FRAME", "РАЗ В 8 КАДРОВ|EVERY 8TH FRAME"};
        static const int outdoorValues[5] = {50, 70, 100, 150, 200};
        static const char* const fogGi[] = {"50%", "100%", "150%", "200%"};
        static const int fogGiValues[4] = {50, 100, 150, 200};
        static const char* const fogSun[] = {"ВЫКЛ|OFF", "50%", "100%"};
        static const char* const fogHaze[] = {"ВЫКЛ|OFF", "10%", "20%", "35%", "50%"};
        static const int fogHazeValues[5] = {0, 10, 20, 35, 50};
        static const char* const fogSamples[] = {"1", "4", "8"};
        static const char* const fogVolumes[] = {"ВЫКЛ|OFF", "ВКЛ|ON", "СИЛЬНЕЕ|STRONG"};
        static const char* const ssmsStrNames[] = {"25%", "50%", "75%", "100%", "140%"};
        static const int ssmsStrValues[5] = {25, 50, 75, 100, 140};
        static const char* const ssmsRadNames[] = {"УЗКИЙ|NARROW", "СРЕДНИЙ|MEDIUM", "ШИРОКИЙ|WIDE"};
        static const int ssmsRadValues[3] = {55, 75, 88};
        static const char* const tonemap[] = {"ДВИЖОК|ENGINE", "PBR NEUTRAL", "AGX", "AGX PUNCHY", "ACES FILMIC"};
        static const char* const tonemapToe[] = {"0%", "25%", "50%", "75%", "100%"};
        static const int tonemapToes[5] = {0, 25, 50, 75, 100};
        static const char* const tonemapExposure[] = {"x0.6", "x0.8", "x1", "x1.25", "x1.6"};
        static const int tonemapExposures[5] = {60, 80, 100, 125, 160};
        static const char* const dlssModel[] = {"K (ТРАНСФОРМЕР)|K (TRANSFORMER)", "J", "L (DLSS 4.5)|L (DLSS 4.5)", "M (DLSS 4.5)|M (DLSS 4.5)",
                                                "F (CNN)|F (CNN)", "E (CNN)|E (CNN)"};
        static const char* const aaDebugNames[] = {"ВСЁ ВКЛ|ALL ON", "БЕЗ СДВИГА КАМЕРЫ|NO JITTER", "БЕЗ ВЕКТОРОВ ДВИЖЕНИЯ|NO MOTION VECTORS",
                                                   "БЕЗ ГЛУБИНЫ ВЬЮПОРТА|NO VIEWPORT DEPTH", "ТОЛЬКО СДВИГ|JITTER ONLY",
                                                   "БЕЗ ВОЗВРАТА СДВИГА|NO JITTER GIVEN BACK"};
        static const char* const aaModes[] = {"ВЫКЛ|OFF", "SMAA 1X", "EDGEAA ИГРЫ|GAME'S EDGEAA", "SMAA 1X + EDGEAA", "DLAA", "FSR NATIVE AA", "SMAA T2X", "TAA",
                                              "SMAA: КРАЯ (ОТЛАДКА)|SMAA: EDGES (DEBUG)", "SMAA СЛЕВА, ВЫКЛ СПРАВА|SMAA LEFT, OFF RIGHT",
                                              "TAA: ИСТОРИЯ (ОТЛАДКА)|TAA: HISTORY (DEBUG)"};
        static const char* const dlssCompare[] = {"ВЫКЛ|OFF", "СПРАВА K|RIGHT: K", "СПРАВА J|RIGHT: J", "СПРАВА L|RIGHT: L", "СПРАВА M|RIGHT: M",
                                                  "СПРАВА F|RIGHT: F", "СПРАВА E|RIGHT: E"};
        static const char* const cbufferVegNames[] = {"Движок|Engine", "Без растит.|Skip veg", "Без растит. + запас|Skip veg + pad", "Без узлов|Skip nodes"};
        static const char* const voxBounceNames[] = {"ВЫКЛ|OFF", "15%", "30%", "45%"};
        static const char* const voxFoliageNames[] = {"20%", "25%", "35%", "50%"};
        static const int voxFoliageValues[4] = {20, 25, 35, 50};
        static const char* const specOccNames[] = {"ВЫКЛ|OFF", "ВКЛ|ON", "СИЛЬНОЕ|STRONG"};
        static const std::vector<PanelItem> items = {
            // GI
            {0, "GI|GI", 0, 1, 1, true, onOff, 0, nullptr, [] { return g_giControl.enabled ? 1 : 0; }, [] { return 1; },
             [](int v) { g_giControl.enabled = v != 0; }, true, nullptr},
            {0, "Окклюзия под укрытием|Occlusion under cover", 0, 30, 1, false, nullptr, 0.1f, "x%.1f",
             [] { return static_cast<int>(lroundf(g_giControl.occlusionScale * 10.0f)); }, [] { return 10; },
             [](int v) { g_giControl.occlusionScale = v / 10.0f; }, true, nullptr},
            // half steps x0.0 .. x4.0 (neutral default x1.0)
            {0, "Отражённый свет|Bounce light", 0, 40, 5, false, nullptr, 0.1f, "x%.1f",
             [] { return static_cast<int>(lroundf(g_giControl.bounceScale * 10.0f)); }, [] { return 10; },
             [](int v) { g_giControl.bounceScale = v / 10.0f; }, true, nullptr},
            {0, "На оружии и руках|On weapon and hands", 0, 1, 1, true, onOff, 0, nullptr, [] { return g_giControl.weapon ? 1 : 0; },
             [] { return 1; }, [](int v) { g_giControl.weapon = v != 0; }, true, nullptr},
            {1, "Затенение|Ambient occlusion", 0, 1, 1, true, ao, 0, nullptr,
             [] { const int v = g_giControl.gtao; return v < 0 ? (GiBase().replaceSsao ? 1 : 0) : v; },
             [] { return GiBase().replaceSsao ? 1 : 0; }, [](int v) { g_giControl.gtao = v; }, true, nullptr},
            // GTAO's own history (the user, 2026-11-14: noisy on small objects and leaves while moving; 0.9 swam): off as
            // before (DLAA accumulates the turning pattern), or mixed with the last frame at 0.5 / 0.7 / 0.9.
            {1, "Накопление GTAO|GTAO accumulation", 0, 3, 1, false, gtaoAcc, 0, nullptr,
             [] { const int v = g_giControl.gtaoHistory; return v >= 0 ? std::min(v, 3) : GtaoHistoryIndex(GiBase()); },
             [] { return GtaoHistoryIndex(GiBase()); }, [](int v) { g_giControl.gtaoHistory = v; }, true, nullptr},
            // The radius' growth with the distance (GtaoFar; the user, 2026-11-25: the SSAO shades recesses of far mountains).
            {1, "GTAO вдали (как SSAO)|GTAO far away (as the SSAO)", 0, 1, 1, true, onOff, 0, nullptr, [] { return GtaoFar() > 0 ? 1 : 0; },
             [] { return GtaoFarBase() > 0 ? 1 : 0; }, [](int v) { g_giControl.gtaoFar = v ? (GtaoFarBase() > 0 ? GtaoFarBase() : 8) : 0; }, true, nullptr},
            {1, "Сила GTAO вдали|GTAO far away, strength", 0, 3, 1, false, farStr, 0, nullptr,
             [] { const int v = GtaoFarStrength(); return v <= 55 ? 0 : v <= 67 ? 1 : v <= 87 ? 2 : 3; },
             [] { const int v = Gi().gtaoFarStrength; return v <= 55 ? 0 : v <= 67 ? 1 : v <= 87 ? 2 : 3; }, [](int v) { g_giControl.gtaoFarStrength = farStrs[v]; }, true, nullptr},
            {1, "1P GTAO: радиус|1P GTAO: radius", 0, 3, 1, false, gtao1pRadNames, 0, nullptr,
             [] {
                 const int v = g_giControl.gtao1pRadius.load();
                 const int mm = v > 0 ? v : static_cast<int>(lroundf(GiBase().gtao1pRadius * 1000.0f));
                 return PanelNearest(gtao1pRadVals, 4, mm);
             },
             [] { return PanelNearest(gtao1pRadVals, 4, static_cast<int>(lroundf(GiBase().gtao1pRadius * 1000.0f))); },
             [](int v) { g_giControl.gtao1pRadius = gtao1pRadVals[v]; }, true, nullptr},
            {1, "1P GTAO: сила|1P GTAO: strength", 0, 4, 1, false, gtao1pStrNames, 0, nullptr,
             [] { const int v = g_giControl.gtao1pStr.load(); return PanelNearest(gtao1pStrVals, 5, v >= 0 ? v : 95); },
             [] { return 3; }, [](int v) { g_giControl.gtao1pStr = gtao1pStrVals[v]; }, true, nullptr},
            // Leaves' AO (CRYMT_GI_LEAFAO; the user, 2026-11-26: GTAO flat in leaves against the SSAO).
            {1, "Затенение растительности|Vegetation's occlusion", 0, 3, 1, true, leafAo, 0, nullptr, [] { return LeafAo(); },
             [] { return Gi().leafAo; }, [](int v) { g_giControl.leafAo = v; }, true, nullptr},
            // The weapon, the hands and faces: the old 12-step contact shadows or SSS (GiSettings::sssOldNear; the user, 2026-11-26).
            {1, "Тени на руках, оружии, лицах|Shadows on hands, weapon, faces", 0, 2, 1, true, nearShadows, 0, nullptr,
             [] { const int v = SssOldNear(); return v == 0 ? 0 : (v == 1 ? 1 : 2); },
             [] { const int v = Gi().sssOldNear; return v == 0 ? 0 : (v == 1 ? 1 : 2); },
             [](int v) { g_giControl.sssOldNear = v == 0 ? 0 : (v == 1 ? 1 : 3); }, true,
             nullptr},
            {1, "Ближние тени (NearCS)|Near shadows (NearCS)", 0, 2, 1, true, nearCsModes, 0, nullptr,
             [] { return NearCsMode(); }, [] { return Gi().nearCs; },
             [](int v) { g_giControl.nearCs = v; }, true, nullptr},
            {1, "Сила ближних теней|Near shadows strength", 0, 4, 1, false, nearCsStrs, 0, nullptr,
             [] { return PanelNearest(nearCsStrVals, 5, static_cast<int>(lroundf(NearCsStrength() * 100.0f))); },
             [] { return PanelNearest(nearCsStrVals, 5, Gi().nearCsStr); },
             [](int v) { g_giControl.nearCsStr = nearCsStrVals[v]; }, true, nullptr},
            {1, "Микро-тени (Micro-Shadow)|Micro-shadowing", 0, 3, 1, true, microShadowModes, 0, nullptr,
             [] { return MicroShadowMode(); }, [] { return Gi().microShadow; },
             [](int v) { g_giControl.microShadow = v; }, true, nullptr},
            {1, "Мягкие тени травы (SSS)|Soft grass shadows (SSS)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return SssFoliageOn() ? 1 : 0; }, [] { return Gi().sssFoliage ? 1 : 0; },
             [](int v) { g_giControl.sssFoliage = v; }, true, nullptr},
            {1, "Тени от фонарика и ламп|Flashlight & lamp contact shadows", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return LocalCsOn() ? 1 : 0; }, [] { return Gi().localCs ? 1 : 0; },
             [](int v) { g_giControl.localCs = v; }, true, nullptr},
            // Leaves' occlusion as the engine's SSAO gives it, dark toward the trunk (CRYMT_GI_LEAFCROWN; the user, 2026-11-26:
            // GTAO shaded the crowns evenly, speckled), and its strength (CRYMT_GI_LEAFBOOST).
            {1, "Объём крон (как SSAO)|Crown depth (as the SSAO)", 0, 4, 1, false, crown, 0, nullptr,
             [] { return PanelNearest(crowns, 5, LeafCrown()); }, [] { return PanelNearest(crowns, 5, Gi().leafCrown); },
             [](int v) { g_giControl.leafCrown = crowns[v]; }, true, nullptr},
            {1, "Сила затенения листвы|Leaves' occlusion strength", 0, 4, 1, false, leafBoost, 0, nullptr,
             [] { return PanelNearest(leafBoosts, 5, LeafBoost()); }, [] { return PanelNearest(leafBoosts, 5, Gi().leafBoost); },
             [](int v) { g_giControl.leafBoost = leafBoosts[v]; }, true, nullptr},
            // Grass blades as occluders of the ground (CRYMT_GI_GRASSAO; the user: a dark band at the grass's foot).
            {1, "Трава затеняет землю (GTAO)|Grass occludes the ground (GTAO)", 0, 4, 1, false, grassOcc, 0, nullptr,
             [] { return PanelNearest(grassOccs, 5, GrassOcclusion()); }, [] { return PanelNearest(grassOccs, 5, Gi().grassOcclusion); },
             [](int v) { g_giControl.grassAo = grassOccs[v]; }, true, nullptr},
            // The light among leaves (CRYMT_GI_FOLIAGESCATTER): trees and bushes in the shade went black under the GI.
            {1, "Рассеяние света в листве|Light scattered in leaves", 0, 3, 1, false, leafScatter, 0, nullptr,
             [] {
                 const int v = g_giControl.foliageScatter >= 0 ? g_giControl.foliageScatter.load() : static_cast<int>(lroundf(GiBase().foliageScatter * 100.0f));
                 int best = 0;
                 for (int i = 1; i < 4; i++)
                     if (abs(leafScatters[i] - v) < abs(leafScatters[best] - v))
                         best = i;
                 return best;
             },
             [] {
                 const int v = static_cast<int>(lroundf(GiBase().foliageScatter * 100.0f));
                 int best = 0;
                 for (int i = 1; i < 4; i++)
                     if (abs(leafScatters[i] - v) < abs(leafScatters[best] - v))
                         best = i;
                 return best;
             },
             [](int v) { g_giControl.foliageScatter = leafScatters[v]; }, true, nullptr},
            {1, "Контактные тени|Contact shadows", 0, 2, 1, true, contact, 0, nullptr,
             [] { const int v = g_giControl.contact; return v < 0 ? BaseContact() : v; },
             [] { return BaseContact(); }, [](int v) { g_giControl.contact = v; }, true, nullptr},
            {1, "Дальность SSS|SSS reach", 0, 5, 1, false, sssReach, 0, nullptr,
             [] { const int v = g_giControl.sssReach; return SssReachIndex(v > 0 ? static_cast<float>(v) : GiBase().sssReach); },
             [] { return SssReachIndex(GiBase().sssReach); }, [](int v) { g_giControl.sssReach = kSssReaches[v]; }, true, nullptr},
            {1, "SSS: толщина рук и оружия|SSS: hands and weapon thickness", 0, 4, 1, false, sssWeapon, 0, nullptr,
             [] { const int v = g_giControl.sssWeapon; return v >= 0 ? v : SssWeaponIndex(GiBase().sssWeaponThickness); },
             [] { return SssWeaponIndex(GiBase().sssWeaponThickness); }, [](int v) { g_giControl.sssWeapon = v; }, true, nullptr},
            // How far the GI works in full; it fades out by 2.5 x that and the engine's baked occlusion comes back (the
            // user, Sponza 2026-11-13: "everything far away much lighter" - where the baked occlusion is weak).
            {0, "GI в полную силу до|GI at full strength up to", 0, 3, 1, false, giNear, 0, nullptr,
             [] { const int v = g_giControl.giNear; return v >= 0 ? v : GiNearIndex(GiBase().terrainAoNear); },
             [] { return GiNearIndex(GiBase().terrainAoNear); }, [](int v) { g_giControl.giNear = v; }, true, nullptr},
            // GI v2 (CRYMT_GI_PROBES): 0 = cones only (Standard), 2 = probes bounce + cones shade 0..155 m (Maximum).
            {0, "Метод GI|GI method", 0, 1, 1, true, giMethod, 0, nullptr,
             [] { const int v = g_giControl.probes < 0 ? GiBase().probes : g_giControl.probes.load(); return v == 0 ? 0 : 1; },
             [] { return GiBase().probes == 0 ? 0 : 1; }, [](int v) { g_giControl.probes = v ? 2 : 0; }, true, nullptr},
            {0, "GI на дыме и пыли|GI on smoke and dust", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.particles; return v < 0 ? (GiBase().particlesGi ? 1 : 0) : v; },
             [] { return GiBase().particlesGi ? 1 : 0; }, [](int v) { g_giControl.particles = v; }, true, nullptr},
            {0, "Дым снаружи темнее|Smoke darker outdoors", 0, 4, 1, true, outdoor, 0, nullptr,
             [] {
                 const int v = g_giControl.particleOut;
                 if (v < 0)
                     return BaseParticleOut();
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(outdoorValues[i] - v) < abs(outdoorValues[best] - v))
                         best = i;
                 return best;
             },
             [] { return BaseParticleOut(); }, [](int v) { g_giControl.particleOut = outdoorValues[v]; }, true, nullptr},
            // Volumetric fog, stage 1 (RunVfog): the engine's fog darkened where the GI sees shade (rooms, under cover).
            {0, "GI в тумане|GI in the fog", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.vfog; return v < 0 ? std::min(GiBase().vfog, 1) : std::min(v, 1); },
             [] { return std::min(GiBase().vfog, 1); }, [](int v) { g_giControl.vfog = v; }, true, nullptr},
            {0, "Сила GI в тумане|GI strength in the fog", 0, 3, 1, false, fogGi, 0, nullptr,
             [] {
                 const int v = g_giControl.vfogGi >= 0 ? g_giControl.vfogGi.load() : static_cast<int>(GiBase().vfogGi * 100.0f + 0.5f);
                 int best = 0;
                 for (int i = 1; i < 4; i++)
                     if (abs(fogGiValues[i] - v) < abs(fogGiValues[best] - v))
                         best = i;
                 return best;
             },
             [] {
                 const int v = static_cast<int>(GiBase().vfogGi * 100.0f + 0.5f);
                 int best = 0;
                 for (int i = 1; i < 4; i++)
                     if (abs(fogGiValues[i] - v) < abs(fogGiValues[best] - v))
                         best = i;
                 return best;
             },
             [](int v) { g_giControl.vfogGi = fogGiValues[v]; }, true, nullptr},
            // Stage 2: the sun's shadow maps in the fog (its haze dark in the shade outdoors too).
            {0, "Тени солнца в тумане|Sun shadows in the fog", 0, 2, 1, true, fogSun, 0, nullptr,
             [] {
                 const int v = g_giControl.vfogSun >= 0 ? g_giControl.vfogSun.load() : static_cast<int>(GiBase().vfogSun * 100.0f + 0.5f);
                 return v <= 25 ? 0 : v <= 75 ? 1 : 2;
             },
             [] {
                 const int v = static_cast<int>(GiBase().vfogSun * 100.0f + 0.5f);
                 return v <= 25 ? 0 : v <= 75 ? 1 : 2;
             },
             [](int v) { g_giControl.vfogSun = v * 50; }, true, nullptr},
            // The sun's shadow samples per cell (smoother shadow edges in the fog, a little more time).
            {0, "Выборки теней в тумане|Fog shadow samples", 0, 2, 1, true, fogSamples, 0, nullptr,
             [] {
                 const int v = g_giControl.vfogSamples >= 0 ? g_giControl.vfogSamples.load() : GiBase().vfogSamples;
                 return v >= 8 ? 2 : v >= 4 ? 1 : 0;
             },
             [] { return GiBase().vfogSamples >= 8 ? 2 : GiBase().vfogSamples >= 4 ? 1 : 0; },
             [](int v) { g_giControl.vfogSamples = v == 2 ? 8 : v == 1 ? 4 : 1; }, true, nullptr},
            // The near air: a haze of its own near the camera (the sun's shafts in a thin fog).
            {0, "Плотность воздуха вблизи|Near air density", 0, 4, 1, false, fogHaze, 0, nullptr,
             [] {
                 const int v = g_giControl.vfogHaze >= 0 ? g_giControl.vfogHaze.load() : static_cast<int>(GiBase().vfogHaze * 100.0f + 0.5f);
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(fogHazeValues[i] - v) < abs(fogHazeValues[best] - v))
                         best = i;
                 return best;
             },
             [] {
                 const int v = static_cast<int>(GiBase().vfogHaze * 100.0f + 0.5f);
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(fogHazeValues[i] - v) < abs(fogHazeValues[best] - v))
                         best = i;
                 return best;
             },
             [](int v) { g_giControl.vfogHaze = fogHazeValues[v]; }, true, nullptr},
            // Its own darkening outdoors (the smoke's row above is the particles' only).
            {0, "Туман снаружи темнее|Fog darker outdoors", 0, 4, 1, true, outdoor, 0, nullptr,
             [] {
                 const int v = g_giControl.vfogOut >= 0 ? g_giControl.vfogOut.load() : static_cast<int>(GiBase().vfogOutdoor * 100.0f + 0.5f);
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(outdoorValues[i] - v) < abs(outdoorValues[best] - v))
                         best = i;
                 return best;
             },
             [] {
                 const int v = static_cast<int>(GiBase().vfogOutdoor * 100.0f + 0.5f);
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(outdoorValues[i] - v) < abs(outdoorValues[best] - v))
                         best = i;
                 return best;
             },
             [](int v) { g_giControl.vfogOut = outdoorValues[v]; }, true, nullptr},
            // Stage 2 (2026-12-08): volumetric GI & sun shadows in local FogVolumes + Screen Space Multiple Scattering (SSMS).
            {0, "Объёмный свет в FogVolume|Volumetric light in FogVolume", 0, 2, 1, true, fogVolumes, 0, nullptr,
             [] { const int v = g_giControl.vfogVolumes; return v < 0 ? std::min(std::max(GiBase().vfogVolumes, 0), 2) : std::min(std::max(v, 0), 2); },
             [] { return std::min(std::max(GiBase().vfogVolumes, 0), 2); }, [](int v) { g_giControl.vfogVolumes = v; }, true, nullptr},
            {0, "Рассеяние в тумане (SSMS)|Fog scattering (SSMS)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.ssms; return v < 0 ? (GiBase().ssms ? 1 : 0) : (v ? 1 : 0); },
             [] { return GiBase().ssms ? 1 : 0; }, [](int v) { g_giControl.ssms = v; }, true, nullptr},
            {0, "Сила SSMS|SSMS strength", 0, 4, 1, false, ssmsStrNames, 0, nullptr,
             [] {
                 const int v = g_giControl.ssmsStrength >= 0 ? g_giControl.ssmsStrength.load() : static_cast<int>(GiBase().ssmsStrength * 100.0f + 0.5f);
                 return PanelNearest(ssmsStrValues, 5, v);
             },
             [] { return PanelNearest(ssmsStrValues, 5, static_cast<int>(GiBase().ssmsStrength * 100.0f + 0.5f)); },
             [](int v) { g_giControl.ssmsStrength = ssmsStrValues[v]; }, true, nullptr},
            {0, "Радиус SSMS|SSMS radius", 0, 2, 1, false, ssmsRadNames, 0, nullptr,
             [] {
                 const int v = g_giControl.ssmsRadius >= 0 ? g_giControl.ssmsRadius.load() : static_cast<int>(GiBase().ssmsRadius * 100.0f + 0.5f);
                 return PanelNearest(ssmsRadValues, 3, v);
             },
             [] { return PanelNearest(ssmsRadValues, 3, static_cast<int>(GiBase().ssmsRadius * 100.0f + 0.5f)); },
             [](int v) { g_giControl.ssmsRadius = ssmsRadValues[v]; }, true, nullptr},
            // Voxels
            {2, "Вид вокселей|Voxel view", 0, 2, 1, true, view, 0, nullptr, [] { return g_giControl.view.load(); }, [] { return 0; },
             [](int v) { g_giControl.view = v; }, true, nullptr},
            {2, "Пробы GI|GI probes", 0, 6, 1, true, probeViewNames, 0, nullptr, [] { return g_giControl.probeView.load(); }, [] { return 0; },
             [](int v) { g_giControl.probeView = v; }, true, nullptr},
            {2, "Геометрия в вокселях|Geometry in voxels", 0, 2, 1, true, geometry, 0, nullptr,
             [] {
                 const int v = g_giControl.geometry;
                 return v >= 0 ? v : GiBase().geometry ? (GiBase().geometryFoliage ? 2 : 1) : 0;
             },
             [] { return GiBase().geometry ? (GiBase().geometryFoliage ? 2 : 1) : 0; }, [](int v) { g_giControl.geometry = v; }, true,
             nullptr},
            // The cells' light (CRYMT_GI_DIRLIGHT): one colour for all directions or 6 directions.
            {2, "Свет ячейки|Cell light", 0, 1, 1, true, cellLight, 0, nullptr,
             [] { const int v = g_giControl.dirLight < 0 ? GiBase().dirLight : g_giControl.dirLight.load(); return v == 0 ? 0 : 1; },
             [] { return GiBase().dirLight == 0 ? 0 : 1; }, [](int v) { g_giControl.dirLight = v ? 2 : 0; }, true, nullptr},
            {2, "2-й отскок GI|GI 2nd bounce", 0, 3, 1, false, voxBounceNames, 0, nullptr,
             [] {
                 const int v = g_giControl.voxBounce >= 0 ? g_giControl.voxBounce.load() : GiBase().voxBounce;
                 return std::min(std::max((v + 7) / 15, 0), 3);
             },
             [] { return std::min(std::max((GiBase().voxBounce + 7) / 15, 0), 3); },
             [](int v) { g_giControl.voxBounce = v * 15; }, true, nullptr},
            {2, "Плотность листвы в вокселях|Voxel foliage opacity", 0, 3, 1, false, voxFoliageNames, 0, nullptr,
             [] {
                 const int p = g_giControl.foliageOpacity >= 0 ? g_giControl.foliageOpacity.load() : static_cast<int>(lroundf(GiBase().foliageOpacity * 100.0f));
                 return PanelNearest(voxFoliageValues, 4, p);
             },
             [] { return PanelNearest(voxFoliageValues, 4, static_cast<int>(lroundf(GiBase().foliageOpacity * 100.0f))); },
             [](int v) { g_giControl.foliageOpacity = voxFoliageValues[v]; }, true, nullptr},
            // Reflections (Tab 3)
            {3, "Отражения|Reflections", 0, 2, 1, true, env, 0, nullptr,
             [] { const int v = g_giControl.env; return v < 0 ? EnvModeBase() : v; }, [] { return EnvModeBase(); },
             [](int v) { g_giControl.env = v; }, true, nullptr},
            {3, "Грань кубкарты рисуется|Cube map face drawn", 0, 6, 1, false, cubeRate, 0, nullptr,
             [] { const int v = g_giControl.envCubeRate; return EnvCubeRateIndex(v >= 0 ? v : EnvCubeRateBase()); },
             [] { return EnvCubeRateIndex(EnvCubeRateBase()); }, [](int v) { g_giControl.envCubeRate = kEnvCubeRates[v]; }, true, nullptr},
            {3, "Отсечение в кубкарте|Cube map culling", 0, 3, 1, true, cubeCull, 0, nullptr, [] { return EngineCubeCull(); },
             [] { return EngineCubeCullBase(); }, [](int v) { g_giControl.envCubeCull = v; }, true, nullptr},
            {3, "Mip кубкарты (отладка)|Cube map mip (debug)", 0, 9, 1, false, cubeMip, 0, nullptr,
             [] { return std::max(g_giControl.envCubeMip.load(), -1) + 1; }, [] { return 0; }, [](int v) { g_giControl.envCubeMip = v - 1; }, true,
             nullptr, true},
            // r_EnvCMResolution, the renderer's int at 0x382E9848 (0 64, 1 128, 2 256, 3 512): the engine makes its cube anew.
            {3, "Размер кубкарты|Cube map size", 0, 3, 1, false, cubeSize, 0, nullptr,
             [] { return std::min(std::max(*reinterpret_cast<const int*>(0x382E9848), 0), 3); }, [] { return 2; },
             [](int v) {
                 char command[48];
                 snprintf(command, sizeof(command), "r_EnvCMResolution %d", v);
                 CryMTConsoleCommand(command);
             },
             true, nullptr},
            {3, "Смешивание граней|Face blending", 0, 2, 1, true, cubeBlend, 0, nullptr, [] { return EngineCubeBlendIndex(EngineCubeBlend()); },
             [] { return EngineCubeBlendIndex(EngineCubeBlendBase()); }, [](int v) { g_giControl.envCubeBlend = v; }, true, nullptr},
            {3, "Сущности в кубкарте|Entities in the cube", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.envCubeEntities; return v < 0 ? EngineCubeEntitiesBase() : v; }, [] { return EngineCubeEntitiesBase(); },
             [](int v) { g_giControl.envCubeEntities = v; }, true, nullptr},
            // The clouds apart from the other entities (the user, 2026-11-14): off by default (cut at the faces' seams,
            // drawn inside rooms).
            {3, "Облака в кубкарте|Clouds in the cube", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.envCubeClouds; return v < 0 ? EngineCubeCloudsBase() : v; }, [] { return EngineCubeCloudsBase(); },
             [](int v) { g_giControl.envCubeClouds = v; }, true, nullptr},
            {3, "Нижняя грань кубкарты|Cube map down face", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.envCubeDown; return v < 0 ? EngineCubeDownBase() : v; }, [] { return EngineCubeDownBase(); },
             [](int v) { g_giControl.envCubeDown = v; }, true, nullptr},
            // Box projection (2026-11-26, the user's stand: level 123): the materials read the cube where their reflected ray
            // leaves the camera's room, its VisArea's box (CryMT.cpp EnvBoxUpdate; on by default, the user 2026-11-26).
            {3, "Проекция по комнате (VisArea)|Box projection (VisArea)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.envBox; return v < 0 ? EnvBoxBase() : v; }, [] { return EnvBoxBase(); },
             [](int v) { g_giControl.envBox = v; }, true, nullptr},
            {3, "Пул проб комнат (VisArea)|Room probe pool (VisArea)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return g_giControl.envPool != 0 ? 1 : 0; }, [] { return 1; },
             [](int v) { g_giControl.envPool = v ? 1 : 0; }, true, nullptr},
            {3, "GI комнаты в кубкарте|Room GI in the cube", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return g_giControl.envRoomGi != 0 ? 1 : 0; }, [] { return 1; },
             [](int v) { g_giControl.envRoomGi = v ? 1 : 0; }, true, nullptr},
            {3, "Контактная резкость бокса|Box contact hardening", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return g_giControl.envContact != 0 ? 1 : 0; }, [] { return 1; },
             [](int v) { g_giControl.envContact = v ? 1 : 0; }, true, nullptr},
            {3, "Параллакс земли (улица, R.z<0)|Ground parallax (outdoor, R.z<0)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return EnvGround(); }, [] { return EnvGroundBase(); },
             [](int v) { g_giControl.envGround = v ? 1 : 0; }, true, nullptr},
            // The objects' view distance in the cube in a room (CryMT.cpp EnvCubeViewDistSet): the engine's recursive passes
            // show a prop to 10 % of its own distance (the stand's far wall tiles missing in the cube).
            {3, "Дальность объектов в кубкарте (в помещении)|Objects' distance in the cube (indoors)", 0, 4, 1, false, cubeRoomDist, 0, nullptr,
             [] { const int v = g_giControl.envCubeRoomDist; return EnvCubeRoomDistIndex(v > 0 ? v : EnvCubeRoomDistBase()); },
             [] { return EnvCubeRoomDistIndex(EnvCubeRoomDistBase()); }, [](int v) { g_giControl.envCubeRoomDist = kEnvCubeRoomDists[v]; }, true,
             nullptr},
            {3, "Снимок кубкарты (logs\\play)|Cube map picture (logs\\play)", 0, 1, 1, true, cubePicture, 0, nullptr, [] { return 0; },
             [] { return 0; }, [](int) { g_cubeDumpWanted = true; }, false, nullptr, true},
            // SSR on the materials (d3d12/matssr.inc): off / on / debug; its strength; the roughness it reaches to.
            {3, "SSR на материалах|SSR on materials", 0, 3, 1, true, matSsr, 0, nullptr, [] { return MatSsrMode(); },
             [] { return MatSsrBase(); }, [](int v) { g_giControl.matSsr = v; }, true, nullptr},
            {3, "SSR на оружии|SSR on the weapon", 0, 2, 1, true, matSsrWeapon, 0, nullptr, [] { return MatSsrWeapon(); },
             [] { return MatSsrWeaponBase(); }, [](int v) { g_giControl.matSsrWeapon = v; }, true, nullptr},
            {3, "Воксельные отражения (конус)|Voxel cone reflections", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return MatSsrVoxel(); }, [] { return MatSsrVoxelBase(); },
             [](int v) { g_giControl.matSsrVoxel = v ? 1 : 0; }, true, nullptr},
            {3, "Сила SSR материалов|Materials SSR strength", 0, 8, 1, false, nullptr, 0.25f, "x%.2f",
             [] { return std::min(std::max((MatSsrStrength() + 12) / 25, 0), 8); }, [] { return std::min(std::max((MatSsrStrengthBase() + 12) / 25, 0), 8); },
             [](int v) { g_giControl.matSsrStrength = v * 25; }, true, nullptr},
            {3, "SSR до шероховатости|SSR up to roughness", 0, 5, 1, false, matSsrRough, 0, nullptr,
             [] { return std::min(std::max((MatSsrRough() - 25) / 10, 0), 5); }, [] { return std::min(std::max((MatSsrRoughBase() - 25) / 10, 0), 5); },
             [](int v) { g_giControl.matSsrRough = 30 + v * 10; }, true, nullptr},
            {3, "Затухание SSR у краёв экрана|SSR fade at the screen's borders", 0, 4, 1, false, matSsrEdge, 0, nullptr,
             [] { return std::min(std::max((MatSsrEdge() - 3) / 5, 0), 4); }, [] { return std::min(std::max((MatSsrEdgeBase() - 3) / 5, 0), 4); },
             [](int v) { g_giControl.matSsrEdge = 5 + v * 5; }, true, nullptr},
            {3, "Сглаживание SSR|SSR smoothing", 0, 1, 1, true, onOff, 0, nullptr, [] { return MatSsrSmooth(); }, [] { return MatSsrSmoothBase(); },
             [](int v) { g_giControl.matSsrSmooth = v; }, true, nullptr},
            {3, "Яркость SSR (мир без Б)|SSR brightness (world without B)", 0, 1, 1, true, matSsrEnc, 0, nullptr, [] { return MatSsrEnc(); }, [] { return MatSsrEncBase(); },
             [](int v) { g_giControl.matSsrEnc = v; }, true, nullptr, true},
            {3, "Отражения оружия и рук|Weapon and hands reflections", 0, 3, 1, true, matSsrFirst, 0, nullptr, [] { return MatSsrFirst(); },
             [] { return MatSsrFirstBase(); }, [](int v) { g_giControl.matSsrFirst = v; }, true, nullptr, true},
            // A and B (the user's list, 2026-11-25): both on; apart from each other, so A, B, both or none.
            {3, "А: глянец Illum в отражении|A: Illum's gloss in the reflection", 0, 1, 1, true, onOff, 0, nullptr, [] { return GlossEnv(); },
             [] { return GlossEnvBase(); }, [](int v) { g_giControl.glossEnv = v; }, true, nullptr, true},
            {3, "Б: отражения без множителя света|B: reflections without the light factor", 0, 1, 1, true, onOff, 0, nullptr, [] { return MatSsrLightFree(); },
             [] { return MatSsrLightFreeBase(); }, [](int v) { g_giControl.matSsrLightFree = v; }, true, nullptr, true},
            // PBR & Materials (Tab 4)
            // PBR-lite on the materials (fragLib's kPbrLite): all of it, the environment BRDF's strength (grazing sheen on
            // rough surfaces), the lights' highlights in shadow, the sky's sun in the reflection in shade.
            {4, "PBR-lite (блик, Френель, отражение)|PBR-lite (highlight, Fresnel, reflection)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.pbrLite; return v < 0 ? (GiBase().pbrLite ? 1 : 0) : v; },
             [] { return GiBase().pbrLite ? 1 : 0; }, [](int v) { g_giControl.pbrLite = v; }, true, nullptr},
            // The .pbr companions (Sandbox X's imports): their roughness at full precision and AO on Illum.
            {4, "PBR из .pbr (шероховатость, AO)|PBR from .pbr (roughness, AO)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.pbrFiles; return v < 0 ? (PbrFilesOn() ? 1 : 0) : v; },
             [] {
                 wchar_t e[8] = {};
                 return GetEnvironmentVariableW(L"CRYMT_PBR_FILES", e, 8) && wcscmp(e, L"0") == 0 ? 0 : 1;
             },
             [](int v) {
                 g_giControl.pbrFiles = v;
                 if (v && ::CryMTIsEditor())
                     ::CryMTConsoleCommand("crymt_pbrscan");
             },
             true, nullptr},
            {4, "True PBR v2 (.pbr)|True PBR v2 (.pbr)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.truePbr; return v < 0 ? (GiBase().truePbr ? 1 : 0) : v; },
             [] { return GiBase().truePbr ? 1 : 0; }, [](int v) { g_giControl.truePbr = v; }, true, nullptr},
            {4, "PBR и SSS кожи|Skin PBR & SSS", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.skinPbr; return v < 0 ? (GiBase().skinPbr ? 1 : 0) : v; },
             [] { return GiBase().skinPbr ? 1 : 0; }, [](int v) { g_giControl.skinPbr = v; }, true, nullptr},
            {4, "Экранное рассеивание кожи (SSSS)|Skin screen-space SSS", 0, 200, 25, false, nullptr, 1.0f, "%.0f%%",
             [] { const int v = g_giControl.skinSsss; return v < 0 ? GiBase().skinSsss : std::min(std::max(v, 0), 200); },
             [] { return GiBase().skinSsss; }, [](int v) { g_giControl.skinSsss = v; }, true, nullptr},
            {4, "Просвечивание кожи (SSS)|Skin translucency (SSS)", 0, 200, 25, false, nullptr, 1.0f, "%.0f%%",
             [] { return std::min(std::max(g_giControl.skinTrans.load(), 0), 200); },
             [] { return 50; }, [](int v) { g_giControl.skinTrans = v; }, true, nullptr},
            {4, "PBR: свечение (.pbr)|PBR: emissive (.pbr)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return PbrEmisOn() ? 1 : 0; }, [] { return PbrFilesOn() && PbrEmisBase() ? 1 : 0; },
             [](int v) { g_giControl.pbrEmis = v; }, true, nullptr},
            {4, "PBR: яркость свечения (%)|PBR: emissive scale (%)", 0, 500, 25, false, nullptr, 1.0f, "%.0f%%",
             [] { return std::min(PbrEmisScale(), 500); }, [] { return std::min(PbrEmisScaleBase(), 500); },
             [](int v) { g_giControl.pbrEmisScale = v; }, true, nullptr},
            // PBR-lite's parts for Illum's lights (2026-11-19, the PBR agreement; on by default, the user compares).
            {4, "Сохранение энергии (диффуз)|Energy conservation (diffuse)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.pbrEnergy; return v < 0 ? (GiBase().pbrEnergy ? 1 : 0) : v; },
             [] { return GiBase().pbrEnergy ? 1 : 0; }, [](int v) { g_giControl.pbrEnergy = v; }, true, nullptr},
            {4, "Smith G и N.L в блике|Smith G and N.L in highlight", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.pbrSmith; return v < 0 ? (GiBase().pbrSmith ? 1 : 0) : v; },
             [] { return GiBase().pbrSmith ? 1 : 0; }, [](int v) { g_giControl.pbrSmith = v; }, true, nullptr},
            {4, "Френель для каждого света|Fresnel per light", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.pbrLightFresnel; return v < 0 ? (GiBase().pbrLightFresnel ? 1 : 0) : v; },
             [] { return GiBase().pbrLightFresnel ? 1 : 0; }, [](int v) { g_giControl.pbrLightFresnel = v; }, true, nullptr},
            {4, "Форма отражения (EnvBRDF)|Reflection shape (EnvBRDF)", 0, 4, 1, false, pct5, 0, nullptr,
             [] {
                 const int on = g_giControl.pbrEnv < 0 ? (GiBase().pbrEnv ? 1 : 0) : g_giControl.pbrEnv.load();
                 const int v = g_giControl.envShape < 0 ? GiBase().envShape : g_giControl.envShape.load();
                 return on ? std::min(std::max((v + 12) / 25, 0), 4) : 0;
             },
             [] { return GiBase().pbrEnv ? std::min(std::max((GiBase().envShape + 12) / 25, 0), 4) : 0; },
             [](int v) {
                 g_giControl.pbrEnv = v > 0 ? 1 : 0; // 0 %: the shape off (the horizon too)
                 g_giControl.envShape = v * 25;
             },
             true, nullptr},
            {4, "Затенение кубкарты (GI AO)|Cubemap specular occlusion", 0, 2, 1, true, specOccNames, 0, nullptr,
             [] { const int v = g_giControl.matSsrSpecOcc; return v < 0 ? 1 : std::min(v, 2); }, [] { return 1; },
             [](int v) { g_giControl.matSsrSpecOcc = v; }, true, nullptr},
            // The nanosuit's (Cloth with anisotropic specular) environment reflection, times its base.
            {4, "Отражение нанокостюма|Nanosuit reflection", 0, 3, 1, false, suitEnv, 0, nullptr,
             [] { const int v = g_giControl.suitEnv; return v < 0 ? GiBase().suitEnv : std::min(v, 3); },
             [] { return GiBase().suitEnv; }, [](int v) { g_giControl.suitEnv = v; }, true, nullptr},
            {4, "Блик в тени|Highlight in shadow", 0, 1, 1, true, specShadow, 0, nullptr,
             [] { const int v = g_giControl.specShadow; return v < 0 ? (GiBase().specShadow ? 1 : 0) : v; },
             [] { return GiBase().specShadow ? 1 : 0; }, [](int v) { g_giControl.specShadow = v; }, true, nullptr},
            {4, "Солнце в отражении в тени|Sun in the reflection in shade", 0, 1, 1, true, envSun, 0, nullptr,
             [] { const int v = g_giControl.envSun; return v < 0 ? (GiBase().envSun ? 1 : 0) : v; },
             [] { return GiBase().envSun ? 1 : 0; }, [](int v) { g_giControl.envSun = v; }, true, nullptr},
            {4, "На всех материалах|On every material", 0, 1, 1, true, onOff, 0, nullptr, [] { return g_giControl.envAll ? 1 : 0; },
             [] { return 1; }, [](int v) { g_giControl.envAll = v != 0; }, true, nullptr},
            {4, "Материалы со своей картой|Materials with a map", 0, 16, 1, false, nullptr, 0.5f, "x%.1f",
             [] { return static_cast<int>(lroundf(g_giControl.envOwnScale * 2.0f)); }, [] { return 2; },
             [](int v) { g_giControl.envOwnScale = v / 2.0f; }, true, nullptr},
            {4, "Все материалы|Every material", 0, 16, 1, false, nullptr, 0.5f, "x%.1f",
             [] { return static_cast<int>(lroundf(g_giControl.envAllScale * 2.0f)); }, [] { return 2; },
             [](int v) { g_giControl.envAllScale = v / 2.0f; }, true, nullptr},
            // Water (Tab 5)
            {5, "Отражение воды|Water reflection", 0, 2, 1, true, water, 0, nullptr, [] { return WaterMode(); },
             [] { return WaterModeBase(); },
             [](int v) {
                 g_giControl.waterCube = v;
                 CryMTConsoleCommand(v ? "r_WaterReflections 0" : "r_WaterReflections 1"); // the engine's planar pass
             },
             true, nullptr},
            {5, "Кубкарта воды|Water cube map", 0, 1, 1, true, waterSource, 0, nullptr, [] { return EngineCubeOn() ? 1 : 0; },
             [] { return 1; }, [](int v) { g_giControl.waterSource = v; }, true, nullptr},
            // The water's SSR hit from the blur pyramid by its footprint (the shimmer on bumpy water).
            {5, "Размытие SSR воды|Water SSR blur", 0, 3, 1, false, waterBlur, 0, nullptr, [] { return WaterBlurLevel(); },
             [] { return WaterBlurBase(); }, [](int v) { g_giControl.waterBlur = v; }, true, nullptr},
            {5, "Небо на дальней воде|Sky on far water", 0, 1, 1, true, waterFarSky, 0, nullptr, [] { return WaterFarSky(); },
             [] { return WaterFarSkyBase(); }, [](int v) { g_giControl.waterFarSky = v; }, true, nullptr},
            {5, "Небо в отражении воды|Sky in the water's reflection", 2, 20, 1, false, nullptr, 0.1f, "x%.1f",
             [] { return static_cast<int>(lroundf(WaterSky() * 10.0f)); }, [] { return static_cast<int>(lroundf(WaterSkyBase() * 10.0f)); },
             [](int v) { g_giControl.waterSky = v / 10.0f; }, true, nullptr},
            {5, "Тени солнца на воде|Sun shadows on water", 0, 2, 1, false, fogVolumes, 0, nullptr,
             [] { const int v = g_giControl.waterShadow; return v < 0 ? std::min(std::max(GiBase().waterShadow, 0), 2) : std::min(std::max(v, 0), 2); },
             [] { return std::min(std::max(GiBase().waterShadow, 0), 2); }, [](int v) { g_giControl.waterShadow = v; }, true, nullptr},
            {5, "Интерактивная вода (океан и реки)|Interactive water (ocean & rivers)", 0, 5, 1, false, waterFluidModes, 0, nullptr,
             [] { const int v = g_giControl.waterFluid; return v < 0 ? std::min(std::max(GiBase().waterFluid, 0), 5) : std::min(std::max(v, 0), 5); },
             [] { return std::min(std::max(GiBase().waterFluid, 0), 5); }, [](int v) { g_giControl.waterFluid = v; }, true, nullptr},
            {5, "Режим моря|Sea state", 0, 3, 1, false, waterFluidSeaNames, 0, nullptr,
             [] { const int v = g_giControl.waterFluidSea; return v < 0 ? std::min(std::max(GiBase().waterFluidSea, 0), 3) : std::min(std::max(v, 0), 3); },
             [] { return std::min(std::max(GiBase().waterFluidSea, 0), 3); }, [](int v) { g_giControl.waterFluidSea = v; }, true, nullptr},
            {5, "Прибой / накат волн|Shore surf waves", 0, 3, 1, false, waterFluidSurfNames, 0, nullptr,
             [] { const int v = g_giControl.waterFluidSurf; return v < 0 ? std::min(std::max(GiBase().waterFluidSurf, 0), 3) : std::min(std::max(v, 0), 3); },
             [] { return std::min(std::max(GiBase().waterFluidSurf, 0), 3); }, [](int v) { g_giControl.waterFluidSurf = v; }, true, nullptr},
            {5, "Стиль рек и озёр|Rivers & lakes style", 0, 2, 1, false, riverStyleNames, 0, nullptr,
             [] { const int v = g_giControl.riverStyle; return v < 0 ? std::min(std::max(GiBase().riverStyle, 0), 2) : std::min(std::max(v, 0), 2); },
             [] { return std::min(std::max(GiBase().riverStyle, 0), 2); }, [](int v) { g_giControl.riverStyle = v; }, true, nullptr},
            {5, "Размер зоны воды|Water sim range", 0, 4, 1, false, waterFluidRangeNames, 0, nullptr,
             [] { const int v = g_giControl.waterFluidRange; return v < 0 ? std::min(std::max(GiBase().waterFluidRange, 0), 4) : std::min(std::max(v, 0), 4); },
             [] { return std::min(std::max(GiBase().waterFluidRange, 0), 4); }, [](int v) { g_giControl.waterFluidRange = v; }, true, nullptr},
            {5, "Плотная сетка (448x640)|Dense ocean mesh (448x640)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { const int v = g_giControl.waterFluidMesh; return v < 0 ? (GiBase().waterFluidMesh ? 1 : 0) : (v ? 1 : 0); },
             [] { return GiBase().waterFluidMesh ? 1 : 0; }, [](int v) { g_giControl.waterFluidMesh = v; }, true, nullptr},
            {5, "Сила ряби и волн|Water ripples & wave strength", 0, 3, 1, false, waterFluidStrNames, 0, nullptr,
             [] {
                 const int p = g_giControl.waterFluidStrength >= 0 ? g_giControl.waterFluidStrength.load()
                                                                   : static_cast<int>(lroundf(GiBase().waterFluidStrength * 100.0f));
                 return p >= 175 ? 3 : p >= 125 ? 2 : p >= 75 ? 1 : 0;
             },
             [] {
                 const int p = static_cast<int>(lroundf(GiBase().waterFluidStrength * 100.0f));
                 return p >= 175 ? 3 : p >= 125 ? 2 : p >= 75 ? 1 : 0;
             },
             [](int v) { g_giControl.waterFluidStrength = waterFluidStrValues[v]; }, true, nullptr},
            {5, "Вихри и течение|Vorticity & swirls", 0, 4, 1, false, waterFluidFoamNames, 0, nullptr,
             [] {
                 const int p = g_giControl.waterFluidVort >= 0 ? g_giControl.waterFluidVort.load()
                                                               : static_cast<int>(lroundf(GiBase().waterFluidVort * 100.0f));
                 return p >= 175 ? 4 : p >= 125 ? 3 : p >= 75 ? 2 : p >= 25 ? 1 : 0;
             },
             [] {
                 const int p = static_cast<int>(lroundf(GiBase().waterFluidVort * 100.0f));
                 return p >= 175 ? 4 : p >= 125 ? 3 : p >= 75 ? 2 : p >= 25 ? 1 : 0;
             },
             [](int v) { g_giControl.waterFluidVort = waterFluidFoamValues[v]; }, true, nullptr},
            {5, "Пена (плотность и след)|Foam density & trail", 0, 4, 1, false, waterFluidFoamNames, 0, nullptr,
             [] {
                 const int p = g_giControl.waterFluidFoam >= 0 ? g_giControl.waterFluidFoam.load()
                                                               : static_cast<int>(lroundf(GiBase().waterFluidFoam * 100.0f));
                 return p >= 175 ? 4 : p >= 125 ? 3 : p >= 75 ? 2 : p >= 25 ? 1 : 0;
             },
             [] {
                 const int p = static_cast<int>(lroundf(GiBase().waterFluidFoam * 100.0f));
                 return p >= 175 ? 4 : p >= 125 ? 3 : p >= 75 ? 2 : p >= 25 ? 1 : 0;
             },
             [](int v) { g_giControl.waterFluidFoam = waterFluidFoamValues[v]; }, true, nullptr},
            {5, "Затухание волн|Wave damping", 0, 2, 1, false, waterFluidDampNames, 0, nullptr,
             [] { const int v = g_giControl.waterFluidDamp; return v < 0 ? std::min(std::max(GiBase().waterFluidDamp, 0), 2) : std::min(std::max(v, 0), 2); },
             [] { return std::min(std::max(GiBase().waterFluidDamp, 0), 2); }, [](int v) { g_giControl.waterFluidDamp = v; }, true, nullptr},
            {5, "Принудительный дождь|Force rain", 0, 2, 1, false, forceRainNames, 0, nullptr,
             [] {
                 const int v = g_giControl.rainForce.load();
                 if (v < 0)
                     return Gi().rainForce ? 2 : 0;
                 if (v == 0)
                     return 0;
                 return (v == 1 || v >= 75) ? 2 : 1;
             },
             [] { return Gi().rainForce ? 2 : 0; },
             [](int v) { g_giControl.rainForce = (v == 0) ? 0 : (v == 1 ? 50 : 100); }, true, nullptr},
            {5, "Лужи в дождь|Rain puddles", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return RainPuddlesOn() ? 1 : 0; }, [] { return Gi().rainPuddles ? 1 : 0; },
             [](int v) { g_giControl.rainPuddles = v; }, true, nullptr},
            {5, "Капли на визоре|Visor raindrops", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return VisorRainOn() ? 1 : 0; }, [] { return Gi().visorRain ? 1 : 0; },
             [](int v) { g_giControl.visorRain = v; }, true, nullptr},
            {5, "Флора: вариация|Flora color variation", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return FloraVarOn() ? 1 : 0; }, [] { return Gi().floraVar ? 1 : 0; },
             [](int v) { g_giControl.floraVar = v; }, true, nullptr},
            {5, "Флора: влажность|Flora rain sheen", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return FloraWetOn() ? 1 : 0; }, [] { return Gi().floraWet ? 1 : 0; },
             [](int v) { g_giControl.floraWet = v; }, true, nullptr},
            // Engine (Tab 6)
            // The anti-aliasing mode (GiControl.h kAa*): SMAA 1x (d3d12/smaa.inc), the game's edge blur (r_UseEdgeAA), DLAA
            // where DLSS started, FSR where its DLLs load (the jitter, DLSS and FSR stop in the other modes), SMAA's debug
            // views. Live only: the next start has the default again. FSR shows the upscaler the API chose (3.1.5 / 4).
            {6, "Сглаживание|Anti-aliasing", 0, kAaModes - 1, 1, true, aaModes, 0, nullptr, [] { return Dx12AaMode(); },
             [] { return Dx12AaDefault(); },
             [](int v) {
                 // An unavailable mode is passed over in the step's direction (wrapping round the list).
                 const int cur = Dx12AaMode();
                 const int dir = v == (cur + 1) % kAaModes ? 1 : -1;
                 for (int i = 0; i < kAaModes && !Dx12AaAvailable(v); i++)
                     v = (v + dir + kAaModes) % kAaModes;
                 CryMTSetAaMode(v);
             },
             true, [](bool ru) {
                 const int m = Dx12AaMode();
                 std::string t = PanelLang(aaModes[m], ru);
                 if (m == kAaFsr && fsr::ProviderName()[0])
                     t += std::string(" (") + fsr::ProviderName() + ")";
                 return t;
             }},
            // The temporal modes' parts off one at a time (GiControl::aaDebug), to find what the grey flicker in Sandbox X's
            // game mode comes from (2026-11-20).
            {6, "Временной AA: отладка|Temporal AA: debug", 0, 5, 1, true, aaDebugNames, 0, nullptr, [] { return g_giControl.aaDebug.load(); },
             [] { return 0; }, [](int v) { g_giControl.aaDebug = v; }, true, nullptr, true},
            // Transparent materials (decals, glass) keep their opacity under more than 4 lights; lights lost for a few frames
            // at portals kept (LightPrepareHook).
            // The decals themselves (the engine's e_decals, through the console), to compare.
            {6, "Декали|Decals", 0, 1, 1, true, onOff, 0, nullptr, [] { return g_giControl.decals.load(); }, [] { return 1; },
             [](int v) {
                 CryMTConsoleCommand(v ? "e_decals 1" : "e_decals 0");
                 g_giControl.decals = v;
             },
             true, nullptr, true},
            {6, "Декали и стекло при >4 ламп|Decals, glass under >4 lights", 0, 1, 1, true, fullOpacity, 0, nullptr, [] { return CryMTFullOpacity(); },
             [] { return CryMTFullOpacityBase(); }, [](int v) { g_giControl.fullOpacity = v; }, true, nullptr},
            // The glow's halos resolved over time (glow.inc) and TAA's still lines (taa.hlsl), off to compare (2026-11-25).
            {6, "Сглаживание Glow/Emissive|Glow/Emissive AA", 0, 2, 1, true, glowAaModes, 0, nullptr, [] { return GlowAaMode(); },
             [] { return GlowAaBase(); }, [](int v) { g_giControl.glowAa = v; }, true, nullptr},
            {6, "TAA: тонкие линии в покое|TAA: thin still lines", 0, 1, 1, true, onOff, 0, nullptr, [] { return TaaStatic() > 0 ? 1 : 0; },
             [] { return TaaStaticBase() > 0 ? 1 : 0; }, [](int v) { g_giControl.taaStatic = v ? std::max(TaaStaticBase(), 5) : 0; }, true, nullptr},
            {6, "Дебандинг (8-бит)|Sky & dark debanding", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return DebandOn() ? 1 : 0; }, [] { return Gi().deband ? 1 : 0; },
             [](int v) { g_giControl.deband = v; }, true, nullptr},
            {6, "Weapon DOF (1P)|Weapon DOF (1P)", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return WeaponDofOn() ? 1 : 0; }, [] { return Gi().weaponDof ? 1 : 0; },
             [](int v) { g_giControl.weaponDof = v; }, true, nullptr},
            // The last tone curve: the engine's, Khronos PBR Neutral, AgX, AgX punchy, ACES Filmic (kTonemapDecl);
            // toe blends between the game's curve (colour only) and the operator's own curve anchored at 1 - exp(-0.5).
            {6, "Тонмаппинг|Tone mapping", 0, 4, 1, true, tonemap, 0, nullptr, [] { return TonemapMode(); },
             [] { return TonemapBase(); }, [](int v) { g_giControl.tonemap = v; }, true, nullptr},
            {6, "Контраст теней (Toe)|Shadow contrast (Toe)", 0, 4, 1, false, tonemapToe, 0, nullptr,
             [] {
                 const int v = TonemapCurve();
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(tonemapToes[i] - v) < abs(tonemapToes[best] - v))
                         best = i;
                 return best;
             },
             [] {
                 const int v = TonemapCurveBase();
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(tonemapToes[i] - v) < abs(tonemapToes[best] - v))
                         best = i;
                 return best;
             },
             [](int v) { g_giControl.tonemapCurve = tonemapToes[v]; }, true, nullptr},
            {6, "Экспозиция тонмаппинга|Tone mapping exposure", 0, 4, 1, false, tonemapExposure, 0, nullptr,
             [] {
                 const int v = TonemapExposure();
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(tonemapExposures[i] - v) < abs(tonemapExposures[best] - v))
                         best = i;
                 return best;
             },
             [] {
                 const int v = TonemapExposureBase();
                 int best = 0;
                 for (int i = 1; i < 5; i++)
                     if (abs(tonemapExposures[i] - v) < abs(tonemapExposures[best] - v))
                         best = i;
                 return best;
             },
             [](int v) { g_giControl.tonemapExposure = tonemapExposures[v]; }, true, nullptr},
            {6, "Кэш дальних теней|Far shadow cache", 0, 1, 1, true, onOff, 0, nullptr, [] { return g_giControl.gsmCache > 0 ? 1 : 0; },
             [] { const int d = g_giControl.gsmDefault; return d < 0 ? (g_giControl.gsmCache > 0 ? 1 : 0) : d; },
             [](int v) {
                 CryMTConsoleCommand(v ? "e_gsm_cache 1" : "e_gsm_cache 0"); // through the console: the engine's own handling
                 g_giControl.gsmCache = v;
             },
             true, [](bool ru) { return std::string(g_giControl.gsmCache < 0 ? "?" : g_giControl.gsmCache ? (ru ? "ВКЛ" : "ON") : (ru ? "ВЫКЛ" : "OFF")); }},
            {6, "Отсечение растит. (cbuffer)|Vegetation culling (cbuffer)", 0, 3, 1, true, cbufferVegNames, 0, nullptr,
             [] { return CryMTCBufferVegMode(); }, [] { return CryMTCBufferVegBase(); }, [](int v) { g_giControl.cbufferVeg = v; }, true, nullptr, true},
            {6, "DLAA в копиях кадра|DLAA into the frame's copies", 0, 1, 1, true, onOff, 0, nullptr,
             [] { return g_giControl.fixCopies ? 1 : 0; },
             [] {
                 wchar_t t[8] = {};
                 return GetEnvironmentVariableW(L"CRYMT_DLSS_FIXCOPIES", t, 8) && wcscmp(t, L"0") == 0 ? 0 : 1;
             },
             [](int v) { g_giControl.fixCopies = v; }, true, nullptr},
            {6, "Модель DLAA|DLAA model", 0, 5, 1, true, dlssModel, 0, nullptr,
             [] { const int v = g_giControl.dlssPreset; return v < 0 ? dlss::PresetDefaultIndex() : v; },
             [] { return dlss::PresetDefaultIndex(); }, [](int v) { g_giControl.dlssPreset = v; }, true, nullptr},
            // A second DLSS with another model on the right half (each half its own history; DLAA's cost twice).
            {6, "Сравнить модели (слева/справа)|Compare models (left/right)", 0, 6, 1, true, dlssCompare, 0, nullptr,
             [] { return g_giControl.dlssCompare + 1; }, [] { return 0; }, [](int v) { g_giControl.dlssCompare = v - 1; }, true, nullptr, true},
            // Sky & Time (Tab 7)
            {7, "Объёмные облака|Volumetric clouds", 0, 2, 1, true, cloudModeNames, 0, nullptr,
             [] { return CloudsMode(); }, [] { return CloudsBaseMode(); },
             [](int v) { g_giControl.clouds = v; }, true, nullptr},
            {7, "Качество облаков|Cloud quality", 0, 2, 1, false, cloudQualityNames, 0, nullptr,
             [] { return CloudQualityMode(); }, [] { return CloudQualityBase(); },
             [](int v) { g_giControl.cloudQuality = v; }, true, nullptr},
            {7, "Репроекция облаков|Cloud reprojection", 0, 1, 1, true, cloudReprojNames, 0, nullptr,
             [] { return CloudFullFrame() ? 1 : 0; }, [] { return 0; },
             [](int v) { g_giControl.cloudFull = v; }, true, nullptr},
            {7, "Шум объёма облаков|Cloud volume noise", 0, 1, 1, true, cloudNoiseNames, 0, nullptr,
             [] { return CloudLutEnabled() ? 1 : 0; }, [] { return CloudLutBase() ? 1 : 0; },
             [](int v) { g_giControl.cloudLut = v; }, true, nullptr},
            {7, "Ванильные облака|Vanilla clouds", 0, 1, 1, true, cloudVanillaNames, 0, nullptr,
             [] { return CloudHideVanillaEnabled() ? 1 : 0; }, [] { return 1; },
             [](int v) { g_giControl.cloudHideVanilla = v; }, true, nullptr},
            {7, "Покрытие облаками|Cloud coverage", 0, 50, 1, false, nullptr, 2.0f, "%.0f %%",
             [] { return std::clamp(static_cast<int>(lroundf(EffectiveCloudParams().coverage * 50.0f)), 0, 50); },
             [] { return std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).coverage * 50.0f)), 0, 50); },
             [](int v) {
                 const int def = std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).coverage * 50.0f)), 0, 50);
                 g_giControl.cloudCoverage = (v == def) ? -1.0f : (v * 0.02f);
                 if (v != def && CloudsMode() == 0) g_giControl.clouds = 1;
             }, true, nullptr},
            {7, "Высота базы|Cloud base height", 4, 120, 1, false, nullptr, 50.0f, "%.0f m",
             [] { return std::clamp(static_cast<int>(lroundf(EffectiveCloudParams().baseHeight / 50.0f)), 4, 120); },
             [] { return std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).baseHeight / 50.0f)), 4, 120); },
             [](int v) {
                 const int def = std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).baseHeight / 50.0f)), 4, 120);
                 g_giControl.cloudBase = (v == def) ? -1.0f : (v * 50.0f);
                 if (v != def && CloudsMode() == 0) g_giControl.clouds = 1;
             }, true, nullptr},
            {7, "Толщина слоя|Cloud thickness", 4, 140, 2, false, nullptr, 50.0f, "%.0f m",
             [] { return std::clamp(static_cast<int>(lroundf(EffectiveCloudParams().thickness / 50.0f)), 4, 140); },
             [] { return std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).thickness / 50.0f)), 4, 140); },
             [](int v) {
                 const int def = std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).thickness / 50.0f)), 4, 140);
                 g_giControl.cloudThick = (v == def) ? -1.0f : (v * 50.0f);
                 if (v != def && CloudsMode() == 0) g_giControl.clouds = 1;
             }, true, nullptr},
            {7, "Плотность облаков|Cloud density", 0, 80, 2, false, nullptr, 0.1f, "%.1f",
             [] { return std::clamp(static_cast<int>(lroundf(EffectiveCloudParams().density * 10.0f)), 0, 80); },
             [] { return std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).density * 10.0f)), 0, 80); },
             [](int v) {
                 const int def = std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).density * 10.0f)), 0, 80);
                 g_giControl.cloudDensity = (v == def) ? -1.0f : (v * 0.1f);
                 if (v != def && CloudsMode() == 0) g_giControl.clouds = 1;
             }, true, nullptr},
            {7, "Свет солнца в облаках|Cloud sunlight", 0, 30, 1, false, nullptr, 0.1f, "%.2f",
             [] { return std::clamp(static_cast<int>(lroundf(EffectiveCloudParams().light * 10.0f)), 0, 30); },
             [] { return std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).light * 10.0f)), 0, 30); },
             [](int v) {
                 const int def = std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).light * 10.0f)), 0, 30);
                 g_giControl.cloudLight = (v == def) ? -1.0f : (v * 0.1f);
                 if (v != def && CloudsMode() == 0) g_giControl.clouds = 1;
             }, true, nullptr},
            {7, "Скорость ветра облаков|Cloud wind speed", 0, 80, 2, false, nullptr, 1.0f, "%.0f m/s",
             [] { return std::clamp(static_cast<int>(lroundf(EffectiveCloudParams().windSpeed)), 0, 80); },
             [] { return std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).windSpeed)), 0, 80); },
             [](int v) {
                 const int def = std::clamp(static_cast<int>(lroundf(CloudPresetForLevel(GetCloudLevelName().c_str()).windSpeed)), 0, 80);
                 g_giControl.cloudWind = (v == def) ? -1.0f : static_cast<float>(v);
                 if (v != def && CloudsMode() == 0) g_giControl.clouds = 1;
             }, true, nullptr},
            {7, "Время суток|Time of day", 0, 47, 2, true, nullptr, 0, nullptr,
             [] { const float t = g_giControl.timeOfDay; return t < 0 ? 0 : static_cast<int>(lroundf(t * 2.0f)) % 48; },
             [] { return static_cast<int>(lroundf(g_giControl.startTime * 2.0f)) % 48; },
             [](int v) { CryMTSetTimeOfDay(v * 0.5f); }, false,
             [](bool) {
                 const float t = g_giControl.timeOfDay;
                 if (t < 0)
                     return std::string("?");
                 const int minutes = static_cast<int>(t * 60.0f + 0.5f) % (24 * 60);
                 char b[16];
                 snprintf(b, sizeof(b), "%02d:%02d", minutes / 60, minutes % 60);
                 return std::string(b);
             }},
            {7, "Ускоренное время|Fast time", 0, 1, 1, true, onOff, 0, nullptr, [] { return g_giControl.fastTime ? 1 : 0; },
             [] { return 0; }, [](int v) { g_giControl.fastTime = v != 0; }, true, nullptr},
        };
        return items;
    }

    // A key of the panel (main thread, CryMT.cpp's GiHotkeys).
    static void PanelKey(int action)
    {
        GiControl& c = g_giControl;
        if (action == kPanelShow)
        {
            c.panel = !c.panel;
            return;
        }
        if (!c.panel)
            return;
        const int tab = c.tab;
        if (action == kPanelTabPrev || action == kPanelTabNext)
        {
            c.tab = (tab + (action == kPanelTabNext ? 1 : kPanelTabs - 1)) % kPanelTabs;
            return;
        }
        const bool dbg = PanelDebugOn();
        std::vector<const PanelItem*> rows;
        for (const PanelItem& it : PanelItems())
            if (it.tab == tab && (!it.debugOnly || dbg))
                rows.push_back(&it);
        if (rows.empty())
            return;
        const int n = static_cast<int>(rows.size());
        int row = std::min(std::max(c.rows[tab].load(), 0), n - 1);
        if (action == kPanelUp || action == kPanelDown)
        {
            c.rows[tab] = (row + (action == kPanelDown ? 1 : n - 1)) % n;
            return;
        }
        const PanelItem& it = *rows[row];
        int v = it.get();
        if (action == kPanelDefault)
            v = it.def();
        else
        {
            v += action == kPanelMore ? it.step : -it.step;
            const int range = it.hi - it.lo + 1;
            v = it.wrap ? it.lo + ((v - it.lo) % range + range) % range : std::min(std::max(v, it.lo), it.hi);
        }
        it.set(v);
        Log("panel: %s = %d (world frame %llu)", PanelLang(it.label, false).c_str(), v, static_cast<unsigned long long>(::CryMTWorldFrame()));
    }

    static std::wstring Wide(const std::string& s)
    {
        std::wstring w(s.size(), L'\0');
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], static_cast<int>(w.size()));
        w.resize(n > 0 ? n : 0);
        return w;
    }

    // The panel into its texture when it changed. False when there is none.
    bool UpdatePanel(UINT screenW, UINT screenH)
    {
        if (!g_giControl.active || !g_giControl.panel)
            return false;
        const bool ru = PanelRussian();
        const GiSettings& b = GiBase();
        const COLORREF white = RGB(225, 225, 225), dim = RGB(140, 150, 165), changed = RGB(255, 165, 60), title = RGB(250, 210, 90),
                       warn = RGB(240, 90, 80), barColour = RGB(28, 46, 78);
        struct Line
        {
            std::wstring left, right;
            COLORREF lc, rc;
            bool bar; // the selected row's background
        };
        std::vector<Line> lines;
        const int tab = std::min(std::max(g_giControl.tab.load(), 0), kPanelTabs - 1);
        if (g_giControl.pakMismatch.load(std::memory_order_acquire))
            lines.push_back({Wide(std::string("WARNING: ") + g_giControl.pakWarning), L"", warn, warn, false});
        if (g_giControl.numLockOff)
            lines.push_back({Wide(ru ? "NumLock выключен: включите его" : "NumLock is off: turn it on"), L"", warn, warn, false});
        // The tabs: the current one in brackets.
        {
            std::string t = "CryMT ";
            for (int i = 0; i < kPanelTabs; i++)
                t += (i == tab ? "[" : " ") + PanelLang(PanelTabName(i), ru) + (i == tab ? "]" : " ");
            lines.push_back({Wide(t), L"", title, title, false});
        }
        const bool dbg = PanelDebugOn();
        std::vector<const PanelItem*> rows;
        for (const PanelItem& it : PanelItems())
            if (it.tab == tab && (!it.debugOnly || dbg))
                rows.push_back(&it);
        const int totalRows = static_cast<int>(rows.size());
        const int selected = rows.empty() ? -1 : std::min(std::max(g_giControl.rows[tab].load(), 0), totalRows - 1);
        std::vector<std::string> notes;
        if (tab == 0 && !b.on)
            notes.push_back(ru ? "GI выключен в CryMT.ini (GI=1)" : "GI is off in CryMT.ini (GI=1)");
        if (tab == 3 || tab == 4)
        {
            if (!b.on)
                notes.push_back(ru ? "нужен включённый GI" : "they need the GI on");
            notes.push_back(ru ? "не растительность и не террейн" : "not vegetation, terrain");
        }
        if (tab == 5)
            notes.push_back(ru ? "тени, JFA прибой, 2D fluid (океан, реки и озёра)" : "shadows, JFA surf, 2D fluid (ocean, rivers & lakes)");
        if (tab == 6)
            notes.push_back(ru ? "дальние каскады теней перерисовываются реже" : "far shadow cascades redrawn less often");
        if (tab == 7)
        {
            const std::string lvl = GetCloudLevelName();
            const CloudPreset cp = CloudPresetForLevel(lvl.c_str());
            char cbuf[128];
            snprintf(cbuf, sizeof(cbuf), ru ? "Пресет уровня '%s': %s" : "Level preset '%s': %s",
                     lvl.empty() ? "default" : lvl.c_str(),
                     !cp.enabled ? (ru ? "выкл" : "off") : (ru ? "вкл" : "on"));
            notes.push_back(cbuf);
            const int start = static_cast<int>(g_giControl.startTime * 60.0f + 0.5f) % (24 * 60);
            char buf[96];
            snprintf(buf, sizeof(buf), ru ? "Num5 на времени: %02d:%02d" : "Num5 on the time: %02d:%02d", start / 60, start % 60);
            notes.push_back(buf);
        }
        int px = static_cast<int>(screenH / 60 > 12 ? screenH / 60 : 12), lineH = px * 5 / 4, pad = px / 2;
        const int headLines = static_cast<int>(lines.size());
        const int tailLines = static_cast<int>(notes.size()) + 3;
        const int maxLines = std::max(8, (static_cast<int>(screenH) * 9 / 10 - 2 * pad) / lineH);
        const int maxRows = std::max(4, maxLines - headLines - tailLines);
        int firstRow = 0, lastRow = totalRows;
        if (totalRows > maxRows)
        {
            const int cap = std::max(1, maxRows - 2);
            const int sel = selected >= 0 ? selected : 0;
            firstRow = std::min(std::max(0, sel - cap / 2), std::max(0, totalRows - cap));
            lastRow = std::min(totalRows, firstRow + cap);
            if (firstRow == 0)
                lastRow = std::min(totalRows, std::max(1, maxRows - 1));
            else if (lastRow == totalRows)
                firstRow = std::max(0, totalRows - std::max(1, maxRows - 1));
        }
        if (firstRow > 0)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), ru ? "  ... вверх ещё %d" : "  ... up %d more", firstRow);
            lines.push_back({Wide(buf), L"", dim, dim, false});
        }
        for (int i = firstRow; i < lastRow; i++)
        {
            const PanelItem& it = *rows[i];
            const int v = it.get();
            std::string value;
            if (it.text)
                value = it.text(ru);
            else if (it.names)
                value = PanelLang(it.names[std::min(std::max(v, it.lo), it.hi) - it.lo], ru);
            else
            {
                char buf[32];
                snprintf(buf, sizeof(buf), it.format, v * it.scale);
                value = buf;
            }
            const bool off = it.mark && v != it.def();
            lines.push_back({Wide((i == selected ? "> " : "  ") + PanelLang(it.label, ru) + (off ? " *" : "")), Wide(value),
                             i == selected ? white : RGB(200, 200, 200), off ? changed : white, i == selected});
        }
        if (lastRow < totalRows)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), ru ? "  ... вниз ещё %d" : "  ... down %d more", totalRows - lastRow);
            lines.push_back({Wide(buf), L"", dim, dim, false});
        }
        for (const std::string& n : notes)
            lines.push_back({Wide("  " + n), L"", dim, dim, false});
        lines.push_back({Wide(ru ? "Num7/9 вкладка  Num8/2 строка  Num4/6 значение" : "Num7/9 tab  Num8/2 row  Num4/6 value"), L"", dim,
                         dim, false});
        lines.push_back({Wide(ru ? "Num5 сброс  Num+/- время  Num/ скрыть" : "Num5 default  Num+/- time  Num/ hide"), L"", dim, dim, false});
        {
            const float tod = g_giControl.timeOfDay;
            char todBuf[48];
            if (tod >= 0.0f)
            {
                const int mins = static_cast<int>(tod * 60.0f + 0.5f) % (24 * 60);
                snprintf(todBuf, sizeof(todBuf), ru ? "Время суток: %02d:%02d" : "Time of day: %02d:%02d", mins / 60, mins % 60);
            }
            else
                snprintf(todBuf, sizeof(todBuf), ru ? "Время суток: ?" : "Time of day: ?");
            lines.push_back({Wide(todBuf), L"", title, title, false});
        }
        std::wstring text;
        for (const Line& l : lines)
            text += l.left + L"|" + l.right + (l.rc == changed ? L"*" : L"") + (l.bar ? L"#" : L"") + L"\n";
        text += std::to_wstring(screenW) + L"x" + std::to_wstring(screenH);
        if (text == m_panelText && m_panelTex)
            return true;
        m_panelText = text;
        const int maxH = static_cast<int>(screenH * 95 / 100);
        if (maxH > 0 && static_cast<int>(lines.size()) * lineH + 2 * pad > maxH)
        {
            const int fitPx = std::max(10, (maxH * 4) / (5 * static_cast<int>(lines.size()) + 4));
            if (fitPx < px)
            {
                px = fitPx;
                lineH = px * 5 / 4;
                pad = px / 2;
            }
        }
        HDC dc = CreateCompatibleDC(nullptr);
        HFONT font = CreateFontW(-px, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                 FIXED_PITCH | FF_MODERN, L"Consolas");
        HGDIOBJ oldFont = SelectObject(dc, font);
        int leftW = 0, rightW = 0, wholeW = 0;
        for (const Line& l : lines)
        {
            SIZE s{};
            GetTextExtentPoint32W(dc, l.left.c_str(), static_cast<int>(l.left.size()), &s);
            if (l.right.empty())
                wholeW = std::max(wholeW, static_cast<int>(s.cx));
            else
            {
                leftW = std::max(leftW, static_cast<int>(s.cx));
                SIZE r{};
                GetTextExtentPoint32W(dc, l.right.c_str(), static_cast<int>(l.right.size()), &r);
                rightW = std::max(rightW, static_cast<int>(r.cx));
            }
        }
        const int gap = px * 2, rightX = pad + leftW + gap;
        const int w = std::max(rightX + rightW, pad + wholeW) + pad, h = static_cast<int>(lines.size()) * lineH + 2 * pad;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h; // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits)
        {
            SelectObject(dc, oldFont);
            DeleteObject(font);
            DeleteDC(dc);
            return false;
        }
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        memset(bits, 0, static_cast<size_t>(w) * h * 4);
        SetBkMode(dc, TRANSPARENT);
        HBRUSH barBrush = CreateSolidBrush(barColour);
        for (size_t i = 0; i < lines.size(); i++)
        {
            const int y = pad + static_cast<int>(i) * lineH;
            const Line& l = lines[i];
            if (l.bar)
            {
                RECT r{pad / 2, y - (lineH - px) / 2, w - pad / 2, y - (lineH - px) / 2 + lineH};
                FillRect(dc, &r, barBrush);
            }
            SetTextColor(dc, l.lc);
            TextOutW(dc, pad, y, l.left.c_str(), static_cast<int>(l.left.size()));
            if (!l.right.empty())
            {
                SetTextColor(dc, l.rc);
                TextOutW(dc, rightX, y, l.right.c_str(), static_cast<int>(l.right.size()));
            }
        }
        DeleteObject(barBrush);
        GdiFlush();
        // Into a texture (B8G8R8A8, as GDI wrote it).
        if (!m_panelTex || m_panelW != static_cast<UINT>(w) || m_panelH != static_cast<UINT>(h))
        {
            DeferRelease(m_panelTex);
            m_panelTex = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = static_cast<UINT>(w);
            d.Height = static_cast<UINT>(h);
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            if (SUCCEEDED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
                                                         reinterpret_cast<void**>(&m_panelTex))))
            {
                m_panelW = static_cast<UINT>(w);
                m_panelH = static_cast<UINT>(h);
                m_panelState = D3D12_RESOURCE_STATE_COPY_DEST;
            }
        }
        bool ok = false;
        if (m_panelTex)
        {
            D3D12_RESOURCE_DESC rd = m_panelTex->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT64 total = 0;
            g.dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
            ID3D12Resource* upload = CreateBufferResource(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* p = nullptr;
            if (upload && SUCCEEDED(upload->Map(0, nullptr, &p)))
            {
                for (int y = 0; y < h; y++)
                    memcpy(static_cast<uint8_t*>(p) + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch,
                           static_cast<const uint8_t*>(bits) + static_cast<size_t>(y) * w * 4, static_cast<size_t>(w) * 4);
                upload->Unmap(0, nullptr);
                if (m_panelState != D3D12_RESOURCE_STATE_COPY_DEST)
                    m_barriers.push_back(Transition(m_panelTex, m_panelState, D3D12_RESOURCE_STATE_COPY_DEST));
                FlushBarriers();
                D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                dst.pResource = m_panelTex;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.pResource = upload;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint = fp;
                NoteCopy("panel", dst, 0, 0, 0, src, nullptr);
                m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                m_barriers.push_back(Transition(m_panelTex, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState));
                m_panelState = kSrvState;
                ok = true;
            }
            DeferRelease(upload);
        }
        SelectObject(dc, oldBmp);
        SelectObject(dc, oldFont);
        DeleteObject(bmp);
        DeleteObject(font);
        DeleteDC(dc);
        if (!ok)
            m_panelText.clear();
        return ok;
    }
