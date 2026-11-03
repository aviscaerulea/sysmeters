# CLAUDE.md

## 動作環境

- Windows 11（64bit）
- MSVC cl.exe（Visual Studio 2022 または Build Tools 2022）
- 管理者権限不要
- CPU 温度を表示するには PawnIO ドライバのインストールが必要（`winget install namazso.PawnIO`）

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
- ソース修正をリビルドした後、AI は確認なしで稼働中の `out/sysmeters.exe` を停止する
  - 停止の例：`taskkill //IM sysmeters.exe //F`
  - 停止後、新しいバイナリで再起動する
  - 理由：修正の効果を画面上で即座に確認できる状態を保つため

## 参考

- README.md
