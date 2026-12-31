// The console's own page in a headless Chrome: every screen at phone and desktop sizes (script errors, sideways overflow),
// the animated backgrounds, a dropdown, the More sheet; screenshots in ./shots. Changes nothing on the console.
// usage: node page_check.mjs HOST PIN
import { spawn } from 'node:child_process';
import { mkdirSync, writeFileSync } from 'node:fs';

const [HOST, PIN] = process.argv.slice(2);
const URL0 = `http://${HOST}:8080/`;
const CHROME = 'C:/Program Files/Google/Chrome/Application/chrome.exe';
const PORT = 9333;
mkdirSync('shots', { recursive: true });
const chrome = spawn(CHROME, ['--headless=new', `--remote-debugging-port=${PORT}`, '--user-data-dir=' + process.cwd() + '/chrome-profile', '--no-first-run', '--mute-audio', 'about:blank'], { stdio: 'ignore' });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let targets;
for (let i = 0; i < 40; i++) { try { targets = await (await fetch(`http://127.0.0.1:${PORT}/json`)).json(); break; } catch (e) { await sleep(250); } }
const page = targets.find(t => t.type === 'page');
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise(r => ws.addEventListener('open', r));
let id = 0; const waiting = new Map(); const errors = [];
ws.addEventListener('message', e => {
  const m = JSON.parse(e.data);
  if (m.id && waiting.has(m.id)) { waiting.get(m.id)(m); waiting.delete(m.id); }
  if (m.method === 'Runtime.exceptionThrown') errors.push(m.params.exceptionDetails.exception?.description?.split('\n')[0] || m.params.exceptionDetails.text);
  if (m.method === 'Log.entryAdded' && m.params.entry.level === 'error' && !/401/.test(m.params.entry.text)) errors.push(m.params.entry.text + ' ' + (m.params.entry.url||''));
});
const send = (method, params = {}) => new Promise(r => { const i = ++id; waiting.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const js = async expr => { const r = await send('Runtime.evaluate', { expression: `(async () => { ${expr} })()`, awaitPromise: true, returnByValue: true }); if (r.result?.exceptionDetails) return 'EXC ' + r.result.exceptionDetails.exception?.description; return r.result?.result?.value; };
const shot = async name => { const r = await send('Page.captureScreenshot', { format: 'png' }); writeFileSync(`shots/${name}.png`, Buffer.from(r.result.data, 'base64')); };
const size = async (w, h, mobile) => send('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: 1, mobile });
await send('Runtime.enable'); await send('Log.enable'); await send('Page.enable');

const results = [];
const check = (name, ok, detail = '') => { results.push(ok); console.log((ok ? 'ok   ' : 'FAIL ') + name + (ok ? '' : '  ' + JSON.stringify(detail))); };

await size(1280, 800, false);
await send('Page.navigate', { url: URL0 }); await sleep(2500);
console.log('login:', await js(`for(const d of '${PIN}') [...document.querySelectorAll('button')].find(b=>b.textContent===d).click(); [...document.querySelectorAll('button')].find(b=>b.textContent==='\u21b5').click(); await new Promise(r=>setTimeout(r,3000)); return !document.getElementById('app').hidden`));

const SCREENS = ['titles', 'files', 'tickets', 'extdata', 'pending', 'mods', 'install', 'store', 'screen', 'remap', 'system', 'settings'];
for (const [w, h, mobile, tag] of process.argv[4]==='bd' ? [] : [[1280, 800, false, 'desk'], [375, 812, true, 'phone']]) {
  await size(w, h, mobile); await sleep(500);
  for (const s of SCREENS) {
    const before = errors.length;
    const r = await js(`location.hash='#${s}'; await new Promise(r=>setTimeout(r,${s === 'titles' || s === 'store' || s === 'system' ? 4500 : 2500})); const sc=document.querySelector('#main .scroll'); return {over: sc ? sc.scrollWidth-sc.clientWidth : -1, page: document.documentElement.scrollWidth-innerWidth, h2: (document.querySelector('#main h2')||{}).textContent}`);
    const newErr = errors.slice(before);
    check(`${tag} ${s}: no script error, no sideways overflow`, r && r.over <= 0 && r.page <= 0 && !newErr.length, { r, newErr });
    if (['titles', 'remap', 'settings', 'system'].includes(s)) await shot(`${tag}-${s}`);
  }
}

// Phone: the bar at the bottom and More.
await size(375, 812, true); await sleep(300);
const bar = await js(`return [...document.querySelectorAll('.rail .navi')].filter(b=>getComputedStyle(b).display!=='none').map(b=>b.textContent)`);
check('phone: bottom bar has at most five buttons', Array.isArray(bar) && bar.length <= 5, bar);
console.log('      bar:', bar);
await js(`document.getElementById('navmore').click(); await new Promise(r=>setTimeout(r,700)); return 1`);
await shot('phone-more');
const rows = await js(`return document.querySelectorAll('dialog .morerow').length`);
check('phone: More lists every screen with a star', rows === SCREENS.length, rows);
await js(`document.querySelectorAll('dialog').forEach(d=>d.remove()); return 1`);

// A dropdown in Settings opened and closed (nothing chosen).
await js(`location.hash='#settings'; await new Promise(r=>setTimeout(r,2500)); return 1`);
const dd = await js(`const b=document.querySelectorAll('.ddbtn')[0]; b.scrollIntoView({block:'center', behavior:'instant'}); await new Promise(r=>setTimeout(r,300)); b.click(); await new Promise(r=>setTimeout(r,300)); const n = ddOpen ? ddOpen.list.children.length : 0; const rc = ddOpen ? ddOpen.list.getBoundingClientRect() : null; return {n, inView: rc && rc.top>=0 && rc.bottom<=innerHeight, count: document.querySelectorAll('.ddbtn').length, natives: document.querySelectorAll('select:not(.ddnative)').length}`);
await shot('phone-dropdown');
check('settings: dropdowns replace every select, one opens inside the screen', dd && dd.n > 1 && dd.inView && dd.natives === 0, dd);
await js(`document.dispatchEvent(new KeyboardEvent('keydown', {key:'Escape'})); ddClose(); return 1`);

// Animated backgrounds: each style drawn for a while (the console's own setting is not changed).
await size(1280, 800, false); await js(`location.hash='#remap'; await new Promise(r=>setTimeout(r,2000)); return 1`);
const own = await js(`return settings.backdrop`);
await js(`window.bdReal = bdApply; bdApply = function(){ if(window.bdForce==null) return bdReal(); const o = settings.backdrop; settings.backdrop = window.bdForce; try { bdReal(); } finally { settings.backdrop = o; } }; return 1`);
for (const [n, name] of [[1, 'bubbles'], [2, 'snow'], [3, 'stars'], [4, 'fireflies'], [5, 'forest'], [6, 'threads'], [7, 'energy']]) {
  const r = await js(`window.bdForce=${n}; bdApply(); await new Promise(r=>setTimeout(r,${n === 6 || n === 5 ? 6000 : 3500})); const c=bd.canvas; const d=c.getContext('2d').getImageData(0,0,c.width,c.height).data; let lit=0; for(let i=3;i<d.length;i+=4*7) if(d[i]>0) lit++; return {lit, w:c.width, h:c.height, style: bd.style}`);
  check(`backdrop ${name}: draws`, r && r.lit > 50 && r.style === n, r);
  await shot('backdrop-' + name);
}
await js(`window.bdForce=null; bdApply(); return 1`);

console.log('\nerrors seen:', errors);
console.log(results.filter(Boolean).length, 'of', results.length, 'passed');
ws.close(); chrome.kill();
process.exit(0);
