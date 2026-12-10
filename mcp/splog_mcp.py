#!/usr/bin/env python3
"""splog MCP server: lets an AI assistant (Claude Desktop, Claude Code, ...) read splog logs.

It speaks the Model Context Protocol over stdio (newline-delimited JSON-RPC 2.0) and calls the
splog executable for every request. Only the Python standard library is used (Python 3.8+).

Tools
  splog_list_files   list the files in the data folder
  splog_info         file header only (instant)
  splog_summary      overview of one log (health, detector, series, anomalies, stuck values, steps, notable blocks)
  splog_compare      compare two logs
  splog_zoom         exact raw values for a range (up to 2,000 points per call)
  splog_encode       CSV/TSV/raw -> splog (only with --allow-write)

Usage
  python splog_mcp.py --root <data folder> [--splog <path to splog>] [--allow-write] [--lang en|ja]
                      [--files a.splg,b.splg]

Every file a tool names must be inside --root (default: the current folder). Paths are given relative
to it; absolute paths inside it are accepted too. Paths outside it are refused, and the root itself is
never shown to the model.

Language of the tool descriptions and instructions: --lang, else SPLOG_LANG, else the locale
(Japanese if it starts with "ja"), else English.

splog_mcp.py — splog のログを AI アシスタント（Claude Desktop、Claude Code など）から読む MCP サーバー。
標準入出力で MCP（1 行 1 メッセージの JSON-RPC 2.0）を話し、要求のたびに splog の実行ファイルを呼ぶ。
Python の標準ライブラリだけを使う。ツールが扱うファイルは --root の中に限る。
"""
import argparse, fnmatch, json, locale, os, re, shutil, subprocess, sys, time

VERSION = "0.6.1"
PROTOCOL_VERSIONS = ("2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05")   # newest first
MAX_ZOOM = 2000
MAX_CHECK = 100
MAX_LIST = 500
MAX_VERIFY_LIST = 200
DATA_EXT = (".splg",)
INPUT_EXT = (".csv", ".tsv", ".txt", ".dat", ".bin", ".raw", ".i16", ".u16", ".i32", ".f32", ".f64")
HERE = os.path.dirname(os.path.abspath(__file__))


# ------------------------------------------------------------------ language
def pick_lang(cli):
    for v in (cli, os.environ.get("SPLOG_LANG")):
        if v:
            return "ja" if v.lower().startswith("ja") else "en"
    for k in ("LC_ALL", "LC_MESSAGES", "LANG"):
        v = os.environ.get(k)
        if v:
            return "ja" if v.lower().startswith("ja") else "en"
    if os.name == "nt":
        try:
            import ctypes
            if ctypes.windll.kernel32.GetUserDefaultUILanguage() & 0x3FF == 0x11:   # LANG_JAPANESE
                return "ja"
        except Exception:
            pass
    else:
        try:
            if (locale.getlocale()[0] or "").lower().startswith("ja"):
                return "ja"
        except Exception:
            pass
    return "en"


# ------------------------------------------------------------------ tool definitions
def T(lang, en, ja):
    return ja if lang == "ja" else en


# One correct call per tool. Shown in the tool descriptions and, with the visible file names, in error replies
# (argument examples cut the tool-call errors of the regression runs from frequent to 1 in 419).
EXAMPLES = {
    "splog_list_files": [{"pattern": "*temp*"}],
    "splog_info": [{"file": "a.splg"}],
    "splog_summary": [{"file": "a.splg", "top_events": 20, "merge_gap": 0},
                      {"file": "a.splg", "top_events": 20, "merge_gap": 0, "baseline": "normal.splg"},
                      {"file": "a.splg", "top_events": 20, "merge_gap": 0, "plateaus": True, "drift": True}],
    "splog_compare": [{"file_a": "a.splg", "file_b": "b.splg", "strict": False}],
    "splog_zoom": [{"file": "a.splg", "start": 3976, "count": 21}],
    "splog_check": [{"file": "a.splg", "indexes": [3986, 19184, 19500]}],
    "splog_verify": [{"file": "a.splg"}],
    "splog_encode": [{"input": "data.csv", "output": "data.splg"}],
}


def example_text(name, files=None):
    """The examples of one tool as compact JSON; with files, the example file names become visible ones."""
    out = []
    for ex in EXAMPLES.get(name, []):
        ex = dict(ex)
        if files:
            fs = sorted(files)
            if "baseline" in ex and len(fs) < 2:
                continue
            for k, i in (("file", 0), ("file_a", 0), ("file_b", 1), ("baseline", 1)):
                if k in ex:
                    ex[k] = fs[min(i, len(fs) - 1)]
        out.append(json.dumps(ex, ensure_ascii=False))
    return " / ".join(out)


def with_example(lang, name, desc):
    return desc + T(lang, " Example: ", " 例: ") + example_text(name)


def tool_defs(lang, files_enum=None, allow_write=False):
    """files_enum: list of visible file names to put in the schema as an enum (None = free text)."""
    def fparam(desc_en, desc_ja):
        p = {"type": "string", "description": T(lang, desc_en, desc_ja)}
        if files_enum is not None:
            p["enum"] = sorted(files_enum)
        return p
    file_p = fparam("splog file, relative to the data folder (see splog_list_files)",
                    "splog ファイル名（データのフォルダからの相対パス。splog_list_files で探せる）")
    ro = {"readOnlyHint": True, "destructiveHint": False, "idempotentHint": True, "openWorldHint": False}
    tools = [
        {
            "name": "splog_list_files",
            "title": T(lang, "List splog files", "splog ファイルの一覧"),
            "description": T(lang,
                "Lists the splog files (.splg) in the data folder with their size and modification time. "
                "With include_inputs=true it also lists CSV/TSV/raw files that splog_encode can convert. "
                "pattern is a glob such as \"*temp*\" or \"2026/*.splg\".",
                "データのフォルダにある splog ファイル（.splg）を、大きさ・更新日時と一緒に一覧する。"
                "include_inputs=true なら、splog_encode で変換できる CSV/TSV/raw のファイルも出す。"
                "pattern は \"*temp*\" や \"2026/*.splg\" のような glob。"),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "pattern": {"type": "string", "description": T(lang, "glob on the relative path (default *)", "相対パスに対する glob（既定 *）")},
                    "include_inputs": {"type": "boolean", "description": T(lang, "also list CSV/TSV/raw inputs (default false)", "CSV/TSV/raw の入力も出す（既定 false）")},
                },
                "additionalProperties": False,
            },
            "annotations": ro,
        },
        {
            "name": "splog_info",
            "title": T(lang, "File header", "ファイルヘッダ"),
            "description": T(lang,
                "Reads only the file header (instant, a few hundred tokens): format version, source type, unit, name, "
                "time axis (start, period), detector settings, lossy-conversion record. Use it to see what a file is "
                "before a summary. Not needed when you call splog_summary, whose series holds the same information. "
                "It does not check the blocks; health comes from splog_summary.",
                "ファイルヘッダだけを読む（一瞬、数百トークン）。形式の版、元の型、単位、名前、時間軸（開始・周期）、"
                "検出器の設定、値が変わる変換の記録が分かる。summary の前に中身を知りたいときに使う。summary を呼ぶなら要らない（summary の series に同じ情報がある）。"
                "ブロックは検査しないので、健全性は splog_summary で見る。"),
            "inputSchema": {"type": "object", "properties": {"file": file_p}, "required": ["file"], "additionalProperties": False},
            "annotations": ro,
        },
        {
            "name": "splog_summary",
            "title": T(lang, "Overview of a log", "ログの全体像"),
            "description": T(lang,
                "Overview of one splog log (up to tens of millions of points). It reads the block headers and the anomaly stream B, plus one sequential "
                "decode for sustained_level (about 0.2 s for 10M points, about 4,500 tokens of output). "
                "Returns (JSON): status / valid_samples / expected_samples / corrupt_blocks (health), detector (detector settings), "
                "series (source type, unit, name, time_axis; values are real values in that unit), "
                "global (mainline min/max/mean; mainline_min_index / mainline_max_index are the exact index where that value first appears "
                "in the mainline; mainline_min_run / mainline_max_run are the run [start, end) and length containing that point where the same "
                "value continues — a large length is the dropout or stuck run itself; sustained_level.lowest / highest = the window with the lowest / highest mainline median and its extent [extent_start, extent_end), the only clue to slow drifts that the detector does not flag, but always present, so check with zoom; trends.segments = where the mainline rose or fell consistently with spikes ignored: direction, abrupt, [start, end), level_before / level_after just outside it, spikes = anomaly clusters inside it, the largest 12 by change (omitted = how many smaller ones were left out); trends.oscillation = a repeating up-and-down reported once (period_points, cycles, amplitude) instead of as segments), "
                "missing (NaN points: count, missing_runs [start, end) with before / after = mainline median just before / after the run "
                "and change = after - before; missing points are not anomalies), "
                "detected_anomalies: count and rate (overall anomaly rate), anomaly_rate_by_decile (anomaly rate of each tenth of the file = "
                "anomalies in the part / points in the part; use this for increases and decreases), "
                "anomaly_rate_by_decile_excluding_stuck (the same rate without points whose value is a stuck-value candidate; use this for "
                "non-stuck anomalies such as spikes), anomaly_share_by_decile (fraction of all anomalies in each part; sums to 1, not a rate), "
                "stuck_value_candidates (a value that appears many times: count, first_index / last_index, count_by_decile, "
                "also_mainline_min_or_max = also the mainline min/max), "
                "top_events (events with the largest |difference| from the block mean, excluding stuck-value events; the number excluded is "
                "top_events_excluded_stuck_events). "
                "step_candidates: index is the first point of the new level, jump = value[index] - value[index-1] (not the value at index), "
                "level_shift = level_after - level_before (mainline medians of the 64 points from the step on / before it), persistent = the level really changed. "
                "notable_blocks: notable blocks with reasons (step-only blocks are left out because they duplicate step_candidates); "
                "range_* / mean_* blocks carry min_index / max_index (first mainline point in that block with the min / max value). "
                "With a time axis, positions also carry *_time (ISO 8601) and lengths duration_s. "
                "Optional detection channels (only when asked for; without them the output is unchanged): baseline (a normal-operation log -> "
                "global.baseline: windows whose median is outside the normal range, intervals with side, start, end, peak_median, beyond_range), "
                "plateaus (-> global.plateaus: short level shifts that return, intervals with direction, start, end, level, level_around, score), "
                "drift (-> global.drift: slow drifts out of the range of the first 20% of the file, intervals with direction, start, alarm, end, level_change). "
                "These say that the level left a range, not why; check the ends with zoom. "
                "Call this first.",
                "1 本の splog ログ（最大数千万点）の全体像を返す。ブロックヘッダと異常ストリーム B を読み、sustained_level のために 1 回だけ順に展開する（1,000 万点で約 0.2 秒、出力は約 4,500 トークン）。"
                "返り値（JSON）: status / valid_samples / expected_samples / corrupt_blocks（健全性）、detector（検出器の設定）、"
                "series（元の型・単位・名前・時間軸 time_axis。値はその単位での実際の値）、"
                "global（本線の min/max/mean。mainline_min_index / mainline_max_index はその値が本線で最初に現れる点の正確な index。mainline_min_run / mainline_max_run はその点を含み同じ値がそのまま続く区間 [start, end) と length で、length が大きければドロップアウトや張り付きの区間そのもの。sustained_level の lowest / highest は本線の中央値が最も低い・高い窓とその広がり [extent_start, extent_end) で、検出器が拾わないゆっくりした変化の唯一の手がかり。ただし必ず出るので zoom で確かめる。trends.segments は外れを無視して本線が一貫して上昇・下降した区間で、direction、abrupt（1 窓以内の急な変化）、[start, end)、区間のすぐ外の水準 level_before / level_after、区間内の異常の塊の数 spikes。変化の大きい 12 件まで（omitted は省いた小さな動きの数）。trends.oscillation は繰り返す上下を 1 つにまとめたもの（period_points、cycles、amplitude）で、区間には出ない）、"
                "missing（欠損 = NaN の点。count と missing_runs [start, end)。before / after は区間の直前 / 直後の本線の中央値、change = after − before。欠損は異常に数えない）、"
                "detected_anomalies: count と rate（全体の異常率）、anomaly_rate_by_decile（全体を 10 等分した各区間の異常率 = 区間の異常件数 ÷ 区間の点数。区間ごとの増減はこれで見る）、"
                "anomaly_rate_by_decile_excluding_stuck（同じ異常率から張り付き候補の値の点を除いたもの。スパイクなど張り付き以外の異常の増減はこれで見る）、"
                "anomaly_share_by_decile（全異常のうち各区間に入る割合。合計 1 で、異常率ではない）、"
                "stuck_value_candidates（何度も現れる同じ値。count、first_index / last_index、count_by_decile = 10 分位ごとの件数、also_mainline_min_or_max = 本線の min/max にも出ている）、"
                "top_events（張り付き候補の値の事象を除いた、ブロック平均からの |差| が大きい事象。除いた数は top_events_excluded_stuck_events）。"
                "step_candidates: index は新しい水準の最初の点、jump = value[index] − value[index−1]（index の点の値そのものではない）、level_shift = level_after − level_before（ステップから後 / 直前の 64 点の本線の中央値の差）、persistent = 水準が本当に変わった。"
                "notable_blocks: 理由付きの目立つブロック（step だけのブロックは step_candidates と重複するので出ない）。range_* / mean_* のブロックには min_index / max_index（そのブロックの本線で min / max の値が最初に現れる点）が付く。"
                "時間軸があれば、位置に *_time（ISO 8601）、長さに duration_s が付く。"
                "任意の検出チャネル（依頼に当たるときだけ付ける。付けなければ出力は従来と同じ）: baseline（正常運転時のログ → global.baseline: 中央値が正常範囲の外に出た窓の区間。side、start、end、peak_median、beyond_range）、"
                "plateaus（→ global.plateaus: 短い時間で戻る段差の区間。direction、start、end、level、level_around、score）、"
                "drift（→ global.drift: ファイルの先頭 20% の範囲から外れていくゆっくりしたずれ。direction、start、alarm、end、level_change）。"
                "どれも「水準が範囲を外れた」ことだけを示し、理由は示さない。端は zoom で確かめる。"
                "まず最初にこれを呼ぶ。"),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file": file_p,
                    "top_events": {"type": "integer", "description": T(lang, "number of events in top_events (1-50, usually 20)", "top_events に出す事象の数（1〜50、普通は 20）")},
                    "merge_gap": {"type": "integer", "description": T(lang, "largest gap (points) at which anomalies count as one event; 0 = adjacent only (usually 0)", "異常点をひと塊とみなす最大の間隔（点）。0 は連続のみ（普通は 0）")},
                    "baseline": fparam("optional: a log of normal operation in the data folder to compare with (same as the CLI's --baseline); "
                                       "adds global.baseline. Example: \"normal.splg\"",
                                       "任意: 比べる正常運転時のログ（データのフォルダ内。CLI の --baseline と同じ）。global.baseline が付く。例: \"normal.splg\""),
                    "plateaus": {"type": "boolean", "description": T(lang, "optional: also look for short level shifts that return, about 4-40 points (same as --plateaus; adds global.plateaus; about 5 s for 10M points). Default false",
                                                                     "任意: 数点〜40 点ほどで戻る短い段差も探す（--plateaus と同じ。global.plateaus が付く。1,000 万点で約 5 秒）。既定 false")},
                    "drift": {"type": "boolean", "description": T(lang, "optional: also look for slow drifts out of the range of the first 20% of the file (same as --drift; adds global.drift). Default false",
                                                                  "任意: ファイルの先頭 20% の範囲から外れていくゆっくりしたずれも探す（--drift と同じ。global.drift が付く）。既定 false")},
                },
                "required": ["file", "top_events", "merge_gap"],
                "additionalProperties": False,
            },
            "annotations": ro,
        },
        {
            "name": "splog_compare",
            "title": T(lang, "Compare two logs", "2 本のログの比較"),
            "description": T(lang,
                "Compares two logs (computes the equivalent of a summary for each and returns the differences; about 80 ms for 10M points, "
                "about 1,000 tokens). Arrays are in [A, B] order. "
                "Returns: health (status of both etc.), config_mismatch and config_diff (detector settings differ; if so, anomaly counts are not "
                "directly comparable), detected_anomalies counts, rates, ratio and amplitude distribution, stuck_values (count and difference per "
                "stuck-value candidate), delta_breakdown (breakdown of the count difference total = B - A: stuck_values = difference from stuck-value "
                "candidates, other = from spikes etc.; use it to decide the main cause), changed_ranges (ranges [start, end) where B's anomaly count "
                "differs significantly from A's, with counts, difference and rates; the unit is 8 blocks = 32,768 points, so edges are that precise), "
                "position_bias (anomaly_rate_by_decile = anomaly rate per tenth, anomaly_share_by_decile = fraction of all anomalies), "
                "mainline (mean/min/max with min_index / max_index), step counts. With a time axis, positions carry *_time.",
                "2 本のログを比べる（それぞれの summary 相当を計算して差を返す。1,000 万点で約 80 ms、約 1,000 トークン）。配列は [A, B] の順。"
                "返り値: health（両方の status など）、config_mismatch と config_diff（検出器設定の違い。違えば異常件数は直接比べられない）、"
                "detected_anomalies の件数・率・比・振幅分布、stuck_values（張り付き候補ごとの件数と差）、"
                "delta_breakdown（異常件数の差 total = B − A の内訳: stuck_values = 張り付き候補の値による差、other = それ以外のスパイク等による差。どちらが主因かはこれで判断する）、"
                "changed_ranges（B の異常件数が A と有意に違う区間 [start, end) と、その区間の件数・差・異常率。8 ブロック = 32,768 点単位なので境界の精度もその程度）、"
                "position_bias（anomaly_rate_by_decile = 10 分位ごとの異常率、anomaly_share_by_decile = 全異常のうちの割合）、"
                "mainline（mean/min/max と min_index / max_index）、ステップ件数。時間軸があれば、位置に *_time が付く。"),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file_a": fparam("first splog file (A)", "1 本目の splog ファイル（A）"),
                    "file_b": fparam("second splog file (B)", "2 本目の splog ファイル（B）"),
                    "strict": {"type": "boolean", "description": T(lang, "true: stop without comparing if the settings differ (usually false)", "true なら設定が違うとき比較せずに止める（普通は false）")},
                },
                "required": ["file_a", "file_b", "strict"],
                "additionalProperties": False,
            },
            "annotations": ro,
        },
        {
            "name": "splog_zoom",
            "title": T(lang, "Raw values of a range", "範囲の生データ"),
            "description": T(lang,
                f"Decodes the raw data of the half-open range [start, start+count) bit-exactly (up to {MAX_ZOOM} points per call, about 2 ms). "
                "Rows are [index, value, is_anomaly] ([index, value, bits, is_anomaly] for float files; is_anomaly=1 means the detector put the point "
                "in B; missing points (value \"NaN\") are not anomalies and show 0). Values are real values (see series.unit). If the range touches a corrupt block, no rows are returned for that part and "
                "corrupt_blocks gives the reason. With a time axis, start_time and the rule for row times are included (files that store every "
                "point's time return row_times, the exact time of each row). "
                "Always confirm here the indexes and values your claims rest on. 20-200 points around an index from the summary "
                "(mainline_min_index etc.) is enough (about 500 tokens per 100 points).",
                f"生データを半開区間 [start, start+count) だけビット単位で正確に復元して返す（1 回 {MAX_ZOOM} 点まで、約 2 ms）。"
                "行は [index, value, is_anomaly]（float のファイルは [index, value, bits, is_anomaly]。is_anomaly=1 は検出器が B に入れた点。欠損点（値 \"NaN\"）は異常ではないので 0）。値は実際の値（単位は series.unit）。破損ブロックに掛かると、その部分の行は返らず corrupt_blocks に理由が出る。"
                "時間軸があれば start_time と行の時刻の決まりも返る（全点の時刻を持つファイルは row_times に各行の正確な時刻が入る）。"
                "主張の根拠となる index と値は必ずここで確かめる。summary の index（mainline_min_index など）を中心に 20〜200 点で十分（100 点で約 500 トークン）。"),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file": file_p,
                    "start": {"type": "integer", "description": T(lang, "first index (0-based)", "先頭の index（0 始まり）")},
                    "count": {"type": "integer", "description": T(lang, f"number of points (1-{MAX_ZOOM})", f"点数（1〜{MAX_ZOOM}）")},
                },
                "required": ["file", "start", "count"],
                "additionalProperties": False,
            },
            "annotations": ro,
        },
        {
            "name": "splog_check",
            "title": T(lang, "Re-read the values of listed points", "指定した点の値の読み直し"),
            "description": T(lang,
                f"Returns the exact value and is_anomaly of each listed index (up to {MAX_CHECK} indexes per call, any spread). "
                "Use it once per file right before the final answer, with every index you cite as evidence, and copy the value from "
                "this output (as written, including \"NaN\"). Indexes that cannot be read (corrupt, beyond the end) are listed in unreadable.",
                f"指定した各 index の正確な値と is_anomaly を返す（1 回 {MAX_CHECK} 個まで、離れていてよい）。"
                "最終回答の直前に、根拠に書くすべての index をファイルごとに 1 回で渡し、値はこの出力からそのまま写す（\"NaN\" もそのまま）。"
                "読めない index（破損・末尾より先）は unreadable に出る。"),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file": file_p,
                    "indexes": {"type": "array", "items": {"type": "integer"},   # no minItems/maxItems: the Claude API rejects them; checked in check()
                                "description": T(lang, f"indexes to read (0-based), 1-{MAX_CHECK} of them", f"読む index（0 始まり）、1〜{MAX_CHECK} 個")},
                },
                "required": ["file", "indexes"],
                "additionalProperties": False,
            },
            "annotations": ro,
        },
        {
            "name": "splog_verify",
            "title": T(lang, "Integrity, sealer and time order (format v5/v6)", "完全性・封印者・時刻の順序（形式 v5/v6）"),
            "description": T(lang,
                "Checks a file's integrity, who sealed it and the order of its stored times. Call it when the user asks about tampering, origin, "
                "integrity or trust, and once when splog_summary reports corrupt blocks; not in ordinary reading otherwise. Reads every block and CRC. Format v6: follows "
                "the SHA-256 block chain (chain.status ok / broken with first_bad_block / incomplete), checks seal version 2 (seal_sha256_ok, "
                "chain_head_ok, file_length_ok, block_count_ok, stats_match) and reports the sealer: sealer.identity (present / absent), "
                "sealer.public_key_fingerprint, signature.status (unsigned / ok / mismatch / not_checked; ok only with verify_key, a public key "
                "the user trusts). Format v5: seal.content_sha256_ok. With a time stream it checks the order witness (order: outliers, "
                "jumped_ahead, late, max_lateness_s, backward_steps, listed). verdict is ok, partial (nothing failed but something could not "
                "be checked, listed in unverified, e.g. a signature without verify_key), nonconforming (readable and checked, but no hash "
                "chain or no sealer identity: older formats) or failed (problems). Always state the sealer fingerprint and the verdict; never "
                "call a partial or nonconforming file fully verified. The identity says who sealed the file (a self-declared key), not that "
                "the data are right. Pass expect (a SHA-256 the user kept elsewhere) to detect a replaced file; without it a seal only shows "
                "the file is self-consistent, so never call a file untampered unless expect matched. tolerance (e.g. 500ms) also counts the "
                "outliers late by more than that.",
                "ファイルの完全性、封印者、保存された時刻の順序を確かめる。利用者が改ざん・出自・完全性・信頼を聞いたときと、splog_summary に破損ブロックが出たとき（1 回）に呼ぶ。それ以外の通常の読解では呼ばない。全ブロックと CRC を読む。形式 v6 では SHA-256 のブロック連鎖をたどり（chain.status が ok / "
                "broken（first_bad_block）/ incomplete）、封印 v2（seal_sha256_ok、chain_head_ok、file_length_ok、block_count_ok、stats_match）を確かめ、封印者を返す: "
                "sealer.identity（present / absent）、sealer.public_key_fingerprint、signature.status（unsigned / ok / mismatch / not_checked。ok はユーザーが信頼する公開鍵 "
                "verify_key を渡したときだけ）。形式 v5 は seal.content_sha256_ok。時刻列があれば順序の証人（order: outliers、jumped_ahead、late、max_lateness_s、"
                "backward_steps、listed）。verdict は ok、partial（失敗はないが確かめられない項目がある。unverified に列挙。例: verify_key なしの署名）、nonconforming"
                "（読めて検証もしたが、連鎖か封印者の識別子がない旧形式）、failed（problems）。封印者の指紋と verdict は必ず書く。partial や nonconforming を「完全に検証済み」と"
                "書かない。識別子は誰が封印したか（自己申告の鍵）を示すだけで、データが正しいことは示さない。差し替えを見破るには expect（ユーザーが別の場所に残した SHA-256）"
                "を渡す。expect がなければ封印は「ファイルが自己矛盾していない」ことしか示さないので、expect が一致しない限り「改ざんされていない」とは書かない。"
                "tolerance（例 500ms）を付けると、それより大きく遅れた外れ点の数も返す。"),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file": file_p,
                    "expect": {"type": "string", "description": T(lang, "SHA-256 (hex) of the file kept elsewhere (optional)", "別の場所に残したファイルの SHA-256（16 進、任意）")},
                    "tolerance": {"type": "string", "description": T(lang, "lateness allowed, e.g. 500ms, 2s (optional)", "許す遅れ。例 500ms, 2s（任意）")},
                    "list": {"type": "integer", "description": T(lang, f"how many outliers to list (default 20, at most {MAX_VERIFY_LIST})", f"挙げる外れ点の数（既定 20、最大 {MAX_VERIFY_LIST}）")},
                    "verify_key": {"type": "string", "description": T(lang, "the sealer's public key file (.pub) the user trusts, in the data folder (optional)", "ユーザーが信頼する封印者の公開鍵ファイル（.pub、データのフォルダ内、任意）")},
                },
                "required": ["file"],
                "additionalProperties": False,
            },
            "annotations": ro,
        },
    ]
    if allow_write:
        tools.append({
            "name": "splog_encode",
            "title": T(lang, "Convert to splog", "splog に変換"),
            "description": T(lang,
                "Converts a CSV/TSV (or raw binary) file in the data folder into a new splog file. The delimiter, header, unit row and an "
                "ISO 8601 time column are detected automatically; values are stored losslessly. Returns the encoder report. "
                "If the conversion would change values (float64 -> float32, too many decimals), it refuses and says so; pass allow_lossy=true "
                "only after the user agreed. Missing values are an error unless allow_missing=true. Existing files are not overwritten unless "
                "overwrite=true.",
                "データのフォルダにある CSV/TSV（または raw のバイナリ）を、新しい splog ファイルに変換する。区切り・見出し・単位の行・ISO 8601 の時刻の列は自動で判定し、値は無損失で格納する。返り値はエンコーダの報告。"
                "値が変わる変換（float64 → float32、桁の多い小数）になる場合は、変換せずにそう返す。allow_lossy=true はユーザーが同意したときだけ付ける。"
                "欠損値は allow_missing=true でなければエラー。既にあるファイルは overwrite=true でなければ上書きしない。"),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "input": {"type": "string", "description": T(lang, "input file, relative to the data folder", "入力ファイル（データのフォルダからの相対パス）")},
                    "output": {"type": "string", "description": T(lang, "new .splg file, relative to the data folder", "作る .splg ファイル（データのフォルダからの相対パス）")},
                    "column": {"type": "string", "description": T(lang, "value column: name or 1-based number (default: first numeric column)", "値の列: 名前か 1 始まりの番号（既定: 最初の数値の列）")},
                    "time_column": {"type": "string", "description": T(lang, "time column: name or number (default: automatic)", "時刻の列: 名前か番号（既定: 自動）")},
                    "period": {"type": "string", "description": T(lang, "sampling period such as 300s, 5min, 360Hz (default: from the time column)", "周期。300s, 5min, 360Hz など（既定: 時刻の列から）")},
                    "start": {"type": "string", "description": T(lang, "start time, ISO 8601", "開始時刻（ISO 8601）")},
                    "unit": {"type": "string", "description": T(lang, "unit of the values", "値の単位")},
                    "name": {"type": "string", "description": T(lang, "series name", "系列の名前")},
                    "type": {"type": "string", "enum": ["i32", "f32", "i16", "u16", "f64"], "description": T(lang, "value type for raw binary input", "raw のバイナリ入力の型")},
                    "allow_lossy": {"type": "boolean", "description": T(lang, "accept changed values (only with the user's consent)", "値が変わってもよい（ユーザーの同意があるときだけ）")},
                    "allow_missing": {"type": "boolean", "description": T(lang, "store missing values as NaN", "欠損値を NaN として格納する")},
                    "overwrite": {"type": "boolean", "description": T(lang, "overwrite an existing output file", "既にある出力ファイルを上書きする")},
                },
                "required": ["input", "output"],
                "additionalProperties": False,
            },
            "annotations": {"readOnlyHint": False, "destructiveHint": False, "idempotentHint": False, "openWorldHint": False},
        })
    for t in tools:
        t["description"] = with_example(lang, t["name"], t["description"])
    return tools


# ------------------------------------------------------------------ server
class ToolError(Exception):
    pass


class ArgError(ToolError):
    """A wrong argument: the reply also shows a correct call (the server keeps no state; retrying is up to the model)."""
    pass


def flag(a, key):
    """Boolean argument; also accepts "true"/"false" strings and 0/1 (a bare string would otherwise count as true)."""
    v = a.get(key)
    if v is None or isinstance(v, bool):
        return bool(v)
    if isinstance(v, (int, float)) and v in (0, 1):
        return bool(v)
    if isinstance(v, str) and v.strip().lower() in ("true", "false", "1", "0", "yes", "no", ""):
        return v.strip().lower() in ("true", "1", "yes")
    raise ArgError(f"{key} must be true or false (got {json.dumps(v, ensure_ascii=False)})")


def to_int(a, key, default=None):
    v = a.get(key, default)
    if isinstance(v, bool):
        raise ArgError(f"{key} must be an integer (got {json.dumps(v)})")
    try:
        return int(v)
    except (TypeError, ValueError):
        if v is None:
            raise ArgError(f"{key} is required (an integer)")
        raise ArgError(f"{key} must be an integer (got {json.dumps(v, ensure_ascii=False)})")


class Server:
    def __init__(self, splog, root, lang, allow_write=False, only=None, timeout=300):
        self.splog = splog
        self.root = os.path.realpath(root)
        self.lang = lang
        self.allow_write = allow_write
        self.only = sorted(set(only)) if only else None
        self.timeout = timeout
        self.instructions = self._read_instructions()

    def _read_instructions(self):
        p = os.path.join(HERE, f"instructions.{self.lang}.md")
        try:
            with open(p, encoding="utf-8") as f:
                return f.read()
        except OSError:
            return ""

    def _t(self, en, ja):
        return T(self.lang, en, ja)

    # ---- paths
    def rel(self, path):
        return os.path.relpath(path, self.root).replace(os.sep, "/")

    def resolve(self, name, must_exist=True, check_only=True):
        if not isinstance(name, str) or not name.strip():
            raise ArgError(self._t("a file name is required", "ファイル名が要ります"))
        name = name.strip()
        p = name if os.path.isabs(name) else os.path.join(self.root, name)
        real = os.path.realpath(p)
        try:
            inside = os.path.normcase(os.path.commonpath([real, self.root])) == os.path.normcase(self.root) and real != self.root
        except ValueError:   # different drives on Windows
            inside = False
        if not inside:
            raise ArgError(self._t(f"'{name}' is outside the data folder; only files inside it can be used",
                                    f"'{name}' はデータのフォルダの外です。フォルダの中のファイルだけを使えます"))
        if check_only and self.only is not None and self.rel(real) not in self.only:
            raise ArgError(self._t(f"unknown file '{name}'. available: {self.only}", f"知らないファイルです: '{name}'。使えるのは {self.only}"))
        if must_exist and not os.path.isfile(real):
            hint = self._t("use splog_list_files to see the files", "splog_list_files でファイルを確かめてください")
            raise ArgError(self._t(f"file not found: '{name}' ({hint})", f"ファイルがありません: '{name}'（{hint}）"))
        return real

    def visible_files(self, include_inputs=False, pattern="*"):
        exts = DATA_EXT + (INPUT_EXT if include_inputs else ())
        out, more = [], False
        if self.only is not None:
            cands = [os.path.join(self.root, f) for f in self.only]
        else:
            cands = []
            for d, dirs, files in os.walk(self.root):
                dirs[:] = sorted(x for x in dirs if not x.startswith("."))
                for f in sorted(files):
                    cands.append(os.path.join(d, f))
                if len(cands) > 20 * MAX_LIST:
                    more = True
                    break
        for p in cands:
            r = self.rel(p)
            if not r.lower().endswith(exts) or not fnmatch.fnmatch(r, pattern) or not os.path.isfile(p):
                continue
            if len(out) >= MAX_LIST:
                more = True
                break
            st = os.stat(p)
            out.append({"file": r, "bytes": st.st_size,
                        "modified": time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime(st.st_mtime))})
        return out, more

    # ---- running splog
    def run(self, args):
        env = dict(os.environ, SPLOG_LANG=self.lang)
        t0 = time.perf_counter()
        try:
            p = subprocess.run([self.splog, *args], stdin=subprocess.DEVNULL, capture_output=True, timeout=self.timeout, env=env)
        except FileNotFoundError:
            raise ToolError(self._t(f"splog executable not found: {self.splog}", f"splog の実行ファイルがありません: {self.splog}"))
        except subprocess.TimeoutExpired:
            raise ToolError(self._t(f"splog took longer than {self.timeout} s", f"splog が {self.timeout} 秒で終わりませんでした"))
        ms = (time.perf_counter() - t0) * 1000
        return p.returncode, p.stdout.decode("utf-8", "replace").strip(), p.stderr.decode("utf-8", "replace").strip(), ms

    def hide_root(self, text):
        """Removes the data folder's absolute path from tool output (also in its JSON-escaped form)."""
        for base in {self.root, os.path.abspath(self.root)}:
            for sep in ("/", os.sep):
                pre = base + sep
                text = text.replace(pre, "")
                text = text.replace(json.dumps(pre)[1:-1], "")
        return text

    # ---- tools
    def call(self, name, a):
        """Returns (text, is_error)."""
        a = a or {}
        if not isinstance(a, dict):
            raise ToolError("arguments must be an object")
        if name == "splog_list_files":
            pat = a.get("pattern") or "*"
            files, more = self.visible_files(bool(a.get("include_inputs")), pat)
            res = {"files": files, "count": len(files)}
            if more:
                res["truncated"] = True
                res["note"] = self._t(f"only the first {MAX_LIST} matches; narrow pattern", f"先頭の {MAX_LIST} 件だけ。pattern で絞ってください")
            return json.dumps(res, ensure_ascii=False), False
        if name == "splog_info":
            args = ["info", self.resolve(a.get("file"))]
        elif name == "splog_summary":
            te = max(1, min(50, to_int(a, "top_events", 20)))
            mg = max(0, min(100000, to_int(a, "merge_gap", 0)))
            args = ["summary", self.resolve(a.get("file")), "--top-events", str(te), "--merge-gap", str(mg)]
            # detection channels (opt-in, same as the CLI; without them the output is byte-identical to before)
            bl = a.get("baseline")
            if bl not in (None, ""):
                if not isinstance(bl, str):
                    raise ArgError("baseline must be a file name (a string)")
                args += ["--baseline", self.resolve(bl)]   # the same path rules as every other file: inside --root (and --files)
            if flag(a, "plateaus"):
                args.append("--plateaus")
            if flag(a, "drift"):
                args.append("--drift")
        elif name == "splog_compare":
            args = ["compare", self.resolve(a.get("file_a")), self.resolve(a.get("file_b"))]
            if flag(a, "strict"):
                args.append("--strict")
        elif name == "splog_zoom":
            if "count" not in a and "end" in a:
                raise ArgError("count is required: the number of points (there is no end argument; count = end - start)")
            st, cnt = to_int(a, "start"), to_int(a, "count")
            if st < 0 or cnt < 1 or cnt > MAX_ZOOM:
                raise ArgError(f"start must be >= 0 and count must be 1..{MAX_ZOOM} (got start={st}, count={cnt}). Zoom into a smaller window.")
            args = ["zoom", self.resolve(a.get("file")), "--start", str(st), "--count", str(cnt)]
        elif name == "splog_check":
            return self.check(a)
        elif name == "splog_verify":
            args = ["verify", self.resolve(a.get("file"))]
            ex = a.get("expect")
            if ex not in (None, ""):
                ex = str(ex).strip()
                if not re.fullmatch(r"[0-9A-Fa-f]{64}", ex):
                    raise ArgError("expect must be a SHA-256 in hex (64 characters)")
                args += ["--expect", ex]
            tol = a.get("tolerance")
            if tol not in (None, ""):
                if not re.fullmatch(r"[0-9.]+(ns|us|ms|s|min|h)?", str(tol)):
                    raise ArgError("tolerance must look like 500ms, 2s or 1min")
                args += ["--tolerance", str(tol)]
            n = to_int(a, "list", 20)
            args += ["--list", str(max(0, min(MAX_VERIFY_LIST, n)))]
            vk = a.get("verify_key")
            if vk not in (None, ""):
                if not str(vk).strip().lower().endswith(".pub"):
                    raise ArgError("verify_key must be a public key file (.pub)")
                args += ["--verify-key", self.resolve(vk, check_only=False)]
        elif name == "splog_encode" and self.allow_write:
            return self.encode(a)
        else:
            raise ArgError(f"unknown tool {name}")
        rc, out, err, ms = self.run(args)
        # exit code 1 (truncated/corrupt), 3 (compare --strict mismatch), 4 (verify partial) and 5 (verify nonconforming)
        # still print JSON; only 2 is an error
        if rc == 2 or not out:
            raise ToolError(self.hide_root(f"splog failed (rc={rc}): {err[:500]}"))
        return self.hide_root(out), False

    def check(self, a):
        idx = a.get("indexes")
        if idx is None:
            for k in ("indices", "index", "points", "idx"):
                if k in a:
                    raise ArgError(f"the key is indexes (not {k}): a list of 1..{MAX_CHECK} integers")
        if isinstance(idx, int) and not isinstance(idx, bool):
            idx = [idx]
        if not isinstance(idx, list) or not idx or len(idx) > MAX_CHECK:
            raise ArgError(f"indexes must be a list of 1..{MAX_CHECK} integers")
        try:
            if any(isinstance(i, bool) for i in idx):
                raise ValueError
            want = sorted({int(i) for i in idx})
        except (TypeError, ValueError):
            raise ArgError("indexes must be integers")
        if want[0] < 0:
            raise ArgError("indexes must be >= 0")
        path = self.resolve(a.get("file"))
        got = {}
        i = 0
        while i < len(want):            # one zoom per cluster of indexes that fits in MAX_ZOOM points
            j = i
            while j + 1 < len(want) and want[j + 1] - want[i] < MAX_ZOOM:
                j += 1
            st, cnt = want[i], want[j] - want[i] + 1
            rc, out, err, ms = self.run(["zoom", path, "--start", str(st), "--count", str(cnt), "--json"])
            if rc == 2 or not out:
                raise ToolError(self.hide_root(f"splog failed (rc={rc}): {err[:500]}"))
            for r in json.loads(out).get("rows", []):
                got[r[0]] = r
            i = j + 1
        pts, bad = [], []
        for k in want:
            r = got.get(k)
            if r is None:
                bad.append(k)
            else:
                pts.append({"index": k, "value": r[1], "is_anomaly": r[-1]})
        res = {"file": a.get("file"), "points": pts, "unreadable": bad}
        return json.dumps(res, ensure_ascii=False), False

    def encode(self, a):
        src = self.resolve(a.get("input"))
        outn = a.get("output")
        if not isinstance(outn, str) or not outn.strip().lower().endswith(".splg"):
            raise ToolError(self._t("output must be a .splg file name", "output は .splg のファイル名にしてください"))
        dst = self.resolve(outn, must_exist=False, check_only=False)
        if os.path.exists(dst) and not a.get("overwrite"):
            raise ToolError(self._t(f"'{outn}' already exists; pass overwrite=true to replace it", f"'{outn}' は既にあります。上書きするなら overwrite=true を付けてください"))
        if os.path.normcase(dst) == os.path.normcase(src):
            raise ToolError(self._t("input and output are the same file", "入力と出力が同じファイルです"))
        if not os.path.isdir(os.path.dirname(dst)):
            raise ToolError(self._t("the output folder does not exist", "出力先のフォルダがありません"))
        args = ["encode", src, dst]
        for k, opt in (("column", "--column"), ("time_column", "--time-column"), ("period", "--period"), ("start", "--start"),
                       ("unit", "--unit"), ("name", "--name"), ("type", "--type")):
            v = a.get(k)
            if v not in (None, ""):
                args += [opt, str(v)]
        if a.get("type"):
            args += ["--format", "raw"]
        for k, opt in (("allow_lossy", "--allow-lossy"), ("allow_missing", "--allow-missing")):
            if a.get(k):
                args.append(opt)
        rc, out, err, ms = self.run(args)
        text = self.hide_root("\n".join(x for x in (out, err) if x))
        if rc != 0:
            return text or f"splog encode failed (rc={rc})", True
        if self.only is not None:
            self.only = sorted(set(self.only) | {self.rel(dst)})
        return text, False

    # ---- error hints
    def hint(self, name, args):
        """How to call the tool correctly: unknown argument names and one or more correct calls (with visible file names)."""
        defs = {t["name"]: t for t in tool_defs(self.lang, self.only, self.allow_write)}
        if name not in defs:
            return self._t(f"\nhint: the tools are {', '.join(sorted(defs))}", f"\nヒント: ツールは {', '.join(sorted(defs))}")
        props = defs[name]["inputSchema"].get("properties", {})
        req = defs[name]["inputSchema"].get("required", [])
        extra = sorted(k for k in (args if isinstance(args, dict) else {}) if k not in props)
        lines = []
        if extra:
            lines.append(self._t(f"unknown argument(s) {', '.join(extra)}; the arguments are {', '.join(props)} (required: {', '.join(req) or 'none'})",
                                 f"知らない引数 {', '.join(extra)}。引数は {', '.join(props)}（必須: {', '.join(req) or 'なし'}）"))
        files = None
        if self.only:
            files = self.only
        lines.append(self._t("correct call: ", "正しい呼び方の例: ") + example_text(name, files))
        return "\n" + self._t("hint: ", "ヒント: ") + "\n".join(lines)

    # ---- prompts
    def prompts(self):
        return [{
            "name": "splog_investigate",
            "title": self._t("Investigate a log", "ログを調べる"),
            "description": self._t("Find anomalies, failures and damaged parts in one or two splog logs, with evidence.",
                                   "1〜2 本の splog ログから、異常・故障の前兆・壊れた箇所を根拠つきで探す。"),
            "arguments": [
                {"name": "files", "description": self._t("file name(s), comma-separated", "ファイル名（カンマ区切り）"), "required": True},
                {"name": "question", "description": self._t("what to find out (optional)", "知りたいこと（任意）"), "required": False},
            ],
        }]

    def get_prompt(self, name, args):
        if name != "splog_investigate":
            raise KeyError(name)
        files = (args or {}).get("files") or ""
        q = (args or {}).get("question") or self._t(
            "Find where anomalies or signs of failure appear, what is happening, and the raw data that supports it. Report file health too.",
            "異常や故障の前兆が出ている区間と、起きている現象を特定し、根拠となる生データの範囲を示してください。ファイルの健全性も報告してください。")
        text = self.instructions + "\n\n---\n\n" + self._t(f"Files: {files}\n\n{q}", f"対象のファイル: {files}\n\n{q}")
        return {"description": self.prompts()[0]["description"],
                "messages": [{"role": "user", "content": {"type": "text", "text": text}}]}

    # ---- JSON-RPC
    def handle(self, msg):
        """Returns a response dict, or None for notifications."""
        if not isinstance(msg, dict) or msg.get("jsonrpc") != "2.0" or not isinstance(msg.get("method"), str):
            if isinstance(msg, dict) and "id" in msg and "method" not in msg:
                return None   # a response to something we never sent; ignore
            return err_resp(msg.get("id") if isinstance(msg, dict) else None, -32600, "Invalid Request")
        mid, method, params = msg.get("id"), msg["method"], msg.get("params") or {}
        is_note = "id" not in msg
        try:
            if method == "initialize":
                req = params.get("protocolVersion")
                ver = req if req in PROTOCOL_VERSIONS else PROTOCOL_VERSIONS[0]
                res = {"protocolVersion": ver,
                       "capabilities": {"tools": {"listChanged": False}, "prompts": {"listChanged": False}},
                       "serverInfo": {"name": "splog", "title": "splog", "version": VERSION}}
                if self.instructions:
                    res["instructions"] = self.instructions
            elif method == "ping":
                res = {}
            elif method == "tools/list":
                enum = None
                if self.only is not None:
                    enum = self.only
                res = {"tools": tool_defs(self.lang, enum, self.allow_write)}
            elif method == "tools/call":
                name = params.get("name")
                args = params.get("arguments") or {}
                try:
                    text, is_err = self.call(name, args)
                except ArgError as e:
                    text, is_err = f"error: {e}" + self.hint(name, args), True
                except ToolError as e:
                    text, is_err = f"error: {e}", True
                except (TypeError, ValueError) as e:
                    text, is_err = f"error: bad arguments: {e}" + self.hint(name, args), True
                res = {"content": [{"type": "text", "text": text}], "isError": is_err}
            elif method == "prompts/list":
                res = {"prompts": self.prompts()}
            elif method == "prompts/get":
                try:
                    res = self.get_prompt(params.get("name"), params.get("arguments"))
                except KeyError:
                    return None if is_note else err_resp(mid, -32602, f"unknown prompt: {params.get('name')}")
            elif method == "resources/list":
                res = {"resources": []}
            elif method == "resources/templates/list":
                res = {"resourceTemplates": []}
            elif method.startswith("notifications/"):
                return None
            else:
                return None if is_note else err_resp(mid, -32601, f"Method not found: {method}")
        except Exception as e:   # never let one bad request kill the server
            return None if is_note else err_resp(mid, -32603, f"Internal error: {type(e).__name__}: {e}")
        return None if is_note else {"jsonrpc": "2.0", "id": mid, "result": res}

    def serve(self, inp, out):
        for line in inp:
            line = line.strip()
            if not line:
                continue
            try:
                msg = json.loads(line.decode("utf-8") if isinstance(line, bytes) else line)
            except (ValueError, UnicodeDecodeError):
                send(out, err_resp(None, -32700, "Parse error"))
                continue
            if isinstance(msg, list):   # JSON-RPC batch (allowed by protocol 2025-03-26)
                rs = [r for r in (self.handle(m) for m in msg) if r is not None]
                if rs:
                    send(out, rs)
            else:
                r = self.handle(msg)
                if r is not None:
                    send(out, r)


def err_resp(mid, code, message):
    return {"jsonrpc": "2.0", "id": mid, "error": {"code": code, "message": message}}


def send(out, obj):
    out.write(json.dumps(obj, ensure_ascii=False).encode("utf-8") + b"\n")
    out.flush()


def find_splog(cli):
    if cli:
        return cli
    if os.environ.get("SPLOG_BIN"):
        return os.environ["SPLOG_BIN"]
    exe = "splog.exe" if os.name == "nt" else "splog"
    for d in (HERE, os.path.join(HERE, ".."), os.path.join(HERE, "..", "build"), os.path.join(HERE, "..", "build", "Release"), os.path.join(HERE, "..", "bin")):
        p = os.path.join(d, exe)
        if os.path.isfile(p):
            return os.path.abspath(p)
    return shutil.which("splog") or exe


def main(argv=None):
    ap = argparse.ArgumentParser(description="splog MCP server (stdio)")
    ap.add_argument("--root", default=os.environ.get("SPLOG_MCP_ROOT", os.getcwd()), help="data folder (default: current folder)")
    ap.add_argument("--splog", default=None, help="path to the splog executable (default: SPLOG_BIN, next to this script, ../build, PATH)")
    ap.add_argument("--allow-write", action="store_true", help="enable splog_encode (writes new .splg files inside --root)")
    ap.add_argument("--lang", choices=["en", "ja"], default=None, help="language of descriptions and instructions")
    ap.add_argument("--files", default=None, help="comma-separated file names (relative to --root); only these are visible")
    ap.add_argument("--timeout", type=int, default=300, help="seconds per splog call")
    a = ap.parse_args(argv)
    if not os.path.isdir(a.root):
        sys.stderr.write(f"splog_mcp: --root is not a folder: {a.root}\n")
        return 2
    only = [f.strip().replace("\\", "/") for f in a.files.split(",") if f.strip()] if a.files else None
    srv = Server(find_splog(a.splog), a.root, pick_lang(a.lang), a.allow_write, only, a.timeout)
    sys.stderr.write(f"splog_mcp {VERSION}: root={srv.root} splog={srv.splog} lang={srv.lang} write={'on' if a.allow_write else 'off'}\n")
    sys.stderr.flush()
    try:
        srv.serve(sys.stdin.buffer, sys.stdout.buffer)
    except (KeyboardInterrupt, BrokenPipeError):
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
