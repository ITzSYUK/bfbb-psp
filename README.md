# Battle for Bikini Bottom PSP Native Port

![SpongeBob SquarePants: Battle for Bikini Bottom — PSP Edition](assets/bfbb-psp-banner.jpg)

**SpongeBob SquarePants: Battle for Bikini Bottom** — native C++ homebrew port for PlayStation Portable (PSP-2000 / 3000 / Go / Street) and PPSSPP.

A full, playable port of the 2003 console classic running natively at **480×272** using the PSP GU renderer, Media Engine ADPCM audio, hardware JPEG FMV playback, Memory Stick saves, and 4 MiB eDRAM support — playable from start to finale.

> **Legal notice:** No game assets, ISOs, audio, videos, or proprietary SDKs are included in this repository or its releases. You must provide your own legally obtained **PlayStation 2 USA (`SLUS-20680`)** or **Europe PAL (`SLES-51968`)** disc image.

---

## Key Features

- **Full story playable start to finish** — all 52 scenes (114 converted `HIP/HOP` archives), bosses, slides, gallery, and credits.
- **Native PSP C++ engine & GU renderer** — 4 MiB eDRAM unlock and 3-buffer display ring (both enabled by default), swizzled `T4`/`T8`/16-bit textures with mipmaps, and compact static/skinned geometry.
- **Media Engine audio & hardware FMV** — resident ME ADPCM audio offloading and all FMV cutscenes (**9/9** USA `.PSS`, **7/7** PAL `.PSP`) decoded on the PSP hardware JPEG engine (`sceJpeg`).
- **Two virtual Memory Cards** — crash-safe saves in `ms0:/PSP/SAVEDATA/` (`BFBBPSP` / `BFBBPSP2`) with full sleep/resume support.
- **Silent Player Mode by default** — no `diagnostic.log` or `frames.csv` files are created unless you opt in with `diagnostics.txt`.
- **Built-in Quick Menu (`L + R + SELECT`)** — live FPS overlay (`OFF / COMPACT / DETAILED` + corner), `30 / 60 FPS` cap, draw-distance presets (`LOW 60m` → `ULTRA+ 230m` / `ORIGINAL`), adaptive draw distance, Cruise Bubble button & Y-axis invert, soft sneak analog curve, runtime `ENGLISH / RUSSIAN` language toggle (when `ru_loc.bin` is present), and persistent `quickmenu.cfg` settings.
- **BFBB PSP Builder** — zero-dependency local web converter (**EN / RU**) for USA (`SLUS-20680`) and Europe PAL (`SLES-51968`) ISOs with incremental caching/resume for fast repeat builds.

---

## Requirements

- **PSP:** PSP-2000, PSP-3000, PSP Go, or PSP Street running custom firmware (**ARK-4 / ARK-5 recommended**) with **Use Extra Memory** enabled (required for 64 MiB RAM + 4 MiB eDRAM), plus **~1.2 GiB free** on Memory Stick — or **PPSSPP**. *(PSP-1000 is not supported due to 32 MiB RAM.)*
- **Game disc image:** Your own **PS2 USA ISO (`SLUS-20680`)** or **PS2 Europe PAL ISO (`SLES-51968`)** of *SpongeBob SquarePants: Battle for Bikini Bottom*. *(GameCube and other regional ISOs are not supported.)*
- **PC (for conversion):** Windows, Linux, or macOS with **Python 3.10+** *(or the portable Windows release ZIP)*.
- **Optional:** **`ffmpeg`** on `PATH` (or placed in a `bin/` folder next to the launcher) to convert the 9 FMV cutscenes. Without `ffmpeg`, FMVs are skipped automatically and the game remains fully playable.

---

## How to Install & Convert (3 Steps)

1. **Launch BFBB PSP Builder:**
   Download the latest release ZIP (or clone this repository) and run the launcher for your OS:
   - **Windows:** double-click `Start-BFBB-Builder.bat`
   - **Linux:** run `./Start-BFBB-Builder.sh`
   - **macOS:** run `./Start-BFBB-Builder.command`

   Your browser opens the local converter UI automatically (runs strictly on `127.0.0.1` — nothing is uploaded anywhere). Switch between **EN / RU** anytime in the top bar.

2. **Pick your ISO & output folder:**
   - Select your **PS2 USA (`SLUS-20680`)** or **Europe PAL (`SLES-51968`)** ISO — the builder verifies the disc serial, all `114/114` `HIP/HOP` archives, and FMV videos (`9/9` USA / `7/7` PAL) in under a second. Re-running into the same folder automatically reuses unchanged archives and FMVs from cache.
   - Select an output folder on your PC or click a detected **PSP drive chip** (auto-targets `ms0:/PSP/GAME/BFBB_PSP/`).
   - *(Optional)* Adjust initial Quick Menu defaults (FPS limit, draw distance, FPS overlay, Cruise Bubble button, stick curve) or toggle **Include FMV Cutscenes**.
   - Click **Build PSP Port** and wait for conversion to finish.

3. **Copy & play on PSP:**
   If you did not write directly to your Memory Stick, copy the generated folder to:
   ```text
   ms0:/PSP/GAME/BFBB_PSP/
   ```
   Enable **Use Extra Memory** in your CFW/ARK settings and launch **Spongebob Squarepants BFBB** from the XMB.

> **Updating later?** Check **Update EBOOT & Settings only** inside BFBB PSP Builder to replace `EBOOT.PBP` and Quick Menu configs without re-converting `HIP/HOP` archives or `FMV/` files. Your saves in `ms0:/PSP/SAVEDATA/` are never touched.

---

## Controls

| Action | PSP Control |
| :--- | :--- |
| Move | Analog Stick *(Soft sneak curve configurable in Quick Menu)* |
| Jump / Double Jump | `Cross (×)` |
| Attack / Bubble Spin | `Square (□)` |
| Bubble Bowl / Ground Pound | `Triangle (△)` |
| Interact / Confirm / Cancel | `Cross (×)` / `Circle (○)` |
| Cruise Bubble (Rocket) | `D-Pad Down` *(default — remappable to `D-Pad Up`, `SELECT`, or `L` in Quick Menu)* |
| Camera Rotate / Adjust | `L` / `R` & `D-Pad` |
| Pause Menu | `START` |
| **Quick Menu (FPS, DD, Rocket, Stick)** | **`L + R + SELECT`** |

---

## Developer Mode & Optional Logs

Normal **Player Mode** never creates `diagnostic.log` or `frames.csv` and never spawns a background writer thread (only `quickmenu.cfg` and `drawdistance.txt` are updated when you save settings in the Quick Menu).

To enable logging or profiling for debugging or bug reports, either toggle **Developer Mode** in BFBB PSP Builder or place an empty `diagnostics.txt` file next to `EBOOT.PBP`. Available optional marker files:

- `diagnostics.txt` — enables async `diagnostic.log` and `frames.csv`.
- `frames-csv-off.txt` — keeps `diagnostic.log` on while disabling `frames.csv`.
- `edram.txt` — `auto` (default), `4mb`, or `2mb`.
- `triple-buffer-off.txt` — disables the default 3-buffer eDRAM display ring (A/B debugging).
- `renderprofile.txt` / `frame-effects.txt` — enables detailed render/effect telemetry.

---

## Building from Source

Requires Linux or WSL (Ubuntu) with **PSPDEV `v20261001`** (`gcc 15.2.0`) and Python 3.10+.

```bash
# 1. Clone the pinned game-logic decompilation (read-only, excluded from git)
mkdir -p external
git clone https://github.com/zcanann/bfbb.git external/bfbb-zcanann
git -C external/bfbb-zcanann checkout 198538632041411d4f6f3adf708166b2cbd09435

# 2. Install PSPDEV v20261001 (see sources.lock.json for SHA-256)
python3 tools/setup_pspdev.py --install

# 3. Build release EBOOT.PBP (compiles 198/198 engine TUs + src/port)
python3 tools/build_port.py --mode release

# 4. Run unit tests
python3 -m unittest discover -s tests

# 5. (Optional) Package a portable BFBB PSP Builder release ZIP
python3 tools/package_release.py --version 1.0.0 --tag portable
```

The built `EBOOT.PBP` is written to `build/psp/port/release/EBOOT.PBP`. Note that `external/bfbb-zcanann` is never modified in place — `tools/build_port.py` stages normalized copies during compilation and omits all proprietary `rwsdk/`, `dolphin/`, and `bink/` sources.

To convert game data from the command line without the web UI:

```bash
python3 tools/convert_hip_psp.py --ps2-iso "/path/to/BFBB_USA.iso" --out-dir "./out" \
  --preset all --show-menu 1 --boot-scene HB00 --production-profile

python3 tools/convert_fmv_psp.py --from-ps2-iso "/path/to/BFBB_USA.iso" --out-dir "./out/FMV"
```

### Optional Russian Localization (`ru_loc.bin`)

The engine includes built-in runtime Cyrillic font support and an `ENGLISH / RUSSIAN` language toggle in the Quick Menu (`L + R + SELECT`, defaulting to English on first boot). No copyrighted translation data is included in this repository. To build your own `ru_loc.bin` (`RLOC v3`) pack from your PS2 USA ISO and a Russian PS2 ViT Co ISO:

```bash
python3 tools/build_ru_loc.py --en-iso "/path/to/BFBB_USA.iso" --ru-iso "/path/to/BFBB_RU.iso" --out-dir "./out"
```

Place the generated `ru_loc.bin` next to `EBOOT.PBP` on your PSP and switch **Language** in the Quick Menu.

---

## Credits & License

- **Game logic source:** [`zcanann/bfbb`](https://github.com/zcanann/bfbb) decompilation (CC0-1.0), pinned in [`sources.lock.json`](sources.lock.json).
- **PSP toolchain & SDK:** [PSPDEV / PSPSDK](https://github.com/pspdev/pspdev) (BSD-3-Clause; see [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)).
- **XMB animated icon (`ICON1.PMF`) container:** `PSMF0014` muxer adapted from [`TotalKommando/psp-media-toolkit`](https://github.com/TotalKommando/psp-media-toolkit) (MIT).
- **Project license:** Original port, renderer, converter, and builder code is released under the [MIT License](LICENSE).

Full third-party notices and exact pinned commits are listed in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) and [`sources.lock.json`](sources.lock.json).
