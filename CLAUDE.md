# CLAUDE.md

## 動作環境

- Windows 11（64bit）
- MSVC cl.exe（Visual Studio 2022 または Build Tools 2022）
- 管理者権限不要（CPU 温度の表示を除く）
- CPU 温度を表示するには、PawnIO ドライバ（`winget install namazso.PawnIO`）の導入と、sysmeters の管理者権限での起動が必要
  - PawnIO のデバイスは SYSTEM と管理者しか開けず、通常権限では `ERROR_ACCESS_DENIED` になる

## ビルド方法

```powershell
# 依存ライブラリの取得（初回のみ）
pwsh.exe scripts/fetch-deps.ps1

# ビルド（デバッグ）
task build

# クリーン
task clean

# リリースビルド（zip パッケージ）
task release
```

ビルド出力先：`out/sysmeters.exe`

## 実装上の注意点

- `docs/screenshot.png` を差し替える際は、グローバル IP アドレスがマスクされていることを必ず確認する
- Claude Code のレートリミット使用率は、アカウントごとの OAuth トークンで取得する
  - メイン：`~/.claude/.credentials.json`
  - サブ：設定の `config_dir` 直下の `.credentials.json`
- statusline 連携は、`session_id` ごとの前回値から変わった値だけを新しい観測として採る
  - 初めて見る `session_id` の値は、古い値かを判断できないため、基準として記録するだけにする
  - 待機中のセッションは、最後に受けた古い使用率を新しい `_ts` で書き続けるため、`_ts` だけでは鮮度を判定できない
  - 使用率の増減を問わず、変化の有無で判定する（リセット権を使うと、`resets_at` が変わらないまま使用率が下がる）
- ソース修正をリビルドした後、AI は確認なしで稼働中の `out/sysmeters.exe` を停止する
  - 停止の例：`taskkill //IM sysmeters.exe //F`
  - 停止後、新しいバイナリで再起動する
  - 理由：修正の効果を画面上で即座に確認できる状態を保つため

## 参考

- README.md
- constitution.md
- spec.md
- docs/gui-regression-test.md
