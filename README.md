# Minecraft PE 0.10.5 – PS Vita so-loader port

Infinite world generation on Vita via the Android so-loader technique.

---

## Prerequisites

| Requirement | Notes |
|---|---|
| VitaSDK (softfp build) | `export VITASDK=/usr/local/vitasdk` |
| vitaGL | must be compiled with softfp |
| kubridge + FdFix | kernel plugins |
| libshacccg.suprx | at `ur0:/data/libshacccg.suprx` |

## Build

```bash
mkdir build && cd build
cmake ..
make -j$(nproc)
```

## Install

1. Add to `ux0:tai/config.txt` under `*KERNEL`:
   ```
   ux0:tai/kubridge.skprx
   ux0:tai/fd_fix.skprx
   ```
   (skip fd_fix if you have rePatch installed)

2. Install `libshacccg.suprx` per:
   https://samilops2.gitbook.io/vita-troubleshooting-guide/shader-compiler/extract-libshacccg.suprx

3. Install `minecraftpe.vpk` via VitaShell.

4. Prepare game data:
   ```
   # Extract the APK (it's a zip file)
   unzip PE-a0_10_5.apk -d mcpe_extracted

   # Copy .so
   ux0:data/minecraftpe/libminecraftpe.so
     ← mcpe_extracted/lib/armeabi-v7a/libminecraftpe.so

   # Copy assets
   ux0:data/minecraftpe/assets/
     ← contents of mcpe_extracted/assets/
   ```

5. Worlds are saved to:
   ```
   ux0:data/minecraftpe/games/com.mojang/minecraftWorlds/
   ```

## Controls

| Vita | Action |
|---|---|
| Touch screen | Look / interact |
| Circle | Back |
| Start | Menu / inventory |
