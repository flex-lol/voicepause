# VoicePause

A small Windows tray app that pauses and resumes your microphone with one click.

Pausing mutes the microphone in Windows itself, so it applies to every app that uses it.

## Features

- Main window with a pause/resume button, microphone list, pitch control and Reset button
- Small window with only the pause/resume button
- Pause all microphones at once, or pick a single one
- Live pitch change, sent to a virtual cable for other apps to use
- Tray icon that shows whether the microphone is live (green) or paused (red)
- Stays on top of other windows (optional)
- Starts with Windows in the background (optional)

## Usage

Click the tray icon for the menu: **Open**, **Pause/Resume microphone**, **Change pitch**, **Reset**, **Small window**, **Always on top**, **Start with Windows** and **Exit**.

- The first button in the title bar switches between the main and small windows. Drag either one by its title bar.
- **Reset** sets the pitch to -1. It also applies the default speakers and mic level below, if you have set them.
- The minimize button sends the window to the taskbar. The close button hides it, and the app keeps running in the tray.
- The first launch turns on **Start with Windows**. Untick it in the tray menu if you don't want it.
- A paused microphone stays paused after you exit the app. Resume it first if you want it back on.

## Pitch change

This needs the free [VB-CABLE](https://vb-audio.com/Cable/) virtual audio device.

1. Click **Pitch** to turn it on. VoicePause sends your microphone to the cable with its pitch changed.
2. Move the slider: left is deeper, right is higher, from -12 to +12 semitones. The middle leaves the pitch as it is.
3. In the app that should hear the changed voice, choose **CABLE Output** as the microphone.

It uses the microphone selected in the list. Pausing silences the cable too.

To always take the sound from one particular microphone instead, whatever is selected in the list, set its name and restart VoicePause:

```powershell
Set-ItemProperty 'HKCU:\Software\VoicePause' PitchSource 'SteelSeries Sonar - Microphone'  # any part of the name
```

## Default speakers and mic level at startup (optional)

Each time it starts, VoicePause can make one audio device the Windows default for playback and set the level of that device's microphone. It doesn't change the default recording device. This is off until you set it:

```powershell
$key = 'HKCU:\Software\VoicePause'
Set-ItemProperty $key StartupDevice 'USB Audio Device'  # any part of the device name
Set-ItemProperty $key StartupMicVolume '50'             # 0 to 100
```

Run VoicePause once before this so the key exists. To turn it off, remove `StartupDevice`.

## Build

The app is written in C++ with the Win32 API and needs a MinGW-w64 compiler:

```powershell
winget install BrechtSanders.WinLibs.POSIX.UCRT
powershell -ExecutionPolicy Bypass -File build.ps1
```

The result is `build\VoicePause.exe`, a single file with nothing else to install. If VoicePause is already running, exit it from the tray before rebuilding.

## Known limitation

VB-Audio virtual cables report that they are muted but keep passing sound through. VoicePause lists them as "can't be paused". Pause the real microphone that feeds the cable instead.
