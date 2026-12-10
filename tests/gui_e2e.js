// gui_e2e.js - browser test of splog gui (optional; not part of ctest because it needs Playwright and Chromium).
//   node tests/gui_e2e.js <splog> <work dir> [<csv dir with the 100 files made by test_gui.py>]
// Drives the real page: acceptance 1 (100 CSV files dropped at once), 2 (a 10M-point file opens and zooms),
// 3 (a flipped byte: failed in the verify screen, a corrupt-block badge in the library, normal viewing),
// 5 (no proof text in the import / library / viewer screens). Screenshots go to <work dir>/shots/.
// (日本語) splog gui のブラウザ試験（任意。Playwright と Chromium が要るので ctest には入れない）。
'use strict';
const { chromium } = require('playwright');
const { spawn, execFileSync } = require('child_process');
const fs = require('fs');
const path = require('path');

const [SPLOG, WORK, CSVDIR] = process.argv.slice(2);
let fails = 0, checks = 0;
const check = (c, msg) => { checks++; if (!c) { fails++; console.log('FAIL', msg); } };
const PROOF = /seal|signature|signed|chain|verif|sha-?256|fingerprint|witness|証明|封印|署名|連鎖/i;

(async () => {
  fs.rmSync(WORK, { recursive: true, force: true });
  const lib = path.join(WORK, 'lib'), shots = path.join(WORK, 'shots'), src = path.join(WORK, 'src');
  for (const d of [lib, shots, src]) fs.mkdirSync(d, { recursive: true });
  // the 10M-point file (sine + noise + spikes), encoded by the CLI into the work folder
  const n = 10000000, buf = Buffer.alloc(n * 4);
  let seed = 1;
  const rnd = () => { seed = (seed + 0x6D2B79F5) | 0; let t = Math.imul(seed ^ (seed >>> 15), 1 | seed); t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t; return ((t ^ (t >>> 14)) >>> 0) / 4294967296; };   // mulberry32
  for (let i = 0; i < n; i++) buf.writeInt32LE(Math.round(Math.sin(i / 50000) * 1000 + (rnd() - 0.5) * 30 + (rnd() < 3e-5 ? 600 : 0)), i * 4);
  fs.writeFileSync(path.join(WORK, 'big.i32'), buf);
  execFileSync(SPLOG, ['encode', path.join(WORK, 'big.i32'), path.join(lib, 'big.splg'), '--type', 'i32', '--quiet']);
  // a file of several blocks to tamper with (the first 50,000 points of the same data)
  fs.writeFileSync(path.join(WORK, 'long.i32'), buf.subarray(0, 200000));
  execFileSync(SPLOG, ['encode', path.join(WORK, 'long.i32'), path.join(lib, 'long.splg'), '--type', 'i32', '--quiet']);
  // the 100 CSV files: from test_gui.py if given, else a small set made here
  let csvs = [];
  if (CSVDIR) csvs = fs.readdirSync(CSVDIR).filter((f) => /^f\d{3}\.csv$/.test(f)).sort().map((f) => path.join(CSVDIR, f));
  check(csvs.length === 100, `100 CSV files (${csvs.length})`);

  const srv = spawn(SPLOG, ['gui', lib, '--no-browser'], { env: { ...process.env, SPLOG_LANG: 'en' } });
  const url = await new Promise((res, rej) => {
    let acc = '';
    srv.stdout.on('data', (d) => { acc += d; const m = acc.match(/http:\/\/127\.0\.0\.1:\d+\/\?t=[0-9a-f]+/); if (m) res(m[0]); });
    setTimeout(() => rej(new Error('server did not start')), 15000);
  });
  const b = await chromium.launch();
  const p = await b.newPage({ viewport: { width: 1300, height: 1000 } });
  const errs = [];
  p.on('pageerror', (e) => errs.push(String(e)));
  p.on('console', (m) => { if (m.type() === 'error') errs.push(m.text()); });
  try {
    await p.goto(url);
    // ---- acceptance 1
    await p.setInputFiles('#pick-files', csvs);
    await p.click('#enc-start');
    await p.waitForFunction(() => !/waiting|encoding|reading/.test(document.querySelector('#queue tbody').innerText), null, { timeout: 120000 });
    const rows = await p.$$eval('#queue tbody tr', (trs) => trs.map((tr) => ({ file: tr.cells[0].innerText, state: tr.cells[2].innerText, result: tr.cells[3].innerText })));
    const st = Object.fromEntries(rows.map((r) => [r.file, r]));
    check(rows.length === 100, `100 rows (${rows.length})`);
    for (const f of ['f011.csv', 'f047.csv']) check(st[f] && st[f].state === 'failed' && /allow-lossy/.test(st[f].result) && /Allow value changes for this file only/.test(st[f].result), `lossy refusal with the per-file choice: ${f}`);
    for (const f of ['f023.csv', 'f071.csv', 'f088.csv']) check(st[f] && st[f].state === 'failed' && /Choose columns/.test(st[f].result), `failure with the column chooser: ${f}`);
    const okc = rows.filter((r) => r.state === 'done').length;
    check(okc === 95, `95 done (${okc})`);
    check(/95 done, 5 failed, 0 waiting/.test(await p.innerText('#enc-counts')), 'counts');
    await p.screenshot({ path: path.join(shots, '1_import.png'), fullPage: false });
    const importText = await p.innerText('#tab-encode');
    check(!PROOF.test(importText), 'acceptance 5: import screen: ' + (importText.match(PROOF) || [''])[0]);
    // the choice for one lossy file: only that file changes
    const r11 = p.locator('#queue tbody tr', { hasText: 'f011.csv' });
    await r11.locator('text=Allow value changes for this file only').click();
    await p.waitForFunction(() => /96 done, 4 failed/.test(document.querySelector('#enc-counts').innerText), null, { timeout: 30000 });
    check(/--allow-lossy/.test(await r11.innerText()), 'lossy allowed for f011 only');
    check(/failed/.test(await p.locator('#queue tbody tr', { hasText: 'f047.csv' }).innerText()), 'f047 still refused');

    // ---- acceptance 3 (library side): tamper with one file, the library shows the badge
    const victim = path.join(lib, 'long.splg');
    const bytes = fs.readFileSync(victim);
    bytes[Math.floor(bytes.length / 2)] ^= 1;
    fs.writeFileSync(victim, bytes);
    await p.click('button[data-tab=library]');
    await p.waitForFunction(() => !/loading/.test(document.querySelector('#library').innerText), null, { timeout: 60000 });
    const vrow = await p.locator('#library tbody tr', { hasText: 'long.splg' }).innerText();
    check(/corrupt blocks: 1/.test(vrow), 'library: corrupt badge: ' + vrow);
    await p.screenshot({ path: path.join(shots, '2_library.png') });
    const libText = await p.innerText('#tab-library');
    check(!PROOF.test(libText), 'acceptance 5: library screen: ' + (libText.match(PROOF) || [''])[0]);
    // sort and search
    await p.selectOption('#lib-sort', 'anom');
    await p.fill('#lib-search', 'f00');
    const shown = await p.$$eval('#library tbody tr', (trs) => trs.map((tr) => tr.cells[0].innerText));
    check(shown.length === 10 && shown.every((s) => s.startsWith('f00')), 'search: ' + shown.length);
    await p.fill('#lib-search', '');

    // ---- the tampered file in the viewer: normal, with the unreadable band
    await p.locator('#library tbody tr', { hasText: 'long.splg' }).click();
    await p.waitForFunction(() => /status corrupt/.test(document.querySelector('#vw-meta').innerText), null, { timeout: 30000 });
    await p.waitForTimeout(500);
    await p.screenshot({ path: path.join(shots, '3_viewer_corrupt.png') });

    // ---- acceptance 2: the 10M-point file
    let t0 = Date.now();
    await p.selectOption('#vw-file', 'big.splg');
    await p.waitForFunction(() => /10,000,000/.test(document.querySelector('#vw-meta').innerText), null, { timeout: 30000 });
    const openMs = Date.now() - t0;
    console.log(`10M points: open ${openMs} ms`);
    check(openMs < 5000, `10M points open in ${openMs} ms`);
    await p.waitForTimeout(300);
    await p.screenshot({ path: path.join(shots, '4_viewer_10M.png') });
    const box = await p.locator('#plot').boundingBox();
    t0 = Date.now();
    await p.mouse.move(box.x + 500, box.y + 200); await p.mouse.down(); await p.mouse.move(box.x + 512, box.y + 200, { steps: 3 }); await p.mouse.up();
    await p.waitForFunction(() => / points$/.test(document.querySelector('#vw-range').innerText));
    await p.waitForTimeout(600);
    const zoomMs = Date.now() - t0;
    console.log(`zoom to real points ${zoomMs} ms (incl. 600 ms wait)`);
    check(zoomMs < 3000, `zoom to real points in ${zoomMs} ms`);
    t0 = Date.now();
    for (let k = 0; k < 10; k++) await p.mouse.wheel(0, k < 5 ? -200 : 200);
    const wheelMs = Date.now() - t0;
    console.log(`10 wheel steps ${wheelMs} ms`);
    check(wheelMs < 3000, `10 wheel steps in ${wheelMs} ms`);
    // event list <-> chart
    await p.click('#events tbody tr >> nth=2');
    await p.waitForTimeout(600);
    const sel = await p.$eval('#events tbody tr.sel', (tr) => tr.cells[3].innerText.split(':')[0].replace(/,/g, ''));
    const range = (await p.innerText('#vw-range')).match(/^([\d,]+).*?– ([\d,]+)/);
    const a = Number(range[1].replace(/,/g, '')), z = Number(range[2].replace(/,/g, ''));
    check(a <= Number(sel) && Number(sel) < z, `event ${sel} inside the view ${a}-${z}`);
    await p.screenshot({ path: path.join(shots, '5_viewer_event.png') });
    // channels: opt-in
    check((await p.$$eval('#intervals tbody tr', (t) => t.length)) === 0, 'no channel run by default');
    await p.check('#ch-drift');
    await p.click('#ch-run');
    await p.waitForFunction(() => /--drift/.test(document.querySelector('#intervals').innerText), null, { timeout: 30000 });
    const viewText = await p.innerText('#tab-viewer');
    check(!PROOF.test(viewText), 'acceptance 5: viewer screen: ' + (viewText.match(PROOF) || [''])[0]);

    // ---- acceptance 3 (verify side)
    await p.click('button[data-tab=verify]');
    await p.setInputFiles('#v-pick-files', [victim]);
    await p.waitForFunction(() => /failed/.test(document.querySelector('#v-results').innerText), null, { timeout: 30000 });
    const vt = await p.innerText('#v-results .vcard');
    check(/first broken block/.test(vt) && /hash chain broken at block/.test(vt), 'verify: failed and the broken block');
    await p.screenshot({ path: path.join(shots, '6_verify.png'), fullPage: true });
    check(errs.length === 0, 'no page errors: ' + errs.join(' | '));
  } catch (e) {
    console.log('FAIL', e.message.split('\n')[0], '| meta:', await p.innerText('#vw-meta').catch(() => ''), '| errors:', errs.join(' | '));
    await p.screenshot({ path: path.join(shots, 'error.png') });
    fails++;
  } finally {
    await b.close();
    srv.kill();
  }
  console.log(`${checks - fails}/${checks} checks passed` + (fails ? `, ${fails} FAILED` : ''));
  process.exit(fails ? 1 : 0);
})().catch((e) => { console.log('FAIL', e); process.exit(1); });
