# VoicePause

A small Windows tray app that pauses and resumes your microphone with one click.

Pausing mutes the microphone in Windows itself, so it applies to every app that uses it.

## Features

- Compact, draggable window with a pause/resume button and a microphone list
- Pause all microphones at once, or pick a single one
- Tray icon that shows whether the microphone is live (green) or paused (red)
- Stays on top of other windows (optional)
- Starts with Windows in the background (optional)

## Usage

Click the tray icon for the menu: **Open**, **Pause/Resume microphone**, **Always on top**, **Start with Windows** and **Exit**.

- The minimize button sends the window to the taskbar. The close button hides it, and the app keeps running in the tray.
- The first launch turns on **Start with Windows**. Untick it in the tray menu if you don't want it.
- A paused microphone stays paused after you exit the app. Resume it first if you want it back on.

## Build

The app is written in C++ with the Win32 API and needs a MinGW-w64 compiler:

```powershell
winget install BrechtSanders.WinLibs.POSIX.UCRT
powershell -ExecutionPolicy Bypass -File build.ps1
```

The result is `build\VoicePause.exe`, a single file with nothing else to install. If VoicePause is already running, exit it from the tray before rebuilding.

## Known limitation

VB-Audio virtual cables report that they are muted but keep passing sound through. VoicePause lists them as "can't be paused". Pause the real microphone that feeds the cable instead.
