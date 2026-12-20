// CryMT launcher v2 UI. Renders from options.js, reads/writes CryMT.ini via ini.js, and talks to CryMTLauncher.exe
// (WebView2 messages: 'load', 'save\n<ini>', 'play\n...', 'editor\n...', 'drag', 'min', 'max', 'resize\n<edge>', 'close',
// 'open\n<what>', 'fetch\n...', 'update-manifest\n...', 'update-install\n...', 'rollback', 'verify', 'restart', 'lang\n<lang>', 'compat-fix').
(function () {
    'use strict';
    const I = window.CryIni;
    const STORE = 'crymt.launcher.v2';
    const THEMES = ['emerald', 'green', 'amber', 'blue', 'white'];
    const LANGS = [['ru', 'RU'], ['en', 'EN']];

    let lang = 'ru';
    let theme = 'emerald';
    const tt = (ru, en) => (lang === 'en' ? en : ru);

    function localize(x) {
        if (Array.isArray(x)) return x.map(localize);
        if (x && typeof x === 'object' && Object.getPrototypeOf(x) === Object.prototype) {
            const keys = Object.keys(x);
            if (keys.length === 2 && 'ru' in x && 'en' in x) return x[lang];
            const out = {};
            keys.forEach(k => (out[k] = localize(x[k])));
            return out;
        }
        return x;
    }

    let C, byId, secById, PERSONAL;
    const CUSTOM = '__custom';

    function applyMods() {
        if (!byId.mod) return;
        const base = byId.mod.choices.slice(0, 1);
        const list = (C.STATUS.mods || []).map(m => {
            let suffix = '';
            if (m.sdk) suffix = ' (CryMT SDK)';
            else if (m.gi) suffix = tt(' (конфликт шейдеров)', ' (shader conflict)');
            return {v: m.name, label: m.name + suffix};
        });
        byId.mod.choices = base.concat(list);
    }

    function setLang(l) {
        lang = l === 'en' ? 'en' : 'ru';
        C = localize(window.CRYMT);
        C.STATUS = window.CRYMT.STATUS;
        byId = {};
        C.OPTIONS.forEach(o => (byId[o.id] = o));
        secById = {};
        C.SECTIONS.forEach((sec, i) => (secById[sec.id] = Object.assign({n: String(i + 1).padStart(2, '0')}, sec)));
        PERSONAL = C.OPTIONS.filter(o => o.personal).map(o => o.id);
        applyMods();
    }

    let saved = null;
    try { saved = JSON.parse(localStorage.getItem(STORE) || 'null'); } catch (e) { /* no storage */ }
    const hashLang = (location.hash.match(/lang=(ru|en)/) || [])[1];
    if (saved && THEMES.includes(saved.theme)) theme = saved.theme;
    setLang(hashLang || (saved && saved.lang) || (/^ru/i.test(navigator.language || '') ? 'ru' : 'en'));

    const MS_SCALE = 7.5;
    const wv = window.chrome && window.chrome.webview;

    const $ = (s, r) => (r || document).querySelector(s);
    const $$ = (s, r) => Array.from((r || document).querySelectorAll(s));
    const esc = s => String(s).replace(/[&<>"]/g, c => ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;'}[c]));
    function el(tag, cls, html) {
        const e = document.createElement(tag);
        if (cls) e.className = cls;
        if (html != null) e.innerHTML = html;
        return e;
    }
    const fmt = v => String(Math.round(v * 100) / 100);
    const same = I.same;

    function defaults() {
        const v = {};
        C.OPTIONS.forEach(o => (v[o.id] = o.def));
        return v;
    }

    const S = {
        values: defaults(),
        tab: 'home',
        expert: false,
        focus: 'mode',
        query: '',
        perfOpen: false,
        channel: C.STATUS.channel || 'stable',
        activeKey: 'Num /',
        iniText: '',
        busy: false,
    };

    try {
        if (saved) {
            ['tab', 'expert', 'focus', 'channel', 'perfOpen'].forEach(k => (saved[k] != null ? (S[k] = saved[k]) : 0));
            if (!wv) Object.keys(saved.values || {}).forEach(k => (byId[k] && I.valid(byId[k], saved.values[k]) ? (S.values[k] = saved.values[k]) : 0));
            if (!byId[S.focus]) S.focus = 'mode';
        }
    } catch (e) { /* ignore */ }

    const hashTab = location.hash.slice(1).split('?')[0];
    const autoAction = (location.hash.match(/auto=(update|rollback)/) || [])[1];
    if (['home', 'adv', 'keys', 'news'].includes(hashTab)) S.tab = hashTab;

    function saveLocal() {
        try {
            localStorage.setItem(STORE, JSON.stringify({
                values: S.values, tab: S.tab, expert: S.expert, focus: S.focus,
                channel: S.channel, perfOpen: S.perfOpen, lang, theme,
            }));
        } catch (e) { /* ignore */ }
    }

    // ---------------------------------------------------------------- logic
    const MODES = {
        mtMode: v => v.mode !== 'off',
        dx12Mode: v => v.mode === 'dx12' || v.mode === 'dlaa',
        dlaaMode: v => v.mode === 'dlaa' || (v.mode === 'dx12' && (v.aaMode === 'auto' || v.aaMode === 'dlaa')),
    };
    const MODE_NEED = () => ({
        mtMode: tt('режим CryMT', 'CryMT mode'),
        dx12Mode: tt('режим MT + DX12', 'MT + DX12 mode'),
        dlaaMode: tt('DirectX 12 со сглаживанием Авто или DLAA', 'DirectX 12 with Auto or DLAA'),
    });

    function isOn(o, v) {
        if (o.type === 'toggle') return !!v;
        if (o.type === 'select') return v !== 'off' && v !== o.offValue && v !== '0';
        return true;
    }

    const modOf = vals => (vals.mod && (C.STATUS.mods || []).find(m => m.name === vals.mod)) || null;
    const modGiOff = vals => { const m = modOf(vals); return !!(m && m.gi && !vals.modShaders); };
    const modGiRisk = vals => { const m = modOf(vals); return !!(m && m.gi && vals.modShaders && MODES.dx12Mode(vals) && vals.gi); };

    function blocker(o, vals) {
        if (o.ini[0] === 'Launcher') return null;
        if (o.id !== 'mode' && vals.mode === 'off') return tt('режим CryMT', 'CryMT mode');
        if (o.id === 'gi' && MODES.dx12Mode(vals) && modGiOff(vals)) return tt('совместимость шейдеров мода', 'compatible mod shaders');
        if (!o.needs) return null;
        if (MODES[o.needs]) return MODES[o.needs](vals) ? null : MODE_NEED()[o.needs];
        const p = byId[o.needs];
        if (!p) return null;
        return blocker(p, vals) || (isOn(p, vals[p.id]) ? null : p.label);
    }

    const featureOn = (id, vals) => !blocker(byId[id], vals) && isOn(byId[id], vals[id]);

    function loadMs(vals) {
        let ms = 0;
        C.OPTIONS.forEach(o => { if (o.ms && !blocker(o, vals)) ms += o.ms(vals[o.id]); });
        return ms;
    }

    const shadersNeeded = vals => featureOn('gi', vals);
    const aaTemporal = vals => MODES.dx12Mode(vals) && ['auto', 'dlaa', 'fsr', 'taa', 'smaat2x'].includes(vals.aaMode);
    const pakMode = vals => shadersNeeded(vals) ? '1' : aaTemporal(vals) ? '2' : '0';

    function launchArgs(vals) {
        const m = modOf(vals);
        const extra = (vals.launchArgs || '').replace(/[\r\n]+/g, ' ').trim();
        return '-dx10' + (vals.devmode ? ' -DEVMODE' : '') +
            (m ? ' -mod ' + (/\s/.test(m.name) ? '"' + m.name + '"' : m.name) : '') +
            (modGiOff(vals) ? ' -crymt-gi=0' : '') +
            (extra ? ' ' + extra : '');
    }

    const editorCryMT = vals => !!vals.editorCryMT && MODES.mtMode(vals);
    const editorArgs = vals => {
        const m = modOf(vals);
        return (m ? '-mod ' + (/\s/.test(m.name) ? '"' + m.name + '"' : m.name) : '') +
            (modGiOff(vals) && editorCryMT(vals) ? ' -crymt-gi=0' : '');
    };
    const msaaOff = vals => !!C.STATUS.msaa && MODES.dx12Mode(vals);

    function valueLabel(o, v) {
        if (o.type === 'toggle') return v ? tt('Вкл', 'On') : tt('Выкл', 'Off');
        if (o.type === 'text') return v || tt('пусто', 'empty');
        if (o.type === 'select') return (o.choices.find(c => c.v === v) || {label: o.custom && o.custom.unit ? v + ' ' + o.custom.unit : v}).label;
        return fmt(v) + (o.unit ? ' ' + o.unit : '');
    }

    const iniExtra = () => [['Launcher', 'Lang', lang], ['Launcher', 'Theme', theme]];
    const iniText = vals => I.merge(C, S.iniText, vals, iniExtra());

    function presetValues(p, base) {
        const v = Object.assign(defaults(), p.values);
        PERSONAL.forEach(k => (v[k] = (base || S.values)[k]));
        return v;
    }

    function currentPreset(vals) {
        for (const p of C.PRESETS) {
            if (!Object.keys(p.values).every(k => same(vals[k], p.values[k]))) continue;
            const pv = presetValues(p, vals);
            const diff = C.OPTIONS.filter(o => !o.personal && !same(vals[o.id], pv[o.id]) && !blocker(o, vals)).length;
            return {preset: p, diff};
        }
        return {preset: null, diff: 0};
    }

    // ---------------------------------------------------------------- host
    let saveTimer = 0;
    const send = text => wv && wv.postMessage(text);
    const host = wv ? {
        save: () => { clearTimeout(saveTimer); send('save\n' + iniText(S.values)); },
        saveSoon: () => { clearTimeout(saveTimer); saveTimer = setTimeout(host.save, 400); },
        backupIni: () => send('backup-ini'),
        play: () => {
            host.save();
            S.busy = true;
            syncFooter();
            send('play\n' + pakMode(S.values) + '\n' + launchArgs(S.values) + '\n' + S.values.afterStart);
        },
        editor: () => {
            host.save();
            S.busy = true;
            syncFooter();
            send('editor\n' + (editorCryMT(S.values) ? pakMode(S.values) : '0') + '\n' + (editorCryMT(S.values) ? '1' : '0') + '\n' +
                 editorArgs(S.values) + '\n' + S.values.afterStart);
        },
        drag: () => send('drag'),
        min: () => send('min'),
        max: () => send('max'),
        resize: edge => send('resize\n' + edge),
        close: () => { host.save(); send('close'); },
        open: what => send('open\n' + what),
        fetch: (id, url) => send('fetch\n' + id + '\n' + url),
        manifest: (url, sig) => send('update-manifest\n' + url + '\n' + sig),
        install: zip => send('update-install\n' + zip),
        rollback: () => send('rollback'),
        verify: () => send('verify'),
        restart: () => send('restart'),
        compatFix: () => send('compat-fix'),
    } : {
        compatFix: () => toast(tt('В окне лаунчера: снять режим совместимости у Bin64\\Crysis.exe', 'In launcher window: remove compatibility mode on Bin64\\Crysis.exe')),
        save: () => {},
        saveSoon: () => {},
        backupIni: () => {},
        play: () => toast(tt('Запуск: Bin64\\Crysis.exe ', 'Launch: Bin64\\Crysis.exe ') + launchArgs(S.values)),
        editor: () => toast(tt('Запуск редактора ', 'Start editor ') + (editorCryMT(S.values) ? tt('с CryMT ', 'with CryMT ') : '') + editorArgs(S.values)),
        drag: () => {},
        max: () => {},
        resize: () => {},
        min: () => toast(tt('Свернуть — в окне лаунчера', 'Minimize — in launcher window')),
        close: () => toast(tt('Закрыть — в окне лаунчера', 'Close — in launcher window')),
        open: what => toast(tt('Открыть папку «', 'Open folder «') + what + tt('» — в окне лаунчера', '» — in launcher window')),
        fetch: (id, url) => window.fetch(url).then(r => r.text().then(body => onHost({type: 'fetched', id, ok: r.ok, status: r.status, body})),
                                                   e => onHost({type: 'fetched', id, ok: false, status: 0, error: String(e), body: ''})),
        manifest: () => onHost({type: 'manifest', ok: false, error: tt('подпись проверяет окно лаунчера', 'signature is verified by launcher window')}),
        install: () => toast(tt('Обновление устанавливает окно лаунчера', 'Updates install in launcher window')),
        rollback: () => toast(tt('Откат — в окне лаунчера', 'Rollback — in launcher window')),
        verify: () => toast(tt('Проверка файлов — в окне лаунчера', 'Verify files — in launcher window')),
        restart: () => toast(tt('Перезапуск — в окне лаунчера', 'Restart — in launcher window')),
    };

    // Updates
    S.upd = {state: 'idle', releases: null, release: null, manifest: null, progress: null, error: ''};
    const tagNumber = tag => parseInt(String(tag || '').replace(/[^0-9]/g, ''), 10) || 0;
    const asset = (rel, test) => (rel.assets || []).find(a => test(a.name));

    function checkUpdates() {
        S.upd = Object.assign(S.upd, {state: 'checking', error: '', release: null, manifest: null, progress: null});
        if (S.tab === 'news') buildNews();
        syncFooter();
        host.fetch('releases', C.UPDATE.api);
    }

    function pickRelease() {
        const list = (S.upd.releases || []).filter(r => !r.draft && (S.channel === 'test' || !r.prerelease));
        list.sort((x, y) => tagNumber(y.tag_name) - tagNumber(x.tag_name));
        const rel = list.find(r => asset(r, n => n === 'manifest.txt') && asset(r, n => n === 'manifest.sig') && asset(r, n => /\.zip$/i.test(n)));
        const installed = tagNumber(C.STATUS.installed);
        if (!rel) return Object.assign(S.upd, {state: 'none'});
        S.upd.release = rel;
        if (installed && tagNumber(rel.tag_name) <= installed) return Object.assign(S.upd, {state: 'latest'});
        S.upd.state = 'verifying';
        host.manifest(asset(rel, n => n === 'manifest.txt').browser_download_url, asset(rel, n => n === 'manifest.sig').browser_download_url);
    }

    function installUpdate() {
        const u = S.upd;
        if (u.state !== 'available') return;
        showTab('news');
        Object.assign(u, {state: 'installing', progress: null});
        buildNews();
        syncFooter();
        host.install(asset(u.release, n => /\.zip$/i.test(n)).browser_download_url);
    }

    function restartLauncher() {
        host.save();
        Object.assign(S.upd, {state: 'restarting'});
        buildNews();
        syncFooter();
        host.restart();
    }

    function parseManifest(text) {
        const lines = String(text || '').split(/\r?\n/);
        const head = (lines[0] || '').split(' ');
        const date = (lines.find(l => l.startsWith('date ')) || '').slice(5);
        const files = lines.filter(l => /^(file|keep) /.test(l)).map(l => l.split(' '));
        return {version: head[1] || '?', date, files: files.length, bytes: files.reduce((n, f) => n + (parseInt(f[2], 10) || 0), 0)};
    }

    if (wv) {
        wv.addEventListener('message', e => onHost(typeof e.data === 'string' ? JSON.parse(e.data) : e.data));
        send('load');
    }

    let firstState = true, shownWars = false;
    function onHost(m) {
        if (m.type === 'state') {
            S.iniText = m.ini || '';
            Object.assign(C.STATUS, m.status || {});
            applyMods();
            let migrated = [], rebuilt = false;
            const first = firstState;
            if (m.exists) {
                const iniLang = (I.get(S.iniText, 'Launcher', 'Lang') || '').toLowerCase();
                if ((iniLang === 'ru' || iniLang === 'en') && iniLang !== lang && !hashLang) {
                    setLang(iniLang);
                }
                const iniTheme = (I.get(S.iniText, 'Launcher', 'Theme') || '').toLowerCase();
                if (THEMES.includes(iniTheme) && iniTheme !== theme) {
                    theme = iniTheme;
                }
                const mg = I.migrate(C, S.iniText, iniExtra());
                S.iniText = mg.text;
                migrated = mg.notes;
                rebuilt = !!mg.rebuilt;
                S.values = I.readValues(C, S.iniText);
            }
            document.documentElement.classList.toggle('maxed', !!C.STATUS.max);
            if (m.reason === 'external') toast(tt('CryMT.ini изменён вне лаунчера — настройки перечитаны', 'CryMT.ini changed outside launcher — settings reloaded'));
            if (firstState) {
                firstState = false;
                if (autoAction === 'rollback') host.rollback();
                else checkUpdates();
            }
            if (isWars() !== shownWars) shownWars = isWars();
            applyChrome();
            buildHome();
            buildAdv();
            buildKeys();
            buildNews();
            sync();
            if (migrated.length) {
                if (rebuilt) host.backupIni();
                host.save();
                toast(rebuilt ? migrated[0] : (tt('Обновлены настройки CryMT: ', 'CryMT settings updated: ') + migrated.join('; ')));
            } else if (first && compatLayers()) {
                toast(tt('Crysis.exe стоит в режиме совместимости с ', 'Crysis.exe uses compatibility mode for ') + compatName() +
                      tt(' — это замедляет CryMT (до 8% на тяжёлых картах)', ' — it slows CryMT down (up to 8% on heavy maps)'),
                      {label: tt('Снять', 'Remove'), run: fixCompat});
            }
        } else if (m.type === 'compat') {
            toast(m.ok ? tt('Режим совместимости снят', 'Compatibility mode removed') : tt('Не удалось снять режим: ', 'Failed to remove mode: ') + m.error);
            send('load');
        } else if (m.type === 'saved') {
            S.iniText = m.ini;
        } else if (m.type === 'played') {
            S.busy = false;
            syncFooter();
            toast(m.ok ? (m.editor ? tt('Редактор запущен', 'Editor started') : tt('Игра запущена', 'Game started')) : tt('Ошибка запуска: ', 'Launch error: ') + m.error);
        } else if (m.type === 'window') {
            document.documentElement.classList.toggle('maxed', !!m.max);
            $('#winMax').title = m.max ? tt('Восстановить', 'Restore') : tt('Развернуть', 'Maximize');
        } else if (m.type === 'fetched' && m.id === 'releases') {
            if (!m.ok) Object.assign(S.upd, {state: 'error', error: tt('GitHub не ответил: ', 'GitHub did not respond: ') + (m.error || m.status)});
            else {
                try {
                    S.upd.releases = JSON.parse(m.body);
                    pickRelease();
                } catch (e) {
                    Object.assign(S.upd, {state: 'error', error: tt('ответ GitHub не читается', 'unreadable GitHub response')});
                }
            }
            buildNews();
            syncFooter();
        } else if (m.type === 'manifest') {
            if (m.ok) {
                Object.assign(S.upd, {state: 'available', manifest: parseManifest(m.text)});
                if (autoAction === 'update') setTimeout(installUpdate, 500);
                else if (S.tab !== 'news')
                    toast(tt('Доступна CryMT v', 'CryMT v') + S.upd.manifest.version + tt('', ' available'), {label: tt('Обновить', 'Update'), run: installUpdate});
            } else {
                Object.assign(S.upd, {state: 'error', error: m.error || tt('ошибка проверки подписи', 'signature check failed')});
            }
            buildNews();
            syncFooter();
        } else if (m.type === 'progress') {
            S.upd.progress = m;
            buildNews();
        } else if (m.type === 'installed' || m.type === 'rolledback') {
            const what = m.type === 'installed' ? tt('Обновление до v', 'Update to v') + m.version : tt('Откат', 'Rollback');
            if (m.ok) {
                Object.assign(S.upd, {state: 'done', progress: null, done: what, restart: !!m.restart});
                if (m.restart && autoAction) setTimeout(restartLauncher, 1500);
                else if (m.restart) toast(what + tt(': готово. Перезапустите лаунчер', ': done. Restart launcher'), {label: tt('Перезапустить', 'Restart'), run: restartLauncher});
                else toast(what + tt(': готово', ': done'));
                send('load');
            } else {
                Object.assign(S.upd, {state: 'error', error: m.error, progress: null});
                toast(what + ': ' + m.error);
            }
            buildNews();
            syncFooter();
        } else if (m.type === 'verified') {
            toast(!m.ok ? tt('Нет CryMT\\version.txt: файлы ставились не через лаунчер', 'No CryMT\\version.txt: files were not installed via launcher') :
                m.wrong ? tt('Проверено файлов: ', 'Files checked: ') + m.checked + tt(', не совпало: ', ', mismatched: ') + m.wrong + ' (' + m.bad.join(', ') + ')' :
                tt('Проверено файлов: ', 'Files checked: ') + m.checked + tt(', все совпали с версией v', ', all match v') + C.STATUS.installed);
        } else if (m.type === 'error') {
            S.busy = false;
            syncFooter();
            toast(m.error);
        }
    }

    // ---------------------------------------------------------------- widgets
    function toast(msg, action) {
        const t = el('div', 'toast panel cut', '<span>' + esc(msg) + '</span>');
        if (action) {
            const b = el('button', 'btn small', esc(action.label));
            b.addEventListener('click', () => { action.run(); t.remove(); });
            t.append(b);
        }
        $('#toasts').append(t);
        setTimeout(() => { if (t.parentNode) t.remove(); }, action ? 10000 : 4200);
    }

    function seg(items, cur, onPick) {
        const wrap = el('div', 'seg');
        items.forEach(([v, label]) => {
            const b = el('button', v === cur ? 'on' : '', esc(label));
            b.type = 'button';
            b.dataset.v = v;
            b.addEventListener('click', () => onPick(v));
            wrap.append(b);
        });
        return wrap;
    }

    function toggleButton(on, onClick) {
        const b = el('button', 'tg', tt('<span>Выкл</span><span>Вкл</span>', '<span>Off</span><span>On</span>'));
        b.type = 'button';
        b.setAttribute('aria-pressed', on ? 'true' : 'false');
        b.addEventListener('click', onClick);
        return b;
    }

    function set(id, v) {
        S.values[id] = v;
        S.focus = id;
        saveLocal();
        host.saveSoon();
        sync();
    }

    function setValues(next, msg) {
        S.values = next;
        saveLocal();
        host.save();
        sync();
        if (msg) toast(msg);
    }

    function pickPreset(p) {
        setValues(presetValues(p));
    }

    function resetAll() {
        const keep = {mod: S.values.mod, afterStart: S.values.afterStart};
        const next = Object.assign(defaults(), C.PRESETS[3].values, keep);
        setValues(next, tt('Настройки сброшены к «Полный»', 'Settings reset to Full'));
    }

    function makeControl(o, compact) {
        const wrap = el('div', 'ctl');
        wrap.dataset.id = o.id;
        wrap.dataset.type = o.type;
        const v = S.values[o.id];
        if (o.type === 'toggle') {
            wrap.append(toggleButton(!!v, () => set(o.id, !S.values[o.id])));
        } else if (o.type === 'text') {
            const inp = el('input', 'ctl-text');
            inp.type = 'text';
            inp.value = v || '';
            inp.placeholder = o.placeholder || '';
            inp.addEventListener('input', () => set(o.id, inp.value));
            inp.addEventListener('change', () => { inp.value = inp.value.trim(); set(o.id, inp.value); host.save(); });
            wrap.append(inp);
        } else if (o.type === 'select' && o.dropdown) {
            const sel = el('select', 'ctl-select');
            o.choices.forEach(c => {
                const op = document.createElement('option');
                op.value = c.v;
                op.textContent = c.label;
                sel.append(op);
            });
            if (o.custom) {
                const op = document.createElement('option');
                op.value = CUSTOM;
                op.textContent = tt('Своё…', 'Custom…');
                sel.append(op);
            }
            const known = o.choices.some(c => c.v === v);
            sel.value = known ? v : (o.custom ? CUSTOM : o.choices[0].v);
            let numBox = null;
            if (o.custom) {
                numBox = el('input', 'ctl-num' + (known ? '' : ' on'));
                numBox.type = 'number';
                numBox.min = o.custom.min;
                numBox.max = o.custom.max;
                numBox.value = known ? '120' : v;
                numBox.addEventListener('change', () => {
                    const n = Math.min(o.custom.max, Math.max(o.custom.min, Math.round(parseFloat(numBox.value) || o.custom.min)));
                    numBox.value = String(n);
                    set(o.id, String(n));
                });
            }
            sel.addEventListener('change', () => {
                if (sel.value === CUSTOM && o.custom) {
                    const curNum = parseInt(numBox.value, 10) || 120;
                    numBox.classList.add('on');
                    set(o.id, String(Math.min(o.custom.max, Math.max(o.custom.min, curNum))));
                    numBox.focus();
                } else {
                    if (numBox) numBox.classList.remove('on');
                    set(o.id, sel.value);
                }
            });
            wrap.append(sel);
            if (numBox) wrap.append(numBox);
        } else if (o.type === 'select') {
            wrap.append(seg(o.choices.map(c => [c.v, c.label]), v, nv => set(o.id, nv)));
        } else {
            const sl = el('div', 'sl');
            const tr = el('div', 'sl-track');
            const inp = el('input');
            inp.type = 'range';
            inp.min = o.min; inp.max = o.max; inp.step = o.step; inp.value = v;
            inp.style.setProperty('--p', (((v - o.min) / (o.max - o.min)) * 100) + '%');
            inp.addEventListener('input', () => set(o.id, parseFloat(inp.value)));
            const def = el('i', 'sl-def');
            def.style.left = (((o.def - o.min) / (o.max - o.min)) * 100) + '%';
            tr.append(inp, def);
            const valBtn = el('button', 'sl-v' + (Math.abs(v - o.def) > 1e-6 ? ' chg' : ''), fmt(v));
            valBtn.type = 'button';
            valBtn.title = tt('Двойной клик: сброс', 'Double click: reset');
            valBtn.addEventListener('dblclick', () => set(o.id, o.def));
            sl.append(tr, valBtn);
            wrap.append(sl);
        }
        return wrap;
    }

    function syncControl(wrap) {
        const o = byId[wrap.dataset.id];
        if (!o) return;
        const v = S.values[o.id];
        if (o.type === 'toggle') {
            const b = $('.tg', wrap);
            if (b) b.setAttribute('aria-pressed', v ? 'true' : 'false');
        } else if (o.type === 'text') {
            const inp = $('.ctl-text', wrap);
            if (inp && document.activeElement !== inp) inp.value = v || '';
        } else if (o.type === 'select' && o.dropdown) {
            const sel = $('.ctl-select', wrap);
            const numBox = $('.ctl-num', wrap);
            const known = o.choices.some(c => c.v === v);
            if (sel) sel.value = known ? v : (o.custom ? CUSTOM : o.choices[0].v);
            if (numBox) {
                numBox.classList.toggle('on', !known);
                if (!known && document.activeElement !== numBox) numBox.value = v;
            }
        } else if (o.type === 'select') {
            $$('.seg button', wrap).forEach(b => b.classList.toggle('on', b.dataset.v === v));
        } else {
            const inp = $('input[type="range"]', wrap);
            const valBtn = $('.sl-v', wrap);
            if (inp) {
                inp.value = v;
                inp.style.setProperty('--p', (((v - o.min) / (o.max - o.min)) * 100) + '%');
            }
            if (valBtn) {
                valBtn.textContent = fmt(v);
                valBtn.classList.toggle('chg', Math.abs(v - o.def) > 1e-6);
            }
        }
    }

    // ---------------------------------------------------------------- chrome / header
    const TABS = () => [
        ['home', tt('Главная', 'Home')],
        ['adv', tt('Настройки', 'Settings')],
        ['keys', tt('Клавиши', 'Keys')],
        ['news', tt('Обновления', 'Updates')],
    ];

    function buildTabs() {
        const tabs = $('#tabs');
        tabs.innerHTML = '';
        TABS().forEach(([id, lbl]) => {
            const b = el('button', 'tab' + (S.tab === id ? ' on' : ''), esc(lbl));
            b.type = 'button';
            b.dataset.tab = id;
            b.addEventListener('click', () => showTab(id));
            tabs.append(b);
        });
    }

    function buildSwatches() {
        const sw = $('#swatches');
        sw.innerHTML = '<span>' + tt('Цвет', 'Hue') + '</span>';
        const titles = {
            emerald: tt('Изумруд (CryMT)', 'Emerald (CryMT)'),
            green: tt('Зелёный (Crysis)', 'Green (Crysis)'),
            amber: tt('Жёлтый (Crysis)', 'Amber (Crysis)'),
            blue: tt('Голубой (Crysis)', 'Blue (Crysis)'),
            white: tt('Белый (Crysis)', 'White (Crysis)'),
        };
        THEMES.forEach(t => {
            const b = el('button', 'sw' + (theme === t ? ' on' : ''));
            b.type = 'button';
            b.dataset.t = t;
            b.title = titles[t];
            b.addEventListener('click', () => switchTheme(t));
            sw.append(b);
        });
    }

    function buildHeader() {
        buildTabs();
        buildSwatches();
        const langSeg = seg(LANGS, lang, l => switchLang(l));
        langSeg.id = 'langSeg';
        $('#langSeg').replaceWith(langSeg);

        $('.top').addEventListener('mousedown', e => {
            if (e.button === 0 && !e.target.closest('button, input, select, a, [role="button"]')) { e.preventDefault(); host.drag(); }
        });
        $('.top').addEventListener('dblclick', e => {
            if (!e.target.closest('button, input, select, a, [role="button"]')) host.max();
        });
        $$('.grips i').forEach(g => g.addEventListener('mousedown', e => { if (e.button === 0) { e.preventDefault(); host.resize(g.dataset.e); } }));
        $('#winMax').addEventListener('click', host.max);
        $('#winMin').addEventListener('click', host.min);
        $('#winClose').addEventListener('click', host.close);
        $('#play').addEventListener('click', () => { if (!S.busy) host.play(); });
        document.documentElement.classList.toggle('in-host', !!wv);
    }

    function switchTheme(t) {
        if (!THEMES.includes(t) || t === theme) return;
        theme = t;
        saveLocal();
        host.saveSoon();
        applyChrome();
    }

    function switchLang(l) {
        if (l === lang) return;
        setLang(l);
        saveLocal();
        host.saveSoon();
        applyChrome();
        buildTabs();
        buildHome();
        buildAdv();
        buildKeys();
        buildNews();
        showTab(S.tab);
    }

    const isWars = () => !!(C.STATUS && C.STATUS.wars);
    const gameName = () => isWars() ? 'Crysis Wars 1.5' : 'Crysis 1.2.1';
    const bench = () => (isWars() && C.BENCH_WARS ? C.BENCH_WARS : C.BENCH);

    function applyChrome() {
        document.documentElement.lang = lang;
        document.documentElement.dataset.theme = theme;
        $('#brandVer').textContent = C.STATUS.installed ? 'v' + C.STATUS.installed : 'v22';
        $('#brandSub').textContent = gameName() + ' · 64-bit';
        $$('#swatches .sw').forEach(b => b.classList.toggle('on', b.dataset.t === theme));
        $$('#langSeg button').forEach(b => b.classList.toggle('on', b.dataset.v === lang));
        $('#winMin').title = tt('Свернуть', 'Minimize');
        $('#winMax').title = document.documentElement.classList.contains('maxed') ? tt('Восстановить', 'Restore') : tt('Развернуть', 'Maximize');
        $('#winClose').title = tt('Закрыть', 'Close');
        send('lang\n' + lang);
    }

    function showTab(id) {
        S.tab = id;
        saveLocal();
        $$('.tab').forEach(b => b.classList.toggle('on', b.dataset.tab === id));
        $$('.view').forEach(v => v.classList.toggle('on', v.id === 'view-' + id));
        sync();
    }

    // ---------------------------------------------------------------- home
    function buildHome() {
        const root = $('#view-home');
        root.innerHTML =
            '<div class="home-head"><h2>' + tt('Режим запуска', 'Launch mode') + '</h2>' +
            '<p>' + tt('Выберите базовый режим — сглаживание и параметры эффектов настраиваются ниже.', 'Select a base mode — anti-aliasing and effects are configured below.') + '</p></div>' +
            '<div class="presets" id="presetGrid"></div>' +
            '<div class="deck">' +
              '<div class="panel cut deck-box" id="deckLeft"></div>' +
              '<div class="panel cut deck-box" id="deckRight"></div>' +
            '</div>';

        const grid = $('#presetGrid', root);
        C.PRESETS.forEach((p, idx) => {
            const card = el('div', 'card panel cut');
            card.dataset.preset = p.id;
            card.innerHTML =
                '<div class="card-top"><span class="card-idx">' + String(idx + 1).padStart(2, '0') + '</span><span class="card-tag">' + esc(p.tag) + '</span></div>' +
                '<div class="card-name">' + esc(p.label) + '</div>' +
                '<div class="card-text">' + esc(p.text) + '</div>' +
                '<div class="pills">' + p.pills.map(([k, on]) => '<span class="pill' + (on ? ' on' : '') + '">' + esc(k) + '</span>').join('') + '</div>' +
                '<div class="card-foot">' +
                  '<div class="card-stat"><span>' + tt('Нагрузка GPU', 'GPU load') + '</span><b></b></div>' +
                  '<span class="meter"><i></i></span>' +
                  '<div class="card-state"></div>' +
                '</div>';
            card.addEventListener('click', () => pickPreset(p));
            grid.append(card);
        });

        const left = $('#deckLeft', root);
        left.innerHTML =
            '<div class="deck-head"><h3>' + tt('Параметры режима', 'Mode settings') + '</h3><span id="deckLeftMode"></span></div>' +
            '<div class="aa-strip">' +
              '<div class="aa-label"><span>' + tt('Сглаживание', 'Anti-aliasing') + '</span><b id="aaValLabel"></b></div>' +
              '<div class="aa-row" id="aaRow"></div>' +
              '<div class="aa-hint" id="aaHint"></div>' +
            '</div>' +
            '<div class="q-grid" id="qGrid"></div>' +
            '<button type="button" class="perf-toggle" id="perfBtn"><span>' + tt('Оценка нагрузки GPU и замеры FPS (2560×1440)', 'GPU cost breakdown & FPS bench (2560x1440)') + '</span><b id="perfSummary"></b></button>' +
            '<div class="perf-drawer" id="perfDrawer"></div>' +
            '<ul class="home-notes" id="homeNotes"></ul>';

        const aaRow = $('#aaRow', left);
        byId.aaMode.choices.forEach(c => {
            const b = el('button', 'aa-btn');
            b.type = 'button';
            b.dataset.v = c.v;
            b.addEventListener('click', () => set('aaMode', c.v));
            aaRow.append(b);
        });

        const qGrid = $('#qGrid', left);
        ['giQuality', 'waterFluid', 'vfogVolumes'].forEach(id => {
            const o = byId[id];
            const item = el('div', 'q-item');
            item.dataset.id = id;
            item.title = o.hint;
            item.innerHTML = '<span>' + esc(o.label) + '</span>';
            item.append(makeControl(o, true));
            qGrid.append(item);
        });

        $('#perfBtn', left).addEventListener('click', () => {
            S.perfOpen = !S.perfOpen;
            saveLocal();
            syncHome();
        });

        const right = $('#deckRight', root);
        right.innerHTML =
            '<div class="deck-head"><h3>' + tt('Запуск и моды', 'Launch & mods') + '</h3><span>' + esc(gameName()) + ' · x64</span></div>' +
            '<div class="quick-cols">' +
              '<div><div class="qgroup-title">' + tt('Игра и окно', 'Game & window') + '</div><div id="qColA"></div></div>' +
              '<div><div class="qgroup-title">' + tt('Моды и редактор', 'Mods & editor') + '</div><div id="qColB"></div></div>' +
            '</div>' +
            '<div class="quick-btns">' +
              '<button type="button" class="btn ghost" id="btnAdv">' + tt('Все настройки', 'All settings') + '</button>' +
              '<button type="button" class="btn ghost" id="btnMods">' + tt('Папка Mods', 'Mods folder') + '</button>' +
              '<button type="button" class="btn" id="btnEditor">' + tt('Редактор', 'Editor') + '</button>' +
            '</div>';

        ['fpsLimit', 'borderless', 'pause', 'keys', 'overlay'].forEach(id => {
            const o = byId[id];
            const row = el('div', 'qrow');
            row.dataset.id = id;
            row.title = o.hint;
            row.innerHTML = '<span>' + esc(o.label) + '</span>';
            row.append(makeControl(o, true));
            $('#qColA', right).append(row);
        });
        ['mod', 'modShaders', 'editorCryMT', 'afterStart'].forEach(id => {
            const o = byId[id];
            const row = el('div', 'qrow');
            row.dataset.id = id;
            row.title = o.hint;
            row.innerHTML = '<span>' + esc(o.label) + '</span>';
            row.append(makeControl(o, true));
            $('#qColB', right).append(row);
        });

        $('#btnAdv', right).addEventListener('click', () => showTab('adv'));
        $('#btnMods', right).addEventListener('click', () => host.open('mods'));
        $('#btnEditor', right).addEventListener('click', () => { if (!S.busy) host.editor(); });
    }

    function syncHome() {
        const root = $('#view-home');
        const vals = S.values;
        const cur = currentPreset(vals);
        const dx12 = MODES.dx12Mode(vals);
        const giActive = dx12 && vals.gi && !modGiOff(vals);

        $$('#presetGrid .card', root).forEach(card => {
            const p = C.PRESETS.find(x => x.id === card.dataset.preset);
            const pv = presetValues(p, vals);
            const ms = loadMs(pv);
            const isCur = cur.preset && cur.preset.id === p.id;
            card.classList.toggle('on', isCur);
            $('.card-stat b', card).textContent = ms ? '≈ ' + fmt(ms) + tt(' мс', ' ms') : '—';
            $('.meter i', card).style.width = Math.min(100, (ms / MS_SCALE) * 100) + '%';
            $('.card-state', card).textContent = isCur
                ? (cur.diff ? tt('● Изменено (', '● Modified (') + cur.diff + ')' : tt('● Выбрано', '● Selected'))
                : '';
        });

        $('#deckLeftMode', root).textContent = cur.preset ? cur.preset.label : tt('Свои настройки', 'Custom');

        const curAa = byId.aaMode.choices.find(c => c.v === vals.aaMode) || byId.aaMode.choices[0];
        $('#aaValLabel', root).textContent = dx12 ? curAa.label : tt('MSAA из настроек игры', 'In-game MSAA');
        $$('#aaRow .aa-btn', root).forEach(b => {
            const c = byId.aaMode.choices.find(x => x.v === b.dataset.v);
            const cost = byId.aaMode.ms(c.v);
            b.classList.toggle('on', dx12 && vals.aaMode === c.v);
            b.disabled = !dx12;
            b.innerHTML = '<span>' + esc(c.label) + '</span><i>' +
                (c.v === 'auto' ? (C.STATUS.dlss ? 'DLAA' : 'FSR') : (cost ? fmt(cost) + tt(' мс', ' ms') : '—')) + '</i>';
        });
        $('#aaHint', root).textContent = dx12
            ? curAa.desc
            : tt('В режиме без DirectX 12 работает штатный MSAA или выкл из настроек Crysis.', 'Outside DirectX 12, stock MSAA/Off from Crysis settings applies.');

        const qGrid = $('#qGrid', root);
        qGrid.style.display = giActive ? 'grid' : 'none';
        if (giActive) $$('.ctl', qGrid).forEach(syncControl);

        $$('#deckRight .qrow', root).forEach(row => {
            const o = byId[row.dataset.id];
            if (o.id === 'mod') {
                const sel = $('.ctl-select', row);
                if (sel) {
                    const prev = sel.value;
                    sel.innerHTML = '';
                    o.choices.forEach(c => {
                        const op = document.createElement('option');
                        op.value = c.v;
                        op.textContent = c.label;
                        sel.append(op);
                    });
                    sel.value = vals.mod || prev || '';
                }
            }
            const b = blocker(o, vals);
            row.style.opacity = b ? '0.52' : '';
            syncControl($('.ctl', row));
        });

        const editorBtn = $('#btnEditor', root);
        if (editorBtn) {
            editorBtn.disabled = S.busy;
            editorBtn.textContent = S.busy ? tt('Запуск…', 'Starting…') : tt('Редактор', 'Editor');
        }

        const totalMs = loadMs(vals);
        $('#perfSummary', root).textContent = '≈ ' + fmt(totalMs) + tt(' мс ', ' ms ') + (S.perfOpen ? '▲' : '▼');
        const drawer = $('#perfDrawer', root);
        drawer.classList.toggle('open', !!S.perfOpen);
        if (S.perfOpen) {
            const activeCosts = C.OPTIONS.filter(o => o.ms && !blocker(o, vals) && o.ms(vals[o.id]) > 0);
            const B = bench(), base = B.fps.vanilla;
            let bKey = cur.preset ? cur.preset.id : 'full';
            if (bKey === 'dx12' && C.STATUS.dlss && MODES.dlaaMode(vals) && B.fps.dlaa) bKey = 'dlaa';
            const curBench = B.fps[bKey] || null;
            drawer.innerHTML =
                '<div class="perf-col"><h4>' + tt('Проходы на GPU (1440p)', 'GPU pass breakdown (1440p)') + '</h4>' +
                (activeCosts.length
                    ? activeCosts.map(o => '<div class="kv-line"><span>' + esc(o.label) + '</span><b>' + fmt(o.ms(vals[o.id])) + tt(' мс', ' ms') + '</b></div>').join('')
                    : '<div class="kv-line"><span>' + tt('Доп. нагрузка CryMT', 'CryMT GPU overhead') + '</span><b>' + tt('0 мс', '0 ms') + '</b></div>') +
                '</div>' +
                '<div class="perf-col"><h4>' + esc(tt('Замер автора (', 'Author bench (') + B.system.split('·')[1].trim() + ')') + '</h4>' +
                B.tests.map(t => {
                    const v = curBench && curBench[t.id];
                    const b = base && base[t.id];
                    if (!v) return '<div class="kv-line"><span>' + esc(t.label) + '</span><b>—</b></div>';
                    const avg = Math.round(v[0]);
                    const g = bKey === 'vanilla' || !b || !b[0] ? null : Math.round((v[0] / b[0] - 1) * 100);
                    return '<div class="kv-line" title="' + esc(t.hint) + '"><span>' + esc(t.label) + '</span><b>' + avg + ' FPS' +
                        (g === null ? '' : '<i class="' + (g >= 0 ? 'up' : 'down') + '">' + (g >= 0 ? '+' : '') + g + '%</i>') + '</b></div>';
                }).join('') + '</div>';
        }

        const notes = [];
        const mod = modOf(vals);
        if (mod) {
            if (mod.sdk) {
                notes.push([false, mod.name + tt(': использует CryMT Shader SDK — эффекты работают без конфликта.', ': uses CryMT Shader SDK — effects run without conflicts.')]);
                if (mod.off && mod.off.length) {
                    notes.push([true, mod.name + tt(': отключено автором мода: ', ': disabled by mod manifest: ') + mod.off.join(', ')]);
                }
            } else if (modGiOff(vals) && dx12 && vals.gi) {
                notes.push([true, mod.name + tt(': меняет шейдеры игры — GI автоматически выключен во избежание артефактов.', ': overrides game shaders — GI auto-disabled to avoid visual glitches.')]);
            } else if (modGiRisk(vals)) {
                notes.push([true, mod.name + tt(': GI принудительно включён поверх чужих шейдеров на ваш риск.', ': GI forced over non-SDK mod shaders at your own risk.')]);
            }
        }
        if (msaaOff(vals)) notes.push([true, tt('MSAA из настроек игры автоматически выключен (в DirectX 12 используйте сглаживание выше).', 'In-game MSAA is disabled in DX12 mode (pick anti-aliasing above).')]);
        if (dx12 && vals.gi && vals.reflQuality === 'normal') notes.push([true, tt('Выбран режим отражений «Воксели» — PBR-материалы отключены (переключите в PBR и отражения).', 'Reflections set to Voxels — PBR materials inactive (change in PBR & reflections).')]);
        if (giActive) notes.push([false, tt('Подключается пакет шейдеров Game\\zzCryMT.pak (24 файла CryFX + CryMT Shader SDK).', 'Mounts Game\\zzCryMT.pak shader patch (24 CryFX files + CryMT Shader SDK).')]);
        $('#homeNotes', root).innerHTML = notes.map(([w, txt]) => '<li' + (w ? ' class="warn"' : '') + '>' + esc(txt) + '</li>').join('');
    }

    // ---------------------------------------------------------------- adv (all settings)
    function matches(o, q) {
        if (!q) return true;
        const iniKey = Array.isArray(o.ini[0]) ? o.ini.map(p => p[1]).join(' ') : o.ini[1];
        return (o.label + ' ' + o.hint + ' ' + o.affects + ' ' + iniKey).toLowerCase().includes(q);
    }

    function buildAdv() {
        const root = $('#view-adv');
        root.innerHTML =
            '<div class="adv">' +
              '<aside class="nav panel cut" id="advNav"></aside>' +
              '<div class="list panel cut">' +
                '<div class="list-head"><input class="search" id="advSearch" type="search" placeholder="' + tt('Поиск по настройкам и ключам CryMT.ini…', 'Search settings or CryMT.ini keys…') + '" value="' + esc(S.query) + '"></div>' +
                '<div class="list-body" id="advBody"></div>' +
              '</div>' +
              '<aside class="side" id="advSide"></aside>' +
            '</div>';

        $('#advSearch', root).addEventListener('input', e => {
            S.query = e.target.value;
            buildAdvList();
            syncAdvSide();
        });
        buildAdvList();
        syncAdvSide();
    }

    function buildAdvList() {
        const nav = $('#advNav');
        const body = $('#advBody');
        if (!nav || !body) return;
        const q = S.query.trim().toLowerCase();
        nav.innerHTML = '<div class="nav-title">' + tt('Разделы', 'Sections') + '</div>';
        body.innerHTML = '';

        let totalShown = 0;
        C.SECTIONS.forEach(s => {
            const all = C.OPTIONS.filter(o => o.section === s.id && matches(o, q));
            const vis = all.filter(o => q || S.expert || !o.expert);
            totalShown += vis.length;
            const a = el('button', 'nav-item' + (vis.length ? '' : ' empty'));
            a.type = 'button';
            a.innerHTML = '<span class="n">' + secById[s.id].n + '</span><span>' + esc(s.label) + '</span><em>' + vis.length + '</em>';
            a.addEventListener('click', () => {
                const secEl = $('#sec-' + s.id);
                if (secEl) body.scrollTo({top: secEl.offsetTop - 6, behavior: 'smooth'});
            });
            nav.append(a);

            if (!vis.length) return;
            const sec = el('div', 'sec');
            sec.id = 'sec-' + s.id;
            const hidden = all.length - vis.length;
            sec.innerHTML = '<h3><span>' + secById[s.id].n + ' · ' + esc(s.label) + '</span>' +
                (hidden ? '<button type="button" class="sec-more">+' + hidden + tt(' для энтузиастов', ' expert') + '</button>' : '') + '</h3>';
            if (hidden) $('.sec-more', sec).addEventListener('click', () => { S.expert = true; saveLocal(); buildAdvList(); syncAdvSide(); });

            vis.forEach(o => {
                const b = blocker(o, S.values);
                const row = el('div', 'opt' + (S.focus === o.id ? ' cur' : '') + (b ? ' off' : '') + (!same(S.values[o.id], o.def) ? ' changed' : ''));
                row.dataset.id = o.id;
                row.innerHTML = '<div class="opt-main"><div class="opt-label"><i class="opt-chg"></i><span>' + esc(o.label) + '</span></div>' +
                    '<div class="opt-why">' + (b ? tt('не активно: требуется ', 'inactive: requires ') + esc(b) : '') + '</div></div>';
                row.append(makeControl(o, false));
                row.addEventListener('mouseenter', () => {
                    if (S.focus !== o.id) {
                        S.focus = o.id;
                        $$('#advBody .opt').forEach(x => x.classList.toggle('cur', x === row));
                        syncAdvSide();
                    }
                });
                sec.append(row);
            });
            body.append(sec);
        });

        if (!totalShown) {
            body.innerHTML = '<div class="empty-list">' + tt('Ничего не найдено по запросу «', 'Nothing matched «') + esc(S.query) + '»</div>';
        }

        const exp = el('div', 'nav-exp');
        exp.innerHTML = '<div><b>' + tt('Режим энтузиаста', 'Enthusiast mode') + '</b><span>' + tt('показать все тонкие опции', 'show all fine-tuning options') + '</span></div>';
        exp.append(toggleButton(S.expert, () => { S.expert = !S.expert; saveLocal(); buildAdvList(); syncAdvSide(); }));
        const rst = el('button', 'btn ghost', esc(tt('Сбросить всё', 'Reset all')));
        rst.type = 'button';
        rst.addEventListener('click', resetAll);
        nav.append(exp, rst);
    }

    function syncRows() {
        $$('#advBody .opt').forEach(row => {
            const o = byId[row.dataset.id];
            if (!o) return;
            const b = blocker(o, S.values);
            row.classList.toggle('cur', S.focus === o.id);
            row.classList.toggle('off', !!b);
            row.classList.toggle('changed', !same(S.values[o.id], o.def));
            const why = $('.opt-why', row);
            if (why) why.textContent = b ? tt('не активно: требуется ', 'inactive: requires ') + b : '';
            syncControl($('.ctl', row));
        });
    }

    function syncAdvSide() {
        const side = $('#advSide');
        if (!side) return;
        const o = byId[S.focus] || byId.mode;
        const iniLine = Array.isArray(o.ini[0]) ? o.ini.map(p => '[' + p[0] + '] ' + p[1]).join(', ') : '[' + o.ini[0] + '] ' + o.ini[1];
        const iniPreview = S.expert ? iniText(S.values) : '';
        side.innerHTML =
            '<div class="help panel cut">' +
              '<div class="help-sec">' + secById[o.section].n + ' · ' + esc(secById[o.section].label) + '</div>' +
              '<h3>' + esc(o.label) + '</h3>' +
              '<p>' + esc(o.hint) + '</p>' +
              '<div class="kv"><span>' + tt('Влияет на', 'Affects') + '</span><div>' + esc(o.affects) + '</div></div>' +
              '<div class="kv"><span>' + tt('Сейчас', 'Current') + '</span><div><b>' + esc(valueLabel(o, S.values[o.id])) + '</b></div></div>' +
              (o.hotkey ? '<div class="kv"><span>' + tt('В игре', 'In game') + '</span><div><kbd>' + esc(o.hotkey) + '</kbd></div></div>' : '') +
              '<div class="kv"><span>CryMT.ini</span><div><code>' + esc(iniLine) + '</code></div></div>' +
            '</div>' +
            (S.expert
                ? '<div class="ini panel cut"><div class="ini-head"><span>CryMT.ini</span><button class="btn small ghost" id="copyIniBtn" type="button">' + tt('Копировать', 'Copy') + '</button></div><pre>' + esc(iniPreview) + '</pre></div>'
                : '');
        const cp = $('#copyIniBtn', side);
        if (cp) {
            cp.addEventListener('click', () => {
                if (navigator.clipboard && navigator.clipboard.writeText) {
                    navigator.clipboard.writeText(iniPreview).then(() => toast(tt('CryMT.ini скопирован', 'CryMT.ini copied')), () => {});
                }
            });
        }
    }

    // ---------------------------------------------------------------- keys
    function buildKeys() {
        const root = $('#view-keys');
        root.innerHTML =
            '<div class="keys-layout">' +
              '<div class="panel cut keys-card">' +
                '<h3>' + tt('Управление панелью CryMT (Numpad)', 'CryMT in-game panel (Numpad)') + '</h3>' +
                '<p>' + tt('Панель открывается прямо поверх игры (нужен включённый NumLock). Язык панели синхронизируется с языком лаунчера.', 'Opens live over the game (keep NumLock on). Panel language matches launcher language.') + '</p>' +
                '<div class="numpad" id="numpadGrid">' +
                  '<div class="nkey muted"><b>NumLock</b><span>' + tt('Включён', 'Keep on') + '</span></div>' +
                  '<div class="nkey active" data-k="Num /"><b>Num /</b><span>' + tt('Показать / скрыть', 'Show / hide') + '</span></div>' +
                  '<div class="nkey muted"><b>Num *</b><span>—</span></div>' +
                  '<div class="nkey active" data-k="Num -"><b>Num -</b><span>' + tt('Время −1 ч', 'Time -1 h') + '</span></div>' +

                  '<div class="nkey active" data-k="Num 7"><b>Num 7</b><span>' + tt('Пред. вкладка', 'Prev tab') + '</span></div>' +
                  '<div class="nkey active" data-k="Num 8"><b>Num 8</b><span>' + tt('Строка вверх', 'Row up') + '</span></div>' +
                  '<div class="nkey active" data-k="Num 9"><b>Num 9</b><span>' + tt('След. вкладка', 'Next tab') + '</span></div>' +
                  '<div class="nkey active tall" data-k="Num +"><b>Num +</b><span>' + tt('Время +1 ч', 'Time +1 h') + '</span></div>' +

                  '<div class="nkey active" data-k="Num 4"><b>Num 4</b><span>' + tt('Значение −', 'Value -') + '</span></div>' +
                  '<div class="nkey active" data-k="Num 5"><b>Num 5</b><span>' + tt('Сброс строки', 'Reset row') + '</span></div>' +
                  '<div class="nkey active" data-k="Num 6"><b>Num 6</b><span>' + tt('Значение +', 'Value +') + '</span></div>' +

                  '<div class="nkey muted"><b>Num 1</b><span>—</span></div>' +
                  '<div class="nkey active" data-k="Num 2"><b>Num 2</b><span>' + tt('Строка вниз', 'Row down') + '</span></div>' +
                  '<div class="nkey muted"><b>Num 3</b><span>—</span></div>' +
                  '<div class="nkey muted tall"><b>Enter</b><span>—</span></div>' +

                  '<div class="nkey active wide" data-k="Num 0"><b>Num 0</b><span>' + tt('Снимок кубкарты в logs\\play', 'Dump cubemap to logs\\play') + '</span></div>' +
                  '<div class="nkey muted"><b>Num .</b><span>—</span></div>' +
                '</div>' +
                '<div class="key-readout" id="keyReadout"></div>' +
              '</div>' +
              '<div class="panel cut keys-card">' +
                '<h3>' + tt('Дополнительные клавиши', 'Extra shortcuts') + '</h3>' +
                '<p>' + tt('Работают на основной клавиатуре в режимах CryMT.', 'Work on the main keyboard in CryMT modes.') + '</p>' +
                '<div class="key-list">' +
                  '<div class="key-item"><kbd>Ctrl+F11</kbd><div><b>' + tt('Оверлей производительности', 'Performance overlay') + '</b><span>' + tt('FPS, время кадра GPU/CPU и загрузка потоков.', 'FPS, GPU/CPU frame time and thread load.') + '</span></div></div>' +
                  '<div class="key-item"><kbd>PgUp</kbd><div><b>' + tt('Снимок 8 кадров для отчёта', 'Capture 8 frames for bug report') + '</b><span>' + tt('Сохраняет логи и серию кадров в CryMT\\logs\\play.', 'Saves logs and frame sequence into CryMT\\logs\\play.') + '</span></div></div>' +
                '</div>' +
              '</div>' +
            '</div>';

        $$('#numpadGrid .nkey.active', root).forEach(kEl => {
            const pick = () => { S.activeKey = kEl.dataset.k; syncKeys(); };
            kEl.addEventListener('mouseenter', pick);
            kEl.addEventListener('click', pick);
        });
        syncKeys();
    }

    function syncKeys() {
        const root = $('#view-keys');
        const grid = $('#numpadGrid', root);
        if (!grid) return;
        $$('.nkey.active', grid).forEach(kEl => kEl.classList.toggle('sel', kEl.dataset.k === S.activeKey));
        const info = C.KEY_INFO[S.activeKey] || '';
        $('#keyReadout', root).innerHTML = '<b>' + esc(S.activeKey) + '</b><span>' + esc(info) + '</span>';
    }

    // ---------------------------------------------------------------- news / updates
    function buildNews() {
        const st = C.STATUS, u = S.upd;
        const v = $('#view-news');
        if (!v) return;
        v.innerHTML = '';
        const wrap = el('div', 'news');
        const list = el('div', 'panel cut news-box');
        const day = iso => (iso ? iso.slice(8, 10) + '.' + iso.slice(5, 7) + '.' + iso.slice(0, 4) : '');
        const notes = body => {
            const text = String(body || '').replace(/\r/g, '');
            const parts = text.split(/^## +/m);
            const mine = parts.find(x => x.startsWith(lang === 'en' ? 'English' : 'Русский' /* not ui */));
            const lines = (mine ? mine.slice(mine.indexOf('\n') + 1) : text).split('\n');
            let html = '', inList = false;
            const inline = s => esc(s).replace(/\*\*(.+?)\*\*/g, '<b>$1</b>').replace(/`([^`]+)`/g, '<code>$1</code>');
            for (const raw of lines) {
                const item = raw.match(/^(\s*)(?:[-*]|\d+\.)\s+(.*)$/);
                if (item) {
                    if (!inList) { html += '<ul class="rel">'; inList = true; }
                    html += '<li' + (item[1].length >= 2 ? ' class="sub"' : '') + '>' + inline(item[2]) + '</li>';
                    continue;
                }
                if (inList) { html += '</ul>'; inList = false; }
                if (raw.trim()) html += '<p>' + inline(raw.trim()) + '</p>';
            }
            return html + (inList ? '</ul>' : '');
        };
        const rels = (u.releases || []).filter(r => !r.draft && (S.channel === 'test' || !r.prerelease)).slice(0, 8);
        list.innerHTML = tt('<h3>Что нового</h3>', '<h3>What\'s new</h3>') + (rels.length
            ? rels.map(r => '<article><time>' + esc(day(r.published_at)) + '</time><div><b>' + esc(r.name || r.tag_name) +
                (r.prerelease ? tt(' <span class="chip">тест</span>', ' <span class="chip">test</span>') : '') + '</b>' + notes(r.body) + '</div></article>').join('')
            : C.NEWS.map(n => '<article><time>' + esc(n.date) + '</time><div><b>' + esc(n.title) + '</b><p>' + esc(n.text) + '</p></div></article>').join(''));

        const side = el('div', 'panel cut news-box');
        const installed = st.installed ? 'v' + st.installed + (st.installedDate ? ' · ' + st.installedDate : '') : tt('не через лаунчер', 'not installed via launcher');
        let box = '';
        if (u.state === 'checking' || u.state === 'verifying') box = tt('<div class="kv"><span>Обновления</span><div class="dim">проверяю…</div></div>', '<div class="kv"><span>Updates</span><div class="dim">checking…</div></div>');
        else if (u.state === 'available' && u.manifest)
            box = tt('<div class="upd"><div><b>Доступна v', '<div class="upd"><div><b>Available: v') + esc(u.manifest.version) + (u.release && u.release.prerelease ? tt(' (тест)', ' (test)') : '') + '</b><span>' +
                esc(u.manifest.date) + ' · ' + u.manifest.files + tt(' файлов · ', ' files · ') + (u.manifest.bytes / 1048576).toFixed(1) + tt(' МБ · подпись проверена</span></div></div>', ' MB · signature checked</span></div></div>');
        else if (u.state === 'installing' || u.progress) {
            const p = u.progress || {};
            const names = {download: tt('скачиваю', 'downloading'), unpack: tt('распаковываю', 'unpacking'), check: tt('сверяю файлы', 'checking files'), install: tt('ставлю', 'installing')};
            const pct = p.total ? Math.round(p.done / p.total * 100) : 0;
            box = '<div class="upd"><div><b>' + esc(names[p.stage] || tt('начинаю', 'starting')) + (p.total ? ' · ' + pct + '%' : '') + '</b>' +
                (p.stage === 'download' ? '<span>' + (p.done / 1048576).toFixed(1) + tt(' МБ', ' MB') + (p.total ? tt(' из ', ' of ') + (p.total / 1048576).toFixed(1) : '') + '</span>' : '') +
                '</div><span class="meter"><i style="width:' + Math.min(100, pct) + '%"></i></span></div>';
        }
        else if (u.state === 'latest') box = tt('<div class="kv"><span>Обновления</span><div>установлена последняя</div></div>', '<div class="kv"><span>Updates</span><div>up to date</div></div>');
        else if (u.state === 'none') box = tt('<div class="kv"><span>Обновления</span><div class="dim">в канале пока нет сборок</div></div>', '<div class="kv"><span>Updates</span><div class="dim">no builds in this channel yet</div></div>');
        else if (u.state === 'restarting') box = tt('<div class="kv"><span>Обновления</span><div>перезапуск…</div></div>', '<div class="kv"><span>Updates</span><div>restarting…</div></div>');
        else if (u.state === 'done')
            box = '<div class="upd"><div><b>' + esc(u.done) + tt(': готово</b><span>', ': done</b><span>') +
                (u.restart ? tt('Перезапустите лаунчер, чтобы закончить', 'Restart the launcher to finish') : tt('Можно играть', 'Ready to play')) + '</span></div></div>';
        else if (u.state === 'error') box = tt('<div class="kv"><span>Обновления</span><div class="warn">', '<div class="kv"><span>Updates</span><div class="warn">') + esc(u.error) + '</div></div>';

        side.innerHTML = tt('<h3>Версия и обновления</h3>', '<h3>Version & updates</h3>') +
            tt('<div class="kv"><span>Установлено</span><div>', '<div class="kv"><span>Installed</span><div>') + esc(installed) + '</div></div>' + box +
            tt('<div class="kv"><span>Канал</span><div class="chan"></div></div>', '<div class="kv"><span>Channel</span><div class="chan"></div></div>') +
            '<div class="btns"></div>' +
            tt('<p class="fine">Сборки загружаются из релизов github.com/', '<p class="fine">Builds are fetched from github.com/') + esc(C.UPDATE.repo) +
            tt('. Проверяются цифровая подпись манифеста и SHA-256 каждого файла; старые файлы сохраняются для отката. CryMT.ini не перезаписывается.</p>',
               '. Manifest signature and file SHA-256 checksums are verified before install; previous files are kept for rollback. CryMT.ini is preserved.</p>');

        $('.chan', side).append(seg([['stable', tt('Стабильный', 'Stable')], ['test', tt('Тестовый', 'Test')]], S.channel, c => {
            S.channel = c;
            saveLocal();
            toast(c === 'test' ? tt('Тестовый канал: ранние сборки сразу после правок', 'Test channel: early pre-release builds') : tt('Стабильный канал', 'Stable channel'));
            checkUpdates();
        }));
        const btns = $('.btns', side);
        const addBtn = (label, cls, run) => {
            const b = el('button', 'btn' + (cls ? ' ' + cls : ''), esc(label));
            b.type = 'button';
            b.disabled = u.state === 'installing' || u.state === 'restarting';
            b.addEventListener('click', run);
            btns.append(b);
        };
        if (u.state === 'available') addBtn(tt('Обновить до v', 'Update to v') + u.manifest.version, '', installUpdate);
        if (u.state === 'done' && u.restart) addBtn(tt('Перезапустить лаунчер', 'Restart launcher'), '', restartLauncher);
        addBtn(tt('Проверить обновления', 'Check updates'), 'ghost', checkUpdates);
        addBtn(tt('Проверить файлы', 'Verify files'), 'ghost', host.verify);
        addBtn(tt('Откатить', 'Roll back'), 'ghost', host.rollback);
        addBtn(tt('Папка игры', 'Game folder'), 'ghost', () => host.open('game'));
        addBtn(tt('Логи CryMT', 'CryMT logs'), 'ghost', () => host.open('logs'));
        wrap.append(list, side);
        v.append(wrap);
    }

    // ---------------------------------------------------------------- compat & footer
    const compatLayers = () => (C.STATUS.compat && C.STATUS.compat.layers) || '';
    function compatName() {
        const names = {WIN95: 'Windows 95', WIN98: 'Windows 98', NT4SP5: 'Windows NT 4.0 SP5', WIN2000: 'Windows 2000', WINXP: 'Windows XP',
                       WINXPSP2: 'Windows XP SP2', WINXPSP3: 'Windows XP SP3', WINSRV03SP1: 'Windows Server 2003 SP1', WINSRV08SP1: 'Windows Server 2008 SP1',
                       VISTARTM: 'Windows Vista', VISTASP1: 'Windows Vista SP1', VISTASP2: 'Windows Vista SP2', WIN7RTM: 'Windows 7', WIN8RTM: 'Windows 8', WIN81RTM: 'Windows 8.1'};
        return compatLayers().split(' ').filter(Boolean).map(l => names[l] || l).join(', ');
    }
    function fixCompat() {
        if (C.STATUS.compat && C.STATUS.compat.machine)
            toast(tt('Windows запросит права администратора: режим совместимости задан для всех пользователей', 'Windows will request admin rights: compatibility mode is machine-wide'));
        host.compatFix();
    }

    function syncFooter() {
        const st = C.STATUS, vals = S.values;
        const dot = cls => '<i class="dot ' + cls + '"></i>';
        const shd = shadersNeeded(vals)
            ? dot('ok') + tt('Шейдеры: zzCryMT.pak (24)', 'Shaders: zzCryMT.pak (24)')
            : aaTemporal(vals)
                ? dot('ok') + tt('Шейдеры: малый пак (AA)', 'Shaders: small pak (AA)')
                : dot('') + tt('Шейдеры: сток', 'Shaders: stock');
        const mod = modOf(vals);
        $('#status').innerHTML =
            '<span title="' + esc(st.game) + '">' + dot(st.buildOk ? 'ok' : 'bad') + (isWars() ? 'Crysis Wars' : 'Crysis') + ' · ' + esc(st.build) +
                (st.buildOk ? '' : isWars() ? tt(' (нужен 6729)', ' (needs 6729)') : tt(' (нужен 6156)', ' (needs 6156)')) +
                (isWars() && st.warsDll === false ? tt(' · нет CryMT_Wars.dll', ' · no CryMT_Wars.dll') : '') + '</span>' +
            '<span>' + dot(st.launcherOk ? (st.launcherWarn ? 'warn' : 'ok') : 'bad') + esc(st.launcher) + '</span>' +
            (st.proxy === false ? '<span>' + dot('bad') + tt('Нет Bin64\\dbghelp.dll', 'Missing Bin64\\dbghelp.dll') + '</span>' : '') +
            '<span>' + shd + '</span>' +
            (mod ? '<span' + (modGiOff(vals) || modGiRisk(vals) ? ' class="warn"' : '') + '>' + dot(modGiOff(vals) || modGiRisk(vals) ? 'warn' : 'ok') +
                tt('Мод: ', 'Mod: ') + esc(mod.name) + (mod.sdk ? ' (SDK)' : (mod.gi && MODES.dx12Mode(vals) && vals.gi ? (modGiRisk(vals) ? tt(' · на свой риск', ' · force GI') : tt(' · GI выкл', ' · GI off')) : '')) + '</span>' : '') +
            (compatLayers() ? '<button class="linkish warn" type="button" id="compatLink">' + dot('warn') + tt('Совместимость: ', 'Compat: ') + esc(compatName()) + tt(' — снять', ' — remove') + '</button>' : '') +
            (S.upd.state === 'available' ? '<button class="linkish" type="button" id="updLink">' + dot('ok') + tt('Обновление v', 'Update v') + esc(S.upd.manifest.version) + '</button>' : '') +
            (S.upd.state === 'done' && S.upd.restart ? '<button class="linkish" type="button" id="restartLink">' + dot('ok') + tt('Перезапустить лаунчер', 'Restart launcher') + '</button>' : '');

        const u = $('#updLink');
        if (u) u.addEventListener('click', () => showTab('news'));
        const r = $('#restartLink');
        if (r) r.addEventListener('click', restartLauncher);
        const cl = $('#compatLink');
        if (cl) cl.addEventListener('click', fixCompat);

        $$('.tab').forEach(b => b.classList.toggle('badge', b.dataset.tab === 'news' && (S.upd.state === 'available' || (S.upd.state === 'done' && S.upd.restart))));

        const cur = currentPreset(vals);
        const ms = loadMs(vals);
        $('#barLoad').innerHTML =
            '<div><span>' + esc(cur.preset ? cur.preset.label : tt('Свои настройки', 'Custom')) + (cur.diff ? ' · ±' + cur.diff : '') + '</span>' +
            '<b>' + (ms ? '≈ ' + fmt(ms) + tt(' мс', ' ms') : '—') + '</b></div>' +
            '<span class="meter"><i style="width:' + Math.min(100, (ms / MS_SCALE) * 100) + '%"></i></span>';

        const play = $('#play');
        play.disabled = S.busy;
        play.textContent = S.busy ? tt('Запуск…', 'Starting…') : tt('Играть', 'Play');
    }

    function sync() {
        if (S.tab === 'home') syncHome();
        if (S.tab === 'adv') {
            syncRows();
            syncAdvSide();
            $$('#view-adv .nav-exp .tg').forEach(t => t.setAttribute('aria-pressed', S.expert ? 'true' : 'false'));
        }
        if (S.tab === 'keys') syncKeys();
        syncFooter();
    }

    buildHeader();
    applyChrome();
    buildHome();
    buildAdv();
    buildKeys();
    buildNews();
    showTab(TABS().some(t => t[0] === S.tab) ? S.tab : 'home');
    if (!wv) checkUpdates();
})();
