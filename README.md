# Garfield Kart Trainer

External Windows x64 trainer for **Garfield Kart: Furious Racing**.

## Startup method

This build uses Unity's supported Mono profiler startup option. The game is Unity 2018.4.3f1, which supports the `-monoProfiler` player argument.

The trainer:
1. Copies `mono-profiler-gktrainer.dll` beside the game executable for the session.
2. Starts the game with `-monoProfiler gktrainer`.
3. Creates the trainer's shared controls before resuming the game's initial thread.
4. Lets Unity load the profiler through Mono's own startup path, before managed gameplay code runs.
5. Removes the temporary profiler DLL after the game process exits.

It does not inject a DLL into a running process, patch the game executable, replace `Assembly-CSharp.dll`, or install BepInEx. Keep the trainer open until the game closes so it can remove its temporary profiler file.

## Hotkeys

| Key | Effect |
|---|---|
| F1 | 2× player kart speed and acceleration |
| F2 | Freeze AI karts |
| F3 | Keep player boost charge full |
| F4 | Disable all modifiers |
| F6 | Hide/show trainer |

The features are intended for offline/single-player play.

## Run

1. Extract the ZIP.
2. Keep `GarfieldKartTrainer.exe` and `mono-profiler-gktrainer.dll` in the same folder.
3. Start Steam.
4. Run `GarfieldKartTrainer.exe`.
5. Select `Garfield Kart Furious Racing.exe` and click **Launch Game**.
6. Enter an offline race and use the buttons or F1–F4 hotkeys.

Do not launch the game separately through Steam while the trainer session is active.

## Diagnostics

The trainer shows profiler startup status and live Player, AI, Gearbox, Kart, and Boost callback counters.

**Open Log** opens:

`%APPDATA%\GarfieldKartTrainer\trainer.log`

The log records trainer startup, profiler loading, API binding errors, hotkey registration, and session cleanup. If the profiler is not confirmed after startup, check that the game folder allows the trainer to create a temporary DLL beside the executable.

## Build

Every push to `main` runs the Windows x64 build workflow. The GitHub Actions artifact contains these files directly at the ZIP root:

- `GarfieldKartTrainer.exe`
- `mono-profiler-gktrainer.dll`
- `README.txt`

The build verifies both PE files are x64 and checks that the exact Mono initializer export `mono_profiler_init_gktrainer` is present.
