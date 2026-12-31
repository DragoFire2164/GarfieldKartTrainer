# Garfield Kart Trainer

Standalone Windows x64 trainer for **Garfield Kart: Furious Racing**.

## Hotkeys

| Key | Effect |
|---|---|
| F1 | 2× player kart speed and acceleration |
| F2 | Freeze AI karts |
| F3 | Keep player boost charge full |
| F4 | Disable cheats and restore normal values |
| F6 | Hide/show trainer |

## Build and download

Every push to `main` runs the Windows x64 build workflow. Open the repository's **Actions** tab, select the latest successful **Build Windows trainer** run, and download the `GarfieldKartTrainer-Windows-x64` artifact. The artifact itself is the ZIP; it contains the EXE, DLL, and README directly (no ZIP-inside-a-ZIP).

## Run

1. Extract the ZIP. Keep the EXE and DLL together.
2. Start Steam.
3. Run `GarfieldKartTrainer.exe`.
4. Select the installed `Garfield Kart Furious Racing.exe` and click **Launch Game** in the trainer.
5. Enter an offline race. Use the three control cards or the global F1–F3 hotkeys.

Do not start the game separately through Steam after opening the trainer. The game must be launched with the trainer so its Mono hooks are installed before managed gameplay starts.

## Diagnostics

The window shows the Mono startup stage and live Player, AI, Gearbox, Kart, and Boost callback counters. The trainer no longer closes the game after an arbitrary 15-second startup timeout. **Open Log** opens:

`%APPDATA%\GarfieldKartTrainer\trainer.log`

The log records launch, bootstrap, profiler, and hotkey status. If Mono initialization stalls, the window reports the stage number (0–8). If a modifier does not activate, check whether the corresponding callback counter increases during an offline race.

The launcher creates the game with its primary thread suspended, loads the bootstrap through the native Windows loader, preloads the game's own Mono DLL, and registers the profiler before resuming Unity's main thread. If initialization fails, the launcher still resumes the game and reports the exact failure stage. It does not replace the game executable or managed assemblies.

## Status

The trainer window reports Mono profiler status and live Player, AI, Gearbox, and Kart hook counters. Enter an offline race to exercise those hooks.

The project is built for Windows x64. Actual gameplay behavior needs validation on the installed game; the status counters indicate whether the hooks are receiving updates.

This is intended for offline/single-player play only.
