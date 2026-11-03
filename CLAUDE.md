# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## 動作環境

- Windows 11（64bit）
- MSVC cl.exe（Visual Studio 2022 または Build Tools 2022）
- 管理者権限不要
- CPU 温度を表示するには PawnIO ドライバのインストールが必要（`winget install namazso.PawnIO`）

## ビルドコマンド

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

## アーキテクチャ

### データフロー

```
WM_TIMER (1s) → Collectors → Metrics → Renderer → Direct2D → Window
```

- CPU/Mem/Disk/Net/GPU：メインスレッドで同期取得（軽量）
- Claude API：バックグラウンドスレッドで非同期取得（WinHTTP）

### 主要技術

- **描画**：Direct2D + DirectWrite
- **CPU/Disk/Net**：PDH（Performance Data Helper）
- **GPU/VRAM**：NVML を `LoadLibrary` で動的ロード（GPU なしでも動作）
- **CPU 温度**：PawnIO ドライバ（`\\.\PawnIO`）経由の直接読み取り（Intel は MSR、AMD は SMN。管理者権限不要）
- **Claude API**：WinHTTP + OAuth トークン（`~/.claude/.credentials.json`）
- **設定**：TOML（toml11 シングルヘッダ）
- **JSON**：nlohmann/json シングルヘッダ

## 実装上の注意点

- `docs/screenshot.png` を差し替える際は、グローバル IP アドレスがマスクされていることを必ず確認する
- ソース修正後にリビルドした場合、AI は稼働中の `out/sysmeters.exe` を `taskkill //IM sysmeters.exe //F` 等で停止し、新しいバイナリで再起動する。ユーザに確認を取る必要はない。修正の効果を画面上で即座に確認できる状態を保つため

## 参考

@README.md
