# Automatic Mosaic Remover

I use this desktop app to reduce a block mosaic with a manually selected frame interval, region, and grid. I can scan the full video for mosaic grids, review multiple proposals on each frame, and keep my approved masks for export. Restoration combines block fidelity and total variation with visible samples from confirmed neighboring frames. I describe the remaining shifted-grid work in the [Detailed Design](doc/detailed_design.md). A permanently hidden region has insufficient evidence to recover its original fine detail.

## Run on Windows

I include a portable Windows x64 build in [Windows x64](dist/windows-x64/). Download and extract the entire repository, then open `dist/windows-x64/mosaic-remover.exe`. Keep the bundled DLLs next to the executable.

## Build and test

On Windows x64 I build from the repository root in w64devkit. The Makefile uses the bundled MinGW import libraries, headers, and Dear ImGui source. It copies the runtime DLLs next to the newly built executable. Use a C++20-capable w64devkit toolchain. I verified the default build with w64devkit 2.11.0 under Wine and used the portable package to export H.264 video. Windows 11 26H2 hardware validation remains open.

```sh
make
./bin/mosaic-remover.exe
```

On Linux I use GCC with C++20 support, GNU Make, pkg-config, and the system SDL2 and FFmpeg 7 development libraries. On Debian 13 the development packages are `libsdl2-dev libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev`. I test with GCC 14.2, SDL 2.32.4, FFmpeg 7.1.5, and the bundled Dear ImGui 1.90.1 source.

```sh
make
./bin/mosaic-remover
```

I run `make test` for the numerical and boundary checks. It only needs a C++20 compiler and Make. I run `make test-media` for the video workflow checks. It also uses Python 3 and `ffmpeg` and `ffprobe` executables with libx264 available for fixture generation.

## Rebuild the Windows package

I build the bundled libraries on Linux with x86-64 MinGW-w64 GCC and binutils, GNU Make, pkg-config, NASM, and the standard archive tools. [Windows Dependency Sources](vendor/sources/) records the inputs, compiler versions, and checksums. The script verifies and builds from the local archives.

```sh
JOBS=4 ./tools/build-windows-deps.sh
make -j4 OS=Windows_NT CXX=x86_64-w64-mingw32-g++ BUILD_DIR=bin/windows-x64 LDFLAGS=-s package-windows
```

On Windows I can rebuild the executable with `make package-windows` from w64devkit. When updating library versions, I also update the source archives and checksum manifest, rebuild the package, remove any obsolete DLLs, and test H.264 and FFV1 export before committing the corresponding files.

## License

I license the application under GPL-2.0-or-later. The Windows package links to the GPL configuration of FFmpeg with libx264 support. [License Text](LICENSE) and [Third-Party Notices](dist/windows-x64/licenses/) document the terms. The application source, corresponding dependency source archives, and build instructions are available with the binaries in this repository. I embed six Japanese glyphs for the export time labels under the SIL Open Font License. [Font Notice](dist/windows-x64/licenses/Mosaic-Time-Glyphs.txt)

## Edit and export

I drop a local video onto the window or enter its path and click **Open video**. Once the frame index is ready, I click **Scan all frames** to examine the entire picture on every frame. I can cancel the scan and review the frames it already examined. I use **Previous detection** and **Next detection** to move between frames with proposals, including after a gap. I use **Detect mosaic** when I want to check only the current frame and ROI. The right and bottom ROI edges are exclusive.

I click **Approve all candidates** after the scan to approve the results from every examined frame in one action. If candidates overlap, I use the higher-ranked grid on the shared pixels and keep the rest of each mask. I can still approve individual masks to give them priority over the batch. I can save or remove the batch as one item. When I run **Detect mosaic** on just one frame, **Approve all here** applies the same process to the candidates displayed for that frame.

I select an orange proposal from the candidate menu and click **Approve** to include that mask in the export. For full-scan results I can also click **Approve matching span** to include unambiguous neighboring matches, or **Add to selected** to attach a returning mask to an existing mosaic. Matching spans stop at a gap or competing match. I repeat the approval for each separate region on the same frame. I use **Approve ROI** when I want to approve a fixed mask using the current rectangle, grid, and inclusive frame range.

I see approved masks in green and click **Save mosaic** to mark an item in pink. Both states are included in the export. I can switch items, change frames, or rescan while keeping my edits. I use **Remove mosaic** to take an item out of the session. Opening a video starts a fresh session, and my edits last until I open a video or close the app.

I use **Track range** to follow the selected mosaic from the accepted frame in both directions across the selected interval. I use **Whole frame** or an ROI that encloses the movement. The **Confirmed spans** menu jumps to tracked intervals, and **Confirm tracked candidate** accepts a proposed frame after review. A scene cut ends automatic association with the current target. The full scan is available when I need independent proposals across a scene cut or a long gap.

I click **Preview restoration** to see the approved or saved masks on the current frame, then use **Show restored** to compare the result with the source. I use visible samples from neighboring frames when the alignment and block evidence support them. **Show evidence** marks those observations in teal and estimated areas in amber.

I enter an output path and click **Export**. The confirmation lists each item's continuous intervals with display times and inclusive video frame numbers. I resolve overlapping masks with incompatible grids before exporting. I confirm the plan to write the full video as H.264 MP4 or lossless FFV1 MKV. MP4 needs even video dimensions. I use FFV1 when I need exact RGB values outside the restored masks. I can copy compatible audio and cancel the export while it is running.
