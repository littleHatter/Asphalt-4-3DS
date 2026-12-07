# Asphalt 4 3DS — Game data preparation source kit

Use your own verified Asphalt 4: Elite Racing iOS 1.3.8 IPA. The tool
accepts the supplied stock os21 executable and the matching H1 restored
executable. It verifies the game files by SHA-256. The source kit contains
the patch, 3DS launcher, and bottom-screen artwork. It does not contain the
IPA, the complete game executable, original archives, or multimedia.

## Run from source

With Python 3, NumPy, Pillow, and FFmpeg installed:

    python prepare_asphalt4.py PATH_TO_GAME.ipa PATH_TO_STAGING_FOLDER

Use `--ffmpeg PATH_TO_FFMPEG` to select a specific executable. Use an empty
staging folder with at least 500 MiB free while preparing. Copy the resulting
`3ds/Asphalt4` directory to your SD card. The tool refuses to replace an existing
installation.

## Build the Windows GUI

From Command Prompt in this folder, with 64-bit Python 3.11 or newer
and a standalone FFmpeg build:

    build_windows.cmd "C:\path\to\ffmpeg.exe"

Double-click `dist\Asphalt4_Prepare.exe`. Choose the IPA, choose an
output folder, and click **Prepare game files**. The result is written
under `3ds\Asphalt4` in the selected folder. FFmpeg and Python are bundled
by the build, so users of the executable do not have to install them.

Use an FFmpeg build you have permission to redistribute and follow its
license and source-distribution terms if sharing the resulting executable.

## Verification

The GUI worker was run under Linux with the supplied stock IPA. Its output
was compared to a fresh run of the previous command-line preparer. An
occupied destination was rejected. The Windows GUI build and the native
file dialogs still need a Windows check.

Baseline update: includes the hardware-tested San Francisco course fix.
