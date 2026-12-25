import { chromium } from 'file:///C:/Users/user/AppData/Local/Temp/aura_docs_tools/node_modules/playwright-core/index.mjs';
import fs from 'node:fs';
const outDir = 'C:/Users/user/AppData/Local/Temp/aura_manual_editor_clean';
fs.rmSync(outDir, { recursive: true, force: true });
fs.mkdirSync(outDir, { recursive: true });
const browser = await chromium.launch({ executablePath: 'C:/Program Files/Google/Chrome/Application/chrome.exe', headless: true, args: ['--no-sandbox', '--disable-gpu', '--hide-scrollbars'] });
const editor = await browser.newPage({ viewport: { width: 1600, height: 1000 }, deviceScaleFactor: 2 });
editor.setDefaultTimeout(15000);
const errors = [];
editor.on('pageerror', e => errors.push('editor pageerror: ' + e.message));
editor.on('dialog', d => d.accept());
async function cleanNames() {
  await editor.evaluate(() => {
    const bad = ' (превью)';
    const walker = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT, null);
    let n;
    while ((n = walker.nextNode())) {
      if (n.nodeValue && n.nodeValue.includes(bad)) n.nodeValue = n.nodeValue.split(bad).join('');
    }
    for (const el of document.querySelectorAll('input,textarea')) {
      if (el.value && el.value.includes(bad)) el.value = el.value.split(bad).join('');
    }
  });
}
await editor.goto('http://127.0.0.1:8090/sound-editor/blocks.html?lang=ru', { waitUntil: 'load' });
await editor.waitForTimeout(3500);
await cleanNames();
await editor.screenshot({ path: outDir + '/editor_mix.png' });
await editor.locator('#b_mode_scheme').click();
await editor.waitForTimeout(1200);
await cleanNames();
await editor.screenshot({ path: outDir + '/editor_scheme.png' });
await editor.locator('#b_mode_mix').click();
await editor.waitForTimeout(600);
const fileBtn = editor.locator('.tm-btn').filter({ hasText: 'Файл' });
await fileBtn.click();
await editor.waitForTimeout(300);
await cleanNames();
await editor.screenshot({ path: outDir + '/editor_file_menu.png' });
await editor.locator('#b_saved_projects').click();
await editor.waitForTimeout(500);
await cleanNames();
await editor.screenshot({ path: outDir + '/editor_projects.png' });
console.log(JSON.stringify({ errors, files: fs.readdirSync(outDir) }, null, 2));
await browser.close();
