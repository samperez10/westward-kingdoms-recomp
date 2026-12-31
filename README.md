# Westward Kingdoms for Android

Native **Android ARM64** port of **Westward Kingdoms** (2010, Sandlot Games), built for touch play with hardware 3D visuals, original OpenAL audio, all **3 built-in Sandbox maps**, and authentic medieval HUD touch controls.

> **[Download Latest Android APK (`arm64-v8a`)](https://github.com/samperez10/westward-kingdoms-recomp/releases/tag/latest-apk)** · **[Report an Issue](https://github.com/samperez10/westward-kingdoms-recomp/issues/new)**

---

## Project Status

- **Status:** **Playable (`v1.0.0`)**
- **What's Working:** Full medieval campaign across 3 Kingdoms (*Travel Map*), hero selection (*Princess Catherine*, *Prince Fenwick*), Basic & Advanced Building, Castles/Barracks/Knights/Wizards/Alchemists, saving/loading & Continue, all 3 built-in Sandbox maps (*Black Guard Keep*, *Friars Forest*, *Highland Hills*), native Help & Trophy rooms, 3D graphics (Classic 4:3, Wide 16:9, Full Wide), music & 3D audio, touch controls, floating soft keyboard, and experimental USB/Bluetooth mouse & keyboard forwarding.
- **Found a Bug?** Please [open an issue](https://github.com/samperez10/westward-kingdoms-recomp/issues/new) with your **device model**, **Android version**, **steps to reproduce**, and any trace from the built-in **Crash Report** dialog (if shown).

---

## Preview

| 3D Main Menu | Kingdom Gameplay |
| :---: | :---: |
| <img src="docs/screenshots/main_menu.jpg" alt="Westward Kingdoms Android 3D Main Menu" height="220" /> | <img src="docs/screenshots/gameplay.jpg" alt="Westward Kingdoms Android 3D Gameplay" height="220" /> |

---

## Features

- **Full Medieval Campaign + 3 Sandbox Maps:** Complete retail game including 18 story & defense missions, Magic & Alchemy, Trophy Sets, native in-game Help, plus *Black Guard Keep*, *Friars Forest*, and *Highland Hills* in Freeplay & Challenge Sandbox modes.
- **Display & Performance Modes:** Hardware GLES2 rendering in **Classic 4:3** (default), **Wide 16:9**, and **Full Wide** (Hor+ in-game, unstretched 4:3 menus), optional **Performance Mode (75% scale)**, and clean minimize/resume recovery.
- **Medieval HUD Touch Controls:** Authentic hand-painted stone-and-timber plaques and a riveted steel **360° Compass Camera Pad** shown only during active gameplay, adapting automatically across all view modes with Android edge-gesture exclusion.
- **2-Step Building Placement & Rotation:** Drag to position blueprints without accidental placement, rotate buildings via **`ROT`** (`R`), then confirm with **`PLACE`** or **`CANCEL`**.
- **Right-Edge Quick Menu (`‹`) & Back Tab (`↩`):** Parchment scroll drawer with instant access to View Mode, Performance Mode, Touch Pad, 2-Finger Mode (Pan / Orbit), Cam Speed, FPS Counter, Controls & Help, and `ESC` / Back.
- **Floating Soft Keyboard & External Peripherals:** Floating input bar above the Android keyboard for profile/save names, plus experimental USB/Bluetooth mouse & keyboard forwarding (`WASD`/Arrows, `Space`+Mouse orbit, `R`, `B`, `F1`–`F6`).

---

## Controls

- **1-Finger Tap / Drag:** Select heroes, villagers, knights, buildings, or HUD buttons; drag to lasso-select or preview building placement.
- **Left Compass Pad:** Smooth 360° analog camera pan independent of unit commands.
- **2-Finger Drag / Pinch / Quick Tap:** Pan map (or 3D Camera Orbit via Quick Menu), zoom in/out, or Right-Click.
- **`ORDER` / `PLACE`:** Tap once for a single Right-Click order; **long-press** while a unit is selected to lock continuous orders (emerald ring) until focus is lost or tapped again.
- **`SHIFT` / `CANCEL`:** Multi-select modifier (or cancel building placement).
- **`HERO` (`F1`) & `ROT` (`R`):** Jump to Hero, and rotate buildings before placement.
- **Back (`↩` Tab or System Back):** Close keyboard/drawer, open in-game menu (`ESC`), or exit from the Main Menu.

---

## Download & Install

1. Download **`westward-kingdoms-arm64.apk`** from the [latest release](https://github.com/samperez10/westward-kingdoms-recomp/releases/tag/latest-apk).
2. Install on any **Android ARM64 (`arm64-v8a`)** device (Android 8.0+).
3. Launch and play—no extra files or emulators required.

---

## Legal / Assets Notice

This repository contains **zero** copyrighted retail game files (`*.exe`, `*.dll`, `*.wwk`, `*.data`, `*.dso`). Building from source requires your own legally owned Windows copy of *Westward Kingdoms*.
