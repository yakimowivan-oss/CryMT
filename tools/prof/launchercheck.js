// Launcher vs code check: node tools\prof\launchercheck.js [CryMT.ini]
// 1. CRYMT_* variables the DLL / proxy read against the ones the launcher knows (options.js), and the code's default
//    of each number knob against the launcher's codec (num(d)).
// 2. CryMT.ini round trip: reading the installed file and saving it unchanged must give the same bytes; changing one
//    knob must change exactly its lines.
'use strict';
const fs = require('fs'), path = require('path'), vm = require('vm');
const repo = path.resolve(__dirname, '..', '..');
const ui = path.join(repo, 'src', 'launcher', 'ui');
const ctx = {window: {}};
vm.createContext(ctx);
vm.runInContext(fs.readFileSync(path.join(ui, 'options.js'), 'utf8'), ctx);
vm.runInContext(fs.readFileSync(path.join(ui, 'ini.js'), 'utf8'), ctx);
const C = ctx.window.CRYMT, I = ctx.window.CryIni;

// Variables that are tests, logs or captures: not for players.
const INTERNAL = /^CRYMT_(BACKGROUND|USERDOCS|POISON|CAPTURE_|.*CENSUS|.*VERIFY|.*TRACE|.*DUMP$|.*LOG$|PSOLOG|GITEST|GI_DEBUG|GI_TIMESWEEP|GI_LAMPTEST|TESTCMD|STARTCMD|DRED|SFQUEUE|BFIDENTITY|PHYSTURN|PARTICLERAYS|RECORDKEYS|FRAMELOG|HEARTBEAT|D3D12DEBUG|DLSS_NOEVAL|DEVGATE|ZCYCLES|ZTRACE|SPRITECHECK|SHADOWREC|GPUPROF|SUNDUMP|VISDUMP|PAKLOG)/;
// Knobs known and kept out of the launcher on purpose (experiments, comparisons, fixed tuning): a new variable in the
// code shows up below until it gets an option in options.js or a place here.
const HIDDEN = new Set([
    'ASYNCPSO', 'ASYNCPSO_WAIT', 'ASYNCSAVE', 'ASYNCSAVE_BIN', 'ASYNCSAVE_THUMB', 'BUFFERS', 'COMPILEFENCE', 'D3DWRAP', 'DLSS_AUTOEXPOSURE', 'DLSS_CLAMP', 'SUBMITDRAWS',
    'DLSS_EXPOSURE', 'DLSS_EXPOSUREKEY', 'DLSS_EXPOSURESCALE', 'DLSS_JITTER', 'DLSS_MVSCALE', 'EARLYBARRIER',
    'FENCE', 'FENCEAT', 'FRUSTUMTEST', 'GI_CONELIFT', 'SSR_PREV', 'SSR_PARTICLES', 'GI_PROBEFAST', 'GI_FLASHLIGHT', 'GI_SKYOCC', 'GI_CELLAXES', 'GI_FARPROBES', 'POM_OLD', 'PAK_RESTORE', 'PAK_RESTORED', 'GI_CONESTART', 'GI_DISTANCE', 'GI_VOXELS',
    'GI_FIXEDNOISE', 'GI_FLOOR', 'GI_FOLIAGE', 'GI_LAMPS', 'GI_MATERIALS', 'GI_MIPOPACITY', 'GI_NARROWNORMALS',
    'GI_NEAREST', 'GI_NEAROCC', 'GI_OCCRANGE', 'GI_OCCSTRENGTH', 'GI_PARTICLECELL', 'GI_ROOFCELLS', 'GI_SCALE', 'GI_CUBEGEOM', 'GI_CUBEINJECT', 'GI_SUNMARCH', 'GI_ROOMLIGHT', 'GI_DIRLIGHT', 'ENVCUBE_DOWNMOVE', 'ENVCUBE_PLAYER', 'ENVCUBE_NEARHIDDEN', 'ENVCUBE_CLOUDS', 'GI_PROBES', 'GI_PROBESTRENGTH', 'OCEANFLAGS', 'WATER_FARSKY', 'VFOG', 'VFOG_GI', 'VFOG_OUT', 'VFOG_SUN', 'VFOG_HAZE', 'VFOG_HAZEREACH', 'VFOG_SAMPLES', 'GI_PROBEVIS',
    // 2026-11-14: guards and A/B switches of the cube, fleet and editor fixes; experiments kept off
    'CUBEDIFF', 'EDITOR', 'ENVCUBE_KEEPIDS', 'ENVCUBE_KEEPSHADOWLISTS', 'ENVCUBE_KEEPVIS',
    'LIGHTCAMCHECK', 'NONULLFRUSTUMS', 'NONULLLIGHTS', 'PARTICLESOUND_RT', 'SYSEVENTSYNC', 'GI_FOLIAGEBOUNCE',
    'GI_SHADOWGEOM', 'GI_SKYFILL', 'GI_STARTTIME', 'GI_SUNALBEDO', 'GI_THIN', 'GI_TIMESPEED', 'GI_UPSAMPLE',
    'GI_VOXELREACH', 'GI_VOXELSIZE', 'GI_VOXELVIEW', 'LOOPGROUPS', 'MIPBIAS', 'MOTION', 'NODEFERFREE', 'NOPROXY',
    'NOPUMP', 'PIFAST', 'PROCBUDGET', 'SCENESYNC', 'SETREUSE', 'SPRITEFIX', 'SYNC_BEGINFRAME', 'TERRAINFENCE',
    'TERRAINTEX', 'WARMUP', 'WORLDSYNC', 'ZBUCKET', 'ZGROUPVALUES', 'ZOWNDRAW', 'ZOWNSPLIT', 'MARKERS', 'RENDERDOC', 'SAFEPOOL_MB', 'MEMFIX', 'ENVMAP', 'ENVTEST', 'RENDERDOC_AT', 'RENDERDOC_AT2', 'ASYNCPRESENT', 'DIRECTMAPS', 'ASYNCQUERIES', 'ASYNCTEXMAP', 'PRESENTQUEUE', 'GPUPASSES', 'EARLYFENCE', 'SLICEMARGIN', 'EARLYIDLE', 'LEVELWATCH', 'THREADLEVEL', 'TODJUMPS', 'STREAMSLOW', 'DIRECTNOOVERWRITE', 'QUERYWAIT', 'RENDERDOC_FRAME', 'EVENTSYNC', 'CASTERCENSUS', 'EARLYAIFENCE', 'FPLUS',
    'FILLLIGHTQ', 'Q17', 'SSS', 'SSS_CONTRAST', 'SSS_EDGE', 'SSS_NEAR', 'SSS_REACH', 'SSS_SAMPLES', 'SSS_THICKNESS', 'SSS_WEAPONTHICK', 'WATERCUBE', 'WATERSKY', 'ENVCUBE', 'ENVCUBE_FLAGS', 'ENVCUBE_JUMP', 'ENVCUBE_RATE', 'ENVCUBE_ROLL1', 'ENVCUBE_SCALE', 'ENVCUBE_CULL', 'ENVCUBE_BLEND', 'ENVCUBE_DOWN', 'ENVCUBE_ENTITIES', 'ENVCUBE_NEAR', 'ENVCUBE_FOV',
    'BENDBEFORE', 'DLSS_BIAS', 'DLSS_SKINBIAS', 'DLSS_SKINBIAS3P', 'ENVCUBE_OWNFRAME', 'MVSEQ', 'MVSEQ_EXT', 'OMB_EXACT', 'OMB_ANYPRESET',
    'MATSSR_EDGE', 'MATSSR_SMOOTH', 'MATSSR_ENC', 'MATSSR_LIGHTFREE', 'GLOSSENV', 'MATSSR_FIRST', 'TONEMAP_CURVE', 'GI_GTAOFAR', 'GI_GTAO1PRADIUS', 'GI_LEAFAO', 'GI_LEAFSHADE', 'GI_LEAFFAR', 'GI_GTAOFARFROM', 'GI_LEAFBOOST', 'GI_LEAFCROWN', 'SSS_FACETFIRST', 'GI_HISTRANGE', 'GI_LEAFLOOSE', 'GI_LEAFTEMPORAL', 'GI_GTAOLEAFLOOSE', 'SSS_OLDNEAR', 'GI_GRASSAO', 'GI_GTAOFARSTR', 'LIGHTAREAS', 'GI_FOLIAGESCATTER', 'GRASSTERRAIN_SHADERS', 'GI_GTAOTOD', 'SSS_FACET', 'ENVCUBE_OWNLIGHT', // materials SSR, the engine cube (2026-11-25)
    'SMAA', 'TAA_FEEDBACK', 'TAA_GAMMA', 'TAA_SHARPEN', 'TAA_SPEED', 'FSR_DEBUG', // anti-aliasing tuning (CRYMT_AA is the launcher's)
    'ENVCUBE_BUDGET', 'GI_VOXCULL', 'HOLDKEEP', 'RAIN_DIST', // 2026-11-27 night optimization: A/B switches, on by default
    // 2026-11-28 (v21): panel switches and A/B knobs of 11-18..27 (lights, materials SSR, PBR-lite, tone mapping, box
    // projection, editor host), their defaults in the code
    'CARRYWIN', 'CASTERCOPY', 'CBUFSHADOWS', 'CBUFFER_VEG', 'ENVBOX', 'ENVCUBE_ROOMDIST', 'ENVSUN', 'FULLOPACITY', 'GAMESPY_DNS', 'GISTREAM', 'GLOWAA', 'HOST',
    'JITTERCHECK', 'LIGHTAGE', 'LIGHTCAP', 'LIGHTHOLD', 'LIGHTPICK', 'LIGHTPORTAL', 'MATSSR', 'MATSSR_ROUGH', 'MATSSR_SKY', 'MATSSR_STRENGTH', 'MATSSR_WEAPON', 'MATSSR_VOXEL', 'ENVGROUND', 'PAK_KEEP', 'SSR_NOWEAPON',
    'PBRLITE', 'PBR_EMISSIVE', 'PBR_EMISSIVE_SCALE', 'PBR_ENERGY', 'PBR_ENV', 'PBR_ENV_STRENGTH', 'PBR_FILES', 'PBR_LIGHTFRESNEL', 'PBR_SMITH', 'REPLAYHOLD', 'SPECSHADOW',
    'SUIT_ENV', 'TAA_STATIC', 'TONEMAP', 'TONEMAP_EXPOSURE', 'WATER_SSR_BLUR',
    // Stage 2 (2026-12-08): internal tuning knobs (main toggles VFOG_VOLUMES, SSMS, WATER_SHADOW, WATER_FLUID, TRUEPBR, SKINPBR are now in options.js)
    'SSMS_STRENGTH', 'SSMS_RADIUS', 'RAIN_SMOOTH', 'WATER_FLUID_STRENGTH', 'WATER_FLUID_FOAM', 'WATERFLUID_SURF', 'WATERFLUID_SEA', 'WATERFLUID_RANGE', 'WATERFLUID_VORT', 'WATERFLUID_DAMP', 'WATERFLUID_MESH', 'RIVER_STYLE',
    'PANEL_DEBUG',
    // Thread placement (CRYMT_COREPIN=auto|off) and particle object merge hash table (CRYMT_PARTICLE_MERGE=1|0)
    'COREPIN', 'PARTICLE_MERGE', 'FILLSYNC', 'GPUOPT',
    // Stage 1 (2026-12-20): NearCS, Micro-Shadowing, soft grass SSS profile
    'SSS_NEARCS', 'SSS_NEARCS_STR', 'SSS_NEARCS_RAD', 'MICROSHADOW', 'SSS_FOLIAGE',
    // Stage 2 (2026-12-20): rain puddles, local lamp contact shadows, debanding, flora, visor rain, weapon DOF
    'RAIN_PUDDLES', 'RAIN_FORCE', 'NEARCS_LIGHTS', 'DEBAND', 'FLORA_VAR', 'FLORA_WET', 'VISOR_RAIN', 'WEAPON_DOF',
    // Volumetric clouds (v47)
    'CLOUDS_HIDEVANILLA',
    // Separable screen-space SSS for HumanSkin (v54)
    'SKIN_SSSS'
].map(k => 'CRYMT_' + k));
// Set by the proxy from [CryMT] Mode / GI / Borderless / PauseOnFocusLoss or [Launcher].
const FROM_MODE = new Set(['CRYMT_MODE', 'CRYMT_LEVEL', 'CRYMT_FILL', 'CRYMT_TERRAINOWN', 'CRYMT_D3D12', 'CRYMT_D3DSTREAM', 'CRYMT_DLSS',
                           'CRYMT_GI', 'CRYMT_BORDERLESS', 'CRYMT_PAUSEONFOCUS', 'CRYMT_LANG', 'CRYMT_MOD', 'CRYMT_MOD_MANIFEST']);

const src = path.join(repo, 'src', 'crymt');
const files = ['CryMT.cpp', 'D3D12Backend.cpp', 'D3DLayer.cpp', 'Dlss.cpp', 'ZPass.cpp', 'Window.cpp', 'RenderDocCapture.cpp', 'MemoryFix.cpp']
    .concat(fs.readdirSync(path.join(src, 'd3d12')).filter(f => f.endsWith('.inc')).map(f => path.join('d3d12', f)))
    .concat(fs.readdirSync(path.join(src, 'engine')).filter(f => f.endsWith('.inc')).map(f => path.join('engine', f)))
    .concat(['proxy/DbgHelpProxy.cpp'])
    .map(f => fs.readFileSync(path.join(src, f), 'utf8')); // the back end's pieces (d3d12/*.inc) and engine layer (engine/*.inc), the loader
const code = new Set();
files.forEach(t => (t.match(/"CRYMT_[A-Z0-9_]+"/g) || []).forEach(m => code.add(m.slice(1, -1))));
const launcher = new Map(); // key -> option
C.OPTIONS.forEach(o => I.keysOf(o).forEach(([sec, key]) => { if (sec === 'Env') launcher.set(key, o); }));

const missing = [...code].filter(k => !launcher.has(k) && !INTERNAL.test(k) && !FROM_MODE.has(k) && !HIDDEN.has(k)).sort();
const unknown = [...launcher.keys()].filter(k => !code.has(k)).sort();
console.log('Переменные: в коде ' + code.size + ', в лаунчере ' + launcher.size + ', отладочных ' + [...code].filter(k => INTERNAL.test(k)).length + ', скрытых намеренно ' + HIDDEN.size);
console.log('  в коде, но нет в лаунчере (' + missing.length + '): ' + (missing.join(' ') || '-'));
console.log('  в лаунчере, но код не читает (' + unknown.length + '): ' + (unknown.join(' ') || '-'));

// Defaults: read(L"CRYMT_X", v.member) + "member = 1.5f" in the GI settings struct.
const backend = files[1] + '\n' + fs.readFileSync(path.join(src, 'd3d12', 'gi_settings.inc'), 'utf8');
let checked = 0;
const wrong = [];
for (const m of backend.matchAll(/read\(L"(CRYMT_[A-Z0-9_]+)",\s*v\.(\w+)\)/g)) {
    const o = launcher.get(m[1]);
    if (!o || !o.codec.code && o.codec.code !== 0) continue;
    const d = backend.match(new RegExp('\\b' + m[2] + '\\s*=\\s*(-?[\\d.]+)f?\\s*[,;]'));
    if (!d) { wrong.push(m[1] + ': нет значения по умолчанию в коде'); continue; }
    checked++;
    if (Math.abs(parseFloat(d[1]) - o.codec.code) > 1e-6) wrong.push(m[1] + ': код ' + d[1] + ', лаунчер ' + o.codec.code);
}
console.log('Значения по умолчанию: сверено ' + checked + ', расхождений ' + wrong.length + (wrong.length ? '\n  ' + wrong.join('\n  ') : ''));

// Round trip on the installed ini.
const iniPath = process.argv[2] || 'D:\\Games\\Crysis\\CryMT\\CryMT.ini';
const raw = fs.readFileSync(iniPath, 'utf8');
// Old defaults (options.js MIGRATIONS): the page applies them at its first look, then saves (ConfigVersion in [Launcher]).
const mg = I.migrate(C, raw);
console.log('Миграции (ConfigVersion ' + mg.from + ' -> ' + C.CONFIG_VERSION + '): ' + (mg.notes.length ? mg.notes.map(n => n.ru).join('; ') : 'нечего менять'));
const text = mg.text === raw && !/ConfigVersion=/i.test(raw) ? I.merge(C, raw, I.readValues(C, raw)) : I.merge(C, mg.text, I.readValues(C, mg.text));
// A test of the step itself on an old file with e_cbuffer=0, and that a file after it is left alone.
{
    const old = '[CryMT]\r\nMode=dx12\r\n[CVars]\r\ne_cbuffer=0\r\npp_RSFDebugWrite=0\r\n';
    const a = I.migrate(C, old), saved = I.merge(C, a.text, I.readValues(C, a.text));
    const b = I.migrate(C, saved.replace('pp_RSFDebugWrite=0', 'e_cbuffer=0\r\npp_RSFDebugWrite=0'));
    console.log('  старый ini с e_cbuffer=0: ' + (/e_cbuffer/.test(saved) ? 'строка ОСТАЛАСЬ' : 'строка убрана') + ', ConfigVersion ' +
                ((saved.match(/ConfigVersion=(\d+)/) || [])[1] || 'НЕТ') + ', буфер ' + (I.readValues(C, saved).cbuffer ? 'вкл' : 'ВЫКЛ') +
                '; выключенный игроком после этого: ' + (b.notes.length ? 'МИГРАЦИЯ СНОВА' : 'остаётся'));
}
{
    const old2 = '[CryMT]\r\nMode=dx12\r\n[Env]\r\nCRYMT_GI_VOXELSTRENGTH=4.5\r\nCRYMT_GI_VOXELAO=1.2\r\nCRYMT_GI_TEMPORAL=0.7\r\n[Launcher]\r\nConfigVersion=1\r\n';
    const a2 = I.migrate(C, old2), saved2 = I.merge(C, a2.text, I.readValues(C, a2.text));
    const manual = saved2.replace('[Env]', '[Env]\r\nCRYMT_GI_VOXELSTRENGTH=4.5');
    const b2 = I.migrate(C, manual);
    const v2 = I.readValues(C, saved2);
    console.log('  миграция v2 (4.5/1.2/0.7): ' + (/CRYMT_GI_VOXELSTRENGTH=4\.5|CRYMT_GI_VOXELAO=1\.2|CRYMT_GI_TEMPORAL=0\.7/.test(saved2) ? 'строки ОСТАЛИСЬ' : 'строки убраны') +
                ', ConfigVersion ' + ((saved2.match(/ConfigVersion=(\d+)/) || [])[1] || 'НЕТ') +
                ', vox=' + v2.voxStrength + '/' + v2.voxAo + '/' + v2.giTemporal +
                '; ручной 4.5 после миграции: ' + (b2.notes.length ? 'МИГРАЦИЯ СНОВА' : 'остаётся'));
}
{
    const modOpt = C.OPTIONS.find(o => o.id === 'mod');
    modOpt.choices.push({v: 'MyMod', label: 'MyMod'});
    for (const cv of ['1', '2']) {
        const old3 = '; old comment\r\n[CryMT]\r\nMode=dlaa\r\nBorderless=0\r\n[Env]\r\nCRYMT_GI_VOXELSTRENGTH=4.5\r\nCRYMT_AA=edge\r\nCRYMT_OLD_GARBAGE=999\r\n' +
                     '[CVars]\r\ne_cbuffer=0\r\n[Launcher]\r\nMod=MyMod\r\nLang=en\r\nTheme=amber\r\nLaunchArgs=+con_restricted 0\r\nConfigVersion=' + cv + '\r\n';
        const m3 = I.migrate(C, old3);
        const re3 = I.migrate(C, m3.text);
        const v3 = I.readValues(C, m3.text);
        const ok = m3.rebuilt === true && !re3.rebuilt && re3.notes.length === 0 &&
                   /ConfigVersion=3/.test(m3.text) && !/CRYMT_OLD_GARBAGE|CRYMT_AA=edge|4\.5|e_cbuffer=0|old comment/.test(m3.text) &&
                   /Mode=dx12/.test(m3.text) && /Borderless=0/.test(m3.text) && /Mod=MyMod/.test(m3.text) &&
                   /Lang=en/.test(m3.text) && /Theme=amber/.test(m3.text) && /LaunchArgs=\+con_restricted 0/.test(m3.text) &&
                   v3.mode === 'dx12' && v3.aaMode === 'auto' && v3.mod === 'MyMod' && v3.borderless === false;
        console.log('  миграция v3 (из ConfigVersion=' + cv + '): ' + (ok ? 'OK (пересобран, личные сохранены, мусор убран, повторно 0 изменений)' : 'ОШИБКА!\n' + m3.text));
        if (!ok) process.exitCode = 1;
    }
    const edgeDirty = '[CryMT]\r\nMode=dx12\r\n[Env]\r\nCRYMT_AA=edge\r\n[Launcher]\r\nConfigVersion=3\r\n';
    const edgeCleaned = I.merge(C, edgeDirty, I.readValues(C, edgeDirty));
    const edgeOk = !/CRYMT_AA=edge/.test(edgeCleaned);
    console.log('  очистка невалидного CRYMT_AA=edge в merge(): ' + (edgeOk ? 'OK (удалено)' : 'ОШИБКА (осталось)'));
    if (!edgeOk) process.exitCode = 1;
    modOpt.choices.pop();
}
const values = I.readValues(C, text);
const same = I.merge(C, text, values);
const lines = t => t.split(/\r?\n/);
const diff = (a, b) => {
    const x = lines(a), y = lines(b), out = [];
    const sx = new Set(x), sy = new Set(y);
    x.forEach(l => { if (!sy.has(l)) out.push('- ' + l); });
    y.forEach(l => { if (!sx.has(l)) out.push('+ ' + l); });
    return out;
};
console.log('CryMT.ini (' + lines(text).length + ' строк): сохранение без изменений ' + (same === text ? 'даёт тот же файл' : 'МЕНЯЕТ файл:\n  ' + diff(text, same).join('\n  ')));
const tries = [['voxStrength', 3], ['zown', !values.zown], ['geometry', values.geometry === 'off' ? 'on' : 'off'], ['keys', !values.keys], ['devmode', !values.devmode], ['waterFluid', values.waterFluid === '0' ? '1' : '0'], ['launchArgs', '+con_restricted 0']];
for (const [k, v] of tries) {
    const t = I.merge(C, text, Object.assign({}, values, {[k]: v}));
    const d = diff(text, t);
    const back = I.readValues(C, t)[k];
    console.log('  ' + k + ' = ' + JSON.stringify(v) + ': ' + d.length + ' строк(и) изменено [' + d.join(' | ') + '], читается обратно: ' + (I.same(back, v) ? 'да' : 'НЕТ (' + back + ')'));
}
const defs = {};
C.OPTIONS.forEach(o => (defs[o.id] = o.def));
const f = I.fresh(C, defs);
const r = I.readValues(C, f);
const off = C.OPTIONS.filter(o => !I.same(r[o.id], o.def)).map(o => o.id);
console.log('Новый ini с нуля: ' + lines(f).length + ' строк, значения лаунчера читаются обратно: ' + (off.length ? 'НЕТ: ' + off.join(' ') : 'все ' + C.OPTIONS.length));
