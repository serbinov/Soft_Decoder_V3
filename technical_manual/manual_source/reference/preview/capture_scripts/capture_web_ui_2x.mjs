import { chromium } from 'file:///C:/Users/user/AppData/Local/Temp/aura_docs_tools/node_modules/playwright-core/index.mjs';
import fs from 'node:fs';
const repo = 'C:/Oleg/OwnCloud/Oleg/KIRILL/Decoder_DCC/Soft_Decoder_V3';
const outDir = 'C:/Users/user/AppData/Local/Temp/aura_manual_shots';
const tmpDir = 'C:/Users/user/AppData/Local/Temp/aura_manual_raw';
fs.rmSync(outDir, { recursive: true, force: true });
fs.rmSync(tmpDir, { recursive: true, force: true });
fs.mkdirSync(outDir, { recursive: true });
fs.mkdirSync(tmpDir, { recursive: true });
const browser = await chromium.launch({ executablePath: 'C:/Program Files/Google/Chrome/Application/chrome.exe', headless: true, args: ['--no-sandbox', '--disable-gpu', '--hide-scrollbars'] });
const errors = [];
const main = await browser.newPage({ viewport: { width: 1440, height: 620 }, deviceScaleFactor: 2 });
main.setDefaultTimeout(10000);
main.on('pageerror', e => errors.push('main pageerror: ' + e.message));
main.on('dialog', d => d.accept());
await main.goto('http://127.0.0.1:8090/', { waitUntil: 'load' });
await main.waitForTimeout(1500);
await main.evaluate(() => { const el = document.querySelector('.brand small'); if (el) el.textContent = 'v0.38'; });
await main.screenshot({ path: outDir + '/01_control.png', fullPage: true });

await main.setViewportSize({ width: 1440, height: 820 });
await main.evaluate(() => { showPage('settings'); showSetting('panel_info'); });
await main.waitForTimeout(500);
await main.evaluate(() => {
  const n = document.getElementById('device_name'); if (n) n.value = 'ТЕПЛОВОЗ';
  const v = document.getElementById('info_version'); if (v) v.textContent = '0.38';
  const a = document.getElementById('info_addr'); if (a) a.textContent = '192.168.100.1';
});
await main.waitForTimeout(150);
await main.screenshot({ path: outDir + '/02_settings_info.png' });

// BEMF wizard step 2
await main.evaluate(() => showSetting('panel_bemf'));
await main.waitForTimeout(400);
await main.locator('#wiz_start').click();
await main.waitForSelector('#wiz_p2', { state: 'visible' });
await main.waitForTimeout(500);
await main.locator('#bemf_low_slider').evaluate((el) => { el.value = '9'; el.dispatchEvent(new Event('input', { bubbles: true })); });
await main.waitForTimeout(400);
await main.locator('#panel_bemf').screenshot({ path: outDir + '/03_bemf_wizard.png' });

// mode
await main.evaluate(() => showSetting('panel_mode'));
await main.waitForTimeout(300);
await main.locator('#panel_mode').screenshot({ path: outDir + '/04_mode.png' });

// sounds filtered
await main.evaluate(() => showSetting('panel_snd'));
await main.waitForTimeout(800);
await main.locator('#lib_search').fill('engine_idle');
await main.waitForTimeout(400);
await main.locator('#panel_snd').screenshot({ path: outDir + '/05_sounds_library.png' });

// sound pack import modal
await main.locator('#pack_file').setInputFiles(repo + '/release/ADDITIPUS_scheme_sounds.asp');
await main.waitForSelector('#pack_modal', { state: 'visible' });
await main.waitForTimeout(400);
await main.locator('#pack_modal .box').screenshot({ path: outDir + '/06_pack_import.png' });
await main.locator('#pack_modal button').filter({ hasText: /Отмен/ }).click();
await main.waitForTimeout(300);

// export password modal
await main.locator('.set-nav .set-item').filter({ hasText: 'Экспорт звуков и схемы' }).click();
await main.waitForSelector('#pw_modal', { state: 'visible' });
await main.waitForTimeout(300);
await main.locator('#pw_modal .box').screenshot({ path: outDir + '/07_export_password.png' });
await main.locator('#pw_modal_cancel').click();
await main.waitForTimeout(200);

// CV full panel
await main.evaluate(() => showSetting('panel_cv'));
await main.waitForTimeout(700);
await main.locator('#panel_cv').screenshot({ path: tmpDir + '/cv_full.png' });

// wifi AP / client
await main.evaluate(() => showSetting('panel_wifi'));
await main.waitForTimeout(400);
await main.evaluate(() => { const s = document.getElementById('wifi_ap_ssid'); if (s) s.value = 'ADDITIPUS AURA-X'; });
await main.waitForTimeout(100);
await main.locator('#panel_wifi').screenshot({ path: outDir + '/09_wifi_ap.png' });
await main.locator('#wifi_role_sta').click();
await main.waitForTimeout(500);
await main.locator('#panel_wifi').screenshot({ path: outDir + '/10_wifi_client.png' });
await main.locator('#wifi_role_ap').click();
await main.waitForTimeout(200);

// ota, factory reset, journal
await main.evaluate(() => showSetting('panel_ota'));
await main.waitForTimeout(300);
await main.locator('#panel_ota').screenshot({ path: outDir + '/11_ota.png' });
await main.evaluate(() => showSetting('panel_bemf_base'));
await main.waitForTimeout(300);
await main.locator('#panel_bemf_base').screenshot({ path: outDir + '/12_factory_reset.png' });
await main.evaluate(() => showSetting('panel_log'));
await main.waitForTimeout(400);
await main.locator('#panel_log').screenshot({ path: outDir + '/13_journal.png' });

// EDITOR
const editor = await browser.newPage({ viewport: { width: 1600, height: 1000 }, deviceScaleFactor: 2 });
editor.setDefaultTimeout(10000);
editor.on('pageerror', e => errors.push('editor pageerror: ' + e.message));
editor.on('dialog', d => d.accept());
await editor.goto('http://127.0.0.1:8090/sound-editor/blocks.html?lang=ru', { waitUntil: 'load' });
await editor.waitForTimeout(3500);
await editor.screenshot({ path: outDir + '/14_editor_mix.png' });
await editor.locator('#b_mode_scheme').click();
await editor.waitForTimeout(1200);
await editor.screenshot({ path: outDir + '/15_editor_scheme.png' });
await editor.locator('#b_mode_mix').click();
await editor.waitForTimeout(500);
await editor.locator('#b_sim_top').click();
await editor.waitForTimeout(2500);
await editor.screenshot({ path: outDir + '/16_editor_simulator.png' });
await editor.locator('#sim_panel').screenshot({ path: outDir + '/16_editor_simulator_panel.png' });
await editor.locator('#sim_close').click();
await editor.waitForTimeout(300);
const fileBtn = editor.locator('.tm-btn').filter({ hasText: 'Файл' });
await fileBtn.click();
await editor.waitForTimeout(300);
await editor.screenshot({ path: outDir + '/17_editor_file_menu.png' });
await editor.locator('#b_saved_projects').click();
await editor.waitForTimeout(400);
await editor.screenshot({ path: outDir + '/18_editor_projects.png' });
console.log(JSON.stringify({ errors, files: fs.readdirSync(outDir) }, null, 2));
await browser.close();
