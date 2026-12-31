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

Every push to `main` runs the Windows x64 build workflow. Open the repository's **Actions** tab, select the latest successful **Build Windows trainer** run, and download the `GarfieldKartTrainer-Windows-x64` artifact.

The ZIP contains `GarfieldKartTrainer.exe`, `GarfieldKartBootstrap.dll`, and this README.

## Run

1. Extract the ZIP. Keep the EXE and DLL together.
2. Start Steam.
3. Run `GarfieldKartTrainer.exe`.
4. Browse to the installed `Garfield Kart Furious Racing.exe` and click **Launch Game**.
5. Enter an offline race and use the hotkeys.

The launcher starts the game suspended, loads the profiler bootstrap into the game process, then resumes the game. It does not replace the game executable or managed assemblies.

## Status

The trainer window reports whether the Mono profiler initialized and whether player/AI update hooks are running. Enter an actual race to exercise those hooks.

The project is built for Windows x64. Actual gameplay behavior needs validation on the installed game; the status counters indicate whether the hooks are receiving updates.

This is intended for offline/single-player play only.
