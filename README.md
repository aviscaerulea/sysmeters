# sysmeters

[![日本語](https://img.shields.io/badge/lang-日本語-red)](README.md)
[![English](https://img.shields.io/badge/lang-English-blue)](README.en.md)
[![Release](https://img.shields.io/github/v/release/aviscaerulea/sysmeters)](https://github.com/aviscaerulea/sysmeters/releases/latest)
[![License](https://img.shields.io/github/license/aviscaerulea/sysmeters)](LICENSE)
[![Build](https://github.com/aviscaerulea/sysmeters/actions/workflows/release.yml/badge.svg)](https://github.com/aviscaerulea/sysmeters/actions/workflows/release.yml)

PC の負荷と Claude Code のレートリミット使用状況を、1 つの小さなウィンドウに常時表示する Windows 11 用のモニタです。

![sysmeters](docs/screenshot.png)

## 機能

- CPU と GPU：使用率の推移と温度を、負荷の高いプロセス名とともに表示する
- メモリ：RAM と VRAM の使用率と使用量を表示する
- ディスク：読み書きの速度、使用量、温度、書き込み量をドライブ別に表示する
- ネットワーク：送受信の速度とグローバル IP アドレスを表示する
- Claude Code：5 時間枠（5h）と 7 日枠（7d）の使用率とリセット時刻を、2 アカウントまで表示する
- 警告：主な監視項目が閾値を超えたとき、表示色、警告音、Toast 通知で知らせる
- リセット通知：Claude Code の 5 時間枠のリセット時刻を過ぎたとき、Toast 通知と専用の音で知らせる
- 次の枠の自動開始（nudge）：有効にすると、リセット後に利用が始まっていないとき、`claude.exe` を起動して次の枠を開始する
- 表示の調整：表示する項目をドライブ単位まで選べ、全体を縮小するコンパクト表示にも切り替えられる

### 表示項目の選択

必要な項目だけを残して、ウィンドウを小さくできます。次の図は、CPU と Claude だけを表示した例です。

![表示項目を絞った例](docs/screenshot-selective.png)

### Claude Code の表示

2 つのアカウントを使い分けている場合は、両方の使用状況を縦に並べて表示できます。使用率に加えて、使うペースが速すぎないかも確認できます。

![Claude マルチアカウント表示](docs/claude_multi_account.png)

### 警告の通知

ゲームやプレゼンなどのフルスクリーンアプリを主モニタで実行している間は、温度の警告を除き、通知と警告音を自動で止めます。

![Toast 通知](docs/toast.png)

### 外部との通信

sysmeters が通信する相手は、次の 3 つだけです。利用者の情報を開発者へ送ることはありません。

| 通信先 | 目的 |
|---|---|
| Anthropic の API | Claude Code の使用状況とプラン名を取得する |
| `checkip.amazonaws.com` | グローバル IP アドレスを取得する |
| GitHub の API | 新しいバージョンがあるかを確認する（`[update]` の設定で止められる） |

使用状況の取得には、Claude Code がログイン時に PC へ保存した認証情報を使います。認証情報は Anthropic の API にだけ送り、ログやキャッシュには残しません。

## インストール

### 動作要件

- Windows 11（64bit）
- 管理者権限は不要（CPU 温度の表示を除く）
- CPU 温度を表示するには、**PawnIO ドライバ**（`winget install namazso.PawnIO`）の導入と、sysmeters の管理者権限での起動が必要
- GPU と VRAM の監視には、NVIDIA 製の GPU が必要（ない場合は `N/A` と表示）
- Claude Code の使用状況を表示するには、`claude auth login` でのログインが必要

### 手順

#### リリースの ZIP から

[リリースページ](https://github.com/aviscaerulea/sysmeters/releases/latest)の ZIP をダウンロードします。次に任意のディレクトリへ展開します。

更新するときに同じ場所へ展開する場合は、`sysmeters.local.toml` を上書きしないでください。ZIP には空の `sysmeters.local.toml` が入っているため、上書きすると自分で書いた設定が消えます。

#### Scoop から

[Scoop](https://scoop.sh/) でインストールできます。

```powershell
scoop bucket add aviscaerulea https://github.com/aviscaerulea/scoop-bucket
scoop install sysmeters
```

#### アンインストール

アンインストールしても、次の設定とキャッシュは残ります。不要であれば手動で削除してください。

- `HKEY_CURRENT_USER\Software\sysmeters`（タスクトレイメニューで切り替えた設定など）
- `HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Run` の `sysmeters` 値
  - スタートアップ登録を ON にすると作成
- `%LOCALAPPDATA%\sysmeters`（Claude Code の使用状況キャッシュ）
- Scoop でインストールしたときの設定ファイル
  - `scoop uninstall -p sysmeters` でアンインストールすると、同時に削除できる

## 使い方

Scoop でインストールしたときは、完了と同時に起動します。以降は `sysmeters` コマンドでも起動できます。

ZIP を展開したときは、展開先の `sysmeters.exe` を実行します。付属ファイルは実行ファイルと同じディレクトリから読み込むため、展開したファイルは分けずにまとめて置いてください。

起動すると、タスクトレイ（通知領域）にアイコンを表示します。左クリックでウィンドウを手前に表示し、右クリックでメニューを開きます。主なメニュー項目は次のとおりです。

| メニュー項目 | できること |
|---|---|
| 常に最前面に表示 | ほかのウィンドウに隠れないようにする |
| 表示項目 | 表示する項目とドライブを選ぶ（隠した項目の警告は続く） |
| コンパクト表示 | 全体を縮小して表示する |
| Toast 通知 | 警告の Toast 通知の ON/OFF を切り替える |
| 5h リセット通知 | 5 時間枠のリセットを知らせる通知の ON/OFF を切り替える |
| フルスクリーン時は通知しない | 主モニタでフルスクリーンアプリを実行している間、通知と警告音を止める（初期設定では温度の警告を除く） |
| 常に警告通知を有効にする | フルスクリーン中も知らせる警告を選ぶ |
| スタートアップ登録 | Windows の起動時に自動で起動する |
| 設定ファイル | `sysmeters.toml` を開く |

Claude Code の表示は、次のように読み取ります。

| 表示 | 意味 |
|---|---|
| バー上の緑の縦線 | 期間全体で均等に使った場合の、現時点での使用率 |
| バーの濃い部分 | 直近の一定時間に増えた使用率 |
| 黄色の使用率 | 均等なペースを超えている |
| 赤色の使用率 | ペースを大きく超えたか、100% に達した |
| 5h バーの右の数字 | 7 日枠のリセットまでに使える 5 時間枠の残り回数 |
| 7d バーの左端の時間 | 均等なペースに戻るまでの時間 |
| 7d バーの下の細いバー | 上位モデル（Fable など）専用枠の使用率 |
| Sessions の左の時刻 | 表示中の使用率を取得した時刻 |
| `Err` | 使用状況を取得できていない |
| `Logout` | ログインしていない |

## 設定

`sysmeters.toml` で、外観や警告の閾値などを変更できます。すべての項目の説明は、このファイルのコメントにあります。変更は、sysmeters を起動し直すと反映されます。

> [!TIP]
> 設定は `sysmeters.toml` を直接編集せず、同じディレクトリの `sysmeters.local.toml` に、変更する項目だけを書くのがお勧めです。こちらの値が優先され、バージョンアップで `sysmeters.toml` が更新されても設定が残ります。

| セクション | 内容 |
|---|---|
| `[window]` | 初期表示位置とウィンドウ幅 |
| `[color]` | 背景色、グラフ色、バー色 |
| `[threshold]` | 警告の閾値、警告音の有効/無効 |
| `[claude]` | 使用状況の取得間隔、nudge の有効化、リセット通知の条件 |
| `[claude_sub]` | 2 つ目のアカウントの有効化と設定ディレクトリ |
| `[topproc]` | 負荷の高いプロセス名を表示する条件 |
| `[update]` | 起動時に新しいバージョンを確認するか |

2 つ目のアカウントを表示する最小例です。`config_dir` には、そのアカウントが使う設定ディレクトリの絶対パスを指定します。

```toml
[claude_sub]
enable     = true
config_dir = "C:\\Users\\xxx\\.claude-sub"
```

Claude Code の statusline（画面下部の状態表示）と連携すると、使用率の変化を応答のたびに反映できます。連携するには、Claude Code の `settings.json` に次のように指定します。この指定では、statusline の表示は空になります。

```json
"statusLine": { "type": "command", "command": "sysmeters --statusline" }
```

ZIP を展開して使う場合は、`sysmeters` の代わりに展開先の `sysmeters.exe` を絶対パスで指定します。自作の statusline スクリプトがある場合は、受け取った入力をそのまま `sysmeters --statusline` の標準入力へ渡してください。

## 制限事項

- ウィンドウを動かした位置は保存せず、次に起動したときは設定ファイルの `[window]` で指定した位置に表示する
- ディスクは固定ドライブだけを最大 8 台まで表示し、Google ドライブなどの仮想ドライブは表示しない
- ディスクの温度と書き込み量は、NVMe SSD でだけ表示する
- statusline 連携は Pro / Max プランでだけ使え、上位モデル専用枠と超過料金は即時反映の対象外とする
- statusline 連携では、Claude Code のセッションを始めた直後の値は反映せず、次に値が変わったときから反映する
