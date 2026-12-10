# Stage Tour — Rock Band 3 CON Mod

Adds native support for Rock Band 3 Xbox 360 STFS CON/LIVE/PIRS custom song files in **Stage Tour** with zero external modloader dependencies.

## Installation
1. Download the latest `StageTour-RB3CON-Mod.zip` from **Releases**.
2. Extract its contents into your Stage Tour install folder (next to `StageTour.exe` — on Steam: *Right-click Stage Tour → Manage → Browse local files*).
3. Drop any Rock Band 3 CON/LIVE/PIRS files (single songs or multi-song packs, with or without file extensions, in subfolders or directly inside) into:
   ```text
   <Stage Tour folder>\customs\
   ```
4. Launch `StageTour.exe` normally.
   - *(Linux / Steam Deck / Proton only)* Add to Steam Launch Options:
     ```text
     WINEDLLOVERRIDES="version=n,b" %command%
     ```
5. Your RB3 CON songs appear natively in the Music Library alongside built-in songs, with full sorting, searching, genre/difficulty filtering, audio previews, album art (`.png_xbox` DXT1/DXT5 decoded automatically), and multitrack stem playback.

## Supported Features
- **STFS Containers**: Xbox 360 `CON `, `LIVE`, and `PIRS` (both read-only/female and read-write/male hash tables, contiguous and non-contiguous block chains, multi-song packs).
- **DTA Metadata**: `songs/songs.dta` S-expression parsing (title, artist, album, year, genre, preview timestamps, difficulty ranks, vocal gender, cover flag, track/pan/vol routing, HOPO threshold).
- **MIDI Charts**: Compiles RB3 `.mid` directly to Stage Tour's native `STct` / `STSG` format:
  - `PART GUITAR` → 5-Fret Guitar (Easy/Medium/Hard/Expert, natural + forced HOPOs, SysEx/RB taps, sustains, Overdrive, Solos)
  - `PART BASS` (fallback `PART RHYTHM`) → 5-Fret Rhythm/Bass
  - `PART DRUMS` → 4-Lane Drums & Pro Drums (cymbal/tom markers `110/111/112`, Expert+ 2x kick `95`, velocity accents/ghosts, rolls, fills/activations, Overdrive, Solos)
  - `PART VOCALS` → Lead Vocals (pitches, lyrics, talkies `#`/`^`, slides `+`, vocal phrases, Overdrive, percussion)
  - Auto-mapped 4-Lane & 5-Lane Pad charts for controller players
  - `BEAT` track beatlines & `EVENTS` `[prc_*]` sections
- **Multitrack Audio**: Supports both `0x0A` (unencrypted) and `0x0B` (RB3 AES-128-CTR encrypted) `.mogg` files, decoded natively via Stage Tour's bundled FMOD Core and mixed with DTA `pans`/`vols` into individual FMOD programmer stems (`BackingTrack`, `Guitar`, `Bass`, `Drums`, `Vocals`, `Keys`) with a 2-song decoded LRU cache so hovering for preview makes starting the song instant.

## Building from Source
Requires MinGW-w64 `g++` (C++20) on `PATH`:
```powershell
pwsh -File build.ps1 -OutDir .\dist
```
Omitting `-OutDir` outputs `version.dll` to the parent directory (handy when this repo is placed inside your Stage Tour folder).

## Troubleshooting & Uninstalling
- Runtime diagnostics are written to `<Stage Tour folder>\rb3con_mod.log`.
- To uninstall, delete `<Stage Tour folder>\version.dll` (and optionally `rb3con_mod.log`).
