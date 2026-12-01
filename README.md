# Automatic Mosaic Remover

I use this desktop app to reduce a block mosaic with a manually selected frame interval, region, and grid. I can also detect candidate grids and review their masks on the current frame. Restoration combines block fidelity and total variation with visible samples from confirmed neighboring frames. I describe the remaining shifted-grid work in the [Detailed Design](doc/detailed_design.md). A permanently hidden region has insufficient evidence to recover its original fine detail.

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

I license the application under GPL-2.0-or-later. The Windows package links to the GPL configuration of FFmpeg with libx264 support. [License Text](LICENSE) and [Third-Party Notices](dist/windows-x64/licenses/) document the terms. The application source, corresponding dependency source archives, and build instructions are available with the binaries in this repository.

## Edit and export

I drop a local video onto the window or enter its path and open it. The app indexes the frame count in the background before enabling the scrubber. I choose the first and last frames inclusively, then drag the region over the video or type its exact bounds. The bottom and right ROI edges are exclusive. For manual restoration, I enter the block width, height, and X and Y offsets in input pixels.

I click **Detect mosaic** to review candidates on the current frame. The amber overlay shows the selected candidate, and its menu shows the dimensions, offsets, and evidence score. Regular textures can produce grid evidence, so I use **Dismiss candidate** to discard a proposal or **Use candidate** to accept it. An accepted mask appears in teal. I can refine it by narrowing the ROI or adjusting the grid fields. I can keep one accepted candidate at a time. **Use manual ROI** returns to editing the selected frame interval with a fixed ROI and grid.

I select a frame interval that includes the accepted frame and click **Track range** to follow that mosaic in both directions. Tracking matches surrounding patches and checks for the grid near the predicted position on each frame. The app checks every frame in the selected interval. When it loses the target, it searches the ROI and can resume after two matching frames in the same shot. The track summary shows the number of confirmed frames and the **Confirmed spans** menu lets me jump to them. I review amber masks labeled **Needs review** and use **Confirm tracked candidate** when I want to confirm that frame. I review the teal confirmed masks before export. The ROI is fixed throughout the interval, so I use **Whole frame** or an ROI that encloses the full movement. Changing the interval, ROI, or grid clears the track so I can run it again.

Without a track, the accepted mask applies to its original frame. With a track, I export the confirmed masks clipped to the ROI, with untracked frames left untouched. A scene cut ends automatic association with the original target. I can review a candidate at the cut or accept a new candidate to start another track. Backward tracking reads bounded batches and can seek to independently decodable FFV1 or H.264 keyframes. I validate the decoded ordinal and timing against the display index and fall back to sequential decoding when the seek cannot be verified. The tracker searches the full ROI on recovery and scene changes. During longer gaps it alternates a bounded search near the prediction with periodic full ROI checks.

I select **Preview restoration** to process the current frame and use **Show restored** to compare it with the source. For tracked masks, I look at up to eight neighboring frames in each direction within half a second of the target. I use an observed pixel only when at least two confirmed, aligned references agree and the source block supports the target's decoded mean. I use the single-frame estimate elsewhere. **Show evidence** marks accepted observations in teal and estimated areas in amber. I enter an output path and export to H.264 MP4 or lossless FFV1 MKV. MP4 requires the libx264 encoder and even video dimensions. The lossless output preserves unchanged RGB pixels in the processing raster. I can copy compatible audio and cancel an export while it is running. I can scrub backward immediately after an index completes, but this first version decodes forward from the beginning to find an earlier frame.
