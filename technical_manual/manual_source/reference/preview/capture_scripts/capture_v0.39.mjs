import { chromium } from 'file:///C:/Users/user/AppData/Local/Temp/aura_docs_tools/node_modules/playwright-core/index.mjs';
const repo='C:/Oleg/OwnCloud/Oleg/KIRILL/Decoder_DCC/Soft_Decoder_V3', out=process.argv[2], base='http://127.0.0.1:8099';
const b=await chromium.launch({executablePath:'C:/Program Files/Google/Chrome/Application/chrome.exe',headless:true,args:['--hide-scrollbars']});
const err=[];
async function web(){
 const m=await b.newPage({viewport:{width:1180,height:620},deviceScaleFactor:2}); m.setDefaultTimeout(10000);
 m.on('pageerror',e=>err.push('web '+e.message)); m.on('dialog',d=>d.accept());
 const def={1:3,2:23,5:255,6:128,7:39,11:20,29:2,54:128,55:60,56:32,63:51,66:128,95:128,114:57,115:5,116:30};
 for(let i=0;i<28;i++)def[67+i]=Math.floor(i*255/27);
 await m.route('**/api/cv/all*',async t=>{const x=await t.fetch(),j=await x.json();for(const k in def)j.values[k-1]=def[k];await t.fulfill({response:x,json:j})});
 await m.route(/\/api\/wifi(\?.*)?$/,async t=>{const x=await t.fetch(),j=await x.json();j.ap_active=true;j.ap_ssid='ADDITIPUS AURA-X';await t.fulfill({response:x,json:j})});
 await m.goto(base+'/'); await m.waitForTimeout(1500);
 const ver=()=>m.evaluate(()=>{const w=document.createTreeWalker(document.body,NodeFilter.SHOW_TEXT);let n;while(n=w.nextNode())if(/v?PREVIEW/.test(n.nodeValue))n.nodeValue=n.nodeValue.replace(/v?PREVIEW/,x=>x[0]=='v'?'v0.39':'0.39');});
 const s=(sel,f)=>ver().then(()=>m.locator(sel).screenshot({path:`${out}/${f}.png`}));
 const go=async p=>{await m.evaluate(p=>{showPage('settings');showSetting(p)},p);await m.waitForTimeout(600)};
 await ver(); await m.screenshot({path:out+'/control_page.png',fullPage:true});
 await m.setViewportSize({width:1180,height:850}); await go('panel_info');
 await m.evaluate(()=>{const n=document.getElementById('device_name');n.value='ТЕПЛОВОЗ';const a=document.getElementById('info_addr');a.textContent='192.168.100.1'});
 await ver(); await m.screenshot({path:out+'/settings_overview.png'});
 await m.setViewportSize({width:1440,height:850}); await go('panel_bemf'); await m.locator('#wiz_start').click(); await m.waitForSelector('#wiz_p2',{state:'visible'}); await m.waitForTimeout(500);
 await m.locator('#bemf_low_slider').evaluate(e=>{e.value='9';e.dispatchEvent(new Event('input',{bubbles:true}))}); await m.waitForTimeout(400); await s('#panel_bemf','bemf_wizard');
 await m.setViewportSize({width:1180,height:850}); await go('panel_mode'); await s('#panel_mode','mode_panel');
 await m.setViewportSize({width:1440,height:850}); await go('panel_snd'); await m.locator('#lib_search').fill('engine_idle'); await m.waitForTimeout(500); await s('#panel_snd','sounds_library');
 await m.setViewportSize({width:1180,height:850});
 await m.locator('#pack_file').setInputFiles(repo+'/release/ADDITIPUS_scheme_sounds.asp'); await m.waitForSelector('#pack_modal',{state:'visible'}); await m.waitForTimeout(500); await s('#pack_modal .box','pack_import');
 await m.locator('#pack_modal button').filter({hasText:/Отмен/}).click();
 await m.locator('.set-nav .set-item').filter({hasText:'Экспорт звуков и схемы'}).click(); await m.waitForSelector('#pw_modal',{state:'visible'}); await m.waitForTimeout(300); await s('#pw_modal .box','export_password'); await m.locator('#pw_modal_cancel').click();
 await go('panel_cv'); await s('#panel_cv','cv_full');
 await go('panel_wifi'); await m.evaluate(()=>{document.getElementById('wifi_ap_ssid').value='ADDITIPUS AURA-X'}); await s('#panel_wifi','wifi_ap');
 await m.locator('#wifi_role_sta').click(); await m.waitForTimeout(500); await s('#panel_wifi','wifi_client'); await m.locator('#wifi_role_ap').click();
 await go('panel_ota'); await s('#panel_ota','ota_panel'); await go('panel_bemf_base'); await s('#panel_bemf_base','factory_reset'); await go('panel_log'); await s('#panel_log','journal');
}
async function ed(){
 const e=await b.newPage({viewport:{width:1280,height:760},deviceScaleFactor:2}); e.setDefaultTimeout(12000);
 e.on('pageerror',x=>err.push('ed '+x.message)); e.on('dialog',d=>d.accept());
 const cl=()=>e.evaluate(()=>{const w=document.createTreeWalker(document.body,NodeFilter.SHOW_TEXT);let n;while(n=w.nextNode())if(n.nodeValue.includes(' (превью)'))n.nodeValue=n.nodeValue.replaceAll(' (превью)','')});
 const s=async(f,clip)=>{await cl();await e.screenshot({path:`${out}/${f}.png`,...(clip?{clip}:{})})};
 await e.goto(base+'/sound-editor/blocks.html?lang=ru'); await e.waitForTimeout(3000);
 const menu=async()=>{await e.locator('.tm-btn').filter({hasText:'Файл'}).click(); await e.waitForTimeout(300); await e.locator('#b_saved_projects').click(); await e.waitForTimeout(600)};
 await menu(); await e.locator('.tm-proj-row').first().locator('.tm-proj-pick').click(); await e.waitForTimeout(2500); await e.mouse.click(700,740); await e.waitForTimeout(600); await s('editor_mix');
 await e.locator('#b_mode_scheme').click(); await e.waitForTimeout(1200); await s('editor_scheme');
 await e.locator('#b_mode_mix').click(); await e.waitForTimeout(500);
 await e.locator('#b_sim_top').click(); await e.waitForTimeout(2500); await cl(); await e.locator('#sim_panel').screenshot({path:out+'/sim_full.png'}); await e.locator('#sim_close').click(); await e.waitForTimeout(300);
 await e.locator('.tm-btn').filter({hasText:'Файл'}).click(); await e.waitForTimeout(400); await s('editor_file_menu',{x:0,y:0,width:760,height:360}); await e.keyboard.press('Escape'); await e.mouse.click(700,740); await e.waitForTimeout(300);
 await e.locator('#b_save, button').filter({hasText:/^Клонировать/}).first().click(); await e.locator('#clone_project_name').fill('Мой тепловоз'); await e.keyboard.press('Enter'); await e.waitForTimeout(2500); await s('after_clone');
 await menu(); await s('pr0'); const del=e.locator('.tm-proj-row').filter({hasNotText:'Мой'}).locator('.tm-proj-del'); if(await del.count()){await del.first().click(); await e.waitForTimeout(1200); await s('pr1'); if(!await e.locator('.tm-proj-row').first().isVisible().catch(()=>false)) await menu();}
 await s('editor_projects',{x:0,y:0,width:900,height:360});
}
const r=await Promise.allSettled([web(),ed()]); console.log(JSON.stringify({err,r:r.map(x=>x.status+' '+(x.reason||''))},null,1)); await b.close();
