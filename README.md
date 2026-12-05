# Asphalt 4: Elite Racing — Nintendo 3DS

![alt text](https://github.com/littleHatter/Asphalt-4-3DS/blob/main/Race.png "Race Screenshot") ![alt text](https://github.com/littleHatter/Asphalt-4-3DS/blob/main/Tuning.png "Tuning Screenshot") ![alt text](https://github.com/littleHatter/Asphalt-4-3DS/blob/main/Menu.png "Menu Screenshot") 

Port for Original and New Nintendo 3DS. Game data is prepared
locally from the verified iOS 1.3.8 IPA. The game and original media are
not included in this source tree.

Inspired by and partially derived from the PSVita port.

## Controls:

In menus: <br>
D-Pad - Select options <br>
Circle Pad - Select options or scroll <br>
A Button - Confirm/Accept <br>
B Button - Back/Cancel <br>

In races: <br>
D-Pad/Circle Pad - Steer <br>
A Button: Accelerate <br>
B/L/Y Button: Brake/Drift <br>
X/R/Double-tap A Button - Nitro <br>
Start - Pause <br>

(Sometimes the touch screen can be used on menus that appear on the bottom screen) <br>

## Build the 3DS launcher

Use devkitARM, libctru, citro3d, picasso, smdhtool, and 3dsxtool.
Download and unpack zlib source separately. From the source tree:

```sh
python3 tools/prepare.py /path/to/restored.ipa --reference-rebases tools/restored-v138-rebase.bin
make hardware ZLIB=/path/to/zlib-source
```

The output is `Asphalt4.3dsx`. Keep `build/` local. If you have the stock
IPA, use the BYO preparer first, then pass the prepared
`3ds/Asphalt4/ASPHALT4` file to `tools/prepare.py` in place of the IPA.

## Build the Windows preparer

Copy the newly built `Asphalt4.3dsx` to `preparer/`. On Windows run
`build_windows.cmd "C:\path\to\ffmpeg.exe"` from that directory.
The GUI executable is written to `preparer/dist/`.

## Prepare game data

Supply the original iOS 1.3.8 ipa to the Asphalt4_Prepare.exe tool, pick an output folder and hit "Prepare game files"
Put the /3ds folder in the root of your 3DS SD card, optionally install the cia, and either run the .3dsx file or launch the game from the home menu to play.

## Notes:

Performance can be quite unstable on Original 3DS, particularly in the garage menu and busy race scenes with 3D turned on.
You'll have a better time on New 3DS, but the game is fully playable on o3DS regardless.

## Credits and terms

Original game by Gameloft. See `licenses/` and `vendor/pvrtc/` for
third-party code notices. 
