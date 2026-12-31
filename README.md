# xemu libretro core

A [libretro](https://www.libretro.com/) core of [xemu](https://xemu.app), the original Xbox emulator, for RetroArch and other libretro frontends.

The emulator is upstream's: this repository follows [xemu-project/xemu](https://github.com/xemu-project/xemu) and adds the libretro frontend in `ui/libretro.c`. It holds the core only; upstream's standalone UI, packaging and CI are not part of it (the paths are listed in `.upstream-excluded`). The version the core reports is upstream's, with the upstream commit it is merged to (`upstream.version`). The core is currently on xemu 0.8.136-53, commit 478b4f4961 of 28 September 2026.

## Downloads

The core is built by libretro's buildbot for Windows and Linux (x86_64, aarch64), and is installed from RetroArch: Online Updater > Core Downloader. Every push to the `libretro` branch is also built in [Actions](https://github.com/WizzardSK/xemu-libretro/actions/workflows/libretro.yml), macOS (Apple Silicon, Intel) and Android (arm64-v8a, x86_64) included; the builds are the artifacts of a run, and downloading them needs a GitHub login.

- **Linux:** `xemu_libretro.so` and `libslirp.so.0`; put both into RetroArch's `cores` folder. glibc builds, they do not load into a musl frontend.
- **macOS:** `xemu_libretro.dylib` and the folder `xemu_libretro_libs`; put both into RetroArch's `cores` folder.
- **Windows:** `xemu_libretro.dll`.
- **Android:** `xemu_libretro_android.so`, Android 10 or newer.

## Setup

Put these files into RetroArch's system directory, under `system/xemu/`:

| File | What it is |
|---|---|
| `mcpx_1.0.bin` | the MCPX boot ROM, 512 bytes, MD5 `d49c52a4102f6df7bcf8d0617ac475ed` |
| `Complex_4627v1.03.bin` | the flash BIOS, a 1 MB or 256 KB image |
| `xbox_hdd.qcow2` | optional: the hard disk. Without one the core writes the ready-made image it carries, [xemu-dashboard](https://github.com/xemu-project/xemu-dashboard)'s (MIT, an unsigned dashboard and no Microsoft software), the same one xemu offers. It keeps the dashboard and the saves (E:); each game's cache partitions (X, Y, Z) are kept in `cache/<content name>.qcow2`, created empty the first time the game runs, so games never overwrite each other's cache. Deleting a game's file there clears its cache |

The boot ROM and the BIOS are Microsoft's and have to be dumped from your own console; see xemu's [required files](https://xemu.app/docs/required-files/). Other names and locations can be set in the core options. The EEPROM (`xbox_eeprom.bin`) is created in the same folder when it is missing. The language and the display shape it gives games come from the core options System Language (RetroArch's by default) and System Aspect Ratio, set at each start; the file keeps what the dashboard set.

For Sega Chihiro games, these files go under `system/xemu/chihiro/bios/` (MAME's names; the boot ROM above is needed too, and the hard disk is written as for an Xbox). What the Chihiro writes itself, its cards (`cards/`), saves (`saves/`), snapshot store (`chihiro_snapshots.qcow2`) and EEPROM (`chihiro_eeprom.bin`), goes into `system/xemu/chihiro/`:

| File | What it is |
|---|---|
| `chihiro_xbox_bios.bin` | the Chihiro BIOS, 512 KB |
| `fpr21042_m29w160et.bin` | the media board's flash, 2 MB |
| `ic10_g24lc64.bin`, `pc20_g24lc64.bin`, `ic11_24lc024.bin` | the EEPROMs of the I/O boards and the baseboard |
| `ver1305.bin` | optional: the network board's firmware, for linked cabinets |

## Content

Xbox games as `.iso` or `.xiso` (xemu's XISO format, as made by extract-xiso), or as `.chd` (chdman's compressed image: `chdman createdvd`, or `createcd` of an ISO or XISO; it is read compressed as the game plays, and has to be on a plain path, not a `saf://` one; `chdman createdvd -c zstd -hs 16384` makes the one that reads fastest). Sega Chihiro games as `.bin` netboot images, as made by [Chihiro-netboot](https://github.com/Tovarichtch/chihiro-netboot): an image that is not an Xbox disc boots a Chihiro. Every game starts on a fresh machine, so Xbox and Chihiro games can follow each other without restarting RetroArch. Chihiro games start in free play (Sega Chihiro > Free Play); with it off, Select inserts a coin.

## Patch Manager

The core comes with the 16:9 widescreen, 60 FPS and miscellaneous patches of [XboxGraphicalPatches](https://github.com/icup321/XboxGraphicalPatches) built in (137 of them, collected by icup321 from their authors; bundled with permission, [issue #16](https://github.com/icup321/XboxGraphicalPatches/issues/16)); they are listed for their games as the files below are, and a file of the same name in `system/xemu/patches/` takes the bundled one's place. Its two BPS patches (Blinx: The Time Sweeper, 16:9) are bundled as IPS ones, so other patches can be combined with them, each listed only for the release it is for (the original or Platinum Hits); the Star Wars: Battlefront II 60 FPS patch is listed only for version 1.0, as it locks 1.1 up while loading; the 60 FPS patches for Halo and Halo 2 are left out, as they kept everything but the camera at 30 (hakuX's mods below take their place). So are the 60 fps mods of [hakuX](https://github.com/rfandango/hakuX) (GPL-3.0; Otogi 2, Halo, Halo 2, Project Gotham Racing 2, Forza Motorsport), each listed as `<game> (60 fps, hakuX)` for the one release it was made for. So are patches made with the core's Patch Debug (60 fps for Blade II, Breakdown, Carve, Half-Life 2, MechAssault, MechAssault 2: Lone Wolf, Midtown Madness 3, 007: From Russia with Love and The Lord of the Rings: The Two Towers and The Return of the King, and Disable Ghosting for TimeSplitters 2; `ui/libretro-patches/`), each listed as `<game> {...}` for the release (title ID and version) it was made on. So is the 16:9 database of the OgXHD tool in the same repository (`!OgXHD/wdb.dat`, 90 games, such as Splinter Cell, House of the Dead III and Crazy Taxi 3 High Roller): each game's entry is listed for its name (or its title ID, where xdb does not know the name), in any region, as `<game> (16-9 Widescreen, OgXHD)`, unless a 16:9 patch is already listed for the game (a bundled 16-9 Widescreen one or a file named as one), and when it is on, every place in the XBE where its bytes are found gets their replacement, as OgXHD does; a release that has none of them is left as it is. IPS, BPS and Jay's Magic Patcher (`.jmp`) patches for a game's `default.xbe` (widescreen, 60 fps and the like, for example [XboxGraphicalPatches](https://github.com/icup321/XboxGraphicalPatches)) go into `system/xemu/patches/`, named after the game as XboxGraphicalPatches names them, `Crimson Skies - High Road to Revenge (16-9 Widescreen Patch).ips`, or as [Jay's Magic Patches](https://github.com/JayYardley/Xbox-Magic-Patches-by-Jay) do, `Dynasty Warriors 3 {Widescreen} (All Regions) [Esppiral].JMP`. When a game is loaded, the patches whose name before ` (`, ` {` or ` [` is its name, in its XBE or in [xdb](https://github.com/xemu-project/xdb) for its title ID, appear in the core options under Patch Manager (Restart), each off until switched on; they apply when the game is started again. The image stays as it is: the drive reads the patched XBE from `system/xemu/patched_disc.qcow2`, made anew at each start, and the rest from the image. IPS patches are listed only for a North American release (its XBE's region), as XboxGraphicalPatches' are made for those and broke PAL and Japanese ones; a `.bps` patch carries the CRC of the XBE it is for and applies to that one alone. A `.jmp` has lines of two kinds: `0xOFFSET:BYTES` writes the bytes at that offset, and such a patch is listed for the regions its `region=` line names; the other lines go in pairs, bytes to find and the bytes to put at the first place they are found, and a patch with a pair whose bytes are not in the XBE is not applied, as it is for another release. A patch that would make the XBE larger is skipped; one for another file ("Apply to intro_17.lvl") is not listed. A `.jmp` applies every line in it: delete the groups you do not want (such as one of two languages) from the file. Not for Chihiro games or images opened through RetroArch's VFS (Android storage).

## Chihiro controls

The cabinet's controls are on RetroArch's pads, by the game. RetroArch's controls list (Quick Menu > Controls) names them by what they do in the game that runs (Gas, Brake, Trigger, Board Front...), so its remapping can rebind them:

| | |
|---|---|
| Every game | Start = Start, Select = coin, L3 = service, R3 = test; player 2's Start and Select on port 2 |
| Gun games (House of the Dead III, Virtua Cop 3, Ghost Squad) | Sega Chihiro > Light Gun Aim on Analog Stick (the default): aim with the left stick or D-pad, as fast across as up and down (Sega Chihiro > Stick Aim Sensitivity, 50 to 200%); trigger = R2, the gun's button = L2, pedal or fire rate = L (in Virtua Cop 3 the other way round: pedal = L2, change weapon = L), off the screen = R. On Mouse: aim with the mouse (or RetroArch's light gun) on the player's port; trigger = left button (gun trigger), the gun's button - House of the Dead III's pump reload, Virtua Cop 3's change weapon, Ghost Squad's action - = right button (gun Aux A), Virtua Cop 3's pedal and Ghost Squad's fire rate = middle button (gun Aux B) - in Virtua Cop 3 the mouse has them the other way round: pedal = right button, change weapon = middle button - off the screen = aiming off the picture, or gun Reload when it is not the right button (RetroArch binds it there by default, where it would take the right button's action off the screen). Ghost Squad's card = X. Each player's aim is drawn over the picture, player 1 red and player 2 blue (Sega Chihiro > Crosshair) |
| Driving games (Crazy Taxi, OutRun 2, Maximum Tune) | steer = left stick or D-pad, gas = R2, brake = L2; OutRun 2: R/L = shift up/down, Y = view; Crazy Taxi: R = drive, L = reverse, B = jump; Maximum Tune: R/L = shift up/down, Y = view, A = intrude, X = card |
| Ollie King | swing = left stick or D-pad left/right, board front/rear = up/down, L/R = grabs |
| Gundam | left stick or D-pad = left stick, L2/L = its trigger/button; right stick = right stick, R2/R = its trigger/button; B = pedal, X = card |

The driving games' force feedback (OutRun 2, Maximum Tune) can rumble port 1's pad: Sega Chihiro > Force Feedback Rumble, at 100% by default (off in standalone), from 25 to 200% or off. A pad gives the knocks and vibrations; the wheel's centering and weight have nothing to act on. Controls > Rumble (Player 1) and (Player 2) turn a player's rumble off altogether, and Controls > Analog Dead Zone sets how far each player's sticks can move before the game sees it (0% by default). Sega Chihiro > Steering Response, Logarithmic by default, steers the driving games and Ollie King with the left stick on a curve, calmer around the centre (Steering Effect: Cubic or Square; Steering Inner Zone: 5 to 50%); Linear steers as the stick is pushed, as standalone does. The D-pad is not affected.

A Chihiro driving game that stops at a drive board calibration error: the left stick must be idle while the game calibrates, so raise Controls > Analog Dead Zone (Player 1) until a stick at rest reads as centred. Wangan Midnight Maximum Tune 1 and 2 need their I/O calibrated in the test menu (R3) before they are played; otherwise the wheel always steers to the right.

## Video

The core renders with OpenGL or Vulkan, whichever RetroArch's video driver is (`glcore` or `vulkan`). On Android it is Vulkan only. On macOS it is OpenGL: MoltenVK has no geometry shaders, which xemu's Vulkan renderer needs, so use RetroArch's `glcore` driver there.

Where RetroArch gives the core no Vulkan context, because it was built without Vulkan or because Settings > Core > Allow Cores to Switch the Video Driver is off and its driver is another one (`d3d11`, say), the core draws with Vulkan on a device of its own and hands each frame over through memory. It then runs with whatever video driver RetroArch uses, at the cost of that copy. Where the only Vulkan is a software one (llvmpipe), it uses OpenGL.

## Hard disk over FTP

The dashboard's FTP server reaches the hard disk image (`xbox_hdd.qcow2`) from the computer RetroArch runs on (NNshi):

1. System > Network Backend: NAT, then restart the core. With NAT the core forwards port 2121 on the computer to the Xbox's FTP port 21.
2. Boot the dashboard (start the core without a game) and leave it running.
3. Look up the computer's LAN address (`ipconfig` on Windows, `ip addr` on Linux), such as 192.168.1.10.
4. Open `ftp://xbox:xbox@<LAN address>:2121/` in the FTP client or file manager, in active mode. In Windows Explorer: Internet Options > Advanced, untick "Use Passive FTP".

127.0.0.1 logs in but lists nothing: in active mode the Xbox connects back to the address the client came from, and inside the NAT 127.0.0.1 is the Xbox itself. If port 2121 is taken by another program (or another RetroArch), xemu cannot forward it and turns the network off.

## Building

Linux, with upstream's build dependencies installed:

```
git clone https://github.com/WizzardSK/xemu-libretro.git
cd xemu-libretro
./configure --extra-cflags="-DXBOX=1 -Wno-error" --target-list=i386-softmmu \
    -Dlibretro=true -Dpipewire=disabled -Db_staticpic=true
ninja -C build xemu_libretro.so
```

The CI workflow `.github/workflows/libretro.yml` builds every platform, and shows each one's dependencies.

## Updating from upstream

This core is not kept in line with upstream on purpose: its renderer and frontend carry their own work, and upstream changes, even single ones, have caused regressions here. An upstream change comes in only when it fixes something for the core, tested on a test branch before it reaches the `libretro` branch. The paths in `.upstream-excluded` (the standalone's parts) stay deleted: after taking upstream code, run `git rm -r -q --ignore-unmatch --pathspec-from-file=.upstream-excluded`, and never restore one of those paths in a conflict.

## License

GPL-2.0, as xemu and QEMU. See [LICENSE](LICENSE).
