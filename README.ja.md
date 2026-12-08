# splog

**異常の索引つき・完全可逆の時系列ログ**
[English](README.md)

splog は、センサーや計測器、設備監視の数値の時系列を、小さなファイルに保存します。ファイルの中身は 2 つに分かれます。

- **本線（ストリーム A）:** ふつうの点です。差分をとって zstd で圧縮します。
- **異常の索引（ストリーム B）:** 頑健な検出器が「目立つ」と判断した点と、その位置です。

「どこが普通と違うか」は、本線を展開せずに、索引とブロックヘッダだけを読んで答えられます。値は、NaN・±0・±Inf も含めて、常にビット単位で元に戻ります。検出器が決めるのは、点をどちらに入れるかだけです。値そのものは変えません。

容量は、差分＋バイトシャッフル＋zstd とほぼ同じです（±1% 程度）。0 落ちやレール値のような張り付き値のスパイクは、これより小さくなります。つまり、異常の索引はほぼ容量なしで付きます。

## 入手

Releases から、Windows・Linux・macOS 用の実行ファイルを入手できます。ソースからも作れます。必要なのは CMake 3.16 以上と、C++17 のコンパイラ（GCC、Clang、MSVC）だけです。zstd は同梱しています。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure   # 任意
```

テストには Python 3 が必要です。Python のテストの多くは numpy も使います（`pip install numpy`）。MCP のテストは、`mcp` パッケージがあればそれも使います。numpy が無いときに動くのは、C++ のテストと、実データ報告の回帰テスト（`field`）だけです。

CMake を使わない場合は、`scripts/build_unix.sh`（Linux・macOS）か `scripts\build_win_clang.bat`（Windows の LLVM clang）で作れます。

## 使い方

```sh
splog encode 温度ログ.csv 温度ログ.splg          # 時刻の列と単位は自動で判定
splog summary 温度ログ.splg                       # 健全性、異常の統計と位置（JSON）
splog zoom 温度ログ.splg --center 12345 --window 20
splog decode 温度ログ.splg --out 戻し.csv          # CSV の文字列と同じ値に戻る
```

- **値は既定で無損失です。** `23.45` のような小数は「整数 × 10^-d」で持ちます。値が変わる変換は、既定では拒否します（終了コード 3）。対象は float64 から float32 への変換と、int32 に収まらない桁の小数です。`--allow-lossy` を付けたときだけ変換し、変わった点の数と最大の絶対誤差をファイルに記録します。
- **欠損値**（空欄・NaN・NA）は、既定ではエラーです。`--allow-missing` を付けると NaN として格納します。データの途中の空行も欠損として数え、黙って飛ばしません。欠損の点は本線に入れず、`summary` の `missing_runs` に、区間とその直前・直後の水準を出します。
- **時間軸:** 時刻の列から、開始時刻と周期（間隔の中央値）を求めます。`--start` や `--period 5min|360Hz` で指定もできます。時刻の飛びは、その点の実際の時刻を最大 4 箇所まで記録します。そのため、表示する時刻はずれません。
- 位置はすべて 0 始まりの index で、区間は半開区間 `[start, end)` です。時間軸があれば、`*_time` と `duration_s` も出します。
- **時刻の順序と封印（形式 v5）:** `--keep-time` を付けると、開始時刻と周期だけでなく全点の時刻をそのまま保存します。`--seal` を付けると、さらにファイルの SHA-256 と時刻の順序の統計を封印として書き、ファイルの SHA-256 を表示します。どちらも「時刻の順を乱している最少の点」（遅れた点と、時計の化けなどで先走った点）を証人として持ち、`splog verify` が 1 回の走査で確かめて、乱れた点の数と遅れの大きさを報告します。封印が示すのは「ファイルが自己矛盾していない」ことです。後から差し替えられていないことを示すには、表示された SHA-256 を書き手が変えられない場所（署名・タイムスタンプ・チケット・Git など）に残し、`splog verify --expect <sha256>` で照合します。時計そのものが正しかったかは分かりません。
- Windows でも、日本語や空白を含むパスを扱えます。
- **メッセージの言語:** エラーや報告のメッセージは、既定では英語です。環境変数 `SPLOG_LANG=ja` を設定すると日本語になります。`SPLOG_LANG` が無いときは、ロケール（`LC_ALL` / `LC_MESSAGES` / `LANG` が `ja` で始まる、または Windows の表示言語が日本語）から決めます。`SPLOG_LANG=en` で英語に固定できます。JSON の出力は言語によらず同じです。

詳しくは [docs/CLI.md](docs/CLI.md)（JSON の項目）と [docs/FORMAT.md](docs/FORMAT.md)（ファイル形式）を見てください。

## AI アシスタントから使う（MCP）

`mcp/splog_mcp.py` は MCP サーバーです。Claude Desktop や Claude Code などの MCP クライアントから、splog のログを直接調べられます。まず全体像を見て、必要な箇所だけ正確な値を読む、という使い方になります。Python のファイル 1 つで、ほかのパッケージは要りません。既定では読むだけで、指定したフォルダの中のファイルしか開きません。

```sh
claude mcp add splog -- python /path/to/splog/mcp/splog_mcp.py --root /path/to/logs
```

Claude Desktop の設定とオプションは [docs/MCP.md](docs/MCP.md) を見てください（`--lang ja` で説明文が日本語になります）。

## 制限

- 1 ファイルに 1 系列です。
- 値は int32 か float32 で持ちます。
- 検出器が拾うのは、局所の水準から外れた点です（スパイク、ステップ、ドロップアウト、張り付き値）。形やリズムだけの変化は見えません（ゆるやかなドリフト、少し早いだけの拍など）。

## ライセンス

MIT です。同梱の zstd は BSD ライセンスです（[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)）。
