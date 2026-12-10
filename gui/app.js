// splog gui - the page. Everything it shows comes from the splog CLI's JSON (run by the local server);
// the page draws and lists, it does not judge. Nothing is sent anywhere but to 127.0.0.1.
// (日本語) splog gui の画面。表示はすべて splog CLI の JSON（ローカルサーバ経由）から取る。
// 画面は描いて並べるだけで、判定はしない。127.0.0.1 以外へは何も送らない。
'use strict';

// ------------------------------------------------------------------ basics
const TOKEN = new URLSearchParams(location.search).get('t') || '';
let LANG = 'en';
const $ = (id) => document.getElementById(id);
const el = (tag, attrs, ...kids) => {
  const e = document.createElement(tag);
  if (attrs) for (const [k, v] of Object.entries(attrs)) {
    if (k === 'class') e.className = v;
    else if (k === 'text') e.textContent = v;
    else if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else if (v !== undefined && v !== null && v !== false) e.setAttribute(k, v === true ? '' : v);
  }
  for (const k of kids) if (k !== null && k !== undefined) e.append(k instanceof Node ? k : document.createTextNode(String(k)));
  return e;
};

const I18N = {
  tab_encode: ['Import', '取り込み'], tab_library: ['Library', '一覧'], tab_viewer: ['Viewer', '閲覧'], tab_verify: ['Verify', '検証'],
  drop_csv: ['Drop CSV / TSV files or folders here', 'CSV / TSV ファイルやフォルダをここにドロップ'],
  pick_files: ['Choose files', 'ファイルを選ぶ'], pick_folder: ['Choose a folder', 'フォルダを選ぶ'],
  writes_to: ['Encoded files are written to', 'encode したファイルの書き込み先:'],
  enc_start: ['Encode all', 'まとめて encode'], enc_clear: ['Clear finished', '終わった行を消す'],
  col_file: ['File', 'ファイル'], col_size: ['Size', 'サイズ'], col_state: ['State', '状態'], col_result: ['Result', '結果'],
  st_wait: ['waiting', '待機'], st_upload: ['reading', '読み込み中'], st_encode: ['encoding', 'encode 中'], st_ok: ['done', '成功'], st_fail: ['failed', '失敗'],
  counts: ['{ok} done, {fail} failed, {wait} waiting', '成功 {ok} / 失敗 {fail} / 待機 {wait}'],
  lossy_choice: ['Allow value changes for this file only (--allow-lossy)', 'このファイルだけ値の変化を許可して encode（--allow-lossy）'],
  lossy_note: ['The file then records how many values changed and the largest error.', 'ファイルには変わった値の数と最大誤差が記録されます。'],
  col_choice: ['Choose columns and encode again', '列を選んで encode し直す'],
  retry_plain: ['Try again', 'もう一度'],
  saved_as: ['saved as', '保存先'], options_used: ['options', 'オプション'], details: ['report', '報告'],
  col_dlg_title: ['Choose the columns', '列を選ぶ'], col_value: ['Value column', '値の列'], col_time: ['Time column', '時刻の列'],
  col_allow_missing: ['Store missing values as NaN (--allow-missing; values are stored as float32)', '欠損値を NaN として保存する（--allow-missing、値は float32 で保存）'],
  auto: ['(automatic, as the CLI)', '（自動: CLI と同じ）'], no_time: ['(no time column: --no-time)', '（時刻なし: --no-time）'],
  cancel: ['Cancel', 'やめる'], retry: ['Encode again', 'encode し直す'],
  search_name: ['Search by name', '名前で検索'], sort_by: ['Sort', '並べ替え'], sort_name: ['Name', '名前'],
  sort_anom: ['Anomalies (most first)', '異常件数（多い順）'], sort_mtime: ['File date (newest first)', 'ファイルの日付（新しい順）'],
  sort_start: ['Data start (newest first)', 'データの開始時刻（新しい順）'], refresh: ['Refresh', '更新'],
  col_name: ['Name', '名前'], col_points: ['Points', '点数'], col_period: ['Period', '期間'], col_anom: ['Anomalies', '異常'],
  col_missing: ['Missing', '欠損'], col_health: ['Health', '状態'], col_format: ['Format', '形式'], col_mtime: ['File date', 'ファイルの日付'],
  b_corrupt: ['corrupt blocks: {n}', '破損ブロック {n}'], b_truncated: ['truncated', '途中で切れている'], b_ok: ['readable', '読める'],
  b_missing: ['{n} missing', '欠損 {n}'], none: ['none', 'なし'], loading: ['loading…', '読み込み中…'], empty_lib: ['No splog files in the work folder yet.', '作業フォルダにはまだ splog ファイルがありません。'],
  vw_all: ['Whole file', '全体'], vw_out: ['Zoom out', '縮小'], dl_all: ['Save all as CSV', '全体を CSV で保存'], dl_range: ['Save shown range as CSV', '表示中の範囲を CSV で保存'],
  vw_help: ['Drag on the chart to zoom into a range; the wheel zooms; drag the strip below to move. Click a marker or an event to link them.',
            'グラフ上をドラッグで範囲を拡大、ホイールで拡大縮小、下の帯をドラッグで移動。マーカーやイベントをクリックすると相互に対応します。'],
  top_events: ['Top events (summary)', '主なイベント（summary）'], ev_start: ['Start', '開始'], ev_dur: ['Length', '長さ'], ev_peak: ['Peak', 'ピーク'], ev_diff: ['vs block mean', 'ブロック平均との差'],
  channels: ['Detection channels (optional)', '検出チャネル（任意）'],
  channels_help: ['Not run by default, as in the CLI. Results are drawn as intervals on the chart.', 'CLI と同じく既定では実行しません。結果は区間としてグラフに重ねます。'],
  ch_run: ['Run', '実行'], ch_none: ['no intervals', '区間なし'], ch_pick_baseline: ['(choose a normal-operation file)', '（正常時のファイルを選ぶ）'],
  iv_channel: ['Channel', 'チャネル'], iv_range: ['Range', '範囲'], iv_what: ['What', '内容'],
  lg_data: ['values', '値'], lg_env: ['block min–max (mean line)', 'ブロックの最小〜最大（線は平均）'], lg_anom: ['anomaly', '異常点'], lg_missing: ['missing', '欠損'],
  lg_corrupt: ['unreadable block', '読めないブロック'], lg_baseline: ['--baseline', '--baseline'], lg_plateaus: ['--plateaus', '--plateaus'], lg_drift: ['--drift', '--drift'],
  m_points: ['points', '点数'], m_type: ['stored', '保存型'], m_period: ['period', '間隔'], m_time: ['time', '時刻'], m_status: ['status', '状態'], m_anom: ['anomalies', '異常'],
  m_missing: ['missing', '欠損'], m_lossy: ['lossy', '非可逆'], m_lossless: ['lossless', '可逆'],
  range_fmt: ['{a} – {b} ({n} points)', '{a} 〜 {b}（{n} 点）'], blocks_mode: ['block summary', 'ブロック集計'], points_mode: ['points', '実際の点'],
  verify_title: ['Verify', '検証'], drop_splog: ['Drop splog files (.splg) or a folder here to verify them', '検証する splog ファイル（.splg）やフォルダをここにドロップ'],
  pick_folder_batch: ['Choose a folder (batch, with series numbers)', 'フォルダを選ぶ（一括・連番の欠番も）'],
  v_run_work: ['Verify this file', 'このファイルを検証'], v_run_dir: ['Verify the whole work folder', '作業フォルダをまとめて検証'],
  v_expect: ['Expected SHA-256 (--expect, for single files)', '期待する SHA-256（--expect、1 ファイルの検証）'],
  v_key: ['Public key for the signature (--verify-key, optional)', '署名を確かめる公開鍵（--verify-key、任意）'],
  v_chain: ['hash chain', 'ハッシュ連鎖'], v_first_bad: ['first broken block', '最初に壊れたブロック'], v_sealer: ['sealer', '封印者'],
  v_fp: ['fingerprint', '指紋'], v_fp_ok: ['fingerprint matches the key', '指紋と鍵の一致'], v_sig: ['signature', '署名'], v_seal: ['seal', '封印'],
  v_order: ['order witness', '順序の証人'], v_series: ['series', '系列番号'], v_expect_r: ['--expect', '--expect'], v_conf: ['conformance', '規格適合'],
  v_problems: ['Failed checks', '失敗した検査'], v_unverified: ['Not checked', '確かめられなかったこと'], v_raw: ['verify JSON', 'verify の JSON'],
  v_status: ['data', 'データ'], v_sha: ['file SHA-256', 'ファイルの SHA-256'], v_exit: ['exit code', '終了コード'], v_files: ['files', 'ファイル'],
  v_missing_nums: ['missing numbers', '欠番'], v_dups: ['duplicates', '重複'],
  v_note_ok: ['"ok" means the file is consistent in itself. That it was not replaced can only be said when it matches a value kept elsewhere (--expect or an anchor record).',
              '「ok」はファイルが自己整合していることを示します。差し替えられていないことは、別の場所に保管した値（--expect やアンカー記録）と一致したときだけ言えます。'],
  v_note_dir_tail: ['', ''],
  v_error: ['could not run verify', 'verify を実行できませんでした'], v_dir_title: ['Folder', 'フォルダ'],
  settings: ['Settings', '設定'], s_key: ['Default sealer key', '既定のシーラー鍵'], s_fp: ['fingerprint', '指紋'], s_path: ['public key file', '公開鍵ファイル'],
  s_nokey: ['None yet. It is created on the first encode, as in the CLI.', 'まだありません。CLI と同じく最初の encode で作られます。'],
  s_cli: ['Making or replacing keys is done with the CLI (splog keygen, encode --key).', '鍵の作成・差し替えは CLI（splog keygen、encode --key）で行います。'],
  s_created: ['The default key was created by an encode in this session.', 'この作業中の encode で既定鍵が作られました。'],
  s_workdir: ['work folder', '作業フォルダ'], s_version: ['version', '版'],
  no_file: ['Open a file from the library.', '一覧からファイルを開いてください。'], err: ['error', 'エラー'],
};
const T = (k, vars) => {
  const p = I18N[k];
  let s = p ? p[LANG === 'ja' ? 1 : 0] : k;
  if (vars) for (const [a, b] of Object.entries(vars)) s = s.replaceAll('{' + a + '}', b);
  return s;
};
function applyI18n() {
  document.documentElement.lang = LANG;
  for (const e of document.querySelectorAll('[data-i18n]')) e.textContent = T(e.dataset.i18n);
  for (const e of document.querySelectorAll('[data-i18n-ph]')) e.placeholder = T(e.dataset.i18nPh);
}

async function api(path, opts = {}) {
  const r = await fetch(path, { ...opts, headers: { ...(opts.headers || {}), 'X-Splog-Token': TOKEN } });
  const ct = r.headers.get('content-type') || '';
  const body = ct.includes('json') ? await r.json() : await r.text();
  if (!r.ok) throw new Error((body && body.error) || ('HTTP ' + r.status));
  return body;
}
const q = (o) => Object.entries(o).filter(([, v]) => v !== undefined && v !== null && v !== '' && v !== false)
  .map(([k, v]) => encodeURIComponent(k) + '=' + encodeURIComponent(v === true ? '1' : v)).join('&');

const fmtInt = (n) => (n === null || n === undefined) ? '' : Number(n).toLocaleString(LANG === 'ja' ? 'ja-JP' : 'en-US');
const fmtBytes = (n) => n < 1024 ? n + ' B' : n < 1048576 ? (n / 1024).toFixed(1) + ' KB' : n < 1073741824 ? (n / 1048576).toFixed(1) + ' MB' : (n / 1073741824).toFixed(2) + ' GB';
const val = (v) => (v && typeof v === 'object') ? (typeof v.value === 'number' ? v.value : NaN) : (typeof v === 'number' ? v : NaN);
const valText = (v) => (v && typeof v === 'object') ? String(v.value) : String(v);
const fmtDate = (sec) => new Date(sec * 1000).toLocaleString(LANG === 'ja' ? 'ja-JP' : 'en-US');
function pool(items, n, fn) {
  let i = 0;
  const next = async () => { while (i < items.length) { const k = i++; try { await fn(items[k], k); } catch (e) { console.error(e); } } };
  return Promise.all(Array.from({ length: Math.min(n, items.length) }, next));
}

// ------------------------------------------------------------------ tabs
let STATE = {};
function showTab(name) {
  for (const b of document.querySelectorAll('#tabs button')) b.classList.toggle('active', b.dataset.tab === name);
  for (const s of document.querySelectorAll('.tab')) s.classList.toggle('active', s.id === 'tab-' + name);
  if (name === 'library') loadLibrary();
  if (name === 'settings') loadSettings();
  if (name === 'verify') fillWorkSelect($('v-work'));
  if (name === 'viewer') { fillWorkSelect($('vw-file'), VW.file); requestAnimationFrame(draw); }
}
for (const b of document.querySelectorAll('#tabs button')) b.addEventListener('click', () => showTab(b.dataset.tab));

// Files from a drop: folders are walked (all levels, or only the top level when depth1 is set)
async function filesFromDrop(dt, depth1) {
  const out = [];   // {file, rel, dir}
  const items = dt.items ? Array.from(dt.items).map((it) => it.webkitGetAsEntry && it.webkitGetAsEntry()).filter(Boolean) : [];
  if (!items.length) { for (const f of dt.files) out.push({ file: f, rel: f.name, dir: null }); return out; }
  const readAll = (reader) => new Promise((res, rej) => {
    const acc = [];
    const step = () => reader.readEntries((ents) => { if (!ents.length) res(acc); else { acc.push(...ents); step(); } }, rej);
    step();
  });
  const fileOf = (ent) => new Promise((res, rej) => ent.file(res, rej));
  async function walk(ent, prefix, top, depth) {
    if (ent.isFile) out.push({ file: await fileOf(ent), rel: prefix + ent.name, dir: top });
    else if (ent.isDirectory && (!depth1 || depth === 0)) {
      for (const c of await readAll(ent.createReader())) await walk(c, prefix + ent.name + '/', top || ent.name, depth + 1);
    }
  }
  for (const ent of items) await walk(ent, '', null, 0);
  return out;
}
function setupDrop(zone, onFiles, depth1) {
  const over = (e) => { e.preventDefault(); zone.classList.add('over'); };
  zone.addEventListener('dragenter', over);
  zone.addEventListener('dragover', over);
  zone.addEventListener('dragleave', () => zone.classList.remove('over'));
  zone.addEventListener('drop', async (e) => { e.preventDefault(); zone.classList.remove('over'); onFiles(await filesFromDrop(e.dataTransfer, depth1)); });
}
// keep a stray drop outside the zones from navigating away
window.addEventListener('dragover', (e) => e.preventDefault());
window.addEventListener('drop', (e) => e.preventDefault());

async function upload(file, name) {
  const r = await api('/api/upload?' + q({ name: name || file.name }), { method: 'POST', body: file, headers: { 'Content-Type': 'application/octet-stream' } });
  return r.id;
}

// ------------------------------------------------------------------ G1: encode queue
const QUEUE = [];
let qseq = 0, running = 0, keyCreated = false;
const CSV_EXT = /\.(csv|tsv|txt)$/i;

function addFiles(list) {
  for (const { file, rel } of list) {
    if (!CSV_EXT.test(file.name)) continue;
    QUEUE.push({ k: ++qseq, file, rel: rel || file.name, state: 'wait', opts: {}, up: null, res: null });
  }
  renderQueue();
}
setupDrop($('dropzone'), addFiles, false);
$('pick-files').addEventListener('change', (e) => { addFiles(Array.from(e.target.files).map((f) => ({ file: f, rel: f.name }))); e.target.value = ''; });
$('pick-folder').addEventListener('change', (e) => { addFiles(Array.from(e.target.files).map((f) => ({ file: f, rel: f.webkitRelativePath || f.name }))); e.target.value = ''; });
$('enc-start').addEventListener('click', startQueue);
$('enc-clear').addEventListener('click', () => {
  for (let i = QUEUE.length - 1; i >= 0; --i) if (QUEUE[i].state === 'ok') QUEUE.splice(i, 1);
  renderQueue();
});

async function startQueue() {
  const workers = 2;
  while (running < workers && QUEUE.some((it) => it.state === 'wait')) { running++; worker(); }
}
async function worker() {
  try {
    for (;;) {
      const it = QUEUE.find((x) => x.state === 'wait');
      if (!it) break;
      await encodeOne(it);
    }
  } finally {
    running--;
    if (running === 0) { renderQueue(); loadLibrary(true); }
  }
}
async function encodeOne(it) {
  try {
    if (!it.up) { it.state = 'upload'; renderQueue(); it.up = await upload(it.file, it.rel); }
    it.state = 'encode'; renderQueue();
    const r = await api('/api/encode?' + q({ id: it.up, ...it.opts }), { method: 'POST' });
    it.res = r;
    it.state = r.exit === 0 && r.output ? 'ok' : 'fail';
    if (it.state === 'ok') { api('/api/discard?' + q({ id: it.up }), { method: 'POST' }).catch(() => {}); it.up = null; }
  } catch (e) {
    it.res = { exit: -1, stderr: String(e.message || e) };
    it.state = 'fail';
  }
  renderQueue();
}

function renderQueue() {
  const tb = $('queue').querySelector('tbody');
  tb.textContent = '';
  const c = { ok: 0, fail: 0, wait: 0 };
  for (const it of QUEUE) {
    if (it.state === 'ok') c.ok++; else if (it.state === 'fail') c.fail++; else c.wait++;
    const stCls = { ok: 'state-ok', fail: 'state-bad', wait: 'state-wait' }[it.state] || 'state-act';
    const result = el('td');
    const r = it.res;
    if (it.state === 'ok') {
      const report = (r.stdout || '').trim().split('\n').filter(Boolean), notes = (r.stderr || '').trim().split('\n').filter(Boolean);
      result.append(el('div', null, el('span', { class: 'muted', text: T('saved_as') + ': ' }), el('code', { text: r.output })));
      if (r.options && r.options.trim() !== '--format csv') result.append(el('div', { class: 'muted small', text: T('options_used') + ':' + r.options.replace(' --format csv', '') }));
      if (report.length) result.append(el('details', null, el('summary', { text: report[0] }), el('pre', { class: 'reason', text: report.join('\n') })));
      if (notes.length) result.append(el('pre', { class: 'reason', text: notes.join('\n') }));
      if (r.default_key_created) keyCreated = true;
      result.append(el('div', { class: 'choice' }, el('button', { class: 'btn small', text: T('col_choice'), onclick: () => chooseColumns(it, true) })));
    } else if (it.state === 'fail') {
      result.append(el('pre', { class: 'reason', text: (r && r.stderr ? r.stderr.trim() : '') || T('err') }));
      const ch = el('div', { class: 'choice' });
      if (r && r.exit === 3) {
        // the lossy refusal: offered per file, only on an explicit click; never done silently
        ch.append(el('button', { class: 'btn small', text: T('lossy_choice'), onclick: () => { it.opts.allow_lossy = true; it.state = 'wait'; it.res = null; renderQueue(); startQueue(); } }),
                  el('span', { class: 'muted small', text: T('lossy_note') }));
      } else if (r && r.exit === 2) {
        ch.append(el('button', { class: 'btn small', text: T('col_choice'), onclick: () => chooseColumns(it, false) }));
      } else {
        ch.append(el('button', { class: 'btn small', text: T('retry_plain'), onclick: () => { it.state = 'wait'; renderQueue(); startQueue(); } }));
      }
      result.append(ch);
    }
    tb.append(el('tr', { 'data-k': it.k }, el('td', null, el('code', { text: it.rel })), el('td', { class: 'num', text: fmtBytes(it.file.size) }),
      el('td', { class: stCls, text: T('st_' + it.state) }), result));
  }
  $('enc-counts').textContent = QUEUE.length ? T('counts', { ok: c.ok, fail: c.fail, wait: c.wait }) : '';
}

// Column chooser: lists the header of the file; the choice becomes --column / --time-column / --no-time
function splitLine(line, d) {
  const out = []; let cur = '', inq = false;
  for (let i = 0; i < line.length; ++i) {
    const ch = line[i];
    if (inq) { if (ch === '"') { if (line[i + 1] === '"') { cur += '"'; ++i; } else inq = false; } else cur += ch; }
    else if (ch === '"') inq = true;
    else if (ch === d) { out.push(cur); cur = ''; }
    else cur += ch;
  }
  out.push(cur);
  return out.map((s) => s.trim());
}
async function chooseColumns(it, fromSuccess) {
  if (!it.up) it.up = await upload(it.file, it.rel);   // successful rows dropped their upload
  const head = (await api('/api/head?' + q({ id: it.up }))).text.replace(/^﻿/, '');
  const lines = head.split(/\r?\n/).filter((l) => l.trim() && !l.startsWith('#'));
  const first = lines[0] || '';
  const d = first.includes('\t') ? '\t' : (first.split(';').length > first.split(',').length ? ';' : ',');
  const fields = splitLine(first, d);
  const numeric = (s) => s !== '' && !isNaN(Number(s));
  const isHeader = fields.some((f) => f !== '' && !numeric(f));
  const vsel = $('coldlg-value'), tsel = $('coldlg-time');
  vsel.textContent = ''; tsel.textContent = '';
  vsel.append(el('option', { value: '', text: T('auto') }));
  tsel.append(el('option', { value: '', text: T('auto') }), el('option', { value: '__none', text: T('no_time') }));
  fields.forEach((f, i) => {
    const label = (i + 1) + (isHeader ? ': ' + f : '');
    vsel.append(el('option', { value: String(i + 1), text: label }));
    tsel.append(el('option', { value: String(i + 1), text: label }));
  });
  vsel.value = it.opts.column || '';
  tsel.value = it.opts.no_time ? '__none' : (it.opts.time_column || '');
  $('coldlg-missing').checked = !!it.opts.allow_missing;
  $('coldlg-file').textContent = it.rel;
  $('coldlg-reason').textContent = it.res && it.res.stderr ? it.res.stderr.trim() : '';
  $('coldlg-reason').hidden = !$('coldlg-reason').textContent;
  $('coldlg-head').textContent = lines.slice(0, 12).join('\n');
  const dlg = $('coldlg');
  dlg.returnValue = '';
  dlg.showModal();
  dlg.onclose = () => {
    if (dlg.returnValue !== 'ok') return;
    const o = { ...it.opts };
    delete o.column; delete o.time_column; delete o.no_time; delete o.allow_missing;
    if (vsel.value) o.column = vsel.value;
    if (tsel.value === '__none') o.no_time = true; else if (tsel.value) o.time_column = tsel.value;
    if ($('coldlg-missing').checked) o.allow_missing = true;
    if (fromSuccess) {   // a new row: the first result stays as it is
      QUEUE.push({ k: ++qseq, file: it.file, rel: it.rel, state: 'wait', opts: o, up: it.up, res: null });
      it.up = null;
    } else { it.opts = o; it.state = 'wait'; it.res = null; }
    renderQueue();
    startQueue();
  };
}

// ------------------------------------------------------------------ G2: library
let LIB = [];          // {name, bytes, mtime, sum, info}
const SUMCACHE = new Map();   // name|bytes|mtime -> summary result
let libLoading = false;
async function loadLibrary(quiet) {
  if (libLoading) return;
  libLoading = true;
  try {
    const r = await api('/api/library');
    LIB = r.files.map((f) => ({ ...f, sum: SUMCACHE.get(f.name + '|' + f.bytes + '|' + f.mtime) || null }));
    renderLibrary();
    await pool(LIB.filter((f) => !f.sum), 2, async (f) => {
      const s = await api('/api/summary?' + q({ f: f.name }));
      f.sum = s; f.exit = s.exit;
      SUMCACHE.set(f.name + '|' + f.bytes + '|' + f.mtime, s);
      renderLibrary();
    });
  } catch (e) { if (!quiet) console.error(e); }
  finally { libLoading = false; }
}
$('lib-refresh').addEventListener('click', () => loadLibrary());
$('lib-search').addEventListener('input', renderLibrary);
$('lib-sort').addEventListener('change', renderLibrary);

function libFields(f) {   // the badge values, straight from the summary JSON
  const s = f.sum && f.sum.result;
  if (!s) return null;
  const ta = s.series && s.series.time_axis;
  return {
    points: s.expected_samples ?? s.valid_samples, valid: s.valid_samples,
    start: ta ? ta.start : null, end: ta ? ta.end : null, dur: ta ? ta.total_duration_s : null,
    anom: s.detected_anomalies ? s.detected_anomalies.count : null,
    missing: s.missing ? s.missing.count : 0,
    corrupt: (s.corrupt_blocks || []).length, status: s.status, version: s.format_version,
  };
}
function periodText(x) {
  if (!x || !x.start) return '—';
  return x.start.replace('T', ' ') + ' – ' + (x.end || '').replace('T', ' ');
}
function renderLibrary() {
  const tb = $('library').querySelector('tbody');
  tb.textContent = '';
  const needle = $('lib-search').value.trim().toLowerCase();
  const rows = LIB.filter((f) => !needle || f.name.toLowerCase().includes(needle)).map((f) => ({ f, x: libFields(f) }));
  const key = $('lib-sort').value;
  rows.sort((a, b) => {
    if (key === 'anom') return ((b.x && b.x.anom) ?? -1) - ((a.x && a.x.anom) ?? -1) || a.f.name.localeCompare(b.f.name);
    if (key === 'mtime') return b.f.mtime - a.f.mtime;
    if (key === 'start') return ((b.x && b.x.start) || '').localeCompare((a.x && a.x.start) || '') || a.f.name.localeCompare(b.f.name);
    return a.f.name.localeCompare(b.f.name);
  });
  if (!rows.length) { tb.append(el('tr', null, el('td', { colspan: 9, class: 'muted', text: LIB.length ? '—' : T('empty_lib') }))); return; }
  for (const { f, x } of rows) {
    const health = el('td');
    if (!x) health.append(el('span', { class: 'muted', text: f.sum ? T('err') : T('loading') }));
    else {
      if (x.corrupt) health.append(el('span', { class: 'badge bad', text: T('b_corrupt', { n: x.corrupt }) }));
      if (x.status === 'truncated') health.append(el('span', { class: 'badge bad', text: T('b_truncated') }));
      if (!x.corrupt && x.status === 'ok') health.append(el('span', { class: 'badge ok', text: T('b_ok') }));
    }
    const miss = el('td');
    if (x) miss.append(x.missing ? el('span', { class: 'badge warn', text: T('b_missing', { n: fmtInt(x.missing) }) }) : el('span', { class: 'muted', text: T('none') }));
    tb.append(el('tr', { class: 'click', onclick: () => openViewer(f.name) },
      el('td', null, el('code', { text: f.name })),
      el('td', { class: 'num', text: x ? fmtInt(x.points) : '' }),
      el('td', { class: 'small', text: x ? periodText(x) : '' }),
      el('td', { class: 'num' }, x && x.anom !== null ? el('span', { class: 'badge ' + (x.anom ? 'warn' : 'info'), text: fmtInt(x.anom) }) : ''),
      miss, health,
      el('td', { text: x && x.version ? 'v' + x.version : '' }),
      el('td', { class: 'num', text: fmtBytes(f.bytes) }),
      el('td', { class: 'small', text: fmtDate(f.mtime) })));
  }
}
async function fillWorkSelect(sel, current) {
  try {
    const r = await api('/api/library');
    const keep = current || sel.value;
    sel.textContent = '';
    for (const f of r.files) sel.append(el('option', { value: f.name, text: f.name }));
    if (keep && r.files.some((f) => f.name === keep)) sel.value = keep;
    return r.files;
  } catch (e) { return []; }
}

// ------------------------------------------------------------------ G3: viewer
const ZOOM_MAX = 200000;   // up to this many points in view, the real points (zoom); above, block summaries
const VW = { file: null, sum: null, blocks: [], n: 0, v0: 0, v1: 0, rows: null, cols: null, chan: {}, sel: -1, drag: null, hist: [], loadTimer: 0, loadingKey: '' };
const COLORS = { baseline: '#1e88e5', plateaus: '#8e24aa', drift: '#ef6c00' };

async function openViewer(name) {
  showTab('viewer');
  await loadFile(name);
}
$('vw-file').addEventListener('change', (e) => loadFile(e.target.value));
async function loadFile(name) {
  if (!name) return;
  VW.file = name; VW.sum = null; VW.blocks = []; VW.rows = null; VW.chan = {}; VW.sel = -1; VW.hist = [];
  fillWorkSelect($('vw-file'), name);
  fillWorkSelect($('ch-baseline-file')).then(() => { $('ch-baseline-file').prepend(el('option', { value: '', text: T('ch_pick_baseline') })); $('ch-baseline-file').value = ''; });
  $('intervals').querySelector('tbody').textContent = '';
  $('ch-state').textContent = '';
  for (const id of ['ch-baseline', 'ch-plateaus', 'ch-drift']) $(id).checked = false;
  $('vw-meta').textContent = T('loading');
  draw();
  const [s, b] = await Promise.all([api('/api/summary?' + q({ f: name, top_events: 50 })), api('/api/summary?' + q({ f: name, all_blocks: 1 }))]);
  if (VW.file !== name) return;
  VW.sum = s.result;
  VW.blocks = (b.result && b.result.blocks) || [];
  if (!VW.sum) { $('vw-meta').textContent = (s.stderr || T('err')).trim(); return; }
  VW.n = VW.sum.expected_samples || VW.sum.valid_samples || 0;
  VW.v0 = 0; VW.v1 = Math.max(1, VW.n);
  renderMeta(); renderEvents(); renderLegend();
  rangeChanged();
}
function renderMeta() {
  const s = VW.sum, m = $('vw-meta'), se = s.series || {};
  m.textContent = '';
  const add = (k, v) => m.append(el('span', null, T(k) + ' ', el('b', { text: v })));
  if (s.expected_samples !== undefined) add('m_points', fmtInt(s.expected_samples));
  if (se.stored_as) add('m_type', se.stored_as + (se.lossless === false ? ' (' + T('m_lossy') + ')' : ''));
  const ta = se.time_axis;
  if (ta) { add('m_time', ta.start + ' – ' + ta.end); add('m_period', ta.period || (ta.period_s + ' s')); }
  add('m_anom', fmtInt(s.detected_anomalies ? s.detected_anomalies.count : 0));
  add('m_missing', fmtInt(s.missing ? s.missing.count : 0));
  add('m_status', s.status + ((s.corrupt_blocks || []).length ? ' (' + T('b_corrupt', { n: s.corrupt_blocks.length }) + ')' : ''));
  if (se.name) add('col_name', se.name + (se.unit ? ' [' + se.unit + ']' : ''));
}
function renderLegend() {
  const lg = $('legend');
  lg.textContent = '';
  const item = (color, k, alpha) => { const i = el('i'); i.style.background = color; if (alpha) i.style.opacity = alpha; lg.append(el('span', null, i, T(k))); };
  item(getCss('--accent'), 'lg_data');
  item(getCss('--accent'), 'lg_env', 0.35);
  item(getCss('--anom'), 'lg_anom');
  item(getCss('--miss'), 'lg_missing');
  item(getCss('--corrupt'), 'lg_corrupt');
  for (const c of Object.keys(VW.chan)) item(COLORS[c], 'lg_' + c);
}
function events() { return (VW.sum && VW.sum.detected_anomalies && VW.sum.detected_anomalies.top_events) || []; }
function timeOf(i) {   // the CLI's rule: time of index i = start + i * period_s
  const ta = VW.sum && VW.sum.series && VW.sum.series.time_axis;
  if (!ta || !ta.start || !ta.period_s) return null;
  const t0 = Date.parse(ta.start);
  if (isNaN(t0)) return null;
  return new Date(t0 + i * ta.period_s * 1000).toISOString().replace('.000Z', 'Z');
}
function posText(i) { const t = timeOf(i); return fmtInt(i) + (t ? ' (' + t + ')' : ''); }
function renderEvents() {
  const tb = $('events').querySelector('tbody');
  tb.textContent = '';
  events().forEach((ev, k) => {
    tb.append(el('tr', { class: 'click' + (k === VW.sel ? ' sel' : ''), 'data-k': k, onclick: () => selectEvent(k, true) },
      el('td', { text: k + 1 }), el('td', { text: posText(ev.start) }), el('td', { class: 'num', text: fmtInt(ev.duration) + (ev.duration_s !== undefined ? ' (' + ev.duration_s + ' s)' : '') }),
      el('td', { text: fmtInt(ev.peak_index) + ': ' + valText(ev.peak) }), el('td', { class: 'num', text: String(ev.diff_from_block_mean ?? '') })));
  });
}
function selectEvent(k, center) {
  VW.sel = k;
  for (const tr of $('events').querySelectorAll('tbody tr')) tr.classList.toggle('sel', Number(tr.dataset.k) === k);
  const tr = $('events').querySelector('tbody tr[data-k="' + k + '"]');
  if (tr && !center) tr.scrollIntoView({ block: 'nearest' });
  if (center) {
    const ev = events()[k];
    const w = Math.max(400, ev.duration * 40);
    setRange(ev.peak_index - w / 2, ev.peak_index + w / 2, true);
  } else draw();
}

function setRange(a, b, push) {
  if (push) VW.hist.push([VW.v0, VW.v1]);
  const n = Math.max(1, VW.n);
  let span = Math.max(Math.min(20, n), Math.min(n, b - a));
  a = Math.max(0, Math.min(n - span, a));
  VW.v0 = Math.floor(a); VW.v1 = Math.ceil(a + span);
  rangeChanged();
}
function rangeChanged() {
  const span = VW.v1 - VW.v0;
  $('vw-range').textContent = VW.sum ? T('range_fmt', { a: posText(VW.v0), b: posText(VW.v1), n: fmtInt(span) }) + ' · ' + (span <= ZOOM_MAX ? T('points_mode') : T('blocks_mode')) : '';
  draw();
  clearTimeout(VW.loadTimer);
  if (span <= ZOOM_MAX) VW.loadTimer = setTimeout(loadRows, 120);
}
async function loadRows() {
  const span = VW.v1 - VW.v0;
  if (span > ZOOM_MAX || !VW.file) return;
  if (VW.rows && VW.rows.start <= VW.v0 && VW.rows.end >= VW.v1) return;
  // fetch a margin around the view so small moves need no new request
  const margin = Math.min(span, Math.max(0, Math.floor((ZOOM_MAX * 2 - span) / 2)));
  const start = Math.max(0, VW.v0 - margin), end = Math.min(VW.n, VW.v1 + margin);
  const key = VW.file + ':' + start + ':' + end;
  if (VW.loadingKey === key) return;
  VW.loadingKey = key;
  const file = VW.file;
  try {
    const r = await api('/api/zoom?' + q({ f: file, start, count: end - start }));
    if (VW.file !== file || !r.result) return;
    const cols = r.result.columns;
    const ci = { i: cols.indexOf('index'), v: cols.indexOf('value'), a: cols.indexOf('is_anomaly') };
    const rows = r.result.rows;
    const idx = new Float64Array(rows.length), v = new Float64Array(rows.length), an = new Uint8Array(rows.length);
    rows.forEach((row, k) => { idx[k] = row[ci.i]; v[k] = typeof row[ci.v] === 'number' ? row[ci.v] : NaN; an[k] = row[ci.a] ? 1 : 0; });
    VW.rows = { start, end, idx, v, an, startTime: r.result.start_time, period: r.result.period_s, rowTimes: r.result.row_times };
    draw();
  } finally { if (VW.loadingKey === key) VW.loadingKey = ''; }
}

function getCss(name) { return getComputedStyle(document.documentElement).getPropertyValue(name).trim(); }
const PAD = { l: 64, r: 12, t: 30, b: 24 };
function niceTicks(lo, hi, n) {
  const span = hi - lo;
  if (!(span > 0)) return [lo];
  const step0 = span / n, mag = Math.pow(10, Math.floor(Math.log10(step0)));
  const step = [1, 2, 5, 10].map((m) => m * mag).find((s) => s >= step0) || 10 * mag;
  const out = [];
  for (let x = Math.ceil(lo / step) * step; x <= hi + 1e-9 * span; x += step) out.push(+x.toPrecision(12));
  return out;
}
function fitCanvas(c) {
  const dpr = window.devicePixelRatio || 1, w = c.clientWidth, h = c.clientHeight;
  if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) { c.width = Math.round(w * dpr); c.height = Math.round(h * dpr); }
  const g = c.getContext('2d');
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  return { g, w, h };
}
function rowsInView() {
  const R = VW.rows;
  if (!R || VW.v1 - VW.v0 > ZOOM_MAX || R.start > VW.v0 || R.end < VW.v1) return null;
  // binary search the first index >= v0
  let lo = 0, hi = R.idx.length;
  while (lo < hi) { const m = (lo + hi) >> 1; if (R.idx[m] < VW.v0) lo = m + 1; else hi = m; }
  let e = lo;
  while (e < R.idx.length && R.idx[e] < VW.v1) e++;
  return { R, a: lo, b: e };
}
function blocksInView() { return VW.blocks.filter((b) => b.end > VW.v0 && b.start < VW.v1); }

function draw() {
  const c = $('plot');
  if (!c.clientWidth) return;
  const { g, w, h } = fitCanvas(c);
  g.clearRect(0, 0, w, h);
  const fg = getCss('--fg'), muted = getCss('--muted'), line = getCss('--line'), accent = getCss('--accent'), anom = getCss('--anom');
  g.font = '11px system-ui, sans-serif';
  if (!VW.sum) { g.fillStyle = muted; g.fillText(VW.file ? T('loading') : T('no_file'), PAD.l, h / 2); drawOverview(); return; }
  const W = w - PAD.l - PAD.r, H = h - PAD.t - PAD.b;
  const v0 = VW.v0, v1 = VW.v1;
  const X = (i) => PAD.l + (i - v0) / (v1 - v0) * W;
  const view = rowsInView();
  // y range from what is drawn
  let ymin = Infinity, ymax = -Infinity;
  if (view) for (let k = view.a; k < view.b; ++k) { const y = view.R.v[k]; if (y === y) { if (y < ymin) ymin = y; if (y > ymax) ymax = y; } }
  else for (const b of blocksInView()) { const lo = val(b.min), hi = val(b.max); if (lo === lo) ymin = Math.min(ymin, lo); if (hi === hi) ymax = Math.max(ymax, hi); }
  for (const ev of events()) if (ev.peak_index >= v0 && ev.peak_index < v1) { const y = val(ev.peak); if (y === y) { ymin = Math.min(ymin, y); ymax = Math.max(ymax, y); } }
  if (!(ymin <= ymax)) { ymin = 0; ymax = 1; }
  if (ymin === ymax) { ymin -= 1; ymax += 1; }
  const yp = (ymax - ymin) * 0.06; ymin -= yp; ymax += yp;
  const Y = (y) => PAD.t + (1 - (y - ymin) / (ymax - ymin)) * H;
  VW.geom = { X, Y, W, H, ymin, ymax };

  // bands: missing runs, unreadable blocks, channel intervals
  const band = (a, b, color, top, height) => { const x0 = Math.max(PAD.l, X(a)), x1 = Math.min(PAD.l + W, X(b)); if (x1 > x0 - 1) { g.fillStyle = color; g.fillRect(x0, top, Math.max(1, x1 - x0), height); } };
  for (const r of (VW.sum.missing && VW.sum.missing.missing_runs) || []) band(r.start, r.end, getCss('--miss'), PAD.t, H);
  for (const cb of VW.sum.corrupt_blocks || []) band(cb.start || 0, cb.end === null || cb.end === undefined ? VW.n : cb.end, getCss('--corrupt'), PAD.t, H);
  let lane = 0;
  for (const [name, ivs] of Object.entries(VW.chan)) {
    for (const iv of ivs) {
      band(iv.start, iv.end, COLORS[name] + '22', PAD.t, H);
      band(iv.start, iv.end, COLORS[name], 4 + lane * 8, 6);
    }
    lane++;
  }
  // axes
  g.strokeStyle = line; g.fillStyle = muted; g.lineWidth = 1;
  g.beginPath(); g.moveTo(PAD.l, PAD.t); g.lineTo(PAD.l, PAD.t + H); g.lineTo(PAD.l + W, PAD.t + H); g.stroke();
  g.textAlign = 'right'; g.textBaseline = 'middle';
  for (const t of niceTicks(ymin, ymax, 5)) {
    const y = Y(t);
    g.strokeStyle = line; g.globalAlpha = 0.5; g.beginPath(); g.moveTo(PAD.l, y); g.lineTo(PAD.l + W, y); g.stroke(); g.globalAlpha = 1;
    g.fillText(String(t), PAD.l - 4, y);
  }
  g.textAlign = 'center'; g.textBaseline = 'top';
  for (const t of niceTicks(v0, v1, Math.max(2, Math.floor(W / 110)))) { if (t < v0 || t > v1) continue; g.fillText(fmtInt(t), X(t), PAD.t + H + 4); }

  g.save();
  g.beginPath(); g.rect(PAD.l, PAD.t, W, H); g.clip();
  if (view) {
    const { R, a, b } = view;
    g.strokeStyle = accent; g.lineWidth = 1.2;
    const npts = b - a;
    if (npts <= W * 2) {   // lines through the points, broken at missing values
      g.beginPath();
      let pen = false;
      for (let k = a; k < b; ++k) {
        const y = R.v[k];
        if (y !== y || (k > a && R.idx[k] !== R.idx[k - 1] + 1)) { pen = false; if (y !== y) continue; }
        const x = X(R.idx[k] + 0.5), yy = Y(y);
        if (pen) g.lineTo(x, yy); else { g.moveTo(x, yy); pen = true; }
      }
      g.stroke();
      if (npts <= W / 4) { g.fillStyle = accent; for (let k = a; k < b; ++k) if (R.v[k] === R.v[k]) { g.beginPath(); g.arc(X(R.idx[k] + 0.5), Y(R.v[k]), 1.8, 0, 7); g.fill(); } }
    } else {   // min-max per pixel column
      const cols = Math.ceil(W);
      const lo = new Float64Array(cols).fill(Infinity), hi = new Float64Array(cols).fill(-Infinity);
      for (let k = a; k < b; ++k) { const y = R.v[k]; if (y !== y) continue; const cx = Math.min(cols - 1, Math.floor(X(R.idx[k]) - PAD.l)); if (y < lo[cx]) lo[cx] = y; if (y > hi[cx]) hi[cx] = y; }
      g.beginPath();
      for (let cx = 0; cx < cols; ++cx) if (lo[cx] <= hi[cx]) { g.moveTo(PAD.l + cx + 0.5, Y(hi[cx]) - 0.5); g.lineTo(PAD.l + cx + 0.5, Y(lo[cx]) + 0.5); }
      g.stroke();
    }
    g.fillStyle = anom;
    for (let k = a; k < b; ++k) if (R.an[k]) { g.beginPath(); g.arc(X(R.idx[k] + 0.5), Y(R.v[k]), 3.2, 0, 7); g.fill(); }
  } else {
    // block envelopes (min-max) and the mean line
    const bl = blocksInView();
    g.fillStyle = accent; g.globalAlpha = 0.35;
    for (const b of bl) {
      const lo = val(b.min), hi = val(b.max);
      if (!(lo === lo && hi === hi)) continue;
      const x0 = X(b.start), x1 = X(b.end);
      g.fillRect(x0, Y(hi), Math.max(1, x1 - x0), Math.max(1, Y(lo) - Y(hi)));
    }
    g.globalAlpha = 1; g.strokeStyle = accent; g.lineWidth = 1.2; g.beginPath();
    let pen = false;
    for (const b of bl) {
      const m = typeof b.mean === 'number' ? b.mean : NaN;
      if (m !== m) { pen = false; continue; }
      const x = X((b.start + b.end) / 2), y = Y(m);
      if (pen) g.lineTo(x, y); else { g.moveTo(x, y); pen = true; }
    }
    g.stroke();
    // blocks that hold anomalies: a tick at the bottom
    g.fillStyle = anom;
    for (const b of bl) if (b.anomalies > 0) { const x0 = X(b.start), x1 = X(b.end); g.fillRect(x0, PAD.t + H - 4, Math.max(2, x1 - x0), 4); }
  }
  // top events from the summary: rings at the peak (selected one with a line)
  events().forEach((ev, k) => {
    if (ev.peak_index < v0 || ev.peak_index >= v1) return;
    const y = val(ev.peak);
    const x = X(ev.peak_index + 0.5);
    if (k === VW.sel) { g.strokeStyle = anom; g.globalAlpha = 0.5; g.beginPath(); g.moveTo(x, PAD.t); g.lineTo(x, PAD.t + H); g.stroke(); g.globalAlpha = 1; }
    if (y === y) { g.strokeStyle = anom; g.lineWidth = k === VW.sel ? 2.5 : 1.5; g.beginPath(); g.arc(x, Y(y), k === VW.sel ? 7 : 5, 0, 7); g.stroke(); }
  });
  // drag selection
  if (VW.drag && VW.drag.kind === 'sel') {
    const x0 = Math.min(VW.drag.x0, VW.drag.x1), x1 = Math.max(VW.drag.x0, VW.drag.x1);
    g.fillStyle = accent; g.globalAlpha = 0.15; g.fillRect(x0, PAD.t, x1 - x0, H); g.globalAlpha = 1;
  }
  g.restore();
  g.fillStyle = fg;
  drawOverview();
}
function drawOverview() {
  const c = $('overview');
  if (!c.clientWidth) return;
  const { g, w, h } = fitCanvas(c);
  g.clearRect(0, 0, w, h);
  if (!VW.sum || !VW.n) return;
  const accent = getCss('--accent'), anom = getCss('--anom');
  const W = w - PAD.l - PAD.r, X = (i) => PAD.l + i / VW.n * W;
  let lo = Infinity, hi = -Infinity;
  for (const b of VW.blocks) { const a = val(b.min), z = val(b.max); if (a === a) lo = Math.min(lo, a); if (z === z) hi = Math.max(hi, z); }
  if (!(lo < hi)) { lo = 0; hi = 1; }
  const Y = (y) => 4 + (1 - (y - lo) / (hi - lo)) * (h - 8);
  for (const r of (VW.sum.missing && VW.sum.missing.missing_runs) || []) { g.fillStyle = getCss('--miss'); g.fillRect(X(r.start), 0, Math.max(1, X(r.end) - X(r.start)), h); }
  for (const cb of VW.sum.corrupt_blocks || []) { g.fillStyle = getCss('--corrupt'); const e = cb.end === null || cb.end === undefined ? VW.n : cb.end; g.fillRect(X(cb.start || 0), 0, Math.max(1, X(e) - X(cb.start)), h); }
  g.fillStyle = accent; g.globalAlpha = 0.45;
  for (const b of VW.blocks) { const a = val(b.min), z = val(b.max); if (a === a && z === z) g.fillRect(X(b.start), Y(z), Math.max(1, X(b.end) - X(b.start)), Math.max(1, Y(a) - Y(z))); }
  g.globalAlpha = 1; g.fillStyle = anom;
  for (const ev of events()) g.fillRect(X(ev.peak_index) - 1, h - 5, 2, 5);
  // the window
  g.strokeStyle = getCss('--fg'); g.lineWidth = 1.5;
  const x0 = X(VW.v0), x1 = X(VW.v1);
  g.fillStyle = accent; g.globalAlpha = 0.12; g.fillRect(x0, 0, Math.max(2, x1 - x0), h); g.globalAlpha = 1;
  g.strokeRect(x0, 1, Math.max(2, x1 - x0), h - 2);
}

// interaction
const plot = $('plot'), ov = $('overview');
const idxAt = (x) => VW.v0 + (x - PAD.l) / (plot.clientWidth - PAD.l - PAD.r) * (VW.v1 - VW.v0);
plot.addEventListener('mousedown', (e) => { if (!VW.sum) return; VW.drag = { kind: 'sel', x0: e.offsetX, x1: e.offsetX }; });
plot.addEventListener('mousemove', (e) => {
  if (VW.drag && VW.drag.kind === 'sel') { VW.drag.x1 = e.offsetX; draw(); }
  showTip(e);
});
plot.addEventListener('mouseleave', () => { $('tip').hidden = true; });
window.addEventListener('mouseup', (e) => {
  if (!VW.drag) return;
  const d = VW.drag;
  VW.drag = null;
  if (d.kind === 'sel') {
    if (Math.abs(d.x1 - d.x0) > 6) { const a = idxAt(Math.min(d.x0, d.x1)), b = idxAt(Math.max(d.x0, d.x1)); setRange(a, b, true); }
    else clickAt(d.x0, e);
  }
  draw();
});
function clickAt(x, e) {
  const r = plot.getBoundingClientRect(), y = e.clientY - r.top;
  if (!VW.geom) return;
  let best = -1, bd = 10;
  events().forEach((ev, k) => {
    if (ev.peak_index < VW.v0 || ev.peak_index >= VW.v1) return;
    const py = val(ev.peak);
    const dx = VW.geom.X(ev.peak_index + 0.5) - x, dy = py === py ? VW.geom.Y(py) - y : 0;
    const d = Math.hypot(dx, dy);
    if (d < bd) { bd = d; best = k; }
  });
  if (best >= 0) selectEvent(best, false);
}
plot.addEventListener('wheel', (e) => {
  if (!VW.sum) return;
  e.preventDefault();
  const c = idxAt(e.offsetX), f = e.deltaY > 0 ? 1.25 : 0.8;
  setRange(c - (c - VW.v0) * f, c + (VW.v1 - c) * f, false);
}, { passive: false });
function showTip(e) {
  const tip = $('tip');
  if (!VW.sum || !VW.geom) { tip.hidden = true; return; }
  const i = Math.floor(idxAt(e.offsetX));
  if (i < VW.v0 || i >= VW.v1) { tip.hidden = true; return; }
  let text = '#' + fmtInt(i);
  const view = rowsInView();
  if (view) {
    const R = view.R;
    let lo = 0, hi = R.idx.length;
    while (lo < hi) { const m = (lo + hi) >> 1; if (R.idx[m] < i) lo = m + 1; else hi = m; }
    if (lo < R.idx.length && R.idx[lo] === i) {
      const v = R.v[lo];
      text += '  ' + (v === v ? v : 'NaN') + (R.an[lo] ? '  ●' : '');
      if (R.rowTimes) text += '  ' + R.rowTimes[lo];
      else if (R.startTime && R.period) text += '  ' + new Date(Date.parse(R.startTime) + (i - R.start) * R.period * 1000).toISOString().replace('.000Z', 'Z');
    }
  } else {
    const b = VW.blocks.find((x) => x.start <= i && i < x.end);
    if (b) text += '  [' + valText(b.min) + ' … ' + valText(b.max) + ']  mean ' + b.mean + (b.anomalies ? '  ● ' + b.anomalies : '');
    const t = timeOf(i); if (t) text += '  ' + t;
  }
  tip.textContent = text;
  tip.hidden = false;
  const x = Math.min(e.offsetX + 12, plot.clientWidth - tip.offsetWidth - 4);
  tip.style.left = x + 'px'; tip.style.top = (e.offsetY + 14) + 'px';
}
function ovMove(e) {
  const W = ov.clientWidth - PAD.l - PAD.r;
  const c = (e.offsetX - PAD.l) / W * VW.n, span = VW.v1 - VW.v0;
  setRange(c - span / 2, c + span / 2, false);
}
ov.addEventListener('mousedown', (e) => { if (!VW.sum) return; VW.hist.push([VW.v0, VW.v1]); VW.drag = { kind: 'ov' }; ovMove(e); });
ov.addEventListener('mousemove', (e) => { if (VW.drag && VW.drag.kind === 'ov') ovMove(e); });
$('vw-reset').addEventListener('click', () => setRange(0, VW.n, true));
$('vw-out').addEventListener('click', () => {
  const h = VW.hist.pop();
  if (h) setRange(h[0], h[1], false);
  else { const c = (VW.v0 + VW.v1) / 2, s = (VW.v1 - VW.v0) * 2; setRange(c - s / 2, c + s / 2, false); }
});
$('vw-left').addEventListener('click', () => { const s = VW.v1 - VW.v0; setRange(VW.v0 - s / 2, VW.v1 - s / 2, false); });
$('vw-right').addEventListener('click', () => { const s = VW.v1 - VW.v0; setRange(VW.v0 + s / 2, VW.v1 + s / 2, false); });
window.addEventListener('resize', () => draw());

// detection channels: summary with the chosen opt-in flags; intervals drawn on the chart
$('ch-run').addEventListener('click', async () => {
  if (!VW.file) return;
  const opts = { f: VW.file };
  if ($('ch-baseline').checked) { if (!$('ch-baseline-file').value) { $('ch-state').textContent = T('ch_pick_baseline'); return; } opts.baseline = $('ch-baseline-file').value; }
  if ($('ch-plateaus').checked) opts.plateaus = 1;
  if ($('ch-drift').checked) opts.drift = 1;
  if (Object.keys(opts).length === 1) { VW.chan = {}; renderIntervals(null); renderLegend(); draw(); return; }
  $('ch-state').textContent = T('loading');
  const file = VW.file;
  try {
    const r = await api('/api/summary?' + q(opts));
    if (file !== VW.file) return;
    const gl = r.result && r.result.global;
    VW.chan = {};
    if (gl) for (const name of ['baseline', 'plateaus', 'drift']) if (gl[name]) VW.chan[name] = gl[name].intervals || [];
    $('ch-state').textContent = r.result ? '' : (r.stderr || T('err')).trim();
    renderIntervals(gl);
    renderLegend();
    draw();
  } catch (e) { $('ch-state').textContent = String(e.message || e); }
});
function renderIntervals(gl) {
  const tb = $('intervals').querySelector('tbody');
  tb.textContent = '';
  if (!gl) return;
  for (const name of ['baseline', 'plateaus', 'drift']) {
    const c = gl[name];
    if (!c) continue;
    const ivs = c.intervals || [];
    const sw = el('i'); sw.style.background = COLORS[name];
    if (!ivs.length) tb.append(el('tr', null, el('td', null, '--' + name), el('td', { colspan: 2, class: 'muted', text: T('ch_none') + (c.state && c.state !== 'ok' ? ' (state: ' + c.state + ')' : '') })));
    for (const iv of ivs) {
      const what = [iv.direction || iv.side, iv.peak_median !== undefined ? 'peak ' + valText(iv.peak_median) : null,
        iv.level !== undefined ? 'level ' + valText(iv.level) : null, iv.level_change !== undefined ? 'change ' + valText(iv.level_change) : null,
        iv.score !== undefined ? 'score ' + iv.score : null, iv.beyond_range !== undefined ? 'beyond ' + valText(iv.beyond_range) : null].filter(Boolean).join(', ');
      tb.append(el('tr', { class: 'click', onclick: () => { const w = Math.max(iv.end - iv.start, 40); setRange(iv.start - w, iv.end + w, true); } },
        el('td', null, '--' + name), el('td', { text: posText(iv.start) + ' – ' + fmtInt(iv.end) }), el('td', { class: 'small', text: what })));
    }
  }
}

// ------------------------------------------------------------------ G4: decode to CSV (download)
function download(params) { location.href = '/api/decode?' + q({ ...params, t: TOKEN }); }
$('vw-dl-all').addEventListener('click', () => { if (VW.file) download({ f: VW.file }); });
$('vw-dl-range').addEventListener('click', () => { if (VW.file) download({ f: VW.file, start: VW.v0, count: VW.v1 - VW.v0 }); });

// ------------------------------------------------------------------ G5: verify (the only screen that shows proof)
let VKEY = null;
const SPLOG_EXT = /\.(splg|splog)$/i;
setupDrop($('vdrop'), verifyDropped, true);
$('v-pick-files').addEventListener('change', (e) => { verifyDropped(Array.from(e.target.files).map((f) => ({ file: f, rel: f.name, dir: null }))); e.target.value = ''; });
$('v-pick-folder').addEventListener('change', (e) => {
  const fs = Array.from(e.target.files).filter((f) => (f.webkitRelativePath || '').split('/').length === 2);   // the folder itself, as verify --dir
  const dir = fs.length ? fs[0].webkitRelativePath.split('/')[0] : '';
  verifyDropped(fs.map((f) => ({ file: f, rel: f.webkitRelativePath, dir })), true);
  e.target.value = '';
});
$('v-key').addEventListener('change', async (e) => {
  const f = e.target.files[0];
  e.target.value = '';
  if (!f) return;
  VKEY = { id: await upload(f), name: f.name };
  $('v-key-name').textContent = f.name; $('v-key-clear').hidden = false;
});
$('v-key-clear').addEventListener('click', () => { VKEY = null; $('v-key-name').textContent = ''; $('v-key-clear').hidden = true; });
$('v-run-work').addEventListener('click', async () => {
  const f = $('v-work').value;
  if (!f) return;
  const card = pendingCard(f);
  try { renderVerify(card, await api('/api/verify?' + q({ f, expect: expectValue(), key: VKEY && VKEY.id }), { method: 'POST' }), f); }
  catch (e) { renderVerifyError(card, f, e); }
});
$('v-run-dir').addEventListener('click', async () => {
  const card = pendingCard(STATE.workdir);
  try { renderVerifyDir(card, await api('/api/verify_dir?' + q({ workdir: 1, key: VKEY && VKEY.id }), { method: 'POST' }), STATE.workdir); }
  catch (e) { renderVerifyError(card, STATE.workdir, e); }
});
function expectValue() { return $('v-expect').value.trim().toLowerCase(); }
function pendingCard(title) {
  const card = el('div', { class: 'vcard' }, el('h3', null, el('code', { text: title }), el('span', { class: 'muted', text: T('loading') })));
  $('v-results').prepend(card);
  return card;
}
async function verifyDropped(list, forceDir) {
  const files = list.filter((x) => SPLOG_EXT.test(x.file.name));
  const groups = new Map();   // folder name -> files (a dropped folder is verified as one, with --dir)
  const singles = [];
  for (const x of files) { if (x.dir) { if (!groups.has(x.dir)) groups.set(x.dir, []); groups.get(x.dir).push(x); } else singles.push(x); }
  if (forceDir && !groups.size && singles.length) groups.set('', singles.splice(0));
  for (const x of singles) {
    const card = pendingCard(x.rel);
    try {
      const id = await upload(x.file, x.file.name);
      const r = await api('/api/verify?' + q({ id, expect: expectValue(), key: VKEY && VKEY.id }), { method: 'POST' });
      api('/api/discard?' + q({ id }), { method: 'POST' }).catch(() => {});
      renderVerify(card, r, x.rel);
    } catch (e) { renderVerifyError(card, x.rel, e); }
  }
  for (const [dir, fs] of groups) {
    const card = pendingCard(dir + '/');
    try {
      const ids = [];
      for (const x of fs) ids.push(await upload(x.file, x.file.name));
      const r = await api('/api/verify_dir?' + q({ ids: ids.join(','), key: VKEY && VKEY.id }), { method: 'POST' });
      for (const id of ids) api('/api/discard?' + q({ id }), { method: 'POST' }).catch(() => {});
      renderVerifyDir(card, r, dir + '/');
    } catch (e) { renderVerifyError(card, dir + '/', e); }
  }
}
function renderVerifyError(card, title, e) {
  card.textContent = '';
  card.append(el('h3', null, el('span', { class: 'verdict error', text: T('err') }), el('code', { text: title })), el('pre', { class: 'reason', text: String(e.message || e) }));
}
function kv(pairs) {
  const dl = el('dl', { class: 'kv' });
  for (const [k, v] of pairs) if (v !== undefined && v !== null && v !== '') dl.append(el('dt', { text: k }), el('dd', null, v));
  return dl;
}
const yesno = (b) => b === true ? '✓' : b === false ? '✗' : String(b);
function renderVerify(card, r, title) {
  card.textContent = '';
  const v = r.result;
  if (!v) { card.append(el('h3', null, el('span', { class: 'verdict error', text: T('v_error') }), el('code', { text: title })), el('pre', { class: 'reason', text: (r.stderr || '').trim() })); return; }
  card.append(el('h3', null, el('span', { class: 'verdict ' + v.verdict, text: v.verdict }), el('code', { text: title }), el('span', { class: 'muted small', text: T('v_exit') + ' ' + r.exit })));
  const ch = v.chain || {};
  const se = v.sealer || {};
  const o = v.order;
  const seal = v.seal;
  const pairs = [
    [T('v_status'), v.status + (v.points !== undefined ? ' · ' + fmtInt(v.points) + ' points' : '') + (v.blocks !== undefined ? ' · ' + v.blocks + ' blocks' : '')],
    [T('v_sha'), el('code', { text: v.file_sha256 || '' })],
    [T('v_chain'), ch.present === false ? 'absent' : (ch.status || '') + (ch.blocks_checked !== undefined ? ' (' + ch.blocks_checked + ' blocks)' : '')],
    [T('v_first_bad'), ch.first_bad_block !== undefined && ch.first_bad_block !== null ? String(ch.first_bad_block) : (ch.file_header_changed ? 'file header' : null)],
    [T('v_sealer'), (se.identity || '') + (se.algorithm ? ' · ' + se.algorithm : '')],
    [T('v_fp'), se.public_key_fingerprint ? el('code', { text: se.public_key_fingerprint }) : null],
    [T('v_fp_ok'), se.fingerprint_ok !== undefined ? yesno(se.fingerprint_ok) : null],
    ['--verify-key', se.matches_verify_key !== undefined ? yesno(se.matches_verify_key) : null],
    [T('v_sig'), v.signature ? v.signature.status + (v.signature.valid_for_embedded_key !== undefined ? ' (embedded key: ' + yesno(v.signature.valid_for_embedded_key) + ')' : '') : null],
    [T('v_seal'), v.sealed ? (seal ? Object.entries(seal).filter(([, x]) => typeof x === 'boolean' || typeof x === 'number').map(([k, x]) => k + ' ' + (typeof x === 'boolean' ? yesno(x) : x)).join(', ') : 'yes') : 'no'],
    [T('v_order'), o ? ['witness_ok ' + yesno(o.witness_ok), 'outliers ' + o.outliers, 'jumped_ahead ' + o.jumped_ahead, 'late ' + o.late, 'max_lateness_s ' + o.max_lateness_s,
      'backward_steps ' + o.backward_steps].join(', ') : null],
    [T('v_series'), v.series_id ? v.series_id + ' #' + v.series_number : null],
    [T('v_expect_r'), v.expect ? yesno(v.expect.match) : null],
    ['anchor', v.anchor ? JSON.stringify(v.anchor) : null],
    [T('v_conf'), v.conformance ? (v.conformance.conforming ? 'conforming' : 'nonconforming: ' + (v.conformance.nonconformities || []).join(', ')) : null],
  ];
  card.append(kv(pairs));
  if ((v.problems || []).length) card.append(el('h4', { text: T('v_problems') }), el('ul', { class: 'problems' }, ...v.problems.map((p) => el('li', { text: p }))));
  if ((v.unverified || []).length) card.append(el('h4', { text: T('v_unverified') }), el('ul', { class: 'unverified' }, ...v.unverified.map((p) => el('li', { text: p }))));
  if (se.note) card.append(el('p', { class: 'note', text: se.note }));
  if (v.verdict === 'ok' && !v.expect && !v.anchor) card.append(el('p', { class: 'note', text: T('v_note_ok') }));
  card.append(el('details', null, el('summary', { text: T('v_raw') }), el('pre', { class: 'reason', text: JSON.stringify(v, null, 2) })));
}
function renderVerifyDir(card, r, title) {
  card.textContent = '';
  const v = r.result;
  if (!v) { card.append(el('h3', null, el('span', { class: 'verdict error', text: T('v_error') }), el('code', { text: title })), el('pre', { class: 'reason', text: (r.stderr || '').trim() })); return; }
  const shown = {};   // temporary copy name -> the name the user gave
  for (const [p, n] of Object.entries(r.names || {})) shown[p.split(/[\\/]/).pop()] = n;
  card.append(el('h3', null, el('span', { class: 'verdict ' + v.verdict, text: v.verdict }), el('span', { text: T('v_dir_title') }), el('code', { text: title }),
    el('span', { class: 'muted small', text: T('v_files') + ' ' + v.splog_files + ' · ' + T('v_exit') + ' ' + r.exit })));
  const tb = el('tbody');
  for (const f of v.files || []) {
    tb.append(el('tr', null, el('td', null, el('span', { class: 'verdict ' + f.verdict, text: f.verdict })), el('td', null, el('code', { text: shown[f.file] || f.file })),
      el('td', { text: f.status }), el('td', { text: f.chain }), el('td', { text: f.signature }), el('td', { text: f.series_id ? f.series_id + ' #' + f.series_number : '' }),
      el('td', { class: 'small' }, (f.problems || []).join('; '))));
  }
  card.append(el('table', { class: 'grid small' }, el('thead', null, el('tr', null, ...['verdict', T('col_file'), T('v_status'), T('v_chain'), T('v_sig'), T('v_series'), T('v_problems')].map((h) => el('th', { text: h })))), tb));
  for (const s of v.series || []) {
    card.append(kv([[T('v_series'), s.series_id || s.id || ''], [T('v_missing_nums'), (s.missing || []).join(', ') || '—'], [T('v_dups'), (s.duplicates || []).join(', ') || '—'],
      ['numbers', s.first !== undefined ? s.first + ' … ' + s.last : (s.numbers || []).join(', ')]]));
  }
  if ((v.problems || []).length) card.append(el('h4', { text: T('v_problems') }), el('ul', { class: 'problems' }, ...v.problems.map((p) => el('li', { text: Object.entries(shown).reduce((s, [a, b]) => s.replaceAll(a, b), p) }))));
  if ((v.unverified || []).length) card.append(el('h4', { text: T('v_unverified') }), el('ul', { class: 'unverified' }, ...v.unverified.map((p) => el('li', { text: p }))));
  if (v.note) card.append(el('p', { class: 'note', text: v.note }));
  card.append(el('details', null, el('summary', { text: T('v_raw') }), el('pre', { class: 'reason', text: JSON.stringify(v, null, 2) })));
}

// ------------------------------------------------------------------ G6: settings (the default key's fingerprint only)
async function loadSettings() {
  const body = $('settings-body');
  body.textContent = T('loading');
  try {
    const s = await api('/api/settings');
    body.textContent = '';
    body.append(el('h3', { text: T('s_key') }));
    if (s.fingerprint) body.append(kv([[T('s_fp'), el('code', { text: s.fingerprint })], [T('s_path'), el('code', { text: s.public_key_file })]]));
    else body.append(el('p', { text: T('s_nokey') }));
    if (keyCreated && s.exists) body.append(el('p', { class: 'note', text: T('s_created') }));
    body.append(el('p', { class: 'muted', text: T('s_cli') }));
    body.append(kv([[T('s_workdir'), el('code', { text: STATE.workdir })], [T('s_version'), STATE.version]]));
  } catch (e) { body.textContent = String(e.message || e); }
}

// ------------------------------------------------------------------ start
(async () => {
  try { STATE = await api('/api/state'); } catch (e) { document.body.textContent = String(e.message || e); return; }
  LANG = STATE.lang === 'ja' ? 'ja' : 'en';
  applyI18n();
  $('workdir1').textContent = STATE.workdir;
  $('workdir2').textContent = STATE.workdir;
  renderQueue();
  draw();
})();
