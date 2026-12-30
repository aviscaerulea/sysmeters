# sysmeters

[![日本語](https://img.shields.io/badge/lang-日本語-red)](README.md)
[![English](https://img.shields.io/badge/lang-English-blue)](README.en.md)
[![Release](https://img.shields.io/github/v/release/aviscaerulea/sysmeters)](https://github.com/aviscaerulea/sysmeters/releases/latest)
[![License](https://img.shields.io/github/license/aviscaerulea/sysmeters)](LICENSE)
[![Build](https://github.com/aviscaerulea/sysmeters/actions/workflows/release.yml/badge.svg)](https://github.com/aviscaerulea/sysmeters/actions/workflows/release.yml)

A monitor for Windows 11 that keeps your PC's load and Claude Code rate limit usage visible in one small window.

![sysmeters](docs/screenshot.png)

## Features

- CPU and GPU: Shows usage over time and temperature, along with the name of the busiest process
- Memory: Shows RAM and VRAM usage as a percentage and an amount
- Disk: Shows read/write speed, space used, temperature, and write volume per drive
- Network: Shows send/receive speed and the global IP address
- Claude Code: Shows usage and reset times of the 5-hour (5h) and 7-day (7d) windows for up to two accounts
- Warnings: When a key monitored item exceeds its threshold, alerts you with color, an alert sound, and a Toast notification
- Reset notification: When the reset time of the Claude Code 5-hour window passes, notifies you with a Toast and a dedicated sound
- Automatic window start (nudge): If enabled, when Claude Code has not been used since a reset, launches `claude.exe` to start the next window
- Display adjustment: Lets you choose which items to show, down to individual drives, and switch to a compact mode that shrinks the whole display

### Choosing Display Items

You can keep only the items you need and make the window smaller. The figure below shows only CPU and Claude.

![Example with display items narrowed down](docs/screenshot-selective.png)

### Claude Code Display

If you use two accounts, you can show the usage of both, stacked vertically. Besides the usage itself, you can see whether you are consuming it too quickly.

![Claude multi-account display](docs/claude_multi_account.png)

### Warning Notifications

Notifications and alert sounds, except for temperature warnings, stop automatically while a fullscreen application, such as a game or a presentation, is running on the primary monitor.

![Toast notification](docs/toast.png)

### External Communication

sysmeters communicates only with the following three destinations. It never sends your information to the developer.

| Destination | Purpose |
|---|---|
| Anthropic API | Fetches Claude Code usage and the plan name |
| `checkip.amazonaws.com` | Fetches the global IP address |
| GitHub API | Checks for a new version (can be turned off in the `[update]` settings) |

Fetching usage relies on the credentials that Claude Code saved on your PC when you logged in. The credentials are sent only to the Anthropic API and are not kept in logs or caches.

## Installation

### Requirements

- Windows 11 (64-bit)
- Administrator privileges are not required, except for displaying CPU temperature
- Displaying CPU temperature requires installing the **PawnIO driver** (`winget install namazso.PawnIO`) and running sysmeters as administrator
- Monitoring GPU and VRAM requires an NVIDIA GPU (shows `N/A` without one)
- Displaying Claude Code usage requires being logged in via `claude auth login`

### Steps

#### From the release ZIP

Download the ZIP from the [releases page](https://github.com/aviscaerulea/sysmeters/releases/latest). Then extract it into any directory.

When updating by extracting into the same directory, do not overwrite `sysmeters.local.toml`. The ZIP contains an empty `sysmeters.local.toml`, so overwriting it erases the settings you wrote.

#### From Scoop

Install via [Scoop](https://scoop.sh/).

```powershell
scoop bucket add aviscaerulea https://github.com/aviscaerulea/scoop-bucket
scoop install sysmeters
```

#### Uninstall

Uninstalling leaves the following settings and cache behind. Remove them manually if you no longer need them.

- `HKEY_CURRENT_USER\Software\sysmeters` (settings toggled from the tray menu, and the like)
- The `sysmeters` value under `HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Run`
  - Created when startup registration is turned on
- `%LOCALAPPDATA%\sysmeters` (Claude Code usage cache)
- The configuration files, when installed via Scoop
  - Uninstalling with `scoop uninstall -p sysmeters` deletes them at the same time

## Usage

When installed via Scoop, it starts as soon as installation completes. After that, the `sysmeters` command also launches it.

When extracted from the ZIP, run `sysmeters.exe` in the extraction directory. The bundled files are read from the directory containing the executable, so keep the extracted files together.

Once started, an icon appears in the system tray (notification area). Left-click it to bring the window to the front, or right-click it to open the menu. The main menu items are as follows.

| Menu item | What it does |
|---|---|
| 常に最前面に表示 (Always on top) | Keeps the window from being hidden by other windows |
| 表示項目 (Display items) | Chooses which items and drives to show (warnings continue for hidden items) |
| コンパクト表示 (Compact mode) | Shrinks the whole display |
| Toast 通知 (Toast notifications) | Turns Toast notifications for warnings on or off |
| 5h リセット通知 (5h reset notification) | Turns the notification for 5-hour window resets on or off |
| フルスクリーン時は通知しない (Do not notify in fullscreen) | Stops notifications and alert sounds while a fullscreen application is running on the primary monitor (except for temperature warnings by default) |
| 常に警告通知を有効にする (Always enable warning notifications) | Chooses which warnings still reach you in fullscreen |
| スタートアップ登録 (Startup registration) | Starts sysmeters automatically with Windows |
| 設定ファイル (Configuration file) | Opens `sysmeters.toml` |

Read the Claude Code display as follows.

| Display | Meaning |
|---|---|
| Green vertical line on a bar | Where usage would be now if spread evenly over the whole window |
| Darker part of a bar | Usage added over a recent period |
| Yellow percentage | Above the even pace |
| Red percentage | Far above the even pace, or at 100% |
| Number to the right of the 5h bar | 5-hour windows left before the 7-day window resets |
| Time at the left edge of the 7d bar | Time until usage is back at the even pace |
| Thin bar below the 7d bar | Usage of the dedicated quota for higher-tier models (such as Fable) |
| Time to the left of Sessions | When the displayed usage was fetched |
| `Err` | Usage could not be fetched |
| `Logout` | Not logged in |

## Configuration

`sysmeters.toml` lets you change the appearance, warning thresholds, and more. Every item is explained in the comments in that file (in Japanese). Changes take effect the next time you start sysmeters.

> [!TIP]
> Rather than editing `sysmeters.toml` directly, it is recommended to write only the items you change in `sysmeters.local.toml` in the same directory. Its values take precedence, and your settings remain when `sysmeters.toml` is updated by a version upgrade.

| Section | Contents |
|---|---|
| `[window]` | Initial window position and width |
| `[color]` | Background color, chart colors, bar colors |
| `[threshold]` | Warning thresholds, alert sound on/off |
| `[claude]` | Usage fetch interval, enabling nudge, reset notification condition |
| `[claude_sub]` | Enabling the second account and its configuration directory |
| `[topproc]` | Conditions for showing the name of the busiest process |
| `[update]` | Whether to check for a new version at startup |

A minimal example that shows a second account. Specify the absolute path of the configuration directory that account uses in `config_dir`.

```toml
[claude_sub]
enable     = true
config_dir = "C:\\Users\\xxx\\.claude-sub"
```

Integrating with the Claude Code statusline (the status display at the bottom of the screen) reflects usage changes on every response. To integrate, specify the following in Claude Code's `settings.json`. With this setting, the statusline itself is empty.

```json
"statusLine": { "type": "command", "command": "sysmeters --statusline" }
```

If you extracted the ZIP, specify the absolute path of the extracted `sysmeters.exe` instead of `sysmeters`. If you have your own statusline script, pass the input it receives as-is to the standard input of `sysmeters --statusline`.

## Limitations

- The position you move the window to is not saved, and the next start shows it at the position specified in `[window]` of the configuration file
- Only fixed drives are shown, up to 8, and virtual drives such as Google Drive are not shown
- Disk temperature and write volume are shown only for NVMe SSDs
- The statusline integration works only on Pro / Max plans, and does not instantly reflect the dedicated quota for higher-tier models or extra usage charges
- The statusline integration does not reflect the value sent right after a Claude Code session starts, only values that change after it
