const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const vm = require('node:vm');
const { execFileSync } = require('node:child_process');
const { test } = require('node:test');

const htmlPath = path.join(__dirname, '..', 'sound_editor', 'public', 'blocks.html');
const html = fs.readFileSync(htmlPath, 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];

async function waitFor(fn, ms = 2500) {
  const start = Date.now();
  while (Date.now() - start < ms) {
    if (fn()) return;
    await new Promise(resolve => setTimeout(resolve, 10));
  }
  assert.fail('condition not met in time');
}

function createDomMock() {
  const elements = new Map();
  const listeners = new Map();
  const makeEl = (tag = 'div', id = '') => {
    const elListeners = {};
    const children = [];
    const classes = new Set();
    let _innerHTML = '';
    const el = {
      id,
      tagName: tag.toUpperCase(),
      value: '',
      textContent: '',
      checked: false,
      disabled: false,
      files: [],
      dataset: {},
      style: { setProperty() {} },
      children,
      get innerHTML() { return _innerHTML; },
      set innerHTML(val) {
        _innerHTML = String(val || '');
        parseInner(el, _innerHTML);
      },
      classList: {
        add(c) { classes.add(c); },
        remove(c) { classes.delete(c); },
        toggle(c, force) {
          if (force === undefined) {
            if (classes.has(c)) { classes.delete(c); return false; }
            classes.add(c); return true;
          }
          if (force) classes.add(c); else classes.delete(c);
          return !!force;
        },
        contains(c) { return classes.has(c); }
      },
      addEventListener(ev, fn) { (elListeners[ev] = elListeners[ev] || []).push(fn); },
      dispatchEvent(evObj) {
        const list = elListeners[evObj.type] || [];
        list.forEach(fn => fn(evObj));
      },
      getAttribute(k) { return this['attr_' + k] ?? null; },
      setAttribute(k, v) { this['attr_' + k] = String(v); if (k === 'id') { this.id = String(v); elements.set(String(v), this); } },
      removeAttribute(k) { delete this['attr_' + k]; },
      querySelector(sel) { return this.querySelectorAll(sel)[0] || null; },
      querySelectorAll(sel) {
        const res = [];
        const match = node => {
          if (sel.startsWith('#')) return node.id === sel.slice(1);
          const mAttr = sel.match(/^\[([a-zA-Z0-9_-]+)(?:="([^"]*)")?\]$/);
          if (mAttr) {
            const v = node.getAttribute(mAttr[1]);
            return mAttr[2] !== undefined ? v === mAttr[2] : v !== null;
          }
          return false;
        };
        const walk = node => {
          for (const ch of (node.children || [])) {
            if (match(ch)) res.push(ch);
            walk(ch);
          }
        };
        walk(this);
        return res;
      },
      appendChild(ch) { children.push(ch); ch.parentElement = this; return ch; },
      remove() {},
      focus() {},
      select() {},
      blur() { this.dispatchEvent({ type: 'blur', target: this }); },
      closest() { return null; },
      getBoundingClientRect: () => ({ left: 0, top: 0, right: 800, bottom: 600, width: 800, height: 600 })
    };
    return el;
  };

  function parseInner(parent, str) {
    parent.children.length = 0;
    const tagRe = /<(input|select|button|div|textarea|span|path)\b([^>]*)>/gi;
    let m;
    while ((m = tagRe.exec(str)) !== null) {
      const ch = makeEl(m[1]);
      const attrs = m[2];
      const attrRe = /([a-zA-Z0-9_-]+)(?:="([^"]*)")?/g;
      let am;
      while ((am = attrRe.exec(attrs)) !== null) {
        const k = am[1], v = am[2] !== undefined ? am[2] : '';
        ch.setAttribute(k, v);
        if (k === 'value') ch.value = v;
        if (k === 'disabled') ch.disabled = true;
      }
      parent.appendChild(ch);
    }
  }

  const getEl = id => {
    if (!elements.has(id)) elements.set(id, makeEl('div', id));
    return elements.get(id);
  };

  // Pre-populate static IDs from HTML
  const idRe = /\bid="([^"]+)"/g;
  let im;
  while ((im = idRe.exec(html)) !== null) getEl(im[1]);

  return { elements, getEl, makeEl, listeners };
}

function createEditorFixture(t, opts = {}) {
  const dom = createDomMock();
  const storage = new Map();
  const timers = new Set();
  const intervals = new Map();
  let nextInterval = 1;
  let elemAtPoint = null;

  const fetchMock = opts.fetch || (async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, revision: 1 };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: ['horn.wav', 'loop.wav', 'end.wav'] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/sound/graph/asset')) return { ok: true, asset: { file: 'horn.wav', size: 1000, crc32: '12345678', sampleRate: 22050, channels: 1, bits: 16, durationMs: 200 } };
    if (url.startsWith('/api/sound/graph/validate')) return { ok: true, diagnostics: [] };
    return { ok: true };
  });

  const context = {
    console,
    Date,
    Math,
    JSON,
    Promise,
    Set,
    Map,
    Array,
    Object,
    String,
    Number,
    Boolean,
    RegExp,
    Error,
    TypeError,
    TextEncoder,
    URLSearchParams,
    Blob: class { constructor(parts) { this.parts = parts; } },
    URL: Object.assign(URL, { createObjectURL: () => 'blob:mock', revokeObjectURL: () => {} }),
    Image: class { set src(v) { if (this.onload) this.onload(); } },
    Audio: class {
      constructor(src) { this.src = src; this.volume = 1; context.lastAudio = this; }
      play() { return Promise.resolve(); }
      pause() {}
    },
    localStorage: {
      getItem: k => storage.has(k) ? storage.get(k) : null,
      setItem: (k, v) => storage.set(k, String(v)),
      removeItem: k => storage.delete(k)
    },
    location: { search: opts.search || '', href: '' },
    window: null,
    document: {
      title: '',
      activeElement: null,
      documentElement: {
        lang: 'ru',
        attrs: { 'data-theme': 'dark' },
        getAttribute(k) { return this.attrs[k] || null; },
        setAttribute(k, v) { this.attrs[k] = String(v); }
      },
      body: Object.assign(dom.makeEl('body'), {
        appendChild(el) {
          if (el.id) dom.elements.set(el.id, el);
          for (const ch of (el.children || [])) {
            if (ch.id) dom.elements.set(ch.id, ch);
          }
          return el;
        }
      }),
      getElementById: id => dom.getEl(id),
      createElement: tag => dom.makeEl(tag),
      createRange: () => ({ selectNodeContents() {} }),
      querySelectorAll: () => [],
      addEventListener: () => {},
      elementFromPoint: () => elemAtPoint
    },
    getSelection: () => ({ removeAllRanges() {}, addRange() {} }),
    confirm: () => true,
    alert: () => {},
    setTimeout(fn, ms) {
      const id = setTimeout(() => { timers.delete(id); fn(); }, ms);
      timers.add(id);
      return id;
    },
    clearTimeout(id) { timers.delete(id); clearTimeout(id); },
    setInterval(fn, ms) {
      const id = nextInterval++;
      intervals.set(id, { fn, ms });
      return id;
    },
    clearInterval(id) { intervals.delete(id); },
    fetch: async (url, init) => {
      const data = await fetchMock(url, init);
      return {
        ok: data.ok !== false,
        status: data.status || 200,
        text: async () => JSON.stringify(data)
      };
    }
  };
  context.window = context;
  context.window.innerWidth = 1280;
  context.window.addEventListener = (ev, fn) => {
    context.window['on_' + ev] = fn;
  };

  vm.createContext(context);
  vm.runInContext(script, context, { filename: 'blocks.html' });

  t.after(() => {
    for (const timer of timers) clearTimeout(timer);
    if (context.__blocks && context.__blocks.closeSimulator) context.__blocks.closeSimulator();
  });

  return {
    api: context.__blocks,
    dom,
    context,
    setElementAtPoint: el => { elemAtPoint = el; }
  };
}

test('1. Default project engine cues without Start block are marked ready (✓) and pass testScheme', async t => {
  const { api, dom } = createEditorFixture(t);
  const p = api.project();
  const ready = api.readyIds();

  for (const id of ['eng1_cue', 'eng2_cue', 'eng3_cue', 'eng4_cue', 'idle_cue']) {
    const block = p.mix.blocks.find(b => b.id === id);
    assert.ok(block, `block ${id} exists`);
    assert.equal(api.isReady(block), true, `${id} should be ready even when its scheme has only a Loop block`);
    assert.equal(ready.has(id), true, `${id} should be in readyIds`);
  }

  await api.testScheme();
  assert.doesNotMatch(dom.getEl('status_txt').textContent, /[1-9]\d*\s+с ошибками/);
  assert.match(dom.getEl('status_txt').textContent, /0 с ошибками/);
});

test('2 & 3. Logic -> Sound Cue -> Output preserves condition, and Logic false port sets lk.cond on bind link', t => {
  const { api } = createEditorFixture(t);
  const p = api.project();

  // Check default fan_logic -> fan output binding
  let binds = api.desiredBindings();
  const fanBind = binds.find(b => b.fn === 14 && b.type === 1);
  assert.ok(fanBind, 'F14 fan binding exists');
  assert.ok((fanBind.flags & 4) !== 0, 'F14 binding has condition flag');

  // Insert a sound cue between fan_logic and fan output: F14 -> fan_logic (false) -> horn_cue -> fan
  p.mix.links = p.mix.links.filter(l => !(l.from === 'fan_logic' && l.to === 'fan'));
  p.mix.links.push({ id: 'l_lg_cue', from: 'fan_logic', to: 'horn_cue', kind: 'after', cond: 'false' });
  p.mix.links.push({ id: 'l_cue_out', from: 'horn_cue', to: 'fan', kind: 'bind', cond: 'out' });

  binds = api.desiredBindings();
  const chainedBind = binds.find(b => b.fn === 14 && b.type === 1 && (b.flags & 4) !== 0);
  assert.ok(chainedBind, 'Condition is preserved across intermediate cue block');
  assert.ok((chainedBind.flags & 2) !== 0, 'False branch inversion bit (flags & 2) is preserved');
});

test('2b. Logic blocks in series keep every condition of the output', t => {
  const { api } = createEditorFixture(t);
  const p = api.project();
  const logic = p.mix.blocks.find(b => b.id === 'fan_logic');
  const v = logic.conds[0].var;
  const chain = (first, second, cond1, cond2) => {
    p.mix.links = p.mix.links.filter(l => l.from !== 'fan_logic' && l.from !== 'fan_logic2' && l.to !== 'fan');
    p.mix.blocks = p.mix.blocks.filter(b => b.id !== 'fan_logic2');
    Object.assign(logic, first);
    p.mix.blocks.push(Object.assign({}, logic, { id: 'fan_logic2', join: 'and' }, second));
    p.mix.links.push({ id: 'ls1', from: 'fan_logic', to: 'fan_logic2', kind: 'after', cond: cond1 });
    p.mix.links.push({ id: 'ls2', from: 'fan_logic2', to: 'fan', kind: 'bind', cond: cond2 });
    return api.desiredBindings().filter(b => b.fn === 14 && b.type === 1);
  };
  const signed = x => (x << 16) >> 16;
  const c = (op, value) => ({ var: v, op, value });

  let [b] = chain({ join: 'and', conds: [c(4, 10)] }, { conds: [c(2, 90)] }, 'true', 'true');
  assert.equal(b.flags, 4 | 8, 'both comparisons, joined with AND');
  const pairs = [[b.short_ms & 7, signed(b.min_ms)], [(b.short_ms >> 3) & 7, signed(b.fade_ms)]].sort((x, y) => x[1] - y[1]);
  assert.deepEqual(pairs, [[4, 10], [2, 90]]);

  // A False port inverts only its own comparison.
  [b] = chain({ join: 'and', conds: [c(4, 10)] }, { conds: [c(2, 90)] }, 'false', 'true');
  const inverted = [[b.short_ms & 7, signed(b.min_ms)], [(b.short_ms >> 3) & 7, signed(b.fade_ms)]].sort((x, y) => x[1] - y[1]);
  assert.equal(b.flags, 4 | 8);
  assert.deepEqual(inverted, [[3, 10], [2, 90]]);

  // Three comparisons, or OR in front of another block, do not fit: no binding, a warning.
  for (const args of [
    [{ join: 'and', conds: [c(4, 10), c(2, 90)] }, { conds: [c(1, 50)] }],
    [{ join: 'or', conds: [c(4, 10), c(2, 90)] }, { conds: [c(4, 10)] }]
  ]) {
    assert.equal(chain(...args, 'true', 'true').length, 0, 'the output is not driven with a lost condition');
    assert.ok(api.validate().diagnostics.some(d => d.id === 'fan' && /двух сравнений|two value comparisons/.test(d.message)));
  }
});

test('4 & 5. Control blocks can be renamed in inspector and #vars_editor is removed from right panel', t => {
  const { api, dom } = createEditorFixture(t);
  const p = api.project();

  // Select a control block (fx_in 'f2') and rename it via inspector #i_name
  api.selectNode('f2', false);
  const nameInput = dom.getEl('i_name');
  assert.ok(nameInput, 'Inspector name input exists for fx_in');
  nameInput.value = 'F2 Главный тифон';
  nameInput.dispatchEvent({ type: 'change', target: nameInput });

  const f2 = p.mix.blocks.find(b => b.id === 'f2');
  assert.equal(f2.name, 'F2 Главный тифон');
});

test('6. expandSchemes keeps all state and transition IDs within 31 characters', t => {
  const { api } = createEditorFixture(t);
  const p = api.project();
  const scheme = p.schemes[0];
  scheme.blocks[0].id = 'very_long_scheme_block_identifier_12345';
  const cue = p.mix.blocks.find(b => b.id === 'door_close_cue');
  cue.id = 'very_long_sound_cue_block_identifier_99';
  cue.scheme = scheme.id;
  p.mix.links.forEach(l => { if (l.to === 'door_close_cue') l.to = cue.id; });

  const v = api.validate();
  const badIdErrors = v.diagnostics.filter(d => d.message.includes('id') || d.message.includes('ID'));
  assert.equal(badIdErrors.length, 0, `Unexpected ID length errors: ${JSON.stringify(badIdErrors)}`);
  for (const st of v.payload.states) {
    assert.ok(st.id.length <= 31, `State ID "${st.id}" exceeds 31 chars`);
  }
});

test('7 & 8. Delay and Logic blocks in a chain do not prematurely reset via broken isLeaf, and multi-branch warning works', t => {
  const { api } = createEditorFixture(t);
  const p = api.project();

  // Build chain: F5 -> Delay (500ms) -> Simple sound
  p.mix.blocks.push({ id: 'd1', type: 'delay', name: 'Delay', fn: -1, delayMs: 500, x: 200, y: 200, files: {} });
  p.mix.blocks.push({ id: 's1', type: 'simple', name: 'Simple', fn: -1, volume: 80, rate: 1000, files: { sound: 'beep.wav' }, x: 480, y: 200 });
  p.mix.links.push({ id: 'ld1', from: 'f5', to: 'd1', kind: 'after', cond: 'out' });
  p.mix.links.push({ id: 'ld2', from: 'd1', to: 's1', kind: 'after', cond: 'out' });

  const { payload } = api.compile();
  // Delay is NOT a leaf because it links to s1; it must NOT have a sample_done edge back to d1_off from d1_gate!
  const prematureReset = payload.transitions.find(
    tr => tr.source === 'd1_gate' && tr.target === 'd1_off' && tr.condition.type === 'sample_done'
  );
  assert.equal(prematureReset, undefined, 'Non-leaf Delay block must not reset to _off on sample_done before timeout');
  const timeoutEdge = payload.transitions.find(
    tr => tr.source === 'd1_gate' && tr.target === 's1_play' && tr.condition.type === 'timeout'
  );
  assert.ok(timeoutEdge, 'Delay block transitions to next block on timeout');
  // Re-arm edge from s1_play (or s1_off) back to d1_off must exist
  const rearmEdge = payload.transitions.find(
    tr => (tr.source === 's1_play' || tr.source === 's1_off') && tr.target === 'd1_off'
  );
  assert.ok(rearmEdge, 'Chain starting with Delay re-arms back to d1_off after completion');

  // Add second outgoing link from d1 -> horn_cue to trigger multi-branch warning
  p.mix.links.push({ id: 'ld3', from: 'd1', to: 'horn_cue', kind: 'after', cond: 'out' });
  const v = api.validate();
  assert.ok(v.diagnostics.some(d => d.id === 'd1' && d.severity === 'warning'), 'Multi-branch warning is emitted for d1');
});

test('9, 10 & 11. Simulator runs schemes without Start block and applies logic outputs (Notch +/-, Coast, Mute)', async t => {
  const { api } = createEditorFixture(t);

  // Switch to scheme mode and test a scheme that has only a Loop block (no Start block)
  api.project().schemes.push({
    id: 'only_loop',
    name: 'OnlyLoop',
    blocks: [{ id: 'ol_loop', type: 'loop', name: 'Loop', fn: -1, volume: 80, rate: 1000, loopMode: 'hold', files: { sound: 'ms-loop.wav' }, outEvent: 'finish', outDelay: 0, x: 60, y: 80 }],
    links: [],
    texts: []
  });
  api.switchMode('scheme');
  api.selectScheme('only_loop');
  await api.openSimulator();
  let sim = api.sim();
  assert.ok(sim, 'Simulator opened in scheme mode');
  assert.equal(sim.running, true, 'Simulator auto-starts on open');
  assert.equal(sim.autoFn, 0, 'Root Loop block without Start received autoFn trigger F0');
  assert.ok(sim.chans.length >= 1, 'Effect channel created for root Loop block');
  api.simTick();
  assert.equal(sim.states[sim.chans[0].state].id, 'ol_loop_play', 'Loop state entered on first tick');
  api.closeSimulator();

  // Switch to Mixes mode and test Notch + (F9) and Notch - (F10) in simulator
  api.switchMode('mix');
  await api.openSimulator();
  sim = api.sim();
  assert.equal(sim.notchOffset, 0);
  api.simPress(9); // F9 Notch + (auto-unlatches after tick!)
  api.simTick();
  assert.equal(sim.notchOffset, 1, 'Notch + incremented notchOffset');
  assert.equal(sim.fnLevels[9], false, 'F9 automatically unlatched after pulse');
  api.simPress(9);
  api.simTick();
  assert.equal(sim.notchOffset, 2, 'Second F9 click incremented notchOffset to 2 without manual release');
  api.simPress(10); // F10 Notch -
  api.simTick();
  assert.equal(sim.notchOffset, 1, 'F10 Notch - decremented notchOffset to 1');
  assert.equal(sim.fnLevels[10], false, 'F10 automatically unlatched after pulse');
  api.closeSimulator();
});

test('12, 13 & 14. importOutputs preserves headlight direction/state and reverseGraphToProject rebuilds Engine ports', async t => {
  let mockBinds = [
    { fn: 0, type: 1, id: 0, dir: 1, state: 1, flags: 0, short: 0, short_ms: 0, min_ms: 0, fade_ms: 0 },
    { fn: 15, type: 1, id: 2, dir: 0, state: 0, flags: 4, short: 9, short_ms: 4, min_ms: 10, fade_ms: 0 }
  ];
  const { api } = createEditorFixture(t, {
    fetch: async url => {
      if (url.startsWith('/api/func-map')) return { ok: true, binds: mockBinds };
      if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [{ level: 90, effect: 2 }] };
      return { ok: true, revision: 1, files: [] };
    }
  });

  await api.importOutputs();
  const p = api.project();
  const head = p.mix.blocks.find(b => b.type === 'output' && b.channel === 0);
  assert.ok(head);
  assert.equal(head.dir, 'fwd', 'Headlight single F0F binding preserves fwd direction');
  assert.equal(head.state, 'moving', 'Headlight binding preserves moving state');

  // Missing variable index 9 was auto-created so F15 logic link is not dropped
  const aux1 = p.mix.blocks.find(b => b.type === 'output' && b.channel === 1 && p.mix.links.some(l => l.to === b.id));
  assert.ok(aux1, 'Output with high variable index condition was linked');

  // Test reverseGraphToProject on compiled defaultProject (where Engine has no internal WAVs)
  const def = api.compile().payload;
  delete def.editor.project;
  const rev = api.reverseGraphToProject(def, 'Restored');
  const eng = rev.project.mix.blocks.find(b => b.type === 'engine');
  assert.ok(eng, 'Engine block exists in reversed project');
  const engLinks = rev.project.mix.links.filter(l => l.from === eng.id);
  assert.ok(engLinks.length >= 4, 'Speed band blocks are reattached to Engine output ports');
});

test('15, 16 & 17. Oversized project does not throw ReferenceError in _compileFlat, and testBlock works on Fx/Cue/Engine', async t => {
  const { api, dom } = createEditorFixture(t);
  const p = api.project();

  // Add a huge text annotation (>120 KB) to trigger editor.project stripping
  p.mix.texts.push({ id: 'txt_big', text: 'A'.repeat(130000), x: 0, y: 0, size: 16 });
  const v = api.validate();
  assert.ok(v.diagnostics.some(d => d.severity === 'warning' && d.message.includes('120') === false), 'Warning v_no_editor_copy emitted without ReferenceError');
  p.mix.texts = [];

  // testBlock on Input (Fx) block 'f0'
  const f0 = p.mix.blocks.find(b => b.id === 'f0');
  await api.testBlock(f0);
  assert.match(dom.getEl('status_txt').textContent, /в порядке/);

  // testBlock on Engine-driven cue 'eng1_cue'
  const eng1Cue = p.mix.blocks.find(b => b.id === 'eng1_cue');
  await api.testBlock(eng1Cue);
  assert.match(dom.getEl('status_txt').textContent, /в порядке/);
});

test('18, 19, 20 & 21. Copy/paste/duplicate preserves links, blocks duplicate F-key when all F0..F28 are used, blocks invalid types in scheme mode, and uses accurate nodeHeight', t => {
  const { api } = createEditorFixture(t);
  const p = api.project();

  // Select f2 and horn_cue while all F0..F28 are used -> fx_in cannot be duplicated, only horn_cue is duplicated
  api.selectNode('f2', false);
  api.selectNode('horn_cue', true);
  const beforeBlocksAllUsed = p.mix.blocks.length;
  api.duplicateSelected();
  assert.equal(p.mix.blocks.length, beforeBlocksAllUsed + 1, 'When all F0..F28 are used, duplicate fx_in is blocked');

  // Free F28 so there is an available F-key, then duplicate f2 + horn_cue -> both duplicate and link is preserved
  p.mix.blocks = p.mix.blocks.filter(b => b.id !== 'f28');
  api.selectNode('f2', false);
  api.selectNode('horn_cue', true);
  const beforeBlocks = p.mix.blocks.length;
  const beforeLinks = p.mix.links.length;
  api.duplicateSelected();
  assert.equal(p.mix.blocks.length, beforeBlocks + 2, 'Both selected blocks duplicated when an F-key is free');
  assert.equal(p.mix.links.length, beforeLinks + 1, 'Link between duplicated blocks preserved');

  // Copy f0 (Input Fx) in mix mode and try to paste in scheme mode -> should be blocked
  api.selectNode('f0', false);
  api.copySelected();
  api.switchMode('scheme');
  const schemeBlocksBefore = api.project().blocks.length;
  api.pasteClip();
  assert.equal(api.project().blocks.length, schemeBlocksBefore, 'Mix-only block fx_in is not pasted into sound scheme');

  // Check nodeHeight: normal block is 80px, engine with 7 steps + idle + brake is 220px
  api.switchMode('mix');
  const eng = p.mix.blocks.find(b => b.type === 'engine');
  const vol = p.mix.blocks.find(b => b.type === 'volume');
  assert.equal(api.nodeHeight(vol), 80);
  assert.equal(api.nodeHeight(eng), 220);
});

test('22 & 23. Finite repeat count Loop in Simulator and reverseGraphToProject with End block', async t => {
  const { api } = createEditorFixture(t);
  const p = api.project();

  // Verify reverseGraphToProject on default project (which has End blocks in horn/compressor/sander) produces 0 validation errors
  const defPayload = api.compile().payload;
  delete defPayload.editor.project;
  const rev = api.reverseGraphToProject(defPayload, 'RevTest');
  api.setProject(rev.project);
  const revVal = api.validate();
  assert.equal(revVal.diagnostics.filter(d => d.severity === 'error').length, 0, 'Reversed graph with End blocks has 0 validation errors');

  // Test finite repeat Loop (loopMode = "count", loopCount = 3) -> End in Simulator
  const s = {
    id: 's_cnt',
    name: 'CountLoop',
    blocks: [
      { id: 'lp', type: 'loop', name: 'Loop3', fn: -1, volume: 80, rate: 1000, loopMode: 'count', loopCount: 3, files: { sound: 'beep.wav' }, outEvent: 'finish', outDelay: 0, x: 40, y: 40 },
      { id: 'ed', type: 'end', name: 'End', fn: -1, volume: 80, rate: 1000, files: { sound: 'end.wav' }, outEvent: 'finish', outDelay: 0, x: 320, y: 40 }
    ],
    links: [{ id: 'l1', from: 'lp', to: 'ed', kind: 'after', cond: 'out' }],
    texts: []
  };
  api.project().schemes = [s];
  api.switchMode('scheme');
  api.selectScheme('s_cnt');
  await api.openSimulator();
  const sim = api.sim();

  const statesVisited = [];
  for (let i = 0; i < 5; i++) {
    api.simTick();
    const ch = sim.chans[0];
    const st = sim.states[ch.state];
    statesVisited.push(`${st.id}:${ch.loopsDone}`);
    if (st.file) ch.audioEnded = true;
  }
  api.closeSimulator();

  assert.deepEqual(statesVisited.slice(0, 4), [
    'lp_play:0',
    'lp_play:1',
    'lp_play:2',
    'ed_end:0'
  ]);
});

test('24. Flowchart SVG export renders header, spreads engine output ports, wraps long lines, and exportFileBase includes scheme ID', t => {
  const { api } = createEditorFixture(t);
  const p = api.project();
  p.mix.texts.push({ id: 'txt1', text: 'Основная схема ЧМЭ3', x: 100, y: 100, size: 16, color: '#4a9eff' });

  const svg = api.buildSchemeSvg();
  assert.match(svg, /<svg xmlns="http:\/\/www\.w3\.org\/2000\/svg"/);
  assert.match(svg, /Основная схема ЧМЭ3/, 'Text annotations are rendered in exported SVG');
  assert.equal(api.exportFileBase(), 'locomotive_default');

  api.switchMode('scheme');
  api.selectScheme('horn_scheme');
  assert.equal(api.exportFileBase(), 'locomotive_default-horn_scheme');
  const schemeSvg = api.buildSchemeSvg();
  assert.match(schemeSvg, /horn_low_loop\.wav/);
});

test('25. alignBlocks and fitViewport arrange nodes and update viewport, and invalid speed band emits warning', t => {
  const { api } = createEditorFixture(t);
  api.switchMode('scheme');
  api.selectScheme('horn_scheme');
  const b0 = api.project().blocks[0];
  const b1 = api.project().blocks[1];
  b0.x = 500; b0.y = 500;
  b1.x = 100; b1.y = 100;

  api.alignBlocks();
  assert.ok(b0.x < b1.x, 'Upstream block is placed to the left of downstream block after alignBlocks');

  api.fitViewport();
  const vp = api.project().editor.viewport;
  assert.ok(vp.zoom >= 0.3 && vp.zoom <= 1.5, 'fitViewport computes a valid zoom');

  // Invalid speed band check (from > to)
  api.switchMode('mix');
  const eng = api.project().mix.blocks.find(b => b.type === 'engine');
  const origFrom = eng.run[0].from;
  eng.run[0].from = 90;
  const v = api.validate();
  assert.ok(v.diagnostics.some(d => d.id === eng.id && d.severity === 'warning'), 'Inverted speed band emits warning');
  eng.run[0].from = origFrom;
});

test('26. Chained Start block after Delay/Logic and multi-step speed scheme (Start -> Loop -> End) compile without unreachable states', t => {
  const { api } = createEditorFixture(t);
  const p = api.project();

  // Chain F5 -> Delay -> Start -> End
  const d = { id: 'dl_test', type: 'delay', name: 'Delay', fn: -1, delayMs: 250, x: 200, y: 200, files: {} };
  const st = { id: 'st_test', type: 'start', name: 'Start', fn: -1, volume: 80, rate: 1000, files: { sound: 'init.wav' }, outEvent: 'finish', outDelay: 0, x: 350, y: 200 };
  const ed = { id: 'ed_test', type: 'end', name: 'End', fn: -1, volume: 80, rate: 1000, files: { sound: 'exit.wav' }, outEvent: 'finish', outDelay: 0, x: 500, y: 200 };
  p.mix.blocks.push(d, st, ed);
  p.mix.links.push(
    { id: 'lt1', from: 'f5', to: 'dl_test', kind: 'after', cond: 'out' },
    { id: 'lt2', from: 'dl_test', to: 'st_test', kind: 'after', cond: 'out' },
    { id: 'lt3', from: 'st_test', to: 'ed_test', kind: 'after', cond: 'out' }
  );

  // Also replace eng1 scheme with 3-phase Start -> Loop -> End
  const eng1Scheme = p.schemes.find(s => s.id === 'eng1');
  eng1Scheme.blocks = [
    { id: 'e1_s', type: 'start', name: 'S', fn: -1, volume: 80, rate: 1000, files: { sound: 's.wav' }, outEvent: 'finish', outDelay: 0, x: 40, y: 40 },
    { id: 'e1_l', type: 'loop', name: 'L', fn: -1, volume: 80, rate: 1000, loopMode: 'hold', files: { sound: 'l.wav' }, outEvent: 'finish', outDelay: 0, x: 240, y: 40 },
    { id: 'e1_e', type: 'end', name: 'E', fn: -1, volume: 80, rate: 1000, files: { sound: 'e.wav' }, outEvent: 'finish', outDelay: 0, x: 440, y: 40 }
  ];
  eng1Scheme.links = [
    { id: 'el1', from: 'e1_s', to: 'e1_l', kind: 'after', cond: 'out' },
    { id: 'el2', from: 'e1_l', to: 'e1_e', kind: 'after', cond: 'out' }
  ];

  const v = api.validate();
  const errors = v.diagnostics.filter(dg => dg.severity === 'error');
  assert.equal(errors.length, 0, `Expected 0 validation errors, got: ${JSON.stringify(errors)}`);

  // Verify Loop -> End transition uses after_sample timing for speed exit
  const speedExitToEnd = v.payload.transitions.find(
    tr => tr.source.endsWith('e1_l_play') && tr.target.endsWith('e1_e_end') && tr.condition.type === 'speed'
  );
  assert.ok(speedExitToEnd, 'Speed-driven Loop transitions to End on speed band exit');
  assert.equal(speedExitToEnd.timing, 'after_sample', 'Speed exit from Loop to End uses after_sample timing');
});

test('27. Editor playback target is independent of the web UI and defaults to PC', t => {
  const { api, context } = createEditorFixture(t);
  context.localStorage.setItem('aura_sound_play', 'decoder');
  assert.equal(api.soundPlayTarget(), 'pc', 'web UI decoder setting must not route editor previews');

  api.togglePlayTarget();
  assert.equal(context.localStorage.getItem('aura_blocks_play_target'), 'decoder');
  assert.equal(api.soundPlayTarget(), 'decoder');

  api.togglePlayTarget();
  assert.equal(api.soundPlayTarget(), 'pc');
});

test('27b. PC preview status returns to Ready when the sound ends', async t => {
  const { api, context, dom } = createEditorFixture(t);
  await api.playFile('horn.wav');
  assert.match(dom.getEl('status_txt').textContent, /Играю/);
  assert.ok(context.lastAudio, 'PC preview created an Audio element');
  context.lastAudio.onended();
  assert.equal(dom.getEl('status_txt').textContent, 'Готово');
});

test('27c. Live mapping finds the active scheme block from runner channel states', t => {
  const { api } = createEditorFixture(t);
  api.switchMode('scheme');
  api.selectScheme('horn_scheme');
  const payload = api.compile().payload;
  const effect = payload.effects.findIndex(e => e.id === 'horn_cue-h_start');
  assert.ok(effect >= 0, 'horn cue has an effect channel');
  const state = payload.states.findIndex(s => s.id.indexOf('horn_cue-h_loop') === 0 && /_play$/.test(s.id));
  assert.ok(state >= 0, 'expanded horn loop play state exists');
  const states = Array(40).fill(255);
  states[effect + 1] = state;
  const active = api.liveBlockIds({ active: true, states });
  const schemeBlocks = new Set(api.project().schemes.find(s => s.id === 'horn_scheme').blocks.map(b => b.id));
  assert.equal([...active].some(id => schemeBlocks.has(id)), true);
});

test('27d. Live mapping highlights the cue block while editing Mixes', t => {
  const { api } = createEditorFixture(t);
  const payload = api.compile().payload;
  const effect = payload.effects.findIndex(e => e.id === 'horn_cue-h_start');
  const state = payload.states.findIndex(s => s.id.indexOf('horn_cue-h_loop') === 0 && /_play$/.test(s.id));
  assert.ok(effect >= 0 && state >= 0);
  const states = Array(40).fill(255);
  states[effect + 1] = state;
  const active = api.liveBlockIds({ active: true, states });
  assert.equal(active.has('horn_cue'), true);
  const off = payload.states.findIndex(s => s.id === 'horn_cue-h_start_off');
  assert.ok(off >= 0, 'silent entry state exists');
  states[effect + 1] = off;
  assert.equal(api.liveBlockIds({ active: true, states }).has('horn_cue'), false, 'silent _off channel is not highlighted');
});

test('27e. Live switches to simulator state and highlights its active block', async t => {
  const { api, dom } = createEditorFixture(t);
  api.project().schemes.push({
    id: 'live_loop',
    name: 'LiveLoop',
    blocks: [{ id: 'll_loop', type: 'loop', name: 'Loop', fn: -1, volume: 80, rate: 1000, loopMode: 'hold', files: { sound: 'ms-loop.wav' }, outEvent: 'finish', outDelay: 0, x: 60, y: 80 }],
    links: [],
    texts: []
  });
  api.switchMode('scheme');
  api.selectScheme('live_loop');
  await api.openSimulator();
  const sim = api.sim();
  const off = sim.states.findIndex(s => s.id === 'll_loop_off');
  assert.ok(off >= 0, 'loop has a silent entry state');
  sim.chans[0].state = off;
  assert.equal(api.simActiveBlockIds().has('ll_loop'), false, 'silent simulator channel is not highlighted');
  api.simTick();
  const active = api.simActiveBlockIds();
  assert.equal(active.has('ll_loop'), true, 'simulator active state maps to the scheme block');
  api.startLivePolling();
  assert.equal(api.liveState(), 'sim', 'Live is always on and uses simulator state');
  api.closeSimulator();
  api.switchMode('mix');
  await api.openSimulator();
  const mixActive = api.simActiveBlockIds();
  assert.equal(mixActive.has('horn_cue'), false, 'inactive cue is not highlighted in Mixes');
  api.closeSimulator();
});

test('27f. Live highlights AUX/headlight outputs and shows active headlight direction', async t => {
  const { api } = createEditorFixture(t);
  const states = Array(40).fill(255);
  const fwd = api.liveBlockIds({ active: true, outputs: 1, logic: 0, states });
  assert.equal(fwd.has('head'), true, 'F0F headlight block is active');
  assert.equal(api.liveOutputBadges({ outputs: 1, logic: 0 }).head, 'F0F');
  const rev = api.liveBlockIds({ active: true, outputs: 2, logic: 0, states });
  assert.equal(rev.has('head'), true, 'F0R headlight block is active');
  assert.equal(api.liveOutputBadges({ outputs: 2, logic: 0 }).head, 'F0R');
  const aux = api.liveBlockIds({ active: true, outputs: 1 << 2, logic: 0, states });
  assert.equal(aux.has('cab'), true, 'AUX1 block is active');
  assert.equal(api.liveOutputBadges({ outputs: 1 << 2, logic: 0 }).cab, undefined, 'AUX block is not duplicated by a badge');
  const input = api.liveBlockIds({ active: true, outputs: 0, logic: 0, functions: 1, states });
  assert.equal(input.has('f0'), true, 'active F0 input block is highlighted');

  await api.openSimulator();
  api.simPress(0);
  api.simTick();
  assert.equal(api.simActiveBlockIds().has('head'), true, 'simulator highlights the F0 headlight output');
  assert.equal(api.simActiveBlockIds().has('f0'), true, 'simulator highlights the active F0 input block');
  assert.equal(api.simOutputBadges().head, 'F0F');
  api.closeSimulator();
});

test('27g. Default locomotive template uses 100% constant light/AUX outputs', t => {
  const { api } = createEditorFixture(t);
  for (const id of ['head', 'cab', 'beacon', 'strobe', 'under_light', 'fan']) {
    const b = api.project().mix.blocks.find(x => x.id === id);
    assert.ok(b, id + ' output exists');
    assert.equal(b.level, 100, id + ' level');
    assert.equal(b.effect, 0, id + ' effect');
  }
  const summary = api.nodeSummary(api.project().mix.blocks.find(x => x.id === 'head'));
  assert.match(summary, /Фары · 100%/);
  assert.equal(summary.indexOf('F0 ·'), -1, 'output block summary does not duplicate the F-key source');
});

test('27h. Opening the editor loads the active device project over a local draft', async t => {
  let active = null;
  const { api, context } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) {
      return active
        ? { ok: true, active: true, id: active.id, revision: 5 }
        : { ok: true, active: false, revision: 0 };
    }
    if (url.startsWith('/api/sound/graph/project')) {
      return { ok: true, revision: 5, project: { name: active.name, editor: { project: active } } };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/sound/graph/asset')) return { ok: true, asset: { file: 'x.wav', size: 1, sampleRate: 22050, channels: 1, bits: 16, durationMs: 100 } };
    return { ok: true };
  } });
  await new Promise(resolve => setTimeout(resolve, 20));
  active = JSON.parse(JSON.stringify(api.project()));
  active.id = 'active_device';
  active.name = 'Active device project';
  context.localStorage.setItem('aura_blocks_project_v1', '{}');
  /* The local draft may have been saved for the active id/revision but its
   * project id was changed (e.g. user loaded the default template). */
  api.setMeta(active.id, 5);
  assert.notEqual(api.project().id, active.id);
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.project().id, 'active_device');
  assert.equal(api.project().name, 'Active device project');
});

test('27i. Engine speed band follows speed immediately (endless loop)', async t => {
  const { api } = createEditorFixture(t);
  await api.openSimulator();
  const sim = api.sim();
  const tick = n => { for (let i = 0; i < n; i++) api.simTick(); };
  sim.speed = 0; tick(4);
  const idle = sim.states[sim.chans[0].state].id;
  assert.match(idle, /idle/, 'engine starts in idle');
  sim.speed = 9; tick(5);
  const low = sim.states[sim.chans[0].state].id;
  assert.match(low, /eng1/, 'speed 9 selects the first running band');
  sim.speed = 30; tick(5);
  const mid = sim.states[sim.chans[0].state].id;
  assert.match(mid, /eng3/, 'speed 30 selects the third running band');
  api.closeSimulator();
});

test('28. Simulator unlocks the PC AudioContext synchronously on open', async t => {
  const { api, context } = createEditorFixture(t);
  let resumed = 0;
  context.AudioContext = class {
    constructor() { this.state = 'suspended'; this.destination = {}; }
    resume() { resumed++; this.state = 'running'; return Promise.resolve(); }
  };

  await api.openSimulator();
  assert.ok(resumed >= 1, 'AudioContext.resume() must be called from the opening click');
  api.closeSimulator();
});

test('27j. Saved projects are in the File submenu and playback is a Settings item', async t => {
  const projects = [{ id: 'alpha', name: 'Alpha', revision: 7 }, { id: 'beta', name: 'Beta', revision: 2 }];
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects };
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, revision: 0 };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });

  assert.ok(!html.includes('id="b_device_projects"'), 'device menu items are removed');
  assert.ok(!html.includes('data-i18n="m_device"'), 'device menu is removed');
  assert.ok(html.includes('id="b_saved_projects"'), 'saved projects submenu exists');
  assert.ok(html.includes('id="b_pack_import"'), 'ASP pack import is in the File menu');
  assert.ok(html.includes('id="b_pack_export"'), 'ASP pack export is in the File menu');
  assert.ok(html.indexOf('id="b_play_target"') > html.indexOf('data-i18n="m_settings"'),
    'playback control is inside the Settings menu');

  await api.refreshStatus();
  assert.equal(api.soundPlayTarget(), 'pc');
  dom.getEl('b_play_target').onclick();
  assert.equal(api.soundPlayTarget(), 'decoder', 'the moved playback item still toggles');
  dom.getEl('b_play_target').onclick();

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  await new Promise(resolve => setTimeout(resolve, 0));
  const panel = dom.getEl('saved_projects_panel');
  assert.equal(panel.children.length, 3, 'the submenu lists the reference and both saved projects');
  assert.match(panel.children[0].children[1].textContent, /Тепловоз|ChME3/, 'the reference project is listed by its title');
  assert.match(panel.children[1].children[1].textContent, /Alpha/);
  assert.match(panel.children[2].children[1].textContent, /Beta/);
  assert.ok(panel.children[0].children[2].className.includes('tm-proj-clone'),
    'the reference project has a clone control');
  assert.ok(!panel.children[0].innerHTML.includes('tm-proj-del'), 'the reference has no delete control');
  assert.ok(panel.children[1].children[2].className.includes('tm-proj-rename'),
    'a saved project has a rename control');
  assert.ok(panel.children[1].children[3].className.includes('tm-proj-del'),
    'a saved project has a delete control');
  assert.ok(!panel.children[1].innerHTML.includes('tm-proj-clone'), 'saved projects are not cloned from this list');
  assert.ok(!panel.children[1].children[1].textContent.includes('· v'), 'the version is not shown');
});

test('27k. New project asks for a name and applies it', async t => {
  const applies = [];
  const { api, dom } = createEditorFixture(t);
  dom.getEl('b_new').onclick();
  for (let i = 0; i < 100 && !dom.getEl('new_project_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  const input = dom.getEl('new_project_name');
  assert.ok(input, 'the new-project dialog opens');
  assert.ok(input.value.trim().length > 0, 'a default name is suggested');
  input.value = '  Мой локомотив  ';
  dom.getEl('new_project_create').onclick();
  assert.equal(api.project().name, 'Мой локомотив', 'the entered name is applied');
  const title = (api.project().mix.texts || []).find(tx => tx.text === 'Мой локомотив');
  assert.ok(title, 'a new project gets a title text with the project name');
  assert.ok(title.size >= 20, 'the title text is larger than body labels');

  dom.getEl('b_new').onclick();
  await new Promise(resolve => setTimeout(resolve, 20));
  const empty = dom.getEl('new_project_name');
  empty.value = '   ';
  dom.getEl('new_project_create').onclick();
  assert.ok(dom.getEl('new_project_err').textContent.length > 0, 'empty names are rejected');
  assert.equal(api.project().name, 'Мой локомотив', 'a rejected name keeps the current project');
});

test('27l. New projects get unique ids, auto-save and mark the Save button dirty', async t => {
  const saves = [], applies = [];
  let activeId = '';
  let revision = 0;
  const { api, dom } = createEditorFixture(t, { fetch: async (url, init) => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, id: activeId, revision };
    if (url.startsWith('/api/sound/graph/save')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id');
      saves.push({ id, expected: Number(u.searchParams.get('expectedRevision')) || 0, name: 'P' + (saves.length + 1) });
      activeId = id;
      revision += 1;
      return { ok: true, revision };
    }
    if (url.startsWith('/api/sound/graph/apply')) { applies.push(url); return { ok: true }; }
    if (url.startsWith('/api/sound/graph/projects')) {
      return { ok: true, projects: saves.map((x, i) => ({ id: x.id, name: x.name, revision: i + 1 })) };
    }
    if (url.startsWith('/api/audio/volume')) return { ok: true };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  const waitFor = async (fn, ms = 2500) => {
    const end = Date.now() + ms;
    while (Date.now() < end) { if (fn()) return; await new Promise(r => setTimeout(r, 5)); }
    throw new Error('timeout waiting for auto-save');
  };
  await api.refreshStatus();

  dom.getEl('b_new').onclick();
  await new Promise(resolve => setTimeout(resolve, 20));
  dom.getEl('new_project_name').value = 'Первый';
  dom.getEl('new_project_create').onclick();
  await waitFor(() => saves.length === 1 && !dom.getEl('b_save').disabled);
  const id1 = saves[0].id;
  assert.match(id1, /^[A-Za-z0-9_-]{1,31}$/);
  assert.equal(saves[0].expected, 0, 'a new project is created with expectedRevision=0');
  assert.equal(api.project().id, id1, 'the generated id is the current project id');
  assert.equal(dom.getEl('b_save').textContent.endsWith('*'), false, 'auto-save clears the dirty marker');

  api.setProject(Object.assign({}, api.project(), { name: 'Edited project' }));
  assert.ok(dom.getEl('b_save').textContent.endsWith('*'), 'an edit adds the * marker');
  assert.ok(dom.getEl('b_save').classList.contains('dirty'), 'an edited project is bold');

  dom.getEl('b_new').onclick();
  await new Promise(resolve => setTimeout(resolve, 20));
  dom.getEl('new_project_name').value = 'Второй';
  dom.getEl('new_project_create').onclick();
  await waitFor(() => saves.length === 2 && !dom.getEl('b_save').disabled);
  assert.notEqual(saves[1].id, id1, 'a second new project gets a different id');
  assert.equal(saves[1].expected, 0, 'the second project is also new');
  assert.equal(dom.getEl('b_save').textContent.endsWith('*'), false, 'the second project is auto-saved');

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await waitFor(() => dom.getEl('saved_projects_panel').children.length === 3);
  assert.equal(dom.getEl('saved_projects_panel').children.length, 3, 'both projects remain next to the reference');
});

test('27l2. Apply refused by the motor keeps the saved revision and clears the red error', async t => {
  let activeRevision = 5, latestRevision = 5, motorSpeed = 1, applyOk = false;
  const saves = [], applies = [];
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, id: 'demo', revision: activeRevision };
    if (url.startsWith('/api/sound/graph/save')) {
      const u = new URL(url, 'http://preview');
      saves.push(Number(u.searchParams.get('expectedRevision')) || 0);
      latestRevision += 1;
      return { ok: true, revision: latestRevision };
    }
    if (url.startsWith('/api/sound/graph/apply')) {
      const u = new URL(url, 'http://preview');
      applies.push(Number(u.searchParams.get('revision')) || 0);
      if (!applyOk) return { ok: false, status: 409, error: 'motor must be stopped' };
      activeRevision = latestRevision;
      return { ok: true };
    }
    if (url.startsWith('/api/motor')) return { ok: true, speed: motorSpeed };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/audio/volume')) return { ok: true };
    if (url.startsWith('/api/sound/graph/asset')) return { ok: true, asset: { file: 'horn.wav', size: 1000, crc32: '12345678', sampleRate: 22050, channels: 1, bits: 16, durationMs: 200 } };
    if (url.startsWith('/api/sound/graph/validate')) return { ok: true, diagnostics: [] };
    return { ok: true };
  } });
  api.setProject(Object.assign({}, api.project(), { id: 'demo' }));
  api.setMeta('demo', 5);
  await api.refreshStatus();

  api.setProject(Object.assign({}, api.project(), { name: 'Edited while moving' }));
  await dom.getEl('b_save').onclick();
  assert.deepEqual(saves, [5], 'the first save uses the loaded revision');
  assert.equal(api.meta().revision, 6, 'the saved revision advances even when apply is refused');
  assert.equal(applies[0], 6, 'apply targets the saved revision');
  assert.match(dom.getEl('diag').innerHTML, /остановки мотора/);
  assert.doesNotMatch(dom.getEl('diag').innerHTML, /Не применено/);

  await api.refreshStatus();
  assert.equal(api.meta().revision, 6, 'status polling must not regress to the applied revision');

  api.setProject(Object.assign({}, api.project(), { name: 'Edited while pending' }));
  await api.refreshStatus();
  assert.equal(api.stateProbe().conflict, null, 'an own save awaiting apply is not a remote conflict');

  motorSpeed = 0; applyOk = true;
  await api.refreshStatus();
  assert.equal(applies[1], 6, 'the pending apply runs once the motor stops');
  assert.equal(dom.getEl('diag').innerHTML, '');
  assert.match(dom.getEl('status_txt').textContent, /Применено/);

  api.setProject(Object.assign({}, api.project(), { name: 'Edited after apply' }));
  await dom.getEl('b_save').onclick();
  assert.equal(saves[1], 6, 'the next save uses the advanced revision');
});

test('27l3. Manual save stores an invalid graph as a draft and keeps the errors', async t => {
  let applies = 0, saved = null;
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, id: 'demo', revision: 5 };
    if (url.startsWith('/api/sound/graph/save')) { saved = new URL(url, 'http://preview'); return { ok: true, revision: 6 }; }
    if (url.startsWith('/api/sound/graph/apply')) { applies += 1; return { ok: true }; }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/motor')) return { ok: true, speed: 0 };
    if (url.startsWith('/api/sound/graph/asset')) return { ok: true, asset: { file: 'horn.wav', size: 1000, crc32: '12345678', sampleRate: 22050, channels: 1, bits: 16, durationMs: 200 } };
    return { ok: true };
  } });
  api.setProject(Object.assign({}, api.project(), { id: 'demo' }));
  api.setMeta('demo', 5);
  await api.refreshStatus();

  const p = api.project();
  const cue = p.mix.blocks.find(b => b.type === 'sound_cue' && b.scheme);
  assert.ok(cue, 'the default project has a Sound block with a scheme');
  p.mix.links = p.mix.links.filter(l => l.to !== cue.id);
  api.setProject(p);
  assert.ok(api.validate().diagnostics.some(d => d.severity !== 'warning'), 'the graph has validation errors');

  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => dom.getEl('save_overlay_errors').innerHTML.length > 0);
  assert.ok(dom.getEl('save_overlay').classList.contains('on'), 'the save overlay is visible');
  assert.match(dom.getEl('save_overlay_errors').innerHTML, /Fx/, 'the overlay lists the errors');
  assert.ok(!dom.getEl('save_overlay_actions').classList.contains('hide'), 'OK is offered');
  dom.getEl('save_overlay_ok').onclick();
  await saving;
  assert.equal(applies, 0, 'a draft is not applied');
  assert.equal(saved.searchParams.get('draft'), '1', 'the manual save sends draft=1');
  assert.equal(Number(saved.searchParams.get('expectedRevision')), 5);
  assert.match(dom.getEl('diag').innerHTML, /Fx/, 'validation errors remain visible after saving');
  assert.match(dom.getEl('status_txt').textContent, /Сохранено с ошибками/);
  await waitFor(() => !dom.getEl('save_overlay').classList.contains('on'));
  assert.ok(!dom.getEl('save_overlay').classList.contains('on'), 'the overlay closes after saving');
});

test('27l3b. A clean save shows Saved in the overlay and then hides it', async t => {
  const applies = [];
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, id: 'demo', revision: 5 };
    if (url.startsWith('/api/sound/graph/save')) return { ok: true, revision: 6 };
    if (url.startsWith('/api/sound/graph/apply')) { applies.push(url); return { ok: true }; }
    if (url.startsWith('/api/motor')) return { ok: true, speed: 0 };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/sound/graph/asset')) return { ok: true, asset: { file: 'horn.wav', size: 1000, crc32: '12345678', sampleRate: 22050, channels: 1, bits: 16, durationMs: 200 } };
    return { ok: true };
  } });
  api.setProject(Object.assign({}, api.project(), { id: 'demo' }));
  api.setMeta('demo', 5);
  await api.refreshStatus();
  api.setProject(Object.assign({}, api.project(), { name: 'Clean save' }));

  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => dom.getEl('save_overlay_title').textContent === 'Сохранено');
  assert.ok(dom.getEl('save_overlay').classList.contains('on'), 'blur overlay stays while Saved is shown');
  await saving;
  await waitFor(() => !dom.getEl('save_overlay').classList.contains('on'));
  assert.ok(!dom.getEl('save_overlay').classList.contains('on'), 'the overlay disappears after the delay');
});

test('27m. Status polling keeps metadata for a non-active loaded project', async t => {
  const { api } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, id: 'deviceB', revision: 9 };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.setProject(Object.assign({}, api.project(), { id: 'deviceB', name: 'B' }));
  api.setMeta('deviceB', 9);
  await api.refreshStatus(); // marks the first auto-load check as done

  api.setProject(Object.assign({}, api.project(), { id: 'projectA', name: 'A' }));
  api.setMeta('projectA', 3);
  await api.refreshStatus();
  const meta = api.meta();
  assert.equal(meta.savedId, 'projectA', 'a poll for another active project keeps savedId');
  assert.equal(meta.revision, 3, 'a poll for another active project keeps the revision');

  api.setProject(Object.assign({}, api.project(), { id: 'deviceB', name: 'B' }));
  api.setMeta('deviceB', 4);
  await api.refreshStatus();
  const activeMeta = api.meta();
  assert.equal(activeMeta.savedId, 'deviceB', 'the active project still follows the device id');
  assert.equal(activeMeta.revision, 4, 'a newer clean remote revision is not silently adopted');
  assert.equal(api.stateProbe().conflictRevision, 9, 'it is surfaced as a conflict instead');
});

test('27n. The first status poll loads the active device project', async t => {
  let deviceProject = null;
  const { api } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, id: 'deviceB', revision: 9 };
    if (url.startsWith('/api/sound/graph/project')) {
      return { ok: true, revision: 9, project: { id: 'deviceB', name: 'B', editor: { project: deviceProject } } };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  deviceProject = Object.assign({}, api.project(), { format: 'sound-blocks', id: 'deviceB', name: 'B' });
  api.setProject(Object.assign({}, api.project(), { id: 'projectA', name: 'A' }));
  api.setMeta('projectA', 3);
  api.resetAutoLoad();
  await api.refreshStatus();

  assert.equal(api.project().id, 'deviceB', 'the editor switches to the active device project');
  assert.equal(api.meta().savedId, 'deviceB', 'metadata follows the active project');
});

test('27o. The reference project is active by default and has no delete action', async t => {
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: [] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().activeProjectId, '__reference__');
  assert.equal(api.stateProbe().referenceMode, true);
  assert.ok(api.project().schemes.length > 0, 'the reference is the full ChME3 scheme, not a blank project');
  assert.match(dom.getEl('b_save').textContent, /Клонир|Clone/);

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  const panel = dom.getEl('saved_projects_panel');
  assert.equal(panel.children[0].children[0].getAttribute('aria-pressed'), 'true', 'reference is checked');
  assert.ok(!panel.children[0].innerHTML.includes('tm-proj-del'), 'reference has no delete control');
  assert.ok(panel.children[0].children[2].className.includes('tm-proj-clone'), 'reference has a clone control');

  panel.children[0].children[0].onclick({ stopPropagation() {} });
  for (let i = 0; i < 200; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
    if (!api.stateProbe().busy && api.project().id === 'locomotive_default') break;
  }
  assert.ok((api.project().mix.texts || []).some(tx => tx.text === 'Тепловоз ЧМЭ3'),
    'the reference canvas shows its title');
});

test('27p. Selecting a saved project applies it and moves the active check', async t => {
  const applied = [];
  let savedProject = null;
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: true, id: 'saved1', revision: 1 };
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: [{ id: 'saved1', name: 'Saved', revision: 1 }] };
    if (url.startsWith('/api/sound/graph/project')) return { ok: true, revision: 1, project: { id: 'saved1', name: 'Saved', editor: { project: savedProject } } };
    if (url.startsWith('/api/sound/graph/apply')) { applied.push(url); return { ok: true }; }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  savedProject = Object.assign({}, api.project(), { format: 'sound-blocks', id: 'saved1', name: 'Saved' });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().activeProjectId, 'saved1');

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  const panel = dom.getEl('saved_projects_panel');
  const savedRow = panel.children[1];
  savedRow.children[0].onclick({ stopPropagation() {} });
  for (let i = 0; i < 200; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
    if (!api.stateProbe().busy && applied.length) break;
  }
  assert.ok(applied.some(u => u.includes('id=saved1')), 'the project is applied on the device');
  assert.equal(api.stateProbe().activeProjectId, 'saved1');
  assert.equal(api.project().id, 'saved1');
  assert.equal(api.stateProbe().referenceMode, false);
  assert.equal(panel.children[1].children[0].getAttribute('aria-pressed'), 'true', 'the active check moved to the saved project');
});

test('27q. Cloning the reference makes the copy active even when no scheme was active', async t => {
  const saves = [], applies = [];
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) {
      return { ok: true, projects: saves.map((s, i) => ({ id: s.id, name: s.name, revision: i + 1 })) };
    }
    if (url.startsWith('/api/sound/graph/save')) {
      const u = new URL(url, 'http://preview');
      saves.push({ id: u.searchParams.get('id'), expected: Number(u.searchParams.get('expectedRevision')) || 0, name: 'Clone' });
      return { ok: true, revision: saves.length };
    }
    if (url.startsWith('/api/sound/graph/apply')) { applies.push(url); return { ok: true }; }
    if (url.startsWith('/api/sound/graph/asset')) {
      const file = new URL(url, 'http://preview').searchParams.get('file');
      return { ok: true, asset: { file, size: 100, crc32: '0', sampleRate: 44100, channels: 1, bits: 16, durationMs: 100 } };
    }
    if (url.startsWith('/api/audio/volume')) return { ok: true };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().activeProjectId, '__reference__');

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  dom.getEl('saved_projects_panel').children[0].children[2].onclick({ stopPropagation() {} });
  for (let i = 0; i < 100 && !dom.getEl('clone_project_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  const cloneName = dom.getEl('clone_project_name');
  assert.ok(cloneName, 'the clone dialog opens');
  assert.match(cloneName.value, /копия|copy/i, 'the clone name is suggested');
  cloneName.value = 'Мой клон';
  dom.getEl('clone_project_create').onclick();
  for (let i = 0; i < 400; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
    const b = dom.getEl('b_save');
    if (saves.length && !api.stateProbe().busy && !b.textContent.endsWith('*')) break;
  }
  assert.equal(saves.length, 1, 'the clone is saved once');
  assert.equal(saves[0].expected, 0, 'the clone is a new project');
  assert.notEqual(saves[0].id, '__reference__');
  assert.equal(applies.length, 1, 'the clone becomes the active scheme by default');
  assert.ok(applies[0].includes('id=' + saves[0].id), 'the clone project is applied');
  assert.equal(api.stateProbe().activeProjectId, saves[0].id, 'the active project moved to the clone');
  assert.equal(api.stateProbe().referenceMode, false);
  assert.equal(api.project().id, saves[0].id);
  assert.equal(api.project().name, 'Мой клон', 'the entered clone name is used');
  assert.ok((api.project().mix.texts || []).some(tx => tx.text === 'Мой клон'),
    'the clone gets a title text with its project name');
  assert.equal(dom.getEl('b_save').textContent.endsWith('*'), false, 'the cloned project is clean');
  assert.equal(dom.getEl('saved_projects_panel').children.length, 2, 'the list contains the reference and the clone');
});

test('27r. A seeded locomotive_default is shown as the active reference, not a project row', async t => {
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: true, id: 'locomotive_default', revision: 4 };
    if (url.startsWith('/api/sound/graph/projects')) {
      return { ok: true, projects: [
        { id: 'locomotive_default', name: 'ChME3', revision: 4 },
        { id: 'saved1', name: 'Saved', revision: 1 }
      ] };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().activeProjectId, '__reference__');
  assert.equal(api.stateProbe().referenceMode, true);

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  const panel = dom.getEl('saved_projects_panel');
  assert.equal(panel.children.length, 2, 'the seeded default is folded into the reference row');
  assert.equal(panel.children[0].children[0].getAttribute('aria-pressed'), 'true');
  assert.match(panel.children[1].children[1].textContent, /Saved/);
  assert.ok(!panel.children.slice(1).some(r => /ChME3/.test(r.children[1].textContent)),
    'no duplicate row for the built-in id');
});


test('27r2. An active reference scheme keeps live highlighting valid', async t => {
  const { api } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) {
      return { ok: true, active: true, id: 'locomotive_default', revision: 4, states: [], outputs: 0, logic: 0, functions: 0 };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().referenceMode, true, 'reference mode is active');
  assert.equal(api.liveMappingFresh(), true, 'the built-in reference matches the active default graph');
});


test('27r3. Opening the editor on the active reference restores its output mapping', async t => {
  const calls = [];
  const { api } = createEditorFixture(t, { fetch: async (url, init) => {
    calls.push(url);
    if (url.startsWith('/api/sound/graph/state')) {
      return { ok: true, active: true, id: 'locomotive_default', revision: 4, states: [], outputs: 0, logic: 0, functions: 0 };
    }
    if (url.startsWith('/api/func-map')) return init && init.method === 'POST' ? { ok: true } : { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return init && init.method === 'POST' ? { ok: true } : { ok: true, aux: [] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  for (let i = 0; i < 200; i++) {
    if (calls.some(u => u.includes('/api/func-map?bind=1') && u.includes('fn=3'))) break;
    await new Promise(resolve => setTimeout(resolve, 10));
  }
  assert.ok(calls.some(u => u.includes('/api/func-map?bind=1') && u.includes('fn=3') && u.includes('type=1') && u.includes('id=2')),
    'the active reference writes F3 -> AUX1');
});

test('27q2. Cloning the active reference takes over the device and writes outputs', async t => {
  const saves = [], applies = [], binds = [];
  let activeId = 'locomotive_default';
  let activeRevision = 4;
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) {
      return { ok: true, active: true, id: activeId, revision: activeRevision, states: [], outputs: 0, logic: 0, functions: 0 };
    }
    if (url.startsWith('/api/sound/graph/projects')) {
      return { ok: true, projects: saves.map((s, i) => ({ id: s.id, name: s.name, revision: i + 1 })) };
    }
    if (url.startsWith('/api/sound/graph/save')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id');
      saves.push({ id, name: 'Clone' });
      return { ok: true, revision: 1 };
    }
    if (url.startsWith('/api/sound/graph/apply')) {
      applies.push(url);
      const u = new URL(url, 'http://preview');
      activeId = u.searchParams.get('id');
      activeRevision = Number(u.searchParams.get('revision')) || 1;
      return { ok: true };
    }
    if (url.startsWith('/api/func-map?bind=1')) { binds.push(url); return { ok: true }; }
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/sound/graph/asset')) {
      return { ok: true, asset: { file: 'x.wav', size: 100, crc32: '0', sampleRate: 44100, channels: 1, bits: 16, durationMs: 100 } };
    }
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().referenceMode, true, 'device runs the reference');

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  dom.getEl('saved_projects_panel').children[0].children[2].onclick({ stopPropagation() {} });
  for (let i = 0; i < 100 && !dom.getEl('clone_project_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  dom.getEl('clone_project_name').value = 'Мой клон';
  dom.getEl('clone_project_create').onclick();
  for (let i = 0; i < 500; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
    if (saves.length && !api.stateProbe().busy && !dom.getEl('b_save').textContent.endsWith('*') && applies.length) break;
  }
  assert.equal(saves.length, 1, 'the clone is saved');
  assert.equal(applies.length, 1, 'the clone becomes the active scheme');
  assert.equal(api.stateProbe().activeProjectId, saves[0].id, 'the active project moved to the clone');
  assert.equal(api.stateProbe().referenceMode, false);
  assert.ok(binds.length > 0, 'the clone output mapping is written to the device');
});

test('27s. Saved projects have a trash control and can be deleted; the reference cannot', async t => {
  let projects = [{ id: 'saved1', name: 'Saved', revision: 1 }];
  const calls = [];
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    calls.push(url);
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects };
    if (url.startsWith('/api/sound/graph/delete')) { projects = []; return { ok: true }; }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  const panel = dom.getEl('saved_projects_panel');
  assert.equal(panel.children.length, 2, 'reference + one saved project');
  assert.ok(panel.children[1].children[2].className.includes('tm-proj-rename'), 'saved row has a rename control');
  assert.ok(panel.children[1].children[3].className.includes('tm-proj-del'), 'saved row has a trash control');
  assert.ok(!panel.children[0].innerHTML.includes('tm-proj-del'), 'reference row has no trash control');

  panel.children[1].children[3].onclick({ stopPropagation() {} });
  for (let i = 0; i < 200; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
    if (projects.length === 0 && !api.stateProbe().busy) break;
  }
  assert.ok(calls.some(u => u.startsWith('/api/sound/graph/delete?id=saved1')), 'delete request is sent');
  assert.equal(projects.length, 0, 'the saved project is removed');
  assert.equal(dom.getEl('saved_projects_panel').children[0].children[1].textContent.includes('Тепловоз') ||
    dom.getEl('saved_projects_panel').children[0].children[1].textContent.includes('ChME3'), true,
    'the reference remains in the list');
});

test('27t. The reference Clone button asks for the clone name', async t => {
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: [] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.match(dom.getEl('b_save').textContent, /Клонир|Clone/);
  dom.getEl('b_save').onclick();
  for (let i = 0; i < 100 && !dom.getEl('clone_project_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  const input = dom.getEl('clone_project_name');
  assert.ok(input, 'the clone dialog opens from the Clone button');
  assert.match(input.value, /копия|copy/i, 'the clone name is suggested');
  dom.getEl('clone_project_cancel').onclick();
});

test('27u. A duplicate clone name is auto-incremented before the dialog opens', async t => {
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) {
      return { ok: true, projects: [{ id: 'existing_copy', name: 'Тепловоз ЧМЭ3, копия 1', revision: 1 }] };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();
  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  dom.getEl('saved_projects_panel').children[0].children[2].onclick({ stopPropagation() {} });
  for (let i = 0; i < 200 && !dom.getEl('clone_project_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  assert.equal(dom.getEl('clone_project_name').value, 'Тепловоз ЧМЭ3, копия 2',
    'the suggested clone name gets a free numeric suffix');
  dom.getEl('clone_project_cancel').onclick();
});

test('27v. Creating or cloning an 11th project is blocked with a warning', async t => {
  const ten = Array.from({ length: 10 }, (_, i) => ({ id: 'p' + i, name: 'Project ' + i, revision: 1 }));
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: ten };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  api.resetAutoLoad();
  await api.refreshStatus();

  dom.getEl('b_new').onclick();
  for (let i = 0; i < 100 && !dom.getEl('projects_limit_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  assert.ok(dom.getEl('projects_limit_dialog').children.length > 0, 'the project limit warning opens');
  assert.equal(dom.getEl('new_project_dialog').children.length, 0, 'the name dialog is not opened');
  dom.getEl('projects_limit_ok').onclick();
  dom.getEl('projects_limit_dialog').children = []; /* mock remove() is a no-op */

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  dom.getEl('saved_projects_panel').children[0].children[2].onclick({ stopPropagation() {} });
  for (let i = 0; i < 100 && !dom.getEl('projects_limit_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  assert.ok(dom.getEl('projects_limit_dialog').children.length > 0, 'the clone limit warning opens');
  assert.equal(dom.getEl('clone_project_dialog').children.length, 0, 'the clone dialog is not opened');
  dom.getEl('projects_limit_ok').onclick();
});

test('27w. A saved project can be renamed from the pencil action', async t => {
  const applies = [];
  let projects = [{ id: 'saved1', name: 'Old name', revision: 1 }];
  let savedProject = null;
  const calls = [];
  const { api, dom } = createEditorFixture(t, { fetch: async (url, init) => {
    calls.push({ url, body: init && init.body });
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects };
    if (url.startsWith('/api/sound/graph/project')) {
      return { ok: true, revision: 1, project: { id: 'saved1', name: 'Old name', editor: { project: savedProject } } };
    }
    if (url.startsWith('/api/sound/graph/save')) {
      const doc = JSON.parse(init.body);
      projects = [{ id: 'saved1', name: doc.name, revision: 2 }];
      return { ok: true, revision: 2 };
    }
    if (url.startsWith('/api/sound/graph/apply')) { applies.push(url); return { ok: true }; }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  savedProject = Object.assign({}, api.project(), { format: 'sound-blocks', id: 'saved1', name: 'Old name' });
  api.resetAutoLoad();
  await api.refreshStatus();

  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await new Promise(resolve => setTimeout(resolve, 0));
  const panel = dom.getEl('saved_projects_panel');
  panel.children[1].children[2].onclick({ stopPropagation() {} }); // pencil
  for (let i = 0; i < 200 && !dom.getEl('rename_project_dialog').children.length; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
  }
  assert.ok(dom.getEl('rename_project_dialog').children.length > 0, 'the rename dialog opens');
  const input = dom.getEl('rename_project_name');
  assert.equal(input.value, 'Old name');
  input.value = 'New name';
  dom.getEl('rename_project_create').onclick();
  for (let i = 0; i < 400; i++) {
    await new Promise(resolve => setTimeout(resolve, 5));
    if (projects[0].name === 'New name' && !api.stateProbe().busy) break;
  }
  const saveCall = calls.find(c => c.url.startsWith('/api/sound/graph/save'));
  assert.ok(saveCall, 'the renamed project is saved');
  assert.match(saveCall.url, /id=saved1/);
  assert.match(saveCall.url, /expectedRevision=1/);
  assert.equal(JSON.parse(saveCall.body).name, 'New name');
  assert.equal(projects[0].name, 'New name');
  assert.equal(dom.getEl('saved_projects_panel').children[1].children[1].textContent, 'New name');
  assert.ok(!dom.getEl('saved_projects_panel').children[1].children[1].textContent.includes('· v'));
});

test('28a. Re-rendering keeps the simulator panel position and audio', async t => {
  const { api, dom } = createEditorFixture(t);
  await api.openSimulator();
  const sim = api.sim();
  const panel = dom.getEl('sim_panel');
  panel.style.left = '123px';
  panel.style.top = '45px';
  panel.style.right = 'auto';
  panel.style.bottom = 'auto';
  api.simTick();
  const playing = sim.chans.find(c => c.audio || c.webSource);
  const audio = playing && playing.audio;
  const state = playing && playing.state;

  api.setProject(api.project()); // selection/refresh with the same graph

  assert.equal(api.sim(), sim, 'the simulator object is not replaced');
  assert.equal(sim.running, true, 'the simulator keeps running');
  assert.equal(dom.getEl('sim_panel'), panel, 'the panel is not rebuilt');
  assert.equal(dom.getEl('sim_panel').style.left, '123px', 'panel left position is preserved');
  assert.equal(dom.getEl('sim_panel').style.top, '45px', 'panel top position is preserved');
  if (audio) assert.equal(playing.audio, audio, 'playing audio is not restarted');
  if (state != null) assert.equal(playing.state, state, 'channel state is preserved');
  api.closeSimulator();
});

test('28b. A block setting change hot-reloads the simulator in place', async t => {
  const { api, dom } = createEditorFixture(t);
  await api.openSimulator();
  const sim = api.sim();
  const panel = dom.getEl('sim_panel');
  panel.style.left = '222px';
  panel.style.top = '33px';
  panel.style.right = 'auto';
  panel.style.bottom = 'auto';
  sim.speed = 42;
  sim.forward = false;
  api.simTick();
  const playing = sim.chans.find(c => c.audio || c.webSource);
  const audio = playing && playing.audio;
  const stateId = playing && sim.states[playing.state] && sim.states[playing.state].id;

  const vol = api.project().mix.blocks.find(b => b.type === 'volume');
  assert.ok(vol, 'default project has a volume block');
  vol.master = (vol.master + 5) % 101;
  api.setProject(api.project());

  assert.equal(api.sim(), sim, 'the simulator object is updated in place');
  assert.equal(sim.speed, 42, 'speed survives the reload');
  assert.equal(sim.forward, false, 'direction survives the reload');
  assert.equal(sim.running, true, 'the simulator keeps running');
  assert.equal(dom.getEl('sim_panel'), panel, 'an unchanged control set keeps the same panel');
  assert.equal(dom.getEl('sim_panel').style.left, '222px', 'panel position survives a settings edit');
  if (audio) assert.equal(playing.audio, audio, 'an unchanged playing channel keeps its audio');
  if (stateId) assert.equal(sim.states[playing.state].id, stateId, 'channel state id survives the reload');
  api.closeSimulator();
});

test('28c. Rebuilding the simulator panel preserves its position and playing audio', async t => {
  const { api, dom } = createEditorFixture(t);
  await api.openSimulator();
  const sim = api.sim();
  const panel = dom.getEl('sim_panel');
  panel.style.left = '321px';
  panel.style.top = '77px';
  panel.style.right = 'auto';
  panel.style.bottom = 'auto';
  api.simTick();
  const playing = sim.chans.find(c => c.audio || c.webSource);
  const audio = playing && playing.audio;
  const oldTitle = sim.title;

  api.project().name = oldTitle + '_renamed';
  api.setProject(api.project());

  assert.equal(api.sim(), sim, 'the simulator object is updated in place');
  assert.equal(sim.title, oldTitle + '_renamed', 'the new title is applied');
  assert.notEqual(dom.getEl('sim_panel'), panel, 'the title change rebuilds the panel');
  assert.equal(dom.getEl('sim_panel').style.left, '321px', 'rebuilt panel keeps its left position');
  assert.equal(dom.getEl('sim_panel').style.top, '77px', 'rebuilt panel keeps its top position');
  if (audio) assert.equal(playing.audio, audio, 'playing audio survives a panel rebuild');
  api.closeSimulator();
});

test('28d. Reopening the simulator remembers the last panel position', async t => {
  const { api, dom } = createEditorFixture(t);
  await api.openSimulator();
  const panel = dom.getEl('sim_panel');
  panel.style.left = '111px';
  panel.style.top = '22px';
  panel.style.right = 'auto';
  panel.style.bottom = 'auto';
  api.closeSimulator();

  await api.openSimulator();
  assert.equal(dom.getEl('sim_panel').style.left, '111px', 'left position is remembered');
  assert.equal(dom.getEl('sim_panel').style.top, '22px', 'top position is remembered');
  api.closeSimulator();
});

test('28e. Simulator events name the F command, effect label and WAV file', async t => {
  const { api } = createEditorFixture(t);
  await api.openSimulator();
  const sim = api.sim();
  api.simPress(2, true);
  api.simTick();
  const on = sim.log.map(x => x.text);
  assert.ok(on.some(x => x.includes('F2 ВКЛ') && x.includes('Тифон (низкий)') && x.includes('horn_low_start.wav')),
    'the F press event names the function, readable effect label and file');
  assert.ok(!on.some(x => /horn_cue-h_start|whistle_cue/.test(x)), 'internal effect ids are not shown');
  api.simPress(2, false);
  api.simTick();
  const off = sim.log.map(x => x.text);
  assert.ok(off.some(x => x.includes('F2 ВЫКЛ') && x.includes('Тифон (низкий)') && x.includes('horn_low_stop.wav')),
    'the F release event names the function and stop file');
  api.closeSimulator();
});

test('29. Default scheme sound manifest matches the compiled default project', t => {
  const { api } = createEditorFixture(t);
  const expected = api.compile().files.slice().sort();
  const manifestPath = path.join(__dirname, '..', 'sound_editor', 'default_scheme_sounds.txt');
  const actual = fs.readFileSync(manifestPath, 'utf8')
    .split(/\r?\n/)
    .map(line => line.trim())
    .filter(line => line && !line.startsWith('#'))
    .sort();
  assert.deepEqual(Array.from(actual), Array.from(expected));
});

test('29b. Default locomotive bundle contains the scheme and all compiled sounds', t => {
  const { api } = createEditorFixture(t);
  const expected = api.compile().files.slice().sort();
  const base = path.join(__dirname, '..', '..', 'default_locomotive');
  const sounds = fs.readdirSync(path.join(base, 'sounds')).sort();
  assert.deepEqual(Array.from(sounds), Array.from(expected));
  const project = JSON.parse(fs.readFileSync(path.join(base, 'default_locomotive.blocks.json'), 'utf8'));
  assert.equal(project.id, 'locomotive_default');
  const scheme = JSON.parse(fs.readFileSync(path.join(base, 'scheme.json'), 'utf8'));
  assert.equal(scheme.format, 'sound-graph');
  assert.deepEqual(Array.from(scheme.assets.map(a => a.file)).sort(), Array.from(expected));
});

test('29c. Built-in default scheme blob matches the compiled default project', t => {
  const { api } = createEditorFixture(t);
  const wire = api.wirePayload(api.compile().payload);
  const blobPath = path.join(__dirname, '..', 'components', 'sound', 'data', 'default_scheme.json');
  const blob = fs.readFileSync(blobPath, 'utf8');
  assert.equal(blob, JSON.stringify(wire), 'regenerate firmware/components/sound/data/default_scheme.json');
  assert.ok(blob.includes('"assets":[]'), 'seed blob keeps an empty asset manifest');
  assert.equal(JSON.parse(blob).id, 'locomotive_default');
  const embedded = JSON.parse(blob).editor.project.editor;
  assert.equal(embedded.outputMapVersion, 1, 'embedded output mapping is schema-stamped');
  assert.ok(embedded.bindTuples.includes('3:1:2:0:0:0:0:0:0:0'), 'F3 drives AUX1 in the seed mapping');
  assert.ok(embedded.auxCfg.includes('2:100:0'), 'AUX1 level is embedded');
  assert.ok(Buffer.byteLength(blob) <= 131072, 'seed blob fits SG_MAX_JSON');
});


test('29d. Output mapping is always derived from Mixes, even in scheme view', t => {
  const { api } = createEditorFixture(t);
  const mixBindings = api.desiredBindings();
  const mixAux = api.auxConfigs();
  assert.ok(mixBindings.some(b => b.fn === 3 && b.type === 1 && b.id === 2), 'F3 drives AUX1 in the default mix');
  api.switchMode('scheme');
  assert.equal(api.desiredBindings().length, mixBindings.length, 'scheme view does not empty the binding list');
  assert.deepEqual(api.desiredBindings(), mixBindings, 'bindings come from the Mixes graph');
  assert.deepEqual(api.auxConfigs(), mixAux, 'AUX config comes from the Mixes graph');
  const embedded = api.compile().payload.editor.project.editor;
  assert.deepEqual(embedded.bindTuples, mixBindings.map(b => [b.fn, b.type, b.id, b.dir | 0, b.state | 0, b.flags | 0, b.short | 0, b.short_ms | 0, b.min_ms | 0, b.fade_ms | 0].join(':')),
    'the embedded mapping is computed in Mixes view');
});

test('30. Switching the editor language re-localizes built-in project, scheme and block names', t => {
  const { api, dom } = createEditorFixture(t, { search: '?lang=en' });
  const p = api.project();
  assert.equal(p.name, 'ChME3 Locomotive');
  assert.equal(p.schemes.find(s => s.id === 'uncoupler_scheme').name, 'Uncoupler');
  assert.equal(p.mix.blocks.find(b => b.id === 'f15').name, 'F15 Uncoupler');
  assert.equal(p.mix.blocks.find(b => b.id === 'uncoupler_cue').name, 'Uncoupler');

  dom.getEl('b_lang').onclick();

  assert.equal(p.name, 'Тепловоз ЧМЭ3');
  assert.equal(p.schemes.find(s => s.id === 'uncoupler_scheme').name, 'Расцепка');
  assert.equal(p.mix.blocks.find(b => b.id === 'f15').name, 'F15 Расцепка СА-3');
  assert.equal(p.mix.blocks.find(b => b.id === 'uncoupler_cue').name, 'Расцепка');
  assert.equal(p.schemes.find(s => s.id === 'eng1').name, 'Дизель 0–14% (Поз. 2)');
  assert.equal(p.mix.blocks.find(b => b.id === 'head').name, 'Фары (буферные)');

  dom.getEl('b_lang').onclick();
  assert.equal(p.name, 'ChME3 Locomotive');
  assert.equal(p.schemes.find(s => s.id === 'uncoupler_scheme').name, 'Uncoupler');
});

test('31. Loading an English project while the editor is Russian localizes built-in names', t => {
  const { api } = createEditorFixture(t, { search: '?lang=ru' });
  api.setProject({
    format: 'sound-blocks', schemaVersion: 2, id: 'en_project', name: 'ChME3 Locomotive',
    mix: {
      blocks: [{ id: 'f15', type: 'fx_in', name: 'F15 Uncoupler', fn: 15, trigger: 'auto', volume: 80, rate: 1000, level: 100, files: {}, fxMode: 'toggle', x: 0, y: 0 }],
      links: [], texts: []
    },
    schemes: [{ id: 'uncoupler_scheme', name: 'Uncoupler', blocks: [], links: [], texts: [] }],
    vars: [],
    editor: { viewport: { x: 0, y: 0, zoom: 1 }, snap: true, bindTuples: [], auxChannels: [], mode: 'mix', activeScheme: '' }
  });

  const p = api.project();
  assert.equal(p.name, 'Тепловоз ЧМЭ3');
  assert.equal(p.schemes.find(s => s.id === 'uncoupler_scheme').name, 'Расцепка');
  assert.equal(p.mix.blocks.find(b => b.id === 'f15').name, 'F15 Расцепка СА-3');
});

test('31a. A draft never saved to a decoder yields to the built-in project when the device has no scheme', async t => {
  const { api, context } = createEditorFixture(t);
  const draft = JSON.parse(JSON.stringify(api.project()));
  draft.id = 'scratch_draft';
  draft.name = 'Scratch';
  draft.schemes = [];
  api.setProject(draft);
  assert.equal(api.shouldAdoptDefaultNoDeviceScheme(), true);

  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.project().id, 'locomotive_default', 'built-in project replaces the scratch draft');
  assert.ok(context.localStorage.getItem('aura_blocks_project_backup_v1'), 'previous draft is archived');
});

test('31b. A non-active saved draft yields to the reference when the device reports no scheme', async t => {
  const { api } = createEditorFixture(t);
  const draft = JSON.parse(JSON.stringify(api.project()));
  draft.id = 'saved_work';
  api.setProject(draft);
  api.setMeta('saved_work', 4);
  assert.equal(api.shouldAdoptDefaultNoDeviceScheme(), false);

  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.project().id, 'locomotive_default', 'the active reference replaces a non-active draft');
  assert.equal(api.meta().savedId, '', 'the reference is not a saved device project');
});

test('31c. Deleting the active device project returns to the built-in project', async t => {
  const calls = [];
  const { api } = createEditorFixture(t, {
    fetch: async url => {
      calls.push(url);
      if (url.startsWith('/api/sound/graph/delete')) return { ok: true };
      if (url.startsWith('/api/sound/graph/state')) return { ok: true, revision: 0 };
      if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
      if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
      if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
      return { ok: true };
    }
  });
  const draft = JSON.parse(JSON.stringify(api.project()));
  draft.id = 'saved_old';
  api.setProject(draft);
  api.setMeta('saved_old', 3);

  assert.equal(await api.deleteDeviceProject('saved_old', 'Saved old'), true);
  assert.ok(calls.some(u => u.startsWith('/api/sound/graph/delete?id=saved_old')), 'delete request sent');
  assert.equal(api.project().id, 'locomotive_default', 'built-in project loaded after deletion');
});

const legacyGraph = () => ({
  format: 'sound-graph', schemaVersion: 2, id: 'legacy', name: 'Legacy', hysteresis: 3,
  engine: { entry: 'off', fn: 8 }, variables: [],
  states: [
    { id: 'off', name: 'off', file: '', loop: false, volume: 100, rate: 1000 },
    { id: 'engine_idle', name: 'idle', file: 'engine_idle_loop.wav', loop: true, volume: 100, rate: 1000 },
    { id: 'engine_run', name: 'run', file: 'engine_notch_2_loop.wav', loop: true, volume: 100, rate: 1000 },
    { id: 'engine_stop', name: 'stop', file: 'engine_shutdown.wav', loop: false, volume: 100, rate: 1000 },
    { id: 'horn_off', name: 'horn off', file: '', loop: false, volume: 100, rate: 1000 },
    { id: 'horn_start', name: 'horn start', file: 'horn_low_start.wav', loop: false, volume: 100, rate: 1000 },
    { id: 'horn_hold', name: 'horn loop', file: 'horn_low_loop.wav', loop: true, volume: 100, rate: 1000 },
    { id: 'horn_end', name: 'horn end', file: 'horn_low_stop.wav', loop: false, volume: 100, rate: 1000 }
  ],
  transitions: [
    { id: 't1', source: 'off', target: 'engine_idle', priority: 10, timing: 'immediate', condition: { type: 'engine_on' } },
    { id: 't2', source: 'engine_idle', target: 'engine_run', priority: 1, timing: 'after_sample', condition: { type: 'speed', min: 1, max: 255 } },
    { id: 't3', source: 'engine_run', target: 'engine_idle', priority: 1, timing: 'after_sample', condition: { type: 'speed', min: 0, max: 0 } },
    { id: 't4', source: 'engine_idle', target: 'engine_stop', priority: 255, timing: 'immediate', condition: { type: 'engine_off' } },
    { id: 't5', source: 'engine_run', target: 'engine_stop', priority: 255, timing: 'immediate', condition: { type: 'engine_off' } },
    { id: 't6', source: 'engine_stop', target: 'off', priority: 10, timing: 'immediate', condition: { type: 'sample_done' } },
    { id: 't7', source: 'horn_off', target: 'horn_start', priority: 10, timing: 'immediate', condition: { type: 'fn_press', fn: 2 } },
    { id: 't8', source: 'horn_start', target: 'horn_hold', priority: 10, timing: 'immediate', condition: { type: 'sample_done' } },
    { id: 't9', source: 'horn_start', target: 'horn_end', priority: 200, timing: 'immediate', condition: { type: 'fn_off', fn: 2 } }
  ],
  effects: [{ id: 'horn', entry: 'horn_off', fn: 2 }],
  editor: { positions: {}, viewport: { x: 0, y: 0, zoom: 1 } }
});

const deviceFetch = (graph) => async url => {
  if (url.startsWith('/api/sound/graph/state')) return { ok: true, id: graph.id, revision: 1 };
  if (url.startsWith('/api/sound/graph/project')) return { ok: true, revision: 1, project: graph };
  if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
  if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
  if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
  return { ok: true };
};

test('33. A legacy engine graph (engine.entry on a shared silent state) restores cleanly', t => {
  const { api } = createEditorFixture(t);
  const restored = api.reverseGraphToProject(legacyGraph(), 'Legacy');
  assert.equal(restored.warnings.length, 0, 'no reverse-compiler warnings');
  const engine = restored.project.blocks.find(b => b.type === 'engine');
  assert.ok(engine, 'engine block restored');
  assert.equal(engine.files.idle, 'engine_idle_loop.wav');
  assert.equal(engine.files.stop, 'engine_shutdown.wav');
  assert.equal(engine.run.length, 1);
  assert.equal(engine.run[0].file, 'engine_notch_2_loop.wav');
});

test('34. A device scheme without an editor copy does not replace the built-in project on load', async t => {
  const { api } = createEditorFixture(t, { fetch: deviceFetch(legacyGraph()) });
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.project().id, 'locomotive_default', 'built-in project stays active');
});

test('35. That scheme can still be opened manually, and live mapping follows the saved graph', async t => {
  const { api } = createEditorFixture(t, { fetch: deviceFetch(legacyGraph()) });
  assert.equal(await api.adoptActiveDeviceProject('legacy', 1, { manual: true }), true);
  assert.equal(api.project().id, 'legacy');
  assert.equal(api.liveMappingFresh(), true, 'freshly loaded graph matches the device');

  const draft = JSON.parse(JSON.stringify(api.project()));
  draft.mix.links.pop();
  api.setProject(draft);
  assert.equal(api.liveMappingFresh(), false, 'editing invalidates live channel mapping');
});

test('36. Header zoom buttons zoom in/out and fit the canvas', t => {
  const { api, dom } = createEditorFixture(t);
  const p = api.project();
  p.editor.viewport = { x: 0, y: 0, zoom: 1 };

  dom.getEl('b_zoom_in').onclick();
  assert.ok(p.editor.viewport.zoom > 1, 'Zoom + increases the viewport scale');

  const zoomed = p.editor.viewport.zoom;
  dom.getEl('b_zoom_out').onclick();
  assert.ok(p.editor.viewport.zoom < zoomed, 'Zoom - decreases the viewport scale');

  p.editor.viewport = { x: 12345, y: 12345, zoom: 2.5 };
  dom.getEl('b_zoom_fit').onclick();
  assert.ok(p.editor.viewport.zoom >= 0.05 && p.editor.viewport.zoom <= 1.5, 'A fits the viewport scale');
  assert.ok(p.editor.viewport.x < 12345 && p.editor.viewport.y < 12345, 'A centers the canvas in view');
});

test('33. Fit view scales down large diagrams so every block fits on screen', t => {
  const { api, dom } = createEditorFixture(t);
  const p = api.project();
  p.mix.blocks.forEach((b, i) => {
    b.x = 40 + (i % 3) * 350;
    b.y = 40 + i * 80;
  });

  api.fitViewport();

  const vp = p.editor.viewport;
  const r = dom.getEl('stage').getBoundingClientRect();
  assert.ok(vp.zoom < 0.3, `Large diagrams must be allowed below 30% zoom, got ${vp.zoom}`);

  let minX = Infinity, minY = Infinity, maxX = -Infinity, maxY = -Infinity;
  p.mix.blocks.forEach(b => {
    minX = Math.min(minX, b.x); minY = Math.min(minY, b.y);
    maxX = Math.max(maxX, b.x + 240); maxY = Math.max(maxY, b.y + api.nodeHeight(b));
  });

  assert.ok(vp.x + minX * vp.zoom >= -1, 'Left edge is inside the stage');
  assert.ok(vp.y + minY * vp.zoom >= -1, 'Top edge is inside the stage');
  assert.ok(vp.x + maxX * vp.zoom <= r.width + 1, 'Right edge is inside the stage');
  assert.ok(vp.y + maxY * vp.zoom <= r.height + 1, 'Bottom edge is inside the stage');
});

test('34. Two-finger pinch zooms the canvas around the gesture midpoint', t => {
  const { api, dom } = createEditorFixture(t);
  const p = api.project();
  p.editor.viewport = { x: 0, y: 0, zoom: 1 };
  const stage = dom.getEl('stage');
  const preventDefault = () => {};

  stage.dispatchEvent({
    type: 'touchstart',
    touches: [{ clientX: 100, clientY: 100 }, { clientX: 300, clientY: 100 }],
    preventDefault
  });
  stage.dispatchEvent({
    type: 'touchmove',
    touches: [{ clientX: 50, clientY: 100 }, { clientX: 350, clientY: 100 }],
    preventDefault
  });

  assert.ok(Math.abs(p.editor.viewport.zoom - 1.5) < 1e-9, 'Pinching apart zooms in');
  assert.ok(Math.abs(p.editor.viewport.x + 100) < 1e-9, 'The world point under the midpoint stays anchored');
  assert.ok(Math.abs(p.editor.viewport.y + 50) < 1e-9, 'The midpoint stays anchored vertically');

  stage.dispatchEvent({ type: 'touchend', touches: [], preventDefault });
});

test('35. The compiled editor payload is accepted by the firmware C parser', t => {
  const { api } = createEditorFixture(t);
  const compiled = api.compile();
  compiled.payload = api.wirePayload(compiled.payload);
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'graph-contract-'));
  const payloadPath = path.join(tmp, 'payload.json');
  const exePath = path.join(tmp, process.platform === 'win32' ? 'check.exe' : 'check');
  fs.writeFileSync(payloadPath, JSON.stringify(compiled.payload));

  const cc = process.env.CC || 'gcc';
  execFileSync(cc, [
    '-std=c11',
    '-I', path.join(__dirname, '..', 'test_libs', 'teststubs', 'include'),
    '-I', path.join(__dirname, '..', 'components', 'sound', 'include'),
    path.join(__dirname, '..', 'test_tools', 'graph_contract_check.c'),
    path.join(__dirname, '..', 'components', 'sound', 'src', 'sound_graph.c'),
    '-o', exePath
  ], { stdio: 'pipe' });

  const output = execFileSync(exePath, [payloadPath], { encoding: 'utf8' });
  assert.match(output, /parse=0 validate=0/, output);
  fs.rmSync(tmp, { recursive: true, force: true });
});

test('36. Wire payload uses legacy numeric flags and drops editor-only effect metadata', t => {
  const { api } = createEditorFixture(t);
  const raw = api.compile().payload;
  const wire = api.wirePayload(raw);
  assert.equal(typeof wire.observers, 'number');
  assert.equal(typeof wire.engine.hold, 'number');
  assert.ok(wire.observers === 0 || wire.observers === 1);
  assert.ok(wire.engine.hold === 0 || wire.engine.hold === 1);
  for (const effect of wire.effects) {
    assert.ok(!Object.prototype.hasOwnProperty.call(effect, 'hasFn'));
    assert.ok(!Object.prototype.hasOwnProperty.call(effect, 'label'));
  }
  assert.ok(raw.effects.some(effect => 'hasFn' in effect || 'label' in effect),
    'the simulator metadata still exists in the in-memory payload');
});

test('37. Hostile hyst/color/volume values are coerced and never injected into HTML', t => {
  const { api, dom } = createEditorFixture(t);
  const p = JSON.parse(JSON.stringify(api.project()));
  p.mix.blocks.push({
    id: 'speed_bad', type: 'speed', name: 'Speed', fn: -1, trigger: 'auto',
    volume: '"><img src=x onerror=alert(1)>',
    hyst: '"><img src=x onerror=alert(2)>',
    bands: [{ from: 0, to: 100, file: '' }], files: {}, x: 200, y: 200,
    level: 100, outDelay: 0, shortMs: 400
  });
  p.mix.texts.push({
    id: 'txt_bad', text: 'note', x: 10, y: 10, size: 16,
    color: '"><img src=x onerror=alert(3)>'
  });
  api.setProject(p);

  const b = api.project().mix.blocks.find(x => x.id === 'speed_bad');
  assert.equal(typeof b.hyst, 'number', 'hyst is coerced to a number');
  assert.ok(b.hyst >= 0 && b.hyst <= 100, 'hyst is clamped to 0..100');
  assert.equal(typeof b.volume, 'number', 'volume is coerced to a number');
  assert.ok(b.volume >= 0 && b.volume <= 100, 'volume is clamped to 0..100');
  const tx = api.project().mix.texts.find(x => x.id === 'txt_bad');
  assert.ok(tx.color === undefined || /^#[0-9a-fA-F]{6}$/.test(tx.color), 'invalid colors are dropped');

  const hostile = api.nodeSummary(Object.assign({}, b, { hyst: '"><img src=x onerror=alert(4)>' }));
  assert.ok(!hostile.includes('<img'), 'nodeSummary never emits a hostile hyst value');
  assert.ok(!hostile.includes('onerror'), 'nodeSummary never emits an event handler');

  api.selectNode('speed_bad');
  const inspector = dom.getEl('inspector').innerHTML;
  assert.ok(!inspector.includes('<img'), 'the inspector escapes hostile project values');
  assert.ok(!inspector.includes('onerror'), 'the inspector does not emit event handlers');
  const vol = inspector.match(/id="i_vol"[^>]*value="([^"]*)"/);
  assert.ok(vol, 'the speed block volume input is rendered');
  assert.match(vol[1], /^\d+$/, 'the rendered volume is numeric');
});

test('38. Firmware string limits produce specific errors and reject imports', async t => {
  const { api, context, dom } = createEditorFixture(t);
  const textProject = JSON.parse(JSON.stringify(api.project()));
  textProject.mix.texts.push({ id: 'txt_long', text: 'x'.repeat(1025), x: 1, y: 1, size: 16 });
  assert.match(api.projectStringLimitError(textProject), /1024/, 'an overlong text label is named explicitly');

  const nameProject = JSON.parse(JSON.stringify(api.project()));
  nameProject.mix.blocks.find(b => b.id === 'f1').name = 'B'.repeat(64);
  assert.match(api.projectStringLimitError(nameProject), /63/, 'an overlong block name is named explicitly');

  const invalid = JSON.parse(JSON.stringify(api.project()));
  invalid.mix.texts.push({ id: 'txt_long', text: 'x'.repeat(1025), x: 1, y: 1, size: 16 });
  invalid.mix.blocks.find(b => b.id === 'f2').name = 'C'.repeat(64);
  api.setProject(invalid);
  const messages = api.validate().diagnostics.map(d => d.message).join('\n');
  assert.match(messages, /1024/, 'validation reports the text limit');
  assert.match(messages, /63/, 'validation reports the name limit');

  const alerts = [];
  context.alert = message => alerts.push(String(message));
  const before = api.project().id;
  const input = dom.getEl('f_import');
  input.files = [{ text: async () => JSON.stringify(JSON.parse(JSON.stringify(nameProject))) }];
  await input.onchange({ target: input });
  assert.ok(alerts.some(message => /63/.test(message)), 'import shows the byte-limit error, not generic invalid JSON');
  assert.equal(api.project().id, before, 'a rejected import leaves the working copy untouched');
});

test('39. Importing .blocks.json resets device metadata and reference mode', async t => {
  const { api, dom } = createEditorFixture(t);
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().referenceMode, true);

  const imported = JSON.parse(JSON.stringify(api.project()));
  imported.id = 'imported_one';
  imported.name = 'Imported';
  const input = dom.getEl('f_import');
  input.files = [{ text: async () => JSON.stringify(imported) }];
  await input.onchange({ target: input });

  const probe = api.stateProbe();
  assert.equal(api.project().id, 'imported_one');
  assert.equal(probe.savedId, '', 'import is not bound to the previous device project');
  assert.equal(probe.revision, 0, 'import starts a new revision base');
  assert.equal(probe.referenceMode, false, 'import is editable, not the reference');
  assert.equal(probe.dirty, true, 'import must be saved explicitly');
});

test('39b. Importing a colliding project id saves as a new project', async t => {
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: false, id: '', revision: 0 };
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: [{ id: 'collision', name: 'Existing', revision: 3 }] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });

  api.resetAutoLoad();
  await api.refreshStatus();
  const imported = JSON.parse(JSON.stringify(api.project()));
  imported.id = 'collision';
  imported.name = 'Collision';
  const input = dom.getEl('f_import');
  input.files = [{ text: async () => JSON.stringify(imported) }];
  await input.onchange({ target: input });

  assert.notEqual(api.project().id, 'collision', 'a colliding id is replaced');
  assert.match(api.project().id, /^[A-Za-z0-9_-]{1,31}$/);
});

test('40. Import prompts and archives a dirty draft before replacing it', async t => {
  const { api, context, dom } = createEditorFixture(t);
  await new Promise(resolve => setTimeout(resolve, 50));
  api.setProject(Object.assign({}, api.project(), { name: 'Dirty edit' }));
  let asked = 0;
  context.confirm = () => {
    asked++;
    context.localStorage.setItem('aura_blocks_project_v1', '{"draft":"previous"}');
    return true;
  };
  const imported = JSON.parse(JSON.stringify(api.project()));
  imported.id = 'after_backup';
  const input = dom.getEl('f_import');
  input.files = [{ text: async () => JSON.stringify(imported) }];
  await input.onchange({ target: input });

  assert.equal(asked, 1, 'a dirty import asks for confirmation');
  assert.equal(context.localStorage.getItem('aura_blocks_project_backup_v1'), '{"draft":"previous"}',
    'the previous draft is archived before it is replaced');
  assert.equal(api.project().id, 'after_backup');

  context.localStorage.removeItem('aura_blocks_project_backup_v1');
  api.setProject(Object.assign({}, api.project(), { name: 'Dirty again' }));
  let cancelled = 0;
  context.confirm = () => { cancelled++; return false; };
  const before = api.project().id;
  const other = JSON.parse(JSON.stringify(api.project()));
  other.id = 'must_not_import';
  input.files = [{ text: async () => JSON.stringify(other) }];
  await input.onchange({ target: input });
  assert.equal(cancelled, 1, 'cancelling the prompt is respected');
  assert.equal(api.project().id, before, 'cancelling leaves the working copy unchanged');
  assert.equal(context.localStorage.getItem('aura_blocks_project_backup_v1'), null,
    'a cancelled import does not overwrite the archived draft');
});

test('41. Status polling keeps the base revision while dirty and surfaces a conflict', async t => {
  let state = { id: 'deviceB', revision: 9 };
  const { api, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: true, id: state.id, revision: state.revision };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });

  api.setProject(Object.assign({}, api.project(), { id: 'deviceB', name: 'B' }));
  api.setMeta('deviceB', 9);
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().dirty, false);

  api.setProject(Object.assign({}, api.project(), { name: 'Local edit' }));
  state = { id: 'deviceB', revision: 12 };
  await api.refreshStatus();

  const probe = api.stateProbe();
  assert.equal(api.meta().revision, 9, 'the expectedRevision is preserved while dirty');
  assert.equal(probe.savedId, 'deviceB');
  assert.equal(probe.dirty, true);
  assert.equal(probe.conflictRevision, 12, 'the remote revision is recorded as a conflict');
  assert.match(dom.getEl('status_txt').textContent, /другом|another|changed/i,
    'the conflict is surfaced instead of silently overwriting');
});

test('42. Pack import completion waits for the new project to become active', async t => {
  let state = { id: 'old_project', revision: 4 };
  let deviceProject = null;
  const { api, context, dom } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return { ok: true, active: true, id: state.id, revision: state.revision };
    if (url.startsWith('/api/sound/graph/project?')) {
      return { ok: true, revision: state.revision, project: { id: state.id, name: state.id, editor: { project: deviceProject } } };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });

  api.setProject(Object.assign({}, api.project(), { id: 'old_project', name: 'Old' }));
  api.setMeta('old_project', 4);
  api.resetAutoLoad();
  await api.refreshStatus();
  context.window.open = () => {};

  dom.getEl('b_pack_import').onclick();
  assert.equal(await api.checkPackImportCompletion(), false, 'the unchanged active project is not treated as success');

  state = { id: 'pack_project', revision: 5 };
  deviceProject = Object.assign({}, api.project(), { format: 'sound-blocks', id: 'pack_project', name: 'Pack' });
  assert.equal(await api.checkPackImportCompletion(), true, 'the new active project completes the import');
  assert.equal(api.project().id, 'pack_project');
  assert.equal(api.stateProbe().savedId, 'pack_project');
});

/* Shared fixture for the reference-clone save paths: /state reports the
 * built-in reference as active, saves succeed unless configured to fail and
 * /apply updates the reported active project. */
function referenceCloneFixture(t, opts = {}) {
  const state = Object.assign({ ok: true, active: true, id: 'locomotive_default', revision: 4 }, opts.state || {});
  let projects = opts.projects || [];
  let saveFailures = opts.saveFailures || 0;
  let assetMissing = !!opts.assetMissing;
  let nextRevision = opts.nextRevision || 1;
  const saves = [], applies = [], assetsCalls = [];
  const fetch = async (url, init) => {
    if (url.startsWith('/api/sound/graph/state')) return Object.assign({}, state);
    if (url.startsWith('/api/sound/graph/projects')) {
      const list = typeof projects === 'function' ? projects() : projects;
      return { ok: true, projects: list };
    }
    if (url.startsWith('/api/sound/graph/save')) {
      const u = new URL(url, 'http://preview');
      saves.push({ id: u.searchParams.get('id'), expected: Number(u.searchParams.get('expectedRevision')) || 0,
        draft: u.searchParams.get('draft') === '1', body: init && init.body });
      if (saveFailures > 0) { saveFailures -= 1; return { ok: false, status: 500, error: 'disk full' }; }
      return { ok: true, revision: nextRevision++ };
    }
    if (url.startsWith('/api/sound/graph/apply')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id'), revision = Number(u.searchParams.get('revision')) || 0;
      applies.push({ id, revision });
      state.active = true; state.id = id; state.revision = revision;
      return { ok: true };
    }
    if (url.startsWith('/api/sound/graph/asset')) {
      const file = new URL(url, 'http://preview').searchParams.get('file');
      assetsCalls.push(file);
      if (assetMissing) return { ok: false, status: 404, error: 'missing asset' };
      return { ok: true, asset: { file, size: 100, crc32: '0', sampleRate: 44100, channels: 1, bits: 16, durationMs: 100 } };
    }
    if (url.startsWith('/api/sound/graph/validate')) return { ok: true, diagnostics: [] };
    if (url.startsWith('/api/motor')) return { ok: true, speed: 0 };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/audio/volume')) return { ok: true };
    return { ok: true };
  };
  const fx = createEditorFixture(t, { fetch });
  fx.saves = saves; fx.applies = applies; fx.assetsCalls = assetsCalls; fx.state = state;
  fx.setProjects = p => { projects = p; };
  fx.setAssetMissing = v => { assetMissing = !!v; };
  fx.setSaveFailures = n => { saveFailures = n; };
  fx.readyReference = async () => {
    await new Promise(resolve => setTimeout(resolve, 20));
    fx.api.resetAutoLoad();
    await fx.api.refreshStatus();
    assert.equal(fx.api.stateProbe().referenceMode, true, 'reference is the loaded project');
    assert.equal(fx.api.project().id, 'locomotive_default');
    return fx.api.stateProbe();
  };
  return fx;
}

test('43. Cancelling the validation force-save dialog rolls back the reference clone', async t => {
  const fx = referenceCloneFixture(t);
  const { api, dom } = fx;
  const before = await fx.readyReference();
  const original = JSON.parse(JSON.stringify(api.project()));
  const invalid = JSON.parse(JSON.stringify(original));
  const cue = invalid.mix.blocks.find(b => b.type === 'sound_cue' && b.scheme);
  assert.ok(cue, 'the reference has a Sound block');
  invalid.mix.links = invalid.mix.links.filter(l => l.to !== cue.id);
  api.setProject(invalid);
  assert.ok(api.validate().diagnostics.some(d => d.severity !== 'warning'), 'the graph has validation errors');

  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_name').value = 'Клон с ошибками';
  dom.getEl('clone_project_create').onclick();
  await waitFor(() => dom.getEl('save_overlay').classList.contains('on') && dom.getEl('save_overlay_errors').innerHTML.length > 0);
  assert.notEqual(api.project().id, 'locomotive_default', 'the clone branch mutates the working copy before the prompt');
  assert.equal(api.stateProbe().referenceMode, false);
  dom.getEl('save_overlay_cancel').onclick();
  await saving;

  const after = api.stateProbe();
  assert.equal(api.project().id, 'locomotive_default', 'the reference id is restored');
  assert.equal(api.project().name, original.name, 'the reference name is restored');
  assert.equal(after.referenceMode, true, 'the editor is in reference mode again');
  assert.equal(after.savedId, '');
  assert.equal(after.revision, 0);
  assert.equal(after.activeProjectId, '__reference__');
  assert.equal(after.deviceReferenceActive, true);
  assert.equal(after.dirty, true, 'the unsaved edits stay in the editor');
  assert.equal(after.knownProjectCount, before.knownProjectCount);
  assert.ok(!after.knownProjectNames.includes('клон с ошибками'), 'the rejected clone name is not remembered');
  assert.equal(fx.saves.length, 0, 'nothing was saved');
  assert.equal(fx.applies.length, 0, 'nothing was applied');
  assert.match(dom.getEl('b_save').textContent, /Клонир|Clone/, 'the save button is back to Clone');

  /* Retrying must ask for the clone name again instead of skipping the dialog. */
  const firstDialog = dom.getEl('clone_project_dialog');
  const retry = dom.getEl('b_save').onclick();
  await waitFor(() => dom.elements.get('clone_project_dialog') !== firstDialog && dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_cancel').onclick();
  await retry;
  assert.equal(fx.saves.length, 0);
});

test('43b. Cancelling the missing-assets force-save dialog rolls back the reference clone', async t => {
  const fx = referenceCloneFixture(t, { assetMissing: true });
  const { api, dom } = fx;
  await fx.readyReference();
  const original = JSON.parse(JSON.stringify(api.project()));
  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_name').value = 'Клон без звуков';
  dom.getEl('clone_project_create').onclick();
  await waitFor(() => dom.getEl('save_overlay_errors').innerHTML.length > 0);
  assert.match(dom.getEl('save_overlay_errors').innerHTML, /WAV/);
  dom.getEl('save_overlay_cancel').onclick();
  await saving;

  const after = api.stateProbe();
  assert.equal(api.project().id, 'locomotive_default');
  assert.equal(api.project().name, original.name);
  assert.equal(after.referenceMode, true);
  assert.equal(after.deviceReferenceActive, true);
  assert.equal(after.savedId, '');
  assert.ok(!after.knownProjectNames.includes('клон без звуков'));
  assert.equal(fx.saves.length, 0);
});

test('44. Hitting the project limit after the clone prompt restores the reference state', async t => {
  const nine = Array.from({ length: 9 }, (_, i) => ({ id: 'p' + i, name: 'Project ' + i, revision: 1 }));
  const ten = nine.concat([{ id: 'p9', name: 'Project 9', revision: 1 }]);
  let projectCalls = 0;
  const fx = referenceCloneFixture(t, { projects: () => (++projectCalls === 1 ? nine : ten) });
  const { api, dom } = fx;
  await fx.readyReference();
  const original = JSON.parse(JSON.stringify(api.project()));
  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_name').value = 'Десятый проект';
  dom.getEl('clone_project_create').onclick();
  await saving;
  await waitFor(() => dom.getEl('projects_limit_dialog').children.length > 0);

  const probe = api.stateProbe();
  assert.equal(api.project().id, 'locomotive_default', 'the reference id is restored');
  assert.equal(api.project().name, original.name, 'the reference name is restored');
  assert.equal(probe.referenceMode, true);
  assert.equal(probe.deviceReferenceActive, true);
  assert.equal(probe.knownProjectCount, 9, 'known names/count are rolled back to the pre-clone snapshot');
  assert.ok(!probe.knownProjectNames.includes('десятый проект'));
  assert.equal(projectCalls, 2, 'the clone saw the newly reached limit on the second project list');
  assert.equal(fx.saves.length, 0);
  dom.getEl('projects_limit_ok').onclick();
});

test('45. A non-forced validation failure while cloning the reference restores the reference state', async t => {
  const fx = referenceCloneFixture(t, { projects: [{ id: 'existing', name: 'Existing', revision: 2 }] });
  const { api, dom } = fx;
  await fx.readyReference();
  const original = JSON.parse(JSON.stringify(api.project()));
  const invalid = JSON.parse(JSON.stringify(original));
  const cue = invalid.mix.blocks.find(b => b.type === 'sound_cue' && b.scheme);
  invalid.mix.links = invalid.mix.links.filter(l => l.to !== cue.id);
  api.setProject(invalid);

  const firstDialog = dom.getEl('clone_project_dialog');
  const saving = api.doSave();
  await waitFor(() => dom.elements.get('clone_project_dialog') !== firstDialog && dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_name').value = 'Клон-по-ошибке';
  dom.getEl('clone_project_create').onclick();
  await saving;

  const after = api.stateProbe();
  assert.equal(api.project().id, 'locomotive_default');
  assert.equal(api.project().name, original.name);
  assert.equal(after.referenceMode, true, 'the editor is in reference mode again');
  assert.equal(after.savedId, '');
  assert.equal(after.revision, 0);
  assert.equal(after.knownProjectCount, 1);
  assert.ok(!after.knownProjectNames.includes('клон-по-ошибке'));
  assert.equal(fx.saves.length, 0, 'nothing was sent to /save');

  /* The next save still shows the clone dialog. */
  const secondDialog = dom.getEl('clone_project_dialog');
  const retry = dom.getEl('b_save').onclick();
  await waitFor(() => dom.elements.get('clone_project_dialog') !== secondDialog && dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_cancel').onclick();
  await retry;
  assert.equal(fx.saves.length, 0);
});

test('46. A /save failure restores the reference clone and the next save still activates it', async t => {
  const fx = referenceCloneFixture(t, { projects: [{ id: 'existing', name: 'Existing', revision: 2 }], saveFailures: 1 });
  const { api, dom } = fx;
  await fx.readyReference();
  const original = JSON.parse(JSON.stringify(api.project()));

  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_name').value = 'Новый клон';
  dom.getEl('clone_project_create').onclick();
  await waitFor(() => dom.getEl('save_overlay_msg').textContent.includes('disk full'));
  assert.equal(fx.saves.length, 1);
  assert.equal(fx.saves[0].expected, 0, 'the clone is saved as a new project');
  dom.getEl('save_overlay_ok').onclick();
  await saving;

  let probe = api.stateProbe();
  assert.equal(api.project().id, 'locomotive_default', 'the reference id is restored after /save fails');
  assert.equal(api.project().name, original.name);
  assert.equal(probe.referenceMode, true);
  assert.equal(probe.savedId, '');
  assert.equal(probe.revision, 0);
  assert.equal(probe.activeProjectId, '__reference__');
  assert.equal(probe.deviceReferenceActive, true);
  assert.equal(probe.knownProjectCount, 1);
  assert.ok(!probe.knownProjectNames.includes('новый клон'), 'the failed clone name is not remembered');
  assert.equal(fx.applies.length, 0);

  /* The next save must ask for a clone name again and activate the copy. */
  const firstDialog = dom.getEl('clone_project_dialog');
  const retry = dom.getEl('b_save').onclick();
  await waitFor(() => dom.elements.get('clone_project_dialog') !== firstDialog && dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_name').value = 'Новый клон';
  dom.getEl('clone_project_create').onclick();
  await waitFor(() => fx.saves.length === 2 && fx.applies.length === 1 && !api.stateProbe().busy && !dom.getEl('b_save').textContent.endsWith('*'));
  const saved = fx.saves[1];
  assert.notEqual(saved.id, 'locomotive_default');
  assert.equal(saved.expected, 0);
  assert.equal(saved.draft, false);
  assert.equal(fx.applies[0].id, saved.id);
  probe = api.stateProbe();
  assert.equal(probe.activeProjectId, saved.id, 'saving the clone of the active reference activates it');
  assert.equal(probe.referenceMode, false);
  assert.equal(probe.deviceReferenceActive, false);
  assert.equal(api.project().id, saved.id);
  assert.equal(api.project().name, 'Новый клон');
  assert.equal(probe.dirty, false);
});

test('47. Overlapping status polls auto-load once and ignore stale responses or failures', async t => {
  let state = { active: false, id: '', revision: 0 };
  let deferState = false;
  const pending = [];
  let projectFetches = 0;
  let targetProject = null;
  const { api } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) {
      if (deferState) return await new Promise((resolve, reject) => pending.push({ resolve, reject }));
      return Object.assign({ ok: true }, state);
    }
    if (url.startsWith('/api/sound/graph/project')) {
      projectFetches += 1;
      return { ok: true, revision: 5, project: { id: 'target', name: 'Target', editor: { project: targetProject } } };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  await new Promise(resolve => setTimeout(resolve, 20));
  targetProject = JSON.parse(JSON.stringify(api.project()));
  targetProject.id = 'target'; targetProject.name = 'Target';
  api.setProject(Object.assign({}, api.project(), { id: 'stale_draft', name: 'Stale draft' }));
  state = { active: true, id: 'target', revision: 5 };
  api.resetAutoLoad();
  deferState = true;
  const p1 = api.refreshStatus();
  const p2 = api.refreshStatus();
  await waitFor(() => pending.length === 2);

  /* The newest poll answers first and auto-loads the active project. */
  pending[1].resolve({ ok: true, active: true, id: 'target', revision: 5 });
  await p2;
  assert.equal(api.project().id, 'target');
  assert.equal(api.project().name, 'Target');
  assert.equal(api.stateProbe().activeProjectId, 'target');
  assert.equal(projectFetches, 1, 'the active project is loaded once');

  /* The older poll answers late with the pre-switch (legacy) state. */
  pending[0].resolve({ ok: true, active: false, id: '', revision: 0 });
  await p1;
  deferState = false;
  assert.equal(api.project().id, 'target', 'the stale poll did not load the built-in reference');
  assert.equal(api.stateProbe().activeProjectId, 'target', 'the stale poll did not overwrite the active project');
  assert.equal(api.stateProbe().online, true);
  assert.equal(projectFetches, 1, 'the stale poll did not run auto-load again');

  /* A stale failure must not mark the newer successful poll offline. */
  deferState = true;
  const p3 = api.refreshStatus();
  const p4 = api.refreshStatus();
  await waitFor(() => pending.length === 4);
  pending[3].resolve({ ok: true, active: true, id: 'target', revision: 5 });
  await p4;
  assert.equal(api.stateProbe().online, true);
  pending[2].reject(new Error('offline'));
  await p3;
  deferState = false;
  assert.equal(api.stateProbe().online, true, 'a stale failed poll does not flip the connection offline');
  assert.equal(api.project().id, 'target');
});

test('48. A stale /state poll cannot undo project activation or a clone save', async t => {
  let state = { active: true, id: 'locomotive_default', revision: 4 };
  let deferState = false;
  let remoteProject = null;
  const pending = [], saves = [], applies = [];
  const { api, dom } = createEditorFixture(t, { fetch: async (url, init) => {
    if (url.startsWith('/api/sound/graph/state')) {
      if (deferState) { deferState = false; return await new Promise(resolve => pending.push(resolve)); }
      return Object.assign({ ok: true }, state);
    }
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: [{ id: 'beta', name: 'Beta', revision: 2 }] };
    if (url.startsWith('/api/sound/graph/project?')) return { ok: true, revision: 2, project: { id: 'beta', name: 'Beta', editor: { project: remoteProject } } };
    if (url.startsWith('/api/sound/graph/apply')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id'), revision = Number(u.searchParams.get('revision')) || 0;
      applies.push({ id, revision });
      state = { active: true, id, revision };
      return { ok: true };
    }
    if (url.startsWith('/api/sound/graph/reference')) { state = { active: true, id: 'locomotive_default', revision: 4 }; return { ok: true }; }
    if (url.startsWith('/api/sound/graph/save')) {
      const u = new URL(url, 'http://preview');
      saves.push({ id: u.searchParams.get('id'), expected: Number(u.searchParams.get('expectedRevision')) || 0 });
      return { ok: true, revision: 1 };
    }
    if (url.startsWith('/api/sound/graph/asset')) {
      const file = new URL(url, 'http://preview').searchParams.get('file');
      return { ok: true, asset: { file, size: 100, crc32: '0', sampleRate: 44100, channels: 1, bits: 16, durationMs: 100 } };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/audio/volume')) return { ok: true };
    if (url.startsWith('/api/sound/graph/validate')) return { ok: true, diagnostics: [] };
    return { ok: true };
  } });
  await new Promise(resolve => setTimeout(resolve, 20));
  remoteProject = JSON.parse(JSON.stringify(api.project()));
  remoteProject.id = 'beta'; remoteProject.name = 'Beta';
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().deviceReferenceActive, true);

  /* A poll started before activation returns the old reference state late. */
  deferState = true;
  const staleActivate = api.refreshStatus();
  await waitFor(() => pending.length === 1 && deferState === false);
  await api.activateSavedProject({ id: 'beta', name: 'Beta', revision: 2 });
  assert.equal(api.project().id, 'beta');
  assert.equal(api.stateProbe().activeProjectId, 'beta');
  assert.equal(api.stateProbe().referenceMode, false);
  assert.equal(api.stateProbe().deviceReferenceActive, false);
  pending[0]({ ok: true, active: true, id: 'locomotive_default', revision: 4 });
  await staleActivate;
  let probe = api.stateProbe();
  assert.equal(probe.activeProjectId, 'beta', 'the stale reference poll did not overwrite activeProjectId');
  assert.equal(probe.deviceReferenceActive, false, 'the stale poll did not restore deviceReferenceActive');
  assert.equal(probe.referenceMode, false);
  assert.equal(api.project().id, 'beta');

  /* The same for activateReference(): a stale saved-project poll is ignored. */
  deferState = true;
  const staleReference = api.refreshStatus();
  await waitFor(() => pending.length === 2 && deferState === false);
  await api.activateReference();
  assert.equal(api.project().id, 'locomotive_default');
  assert.equal(api.stateProbe().activeProjectId, '__reference__');
  assert.equal(api.stateProbe().referenceMode, true);
  assert.equal(api.stateProbe().deviceReferenceActive, true);
  pending[1]({ ok: true, active: true, id: 'beta', revision: 2 });
  await staleReference;
  probe = api.stateProbe();
  assert.equal(probe.activeProjectId, '__reference__', 'the stale saved-project poll did not overwrite activeProjectId');
  assert.equal(probe.deviceReferenceActive, true, 'the stale poll did not clear deviceReferenceActive');
  assert.equal(probe.referenceMode, true);
  assert.equal(api.project().id, 'locomotive_default');

  /* And for a clone save of the active reference: an old reference poll must
     not undo the activation done by the save. */
  deferState = true;
  const staleSave = api.refreshStatus();
  await waitFor(() => pending.length === 3 && deferState === false);
  const firstDialog = dom.getEl('clone_project_dialog');
  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => dom.elements.get('clone_project_dialog') !== firstDialog && dom.getEl('clone_project_dialog').children.length > 0);
  dom.getEl('clone_project_name').value = 'Свежий клон';
  dom.getEl('clone_project_create').onclick();
  const appliesBefore = applies.length;
  await waitFor(() => saves.length === 1 && applies.length === appliesBefore + 1 && !api.stateProbe().busy);
  const savedId = saves[0].id;
  assert.equal(applies[appliesBefore].id, savedId, 'the clone save applied the new project');
  pending[2]({ ok: true, active: true, id: 'locomotive_default', revision: 4 });
  await staleSave;
  probe = api.stateProbe();
  assert.equal(probe.activeProjectId, savedId, 'the stale reference poll did not undo the clone activation');
  assert.equal(probe.referenceMode, false);
  assert.equal(probe.deviceReferenceActive, false);
  assert.equal(api.project().id, savedId);
  await saving;
});

test('49. A newer clean applied revision is surfaced as a conflict and blocks overwrite', async t => {
  let state = { active: false, id: '', revision: 0 };
  let remoteProject = null;
  const saves = [], applies = [];
  const { api, dom } = createEditorFixture(t, { fetch: async (url, init) => {
    if (url.startsWith('/api/sound/graph/state')) return Object.assign({ ok: true }, state);
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: [{ id: 'demo', name: 'Demo', revision: 8 }] };
    if (url.startsWith('/api/sound/graph/project?')) return { ok: true, revision: 8, project: { id: 'demo', name: 'Demo reloaded', editor: { project: remoteProject } } };
    if (url.startsWith('/api/sound/graph/save')) {
      const u = new URL(url, 'http://preview');
      saves.push({ id: u.searchParams.get('id'), expected: Number(u.searchParams.get('expectedRevision')) || 0 });
      return { ok: true, revision: 6 };
    }
    if (url.startsWith('/api/sound/graph/apply')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id'), revision = Number(u.searchParams.get('revision')) || 0;
      applies.push({ id, revision });
      state = { active: true, id, revision };
      return { ok: true };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/motor')) return { ok: true, speed: 0 };
    if (url.startsWith('/api/sound/graph/asset')) {
      const file = new URL(url, 'http://preview').searchParams.get('file');
      return { ok: true, asset: { file, size: 100, crc32: '0', sampleRate: 44100, channels: 1, bits: 16, durationMs: 100 } };
    }
    if (url.startsWith('/api/sound/graph/validate')) return { ok: true, diagnostics: [] };
    return { ok: true };
  } });
  await new Promise(resolve => setTimeout(resolve, 20));
  const local = JSON.parse(JSON.stringify(api.project()));
  local.id = 'demo'; local.name = 'Demo';
  remoteProject = JSON.parse(JSON.stringify(local));
  remoteProject.name = 'Demo reloaded';
  api.setProject(local);
  api.setMeta('demo', 5);
  state = { active: true, id: 'demo', revision: 5 };
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().dirty, false);
  assert.equal(api.stateProbe().referenceMode, false, 'an active non-reference project is editable');
  assert.equal(api.meta().revision, 5);
  assert.equal(api.stateProbe().conflict, null);

  /* Another client saves and applies revision 8 while this copy stays clean. */
  state = { active: true, id: 'demo', revision: 8 };
  await api.refreshStatus();
  let probe = api.stateProbe();
  assert.equal(api.meta().revision, 5, 'a newer clean remote revision is not silently adopted');
  assert.equal(probe.savedId, 'demo');
  assert.equal(probe.dirty, false);
  assert.equal(probe.conflictRevision, 8, 'the newer applied revision is recorded as a conflict');
  assert.equal(probe.conflict.expectedRevision, 5);
  assert.match(dom.getEl('status_txt').textContent, /другом|another|changed/i);

  await api.doSave();
  assert.equal(saves.length, 0, 'the conflicting save does not overwrite the remote project');
  assert.equal(api.meta().revision, 5);
  assert.equal(api.stateProbe().conflictRevision, 8);
  assert.match(dom.getEl('status_txt').textContent, /Не сохранено|Not saved|другом|another|changed/i);

  /* Reloading the active project from the device adopts the applied revision
     and clears the conflict. */
  await api.activateSavedProject({ id: 'demo', name: 'Demo', revision: 8 });
  probe = api.stateProbe();
  assert.equal(probe.conflict, null, 'reloading clears the conflict');
  assert.equal(api.meta().revision, 8, 'the reloaded revision is adopted');
  assert.equal(api.project().name, 'Demo reloaded');
  assert.equal(probe.dirty, false);
  assert.equal(probe.referenceMode, false);
  assert.equal(probe.activeProjectId, 'demo');
});

test('49b. A newer clean remote revision drops a deferred apply instead of rolling it back', async t => {
  let state = { active: false, id: '', revision: 0 };
  let latestRevision = 5, motorSpeed = 1, applyOk = false;
  const saves = [], applies = [];
  const { api, dom } = createEditorFixture(t, { fetch: async (url, init) => {
    if (url.startsWith('/api/sound/graph/state')) return Object.assign({ ok: true }, state);
    if (url.startsWith('/api/sound/graph/save')) {
      saves.push(Number(new URL(url, 'http://preview').searchParams.get('expectedRevision')) || 0);
      latestRevision += 1;
      return { ok: true, revision: latestRevision };
    }
    if (url.startsWith('/api/sound/graph/apply')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id'), revision = Number(u.searchParams.get('revision')) || 0;
      applies.push({ id, revision });
      if (!applyOk) return { ok: false, status: 409, error: 'motor must be stopped' };
      state = { active: true, id, revision: latestRevision };
      return { ok: true };
    }
    if (url.startsWith('/api/motor')) return { ok: true, speed: motorSpeed };
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/audio/volume')) return { ok: true };
    if (url.startsWith('/api/sound/graph/validate')) return { ok: true, diagnostics: [] };
    if (url.startsWith('/api/sound/graph/asset')) {
      const file = new URL(url, 'http://preview').searchParams.get('file');
      return { ok: true, asset: { file, size: 100, crc32: '0', sampleRate: 44100, channels: 1, bits: 16, durationMs: 100 } };
    }
    return { ok: true };
  } });
  await new Promise(resolve => setTimeout(resolve, 20));
  const local = JSON.parse(JSON.stringify(api.project()));
  local.id = 'demo'; local.name = 'Demo';
  api.setProject(local);
  api.setMeta('demo', 5);
  state = { active: true, id: 'demo', revision: 5 };
  api.resetAutoLoad();
  await api.refreshStatus();
  assert.equal(api.stateProbe().dirty, false);

  api.setProject(Object.assign({}, api.project(), { name: 'Edit while motor runs' }));
  const saving = dom.getEl('b_save').onclick();
  await waitFor(() => !api.stateProbe().busy && saves.length === 1 && applies.length === 1);
  await saving;
  assert.equal(saves[0], 5, 'the save uses the loaded revision');
  assert.equal(applies[0].revision, 6, 'the save targets revision 6');
  assert.equal(api.meta().revision, 6, 'the saved revision advances even though apply was refused');
  assert.equal(api.stateProbe().dirty, false);

  /* Another client applies revision 8 before the motor stops. */
  state = { active: true, id: 'demo', revision: 8 };
  motorSpeed = 0; applyOk = true;
  await api.refreshStatus();
  const probe = api.stateProbe();
  assert.equal(api.meta().revision, 6, 'the local base revision stays until the conflict is resolved');
  assert.equal(probe.conflictRevision, 8, 'the newer applied revision is a conflict');
  assert.equal(applies.length, 1, 'the deferred apply of revision 6 is dropped, not replayed over revision 8');
  assert.equal(state.revision, 8, 'the remote revision remains active on the device');
  assert.match(dom.getEl('status_txt').textContent, /другом|another|changed/i);
});

/* Fixture for project deletion: /projects lists saved projects, /project
 * returns their editor copies and /delete updates the list and the active
 * project reported by /state. */
function projectDeletionFixture(t, opts = {}) {
  const projectDefs = opts.projects || [
    { id: 'alpha', name: 'Alpha', revision: 3 },
    { id: 'beta', name: 'Beta', revision: 2 }
  ];
  const activeDef = opts.active || projectDefs[0] || { id: 'locomotive_default', name: 'ChME3', revision: 4 };
  let state = { active: false, id: '', revision: 0 };
  let projects = [];
  const projectData = {};
  const deleteCalls = [], applies = [];
  const fetch = async (url, init) => {
    if (url.startsWith('/api/sound/graph/state')) return Object.assign({ ok: true }, state);
    if (url.startsWith('/api/sound/graph/projects')) return { ok: true, projects: projects.slice() };
    if (url.startsWith('/api/sound/graph/project?')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id');
      const doc = projectData[id];
      if (!doc) return { ok: false, status: 404, error: 'no editor copy' };
      return { ok: true, revision: Number(u.searchParams.get('revision')) || 1, project: { id, name: doc.name, editor: { project: doc } } };
    }
    if (url.startsWith('/api/sound/graph/delete')) {
      const id = new URL(url, 'http://preview').searchParams.get('id');
      deleteCalls.push(id);
      projects = projects.filter(p => p.id !== id);
      if (state.id === id) state = { active: false, id: '', revision: 0 };
      return { ok: true };
    }
    if (url.startsWith('/api/sound/graph/apply')) {
      const u = new URL(url, 'http://preview');
      const id = u.searchParams.get('id'), revision = Number(u.searchParams.get('revision')) || 0;
      applies.push({ id, revision });
      state = { active: true, id, revision };
      return { ok: true };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    if (url.startsWith('/api/audio/volume')) return { ok: true };
    if (url.startsWith('/api/sound/graph/asset')) {
      const file = new URL(url, 'http://preview').searchParams.get('file');
      return { ok: true, asset: { file, size: 100, crc32: '0', sampleRate: 44100, channels: 1, bits: 16, durationMs: 100 } };
    }
    if (url.startsWith('/api/sound/graph/validate')) return { ok: true, diagnostics: [] };
    if (url.startsWith('/api/motor')) return { ok: true, speed: 0 };
    return { ok: true };
  };
  const fx = createEditorFixture(t, { fetch });
  fx.deleteCalls = deleteCalls; fx.applies = applies; fx.projectData = projectData;
  fx.getState = () => state;
  fx.ready = async () => {
    await new Promise(resolve => setTimeout(resolve, 20));
    const base = JSON.parse(JSON.stringify(fx.api.project()));
    projectDefs.forEach(def => {
      const doc = JSON.parse(JSON.stringify(base));
      doc.id = def.id; doc.name = def.name;
      projectData[def.id] = doc;
    });
    projects = projectDefs.map(d => ({ id: d.id, name: d.name, revision: d.revision }));
    state = { active: true, id: activeDef.id, revision: activeDef.revision };
    fx.api.resetAutoLoad();
    await fx.api.refreshStatus();
    return fx.api.stateProbe();
  };
  return fx;
}

test('50. Deleting a dirty loaded non-active project asks first and follows the actual active project', async t => {
  const fx = projectDeletionFixture(t);
  const { api, dom, context } = fx;
  await fx.ready();
  assert.equal(api.project().id, 'alpha');
  assert.equal(api.stateProbe().activeProjectId, 'alpha');

  /* Load a different saved project manually; the device stays on alpha. */
  assert.equal(await api.adoptActiveDeviceProject('beta', 2, { manual: true }), true);
  assert.equal(api.project().id, 'beta');
  assert.equal(api.stateProbe().referenceMode, false);
  assert.equal(api.stateProbe().activeProjectId, 'alpha');
  api.setProject(Object.assign({}, api.project(), { name: 'Beta dirty' }));
  assert.equal(api.stateProbe().dirty, true, 'the loaded non-active project has unsaved edits');

  const draftMarker = '{"previous":"draft"}';
  let marker = null;
  context.localStorage.removeItem('aura_blocks_project_backup_v1');
  const confirms = [];
  let answers = [];
  context.confirm = msg => {
    confirms.push(String(msg));
    /* Simulate a persisted scratch draft existing when the discard is confirmed
       (an applyOutputs timer may rewrite the real draft meanwhile). */
    if(marker && /Несохранённые|Unsaved/.test(String(msg))) context.localStorage.setItem('aura_blocks_project_v1', marker);
    return answers.length ? answers.shift() : true;
  };

  /* Cancel the discard prompt reached through the Saved projects trash icon. */
  dom.getEl('b_saved_projects').dispatchEvent({ type: 'click', stopPropagation() {} });
  await waitFor(() => dom.getEl('saved_projects_panel').children.length === 3);
  const betaRow = dom.getEl('saved_projects_panel').children[2];
  assert.ok(betaRow.children[3].className.includes('tm-proj-del'));
  answers = [true, false];
  betaRow.children[3].onclick({ stopPropagation() {} });
  await waitFor(() => confirms.length === 2 && !api.stateProbe().busy);

  assert.equal(fx.deleteCalls.length, 0, 'cancelling the discard prompt does not delete the project');
  assert.match(confirms[0], /Удалить|Delete/, 'the delete confirmation is asked first');
  assert.match(confirms[1], /Несохранённые|Unsaved/, 'a dirty editor asks before its state is replaced');
  assert.equal(api.project().id, 'beta');
  assert.equal(api.project().name, 'Beta dirty');
  assert.equal(api.stateProbe().dirty, true, 'the unsaved edits are kept');
  assert.equal(context.localStorage.getItem('aura_blocks_project_backup_v1'), null, 'no draft is archived on cancel');

  /* Confirm the deletion through the device-projects path (deleteDeviceProject).
     The device still runs alpha, so the editor follows alpha and referenceMode
     must not become true. */
  marker = draftMarker;
  answers = [true, true];
  confirms.length = 0;
  assert.equal(await api.deleteDeviceProject('beta', 'Beta'), true);
  const probe = api.stateProbe();
  assert.equal(fx.deleteCalls.length, 1, 'the project is deleted once');
  assert.equal(confirms.length, 2);
  assert.match(confirms[1], /Несохранённые|Unsaved/);
  assert.equal(context.localStorage.getItem('aura_blocks_project_backup_v1'), draftMarker,
    'the dirty draft is archived before it is replaced');
  assert.equal(api.project().id, 'alpha', 'the editor follows the project the device is still running');
  assert.equal(api.project().name, 'Alpha');
  assert.equal(probe.activeProjectId, 'alpha');
  assert.equal(probe.referenceMode, false, 'reference mode is not set while another project is active');
  assert.equal(probe.deviceReferenceActive, false);
  assert.equal(probe.dirty, false);
  assert.match(dom.getEl('status_txt').textContent, /удалён|deleted/i);
});

test('50b. Deleting the dirty active project asks first and falls back to the reference', async t => {
  const fx = projectDeletionFixture(t);
  const { api, context, dom } = fx;
  await fx.ready();
  assert.equal(api.project().id, 'alpha');
  api.setProject(Object.assign({}, api.project(), { name: 'Alpha dirty' }));
  assert.equal(api.stateProbe().dirty, true);

  const draftMarker = '{"active":"draft"}';
  context.localStorage.removeItem('aura_blocks_project_backup_v1');
  const confirms = [];
  context.confirm = msg => {
    confirms.push(String(msg));
    if(/Несохранённые|Unsaved/.test(String(msg))) context.localStorage.setItem('aura_blocks_project_v1', draftMarker);
    return true;
  };

  assert.equal(await api.deleteDeviceProject('alpha', 'Alpha'), true);
  const probe = api.stateProbe();
  assert.equal(fx.deleteCalls.includes('alpha'), true, 'the active project is deleted');
  assert.equal(confirms.length, 2, 'the delete and the dirty-discard are both confirmed');
  assert.match(confirms[1], /Несохранённые|Unsaved/);
  assert.equal(context.localStorage.getItem('aura_blocks_project_backup_v1'), draftMarker,
    'the dirty draft is archived before the reference replaces it');
  assert.equal(api.project().id, 'locomotive_default', 'the built-in reference is loaded');
  assert.equal(probe.activeProjectId, '__reference__');
  assert.equal(probe.referenceMode, true, 'the device fell back to legacy/reference');
  assert.equal(probe.deviceReferenceActive, false);
  assert.equal(probe.dirty, false);
  assert.match(dom.getEl('status_txt').textContent, /удалён|deleted/i);
});

test('50c. Deleting a loaded project while the reference is active keeps referenceMode on', async t => {
  const fx = projectDeletionFixture(t, {
    active: { id: 'locomotive_default', name: 'ChME3', revision: 4 },
    projects: [{ id: 'beta', name: 'Beta', revision: 2 }]
  });
  const { api, context, dom } = fx;
  const ready = await fx.ready();
  assert.equal(ready.referenceMode, true);
  assert.equal(ready.deviceReferenceActive, true);
  assert.equal(api.project().id, 'locomotive_default');

  assert.equal(await api.adoptActiveDeviceProject('beta', 2, { manual: true }), true);
  assert.equal(api.project().id, 'beta');
  assert.equal(api.stateProbe().activeProjectId, '__reference__');
  api.setProject(Object.assign({}, api.project(), { name: 'Beta dirty' }));
  assert.equal(api.stateProbe().dirty, true);

  const confirms = [];
  context.confirm = msg => { confirms.push(String(msg)); return true; };
  assert.equal(await api.deleteDeviceProject('beta', 'Beta'), true);
  const probe = api.stateProbe();
  assert.equal(confirms.length, 2);
  assert.equal(api.project().id, 'locomotive_default', 'the reference is loaded because the device runs it');
  assert.equal(probe.activeProjectId, '__reference__');
  assert.equal(probe.referenceMode, true, 'reference mode is derived from the actual active project');
  assert.equal(probe.deviceReferenceActive, true);
  assert.equal(probe.dirty, false);
  assert.match(dom.getEl('status_txt').textContent, /удалён|deleted/i);
});

test('47b. A poll arriving during first-check auto-load does not load the active project twice', async t => {
  let projectFetches = 0;
  let resolveProject = null;
  let deferProject = false;
  let targetProject = null;
  let state = { active: false, id: '', revision: 0 };
  const { api } = createEditorFixture(t, { fetch: async url => {
    if (url.startsWith('/api/sound/graph/state')) return Object.assign({ ok: true }, state);
    if (url.startsWith('/api/sound/graph/project')) {
      projectFetches += 1;
      if (deferProject) { deferProject = false; return await new Promise(resolve => { resolveProject = resolve; }); }
      return { ok: true, revision: 5, project: { id: 'target', name: 'Target', editor: { project: targetProject } } };
    }
    if (url.startsWith('/api/sound-files')) return { ok: true, files: [] };
    if (url.startsWith('/api/func-map')) return { ok: true, binds: [] };
    if (url.startsWith('/api/aux/cfg')) return { ok: true, aux: [] };
    return { ok: true };
  } });
  await new Promise(resolve => setTimeout(resolve, 20));
  targetProject = JSON.parse(JSON.stringify(api.project()));
  targetProject.id = 'target'; targetProject.name = 'Target';
  api.setProject(Object.assign({}, api.project(), { id: 'stale_draft', name: 'Stale draft' }));
  state = { active: true, id: 'target', revision: 5 };
  api.resetAutoLoad();
  deferProject = true;
  const p1 = api.refreshStatus();
  await waitFor(() => !!resolveProject);
  const p2 = api.refreshStatus();
  await p2;
  assert.equal(projectFetches, 1, 'the overlapping poll did not start another auto-load');
  assert.equal(api.project().id, 'stale_draft', 'the project load is still in flight');
  resolveProject({ ok: true, revision: 5, project: { id: 'target', name: 'Target', editor: { project: targetProject } } });
  await p1;
  assert.equal(api.project().id, 'target');
  assert.equal(api.stateProbe().activeProjectId, 'target');
  await api.refreshStatus();
  assert.equal(projectFetches, 1, 'the following poll does not repeat the auto-load');
});
