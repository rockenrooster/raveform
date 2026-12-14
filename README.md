<h1 align="center">RAVEFORM</h1>

<p align="center">
  <b>Sound becomes light.</b><br>
  A neon twin-stick shooter where the music is the game: every shot plays a note, every upgrade adds a layer to the
  band, and the beat drops when the swarm pours in. Solo, or two to four players on one Wi-Fi.
</p>

<p align="center">
  <a href="https://raveform-game.netlify.app"><img src="https://img.shields.io/badge/Play-in%20your%20browser-d16bf1?style=for-the-badge&logo=googlechrome&logoColor=white" alt="Play in your browser" height="40"></a>
  &nbsp;
  <a href="https://github.com/rockenrooster/raveform/releases/latest/download/raveform.apk"><img src="https://img.shields.io/badge/Download-Android%20APK-17dee0?style=for-the-badge&logo=android&logoColor=white" alt="Download the Android APK" height="40"></a>
</p>

<p align="center">
  <a href="https://github.com/rockenrooster/raveform/releases/latest"><img src="https://img.shields.io/github/v/release/rockenrooster/raveform?label=latest%20build&color=d16bf1" alt="Latest build"></a>
  <img src="https://img.shields.io/badge/Android-10%2B%20(Vulkan)-3ddc84" alt="Android 10 or later with Vulkan">
  <img src="https://img.shields.io/badge/C%2B%2B20-Vulkan%201.1%20%C2%B7%20SDL3-5c7cff" alt="C++20, Vulkan 1.1, SDL3">
</p>

<p align="center">
  <img src="docs/images/late-game.jpg" width="860" alt="Late in a run: hundreds of neon enemies, the ship's weapons and the arena's grid pulsing with the music">
</p>

## Play

- **In a browser:** open **[raveform-game.netlify.app](https://raveform-game.netlify.app)** on a phone or a PC.
  Headphones recommended. Co-op works in the browser too: one player makes a room, the others join it from the list
  or with its code.
- **On Android:** download **[raveform.apk](https://github.com/rockenrooster/raveform/releases/latest/download/raveform.apk)**
  on your phone and open it (Android asks once to allow installs from your browser). Android 10 or later with Vulkan.
  The game offers its own updates on the title screen.
- **On Windows:** build it from source (below).

## How to play

| | Touch | Gamepad | Keyboard and mouse |
|---|---|---|---|
| Move | Left half of the screen: a floating stick | Left stick | WASD |
| Aim and fire | Right half: a floating stick, fires while held | Right stick | Mouse, left button |
| Nova (clears the area) | Button above the aim zone | RB / R1 | E or right button |
| Dash | Small button beside Nova | LB / L1 | Space |
| Pause | Top centre, or Back | Start | Esc |

One thumb is enough: with the aim stick idle, the ship fires at the nearest threat on its own (auto-aim, at half
rate). A second thumb chooses what dies first.

<p align="center">
  <img src="docs/images/title.jpg" width="49%" alt="The title screen: PLAY, CO-OP and SETTINGS, with the mode pill showing THE SET">
  <img src="docs/images/mid-game.jpg" width="49%" alt="Mid-run: the ship surrounded by shapes, its Riffs firing on their own">
</p>

## What's in it

- **The set:** ten Tracks of original music, each with its own boss, then an encore. A run lasts 5 to 20 minutes.
- **Music you build.** The gun plays the melody. Riffs (autonomous weapons) each add a layer to the mix, so by minute
  ten the band is the loadout you chose. The arena, the enemies and the light all pulse with the beat.
- **Build and Drop.** Each phrase builds, the screen tightens, the beat drops and a wave pours in. In the calm that
  follows you pick an upgrade: 33 Mods, 12 Riffs, 16 Boosts and 8 Fusions.
- **16 enemy families, 12 elite traits, 12 mini-bosses and 10 bosses**, all original.
- **Seven modes:** THE SET (the whole game), ONE TRACK (one Track and its boss), HEADLINERS (the ten bosses back to
  back), FULL BLAST (every power on for three minutes), TRACERS (draw rings of light, no aiming), SONGLINE (fly along the
  tune) and JAM (nothing hurts; play with the band).
- **Co-op and versus, 2 to 4 players** in every mode, on one Wi-Fi or across browsers. Nobody can steal loot; downed
  players are revived by standing in their beacon.
- **Kind to eyes and thumbs:** a reduce-flashing mode, adjustable and swappable sticks, haptics, and controls that keep
  clear of the screen's cut-outs.

<p align="center">
  <img src="docs/images/meteor-rain.jpg" width="860" alt="A meteor rain event: falling light and red impact zones around the ship">
</p>

<details>
<summary><b>Build from source</b></summary>

A custom C++20 engine: Vulkan 1.1 renderer, SDL3 for the window and input, Oboe audio on Android, ENet networking,
everything (music, sound, shapes) made in code. Requirements: Windows, PowerShell 7, CMake, clang and Ninja on
`PATH`, the Vulkan SDK and Python 3; for Android the Android SDK with NDK 29 and JDK 17; for the browser Emscripten.
The tool paths are set at the top of `scripts\env.ps1`: change them to match your PC.

```powershell
scripts\fetch-deps.ps1                      # pinned SDL3, volk, Vulkan headers and ENet into third_party\
scripts\run-desktop.ps1 -Config dev -Sound  # build and play on Windows
scripts\test.ps1                            # unit tests (audio, simulation, determinism, networking)
scripts\build-android.ps1 -Config release   # the Android APK
scripts\build-web.ps1                       # the browser build (docs\WEB.md)
```

Every push to `main` builds the release APK on GitHub Actions and publishes it as `build-<number>`
(`docs\RELEASE_PIPELINE.md`). The design is in `docs\GAME_DESIGN.md`, the plan and performance targets in
`docs\PLAN.md`, and the libraries and their licences in `docs\LICENSES.md`.

</details>
