# YouTube app for Tizen TVs (yttv): handoff

For the person or AI that continues this work. Read it fully before changing or building anything.
State: 2026-12-29. Tested TV: Samsung S95C, Tizen 9.

Two parts:

| Part | What | Where |
|---|---|---|
| `yttv-tizen` | The app: C code in `src/`, a small .NET launcher in `app/` | Folder you got from Namer03, not on GitHub |
| mpv | The player library `libmpv.so` | `github.com/Namer03/mpv`, branch **`youtube/tizen`** |

Use the branch `youtube/tizen` only. Do not build from `master`, and do not merge this branch into it.

## 1. What is tested and what is not

| Version | mpv | Status |
|---|---|---|
| TPK `yttvnative-0.1.0.tpk` of 2026-12-13 | `620152425` + `ci/tizen/youtube-known-good.patch` | Same playback code as a build that played on the S95C. Its last change (signature decipher in the app) was never confirmed on a TV |
| Branch `youtube/tizen` | Fluxa's newer mpv (`8a279f4028`) + the YouTube fixes | Compiles, and the app links against it. **Not run on a TV yet** |

If the new branch misbehaves, compare with the known good player first:

    git checkout -b youtube-known-good 620152425
    git show origin/youtube/tizen:ci/tizen/youtube-known-good.patch | git apply

## 2. What the branch adds to mpv

| Change | File | Why |
|---|---|---|
| No Annex B setup data for the TV | `video/decode/vd_esplus.c` | YouTube's HLS is H.264 in MPEG-TS. The TV reads `codec_data` as avcC/hvcC and crashed in prepare |
| An audio-only flush is no seek | `video/out/tizen_esplus.c` | mpv resets its audio output when the sound starts. The TV took that as a seek that never finished, and the picture stood still at the resume point |
| `MPV_RENDER_RENDERER=gpu` works again | `video/out/vo_libmpv.c` | The app picks the renderer with this variable. The newer mpv ignored it and tries `gpu-next` first |

A third crash fix from the TPK (no `av_packet_unref` on a packet that was never allocated, `convert()` in
`vd_esplus.c`) was already in the newer mpv.

Differences between the two mpv versions that matter here:

- `MPV_ESPLUS_BIND` and `MPV_ESPLUS_RUNNER` no longer exist. The video plane is always bound on mpv's own thread, which is
  what the app uses by default. `YTTV_BIND=main` has no effect with this branch.
- `MPV_ESPLUS_VIDEO_SYNC=1` turns on Fluxa's own picture path. Leave it unset: the app was never tested with it, and the
  audio flush fix is only active without it.

## 3. The JavaScript engine

It is **not in mpv**; mpv is built with `-Djavascript=disabled`, and that is correct.

- The app compiles in its own QuickJS-ng (`vendor/quickjs`), used by `src/nsig.c`.
- It runs yt-dlp's `ejs` solver (`app/res/nsig-lib.js`, `nsig-core.js`, version 0.9.0) on YouTube's current player script.
- It solves the `n` value and the ciphered signature. The app fetches newer `ejs` releases by itself and checks their SHA-256.

Checked on a PC on 2026-12-29 with YouTube's live player `4c4e7363`: engine loaded, `n` solved, signature function ran,
ready after 8 s. That proves the functions run, not that YouTube accepts the resulting URLs. On the TV, look for:

    nsig: n solver ready, signature decipher ready
    nsig: player <id> ready with ejs <version>

`missing`, `unusable` or no `nsig:` line at all means that the engine is the problem.

## 4. Open problems

1. **Slow starts, 2.5 to 4.5 s.** Most videos fell back to HLS, because YouTube refused the signed-in stream with HTTP 403 or its
   URL was ciphered. Signed-in DASH starts in about 0.5 s. Deciphering was added last and needs checking on a TV. Read these lines:
   `player: account formats: N with a URL, M ciphered (K not deciphered)` and
   `player: stream refused, HTTP ..., client ..., parameters: ...`.
2. **Remaining 403s.** Cause unknown. Suspects: the `n` value or a missing proof-of-origin token. Compare with yt-dlp's TV client.
3. **VP9 (needed for 4K).** The TV player crashed in prepare on every VP9 video, so H.264 comes first
   (`YTTV_PREFER_H264`, set in `src/tizen.c`; `watch.c` only checks whether it exists). The crash fixes and the audio setting came
   afterwards, so VP9 may work now. Not tested.
4. **HLS probing.** FFmpeg still read about 1.2 MB before playing. The limits in `src/player.c` did not visibly help.
5. **Leftover.** A diagnostic in the home feed logs ad-like keys. Remove it when no longer needed.
6. **Not implemented:** Kids profiles, parental code, purchases and memberships, DRM films, HDR, ads. Members-only videos fail correctly.

Settings found by testing on the TV. Do not change them without a TV test:

| Setting | Reason |
|---|---|
| `MPV_ESPLUS_AUDIO=surround` | With the 16-bit 48 kHz stereo mode the TV player crashed in prepare on every video |
| Video and audio loaded as two sources (`edl://`) | A combined HLS master playlist never delivered audio |
| `background-color=#00000000` | mpv's black background covered the video plane |
| `cache-secs=36000`, `demuxer-max-bytes=48MiB` | A 20 s limit caused regular stalls |
| mpv calls from the main thread are asynchronous | Waiting there can lock up the app and mpv |

## 5. Build

Linux or WSL, x86_64.

Needed: `git`, `curl`, `python3`, `meson` (1.3 or newer), `ninja`, `cmake`, `pkg-config`, `make`, a C/C++ compiler, the .NET 8 SDK, and the
toolchain `arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz` from
<https://github.com/openlgtv/buildroot-nc4/releases>. The tested release is `webos-a38c582`. The toolchain is made for webOS;
it is right for this too.

    mkdir -p ~/.cache/webos-toolchain/sdk
    tar xf arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz -C ~/.cache/webos-toolchain/sdk
    ~/.cache/webos-toolchain/sdk/arm-webos-linux-gnueabi_sdk-buildroot/relocate-sdk.sh

Put both folders next to each other, then build the player once and the app after each change:

    git clone -b youtube/tizen https://github.com/Namer03/mpv.git mpv-fork-tizen
    ./mpv-fork-tizen/ci/tizen/build.sh
    cd yttv-tizen && ./build.sh

- Player: `mpv-fork-tizen/tizen-build/out/libmpv.so`. The app's build script copies it into the package.
- Package: `yttv-tizen/app/bin/Release/tizen80/yttvnative-0.1.0.tpk`.
- `TIZEN_CROSS_SDK` sets another toolchain folder, `MPV_TIZEN` another player build folder, `DOTNET` another `dotnet`, `JOBS` the
  number of parallel jobs for the player.
- `bad interpreter` or `\r` errors: the scripts have Windows line endings. Run `sed -i 's/\r$//' build.sh Makefile`.

## 6. Install and read the log

The TV needs developer mode with your PC's IP address. Retail Samsung TVs also need the package re-signed with a Samsung certificate made for
that TV (Tizen Studio's Certificate Manager, or Apps2Samsung).

    sdb connect <tv-ip>
    sdb install yttvnative-0.1.0.tpk
    sdb shell 0 execute yttvnative.yttv

Log of this run: `http://<tv-ip>:8098/`. The run before, for example one that crashed: `http://<tv-ip>:8098/previous`.
Fluxa uses the same port, so close it first. Installing closes the app. Logs can contain stream addresses: do not post them.

First test for the new branch, in this order:

1. The `nsig:` lines appear, and the log says `Using the gpu renderer.`
2. A normal video starts, with sound.
3. A video resumes from the middle (the audio flush fix).
4. Pause, resume, and several jumps.
5. A live stream (HLS only).
6. Then VP9, with the `YTTV_PREFER_H264` line in `src/tizen.c` commented out.

## 7. TV files that may be needed

The app builds **without** any of these. They help when a crash or a changed function has to be looked up. They are Samsung's
files: take them from your own TV, do not publish them, and do not put them in the package. Paths are from the S95C (Tizen 9);
other models can differ.

Video and sound, the most important ones:

| File on the TV | Used for |
|---|---|
| `/usr/lib/libesplusplayer.so` | The TV's player, called by mpv (`video/out/tizen_esplus.c`). First file to check on another Tizen version |
| `/usr/lib/libtrackrenderer.so` | Works under the player: prepare, seek, dropped pictures |
| `/usr/lib/gstreamer-1.0/libgstomx.so` | The hardware decoder |
| `/usr/lib/libgstreamer-1.0.so.0`, `/usr/lib/libgstbase-1.0.so.0`, `/usr/lib/libgobject-2.0.so.0` | Media framework under the player |
| `/usr/lib/libtbm.so.1` | Picture memory |

Window, input and graphics:

| File on the TV | Used for |
|---|---|
| `/usr/lib/libecore_wl2.so.1`, `/usr/lib/libecore.so.1` | Window and main loop |
| `/usr/lib/libecore_input.so.1`, `/usr/lib/libecore_imf.so.1` | Remote and keyboard |
| `/usr/lib/libwayland-egl.so.1`, `/usr/lib/libEGL.so.1` | Drawing surface |
| `/usr/lib/driver/libmali.so` | Graphics driver |

App functions:

| File on the TV | Used for |
|---|---|
| `/usr/lib/libcapi-appfw-application.so.0` | App start and lifecycle |
| `/usr/lib/libcapi-system-info.so.0` | Model name |
| `/usr/lib/libcapi-network-bluetooth.so.0`, `/usr/lib/libcapi-network-bluetooth-tv.so.0` | Microphone in the remote |
| `/usr/lib/libcurl.so.4` | All network requests |
| `/usr/lib/libcrypto.so.1.1` or `/usr/lib/libcrypto.so.3` | Checks downloaded `ejs` files |
| `/etc/ssl/ca-bundle.pem` | Certificates for mpv's HTTPS |

To see which functions a library offers: `readelf -Ws --dyn-syms libesplusplayer.so`. mpv looks functions up by name while
running, so a renamed one shows up in the log, not in the build.

## 8. Where things are in the app

| File | Content |
|---|---|
| `src/yt.c` | YouTube requests, stream choice, sign-in |
| `src/nsig.c` | JavaScript engine: `n` value and signature |
| `src/watch.c` | Watch page, start of a video, SponsorBlock, H.264 before VP9 |
| `src/player.c` | mpv options and commands |
| `src/tizen.c` | TV window, remote, microphone, log server, mpv environment variables |
| `src/desktop.c` | PC version for working on the interface: `make && ./build/yttv` |
| `app/Program.cs` | Loads the library, shows the log if that fails |

## 9. Rules for continuing

- Work on `youtube/tizen` or a branch from it, never on `master` or the `fluxa/*` branches.
- Never commit logins, tokens, stream addresses, certificates or TV files.
- Change one thing at a time, test on the TV, and write the result into this file, also when it did not help.
- Never claim that something works on the TV when it was only built.
