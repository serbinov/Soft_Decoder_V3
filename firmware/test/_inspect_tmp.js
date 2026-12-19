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


(async () => {
  const { api } = createEditorFixture({ after(){} });
  await api.openSimulator();
  const sim = api.sim();
  console.log('initial log:', JSON.stringify(sim.log.slice(-5).map(x=>x.text)));
  api.simPress(2, true);
  api.simTick();
  console.log('after F2 on:', JSON.stringify(sim.log.slice(-6).map(x=>x.text)));
  api.simPress(2, false);
  api.simTick();
  console.log('after F2 off:', JSON.stringify(sim.log.slice(-6).map(x=>x.text)));
  api.closeSimulator();
  process.exit(0);
})();
