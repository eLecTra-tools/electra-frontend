# Cross-platform status

The GUI is developed and tested on macOS. This file tracks everything that is macOS-only, POSIX-only,
or untested elsewhere, so it can be ported later. **Keep it updated** whenever platform-specific code
is added or a gap is closed.

Legend: ✅ works · ⚠️ degraded fallback · ❌ missing · ❔ written but never built or tested

## Summary

| Area | macOS | Linux | Windows |
|---|---|---|---|
| Build (Makefile) | ✅ | ❔ | ❌ |
| Running electra (job runner) | ✅ | ❔ | ❌ |
| Scripting socket (`--listen` / `--send`) | ✅ | ❔ | ❌ |
| File dialogs | ✅ | ⚠️ zenity | ❌ |
| Open files and links, show in file manager | ✅ | ⚠️ folder only | ❔ |
| Trackpad scrolling, rubber band, pinch | ✅ | ⚠️ | ⚠️ |
| Scroll events resampled to frames (no judder) | ✅ | ❌ | ❌ |
| Prompt window move/resize, redraw while resizing | ✅ | ⚠️ | ❌ |
| Title bar styling | ✅ | ❌ | ❌ |
| App icon | ✅ Dock | ❔ window icon | ❔ window icon |
| App bundle / desktop integration | ✅ `.app` | ❌ | ❌ |
| Updating itself | ✅ | ❌ | ❌ |
| Double-click interval (system setting) | ✅ | ⚠️ fixed 0.4 s | ⚠️ fixed 0.4 s |
| No idle sleep while playing / working | ✅ | ❌ | ❌ |
| Move to Trash (deleting a downloaded recording) | ✅ | ❌ | ❌ |
| Courses (embedded browser for the Polimi sign-in) | ✅ WebKit | ❌ | ❌ |
| Fonts | ✅ | ⚠️ | ❌ |
| Threads (decoder, page renderers) | ✅ | ❔ | ❌ |
| Paths, config dir | ✅ | ❔ | ❌ |
| Tests and fixtures | ✅ | ❔ | ❌ |

The electra backend itself (`eLecTra.sh`) is a bash script: on Windows it needs WSL or a port of its own.

## Details

### Build — `Makefile`
- On macOS the build also compiles `src/*.m` (Objective-C with ARC, `web_mac.m`) and links WebKit.
  Elsewhere only `src/*.c` is built and `web_none.c` stands in.
- Only `Darwin` (Homebrew prefix) and a generic Linux branch (`pkg-config raylib`, `-lmupdf -lmupdf-third`)
  exist. The Linux branch has never been run; distro MuPDF packaging differs (some need
  `-lmupdf-third`, some don't, some lack it entirely).
- No Windows toolchain (MSVC or MinGW). It needs raylib, MuPDF and FFmpeg builds plus a pthreads
  replacement (see Threads).
- The sanitizer targets assume clang or gcc flags; `-fsanitize=thread` isn't available with MSVC.

### Job runner — `src/runner.c`
- POSIX only: `fork`/`execv` through `$SHELL -lc`, `pipe` plus non-blocking `fcntl`, `setpgid`, and
  `kill(-pgid, SIGTERM/SIGKILL)` to cancel the whole pipeline (whisper, claude, ...), `waitpid`.
- Windows: stubbed (`runner_start` returns "not supported, use WSL"). A port needs `CreateProcess`
  with redirected pipes, a Job Object to kill the process tree, and an overlapped or threaded pipe reader.

### Models and usage of the notes writer — `src/llm.c`
- `popen` of the user's login shell (`$SHELL -lc`) running `electra --llm-info`; on Windows it needs the same
  replacement as the job runner.

### Scripting control channel — `src/control.c`
- Unix domain sockets (`AF_UNIX`, `sockaddr_un`, 104-byte path limit on macOS), `chmod 0600`,
  `unlink`, default path `/tmp/electra-gui-<getuid()>.sock`.
- Non-blocking stdin with `fcntl(STDIN_FILENO, O_NONBLOCK)` for `--script -`.
- Windows: named pipes (`\\.\pipe\electra-gui-<user>`) or AF_UNIX through Winsock (Windows 10+).
  Stdin polling needs `PeekNamedPipe` or a reader thread.

### File dialogs — `src/platform.c` (`plat_dialog_*`)
- macOS: `osascript` (`choose folder` / `choose file`), run on a background thread with `popen`.
- Linux: `zenity` only. Missing: `kdialog` fallback, the XDG desktop portal, and a message when no
  dialog tool exists (the buttons currently just do nothing).
- Windows: stubbed (`plat_dialog_open` returns false). Needs `IFileOpenDialog` (multi-select,
  folder picking).

### Opening files and showing them in the file manager — `src/platform.c`
- `plat_open`: `open` (macOS), `xdg-open` (Linux), `ShellExecuteA` (Windows; ANSI, so non-ASCII paths break).
- `plat_reveal` (the toolbars' folder button): `open -R` (Finder, file selected); Linux opens the
  containing folder with `xdg-open` (no selection; `dbus-send ... org.freedesktop.FileManager1.ShowItems`
  would select it); Windows `explorer /select,` (untested).
- Spawning uses a double `fork` + `execvp` (POSIX).

### Gestures and scrolling — `src/platform.c` (`plat_gestures_*`), `src/input.c`
- macOS: AppKit local event monitor through the Objective-C runtime and a C block (needs clang
  `-fblocks`, the default on Apple). It provides exact point deltas, momentum phases (for the rubber
  band) and pinch.
- Elsewhere: falls back to raylib's wheel × 40 pt per notch. No precise/trackpad detection, so no
  rubber band, and no pinch zoom (Ctrl + wheel still zooms). Linux trackpads (libinput/Wayland) send
  smooth deltas that GLFW reports in different units, so speed needs tuning there.
- Trackpad events are resampled to the frame clock (`src/resample.c`, portable) using `NSEvent.timestamp`
  and `CLOCK_UPTIME_RAW` (`clock_gettime_nsec_np`, macOS only). Elsewhere wheel deltas are summed per
  frame, which judders when events and frames run at different rates; a port needs event timestamps
  (libinput/Wayland provide them; Windows `GetMessageTime`) in the same clock as the frame time.
- Samples are taken at a steady frame clock (`fc_tick`), not at the time each frame starts: with
  OpenGL on macOS the swap returns unevenly (frames start 5 and 12 ms apart at 120 Hz while the
  display shows one per 8.3 ms). The refresh period comes from `NSScreen.maximumFramesPerSecond`;
  a port passes its display's rate (GLFW `glfwGetVideoMode` refresh rate, DXGI on Windows). At 60 Hz
  macOS starts two frames per refresh; the clock then steps by the frames' average spacing.
- Mouse-wheel notches glide (eased in `pdfview.c`) on every platform.
- Frame pacing relies on vsync (no software limiter during gestures); this is fine on macOS. On Linux
  without a compositor and on some Windows drivers, vsync may not throttle.

### Main loop and window operations — `src/platform.c` (`plat_wait_events`, `plat_on_live_resize`), `src/main.c`
- Between idle frames macOS waits on AppKit events (`nextEventMatchingMask:untilDate:...dequeue:NO`)
  instead of sleeping, and hands title-bar and window-edge clicks to AppKit at once, so moves and
  resizes start without a frame of delay. Elsewhere it is a plain `WaitTime` sleep (up to 16 ms of
  extra input latency at idle); GLFW's `glfwWaitEventsTimeout` would do, but raylib doesn't expose it.
- macOS polls no events during a live resize; the app redraws from `NSWindowDidResizeNotification`
  (rendering with `SwapScreenBuffer`, no polling). Windows blocks the same way during moves and
  resizes (modal loop) and needs the equivalent (`WM_SIZING`/`WM_MOVING`, or GLFW's refresh callback
  if raylib is built from source). X11/Wayland don't block.

### App icon — `src/ui.c` (`ui_app_icon`), `src/platform.c` (`plat_set_app_icon`)
- The icon is drawn at startup (the sidebar logo). macOS: `-[NSApplication setApplicationIconImage:]`
  (Dock and app switcher, while running); the `.app` bundle's `.icns` is made from it by `make app`.
  Elsewhere: raylib's `SetWindowIcon`, untested; Wayland ignores window icons and needs a `.desktop`
  file. `electra-gui --export-icon icon.png` writes the 1024 px source for packaging.

### Double-click interval — `src/platform.c` (`plat_double_click_interval`)
- Double-clicking a side of the video seeks ±10 s. macOS reads `+[NSEvent doubleClickInterval]`
  (System Settings › Accessibility › Pointer Control); elsewhere it is a fixed 0.4 s. Windows has
  `GetDoubleClickTime()` (milliseconds); GTK desktops have `gtk-double-click-time`.

### Keeping the computer awake — `src/platform.c` (`plat_keep_awake`), `src/main.c`
- Each frame `app_frame` asks for a level: the display stays on while any video plays, the system
  stays awake (display may sleep) while a transcription or a download runs. macOS: an IOKit power
  assertion (`IOPMAssertionCreateWithName`, `PreventUserIdleDisplaySleep` / `PreventUserIdleSystemSleep`),
  visible in `pmset -g assertions`; only a change of level reaches the OS.
- Elsewhere: a no-op. Windows needs `SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED /
  ES_SYSTEM_REQUIRED)`; Linux `org.freedesktop.ScreenSaver.Inhibit` over D-Bus (or
  `systemd-inhibit`, or the XDG portal's `Inhibit` in a sandbox).

### Moving files to the Trash — `src/platform.c` (`plat_trash`)
- Deleting a downloaded course recording moves it to the Trash, so it can be put back. macOS:
  `-[NSFileManager trashItemAtURL:resultingItemURL:error:]` through the Objective-C runtime.
- Elsewhere: not supported (the app says so and keeps the file). Linux needs `gio trash` or the
  freedesktop.org Trash spec; Windows `SHFileOperationW` with `FOF_ALLOWUNDO` (or `IFileOperation`).

### App bundle — `Makefile` (`app`, `install-app`), `packaging/Info.plist`, `src/platform.c`
- macOS only: `build/eLecTra.app` with the binary, `Info.plist` (document types for PDFs, movies and
  folders, `NSHighResolutionCapable`), an `.icns` from `--export-icon` (`sips`, `iconutil`), ad-hoc
  signed. Its Homebrew dylibs stay where they are; `packaging/release.sh` makes the self-contained one
  (libraries into `Contents/Frameworks` with `otool` / `install_name_tool`, tools into
  `Contents/Helpers`, the backend and Python into `Contents/Resources`) as a DMG, for Apple silicon and
  the macOS version it is built on or later. `setup.c` finds that backend with `_NSGetExecutablePath`;
  elsewhere there is no bundled electra (AppImage or an installer would need the same).
- Files from Finder and the Dock arrive as "open" Apple events: `plat_accept_opened_files` adds
  `application:openURLs:` to GLFW's `GLFWApplicationDelegate` class before the window is created.
  Linux needs a `.desktop` file (`Exec=electra-gui %F`, `MimeType=`); Windows file associations.
- The job runner falls back to the login shell from `getpwuid` when `SHELL` is unset (apps started
  from Finder have no shell environment of their own).

### Updates — `src/update.c`, `packaging/install.sh`
- The bundled `install.sh` finds, downloads and swaps in a new version, using macOS tools (`plutil`,
  `codesign`, `ditto`, `open`, `stat -f`, `sort -V`). `update.c` finds it with `_NSGetExecutablePath`
  and starts the swap with `fork`/`setsid`. Elsewhere there is no installer and no update is offered;
  a port needs its own script with the same options and output (on Windows, also a process launch).

### Window chrome — `src/platform.c` (`plat_style_titlebar`)
- macOS: transparent title bar with the app background color and the dark appearance, through
  `NSWindow` calls. Other platforms: no-op, so the default light or dark system title bar shows.
  Windows 10+ could use `DwmSetWindowAttribute(DWMWA_USE_IMMERSIVE_DARK_MODE / DWMWA_CAPTION_COLOR)`.

### Fonts — `src/ui.c`
- The search list is SF Pro / SF Mono (user and system font dirs), `/System/Library/Fonts/SFNS*.ttf`,
  and Arial/Courier from `/System/Library/Fonts/Supplemental`, then DejaVu paths (Debian/Ubuntu
  layout only) and finally the raylib default font.
- Missing: fontconfig lookup on Linux; `C:\Windows\Fonts\segoeui.ttf` / `consola.ttf` on Windows.
- `~` is expanded with `$HOME`.

### Threads — `src/vdec.c`, `src/video.c`, `src/pdfview.c`, `src/platform.c`
- pthreads: mutexes (including `pthread_mutex_trylock`), condition variables, `pthread_create` and
  `pthread_join`. Each open PDF has a pool of 4 rasterizer threads (`NWORKERS` in `pdfview.c`). MuPDF
  locking is also implemented with pthread mutexes. Portable to Linux. Windows needs winpthreads (MinGW), C11
  `<threads.h>`, or a small wrapper over SRW locks and condition variables.
- Tests use `usleep` and `<stdatomic.h>`.

### Paths and filesystem — `src/main.c`, `src/commands.c`, `src/links.c`, `src/platform.c`
- `/` as the only separator (`base_name`, `strip_slash`, "absolute means starts with `/`" in
  `make_abs`/`abs_path`), `~` expansion via `$HOME`, `realpath`, `getcwd`, `opendir`/`readdir`,
  `mkdir(path, 0755)`, `access`.
- Link parsing assumes `file:///absolute/path` URIs. Windows needs `file:///C:/...` handling and
  drive letters.
- Config dir: `$XDG_CONFIG_HOME/eLecTra` or `~/.config/eLecTra` (shared with electra's own config).
  Windows would use `%APPDATA%\eLecTra`.
- `strcasecmp`/`strcasestr` (POSIX/BSD; not in MSVC).
- Settings view (`src/settings_view.c`): whether an LLM tool is installed is checked with `access(X_OK)`
  over `$PATH` split at `:` plus `/opt/homebrew/bin`, `~/.local/bin` and similar; Windows splits at `;`
  and needs `.exe`/`.cmd` suffixes.

### Keyboard shortcuts and labels — `src/input.c`, `src/main.c`
- `inp_mod()` accepts Cmd (Super) or Ctrl, so shortcuts work everywhere. But tooltips are written for
  macOS ("Cmd+\", "Cmd+["), and Super is reserved by most Linux desktops: show "Ctrl" off macOS.

### Session — `src/session.c`
- Portable C over raylib's window functions, except `rename` over an existing file (POSIX; Windows needs
  `MoveFileEx` with `MOVEFILE_REPLACE_EXISTING`). Wayland doesn't let an app place its window.

### Video playback — `src/vdec.c`, `src/video.c`, `src/vthumb.c`
- FFmpeg (including libavfilter's `atempo` for playback speed and the voice filters) and raylib audio are portable. Only software decoding is used everywhere; hardware decoding
  (VideoToolbox / VA-API / D3D11VA) is not wired up on any platform.
- Seek bar previews (`vthumb.c`): FFmpeg and pthreads only, portable.
- The zoomed region (experimental) uses a GLSL 330 fragment shader (bicubic, `video_draw_region`):
  fine wherever raylib runs on OpenGL 3.3; on OpenGL ES (`#version 100`) it fails to compile and the
  region falls back to bilinear filtering, and Enhance (done in the same shader) is unavailable.

### Tests — `tests/`, `Makefile`
- `tests/fake_electra.sh` and `tests/make_fixtures.sh` are bash; fixtures need `ffmpeg` and `pdflatex`
  on `PATH`.
- The end-to-end GUI tests need a display. macOS works from a normal terminal; Linux CI would need
  Xvfb (or a Wayland headless compositor) plus an audio sink.
- `screencapture` is only used for manual checks (title bar); it needs Screen Recording permission.

### Courses: the embedded browser — `src/web.h`, `src/web_mac.m`, `src/web_none.c`
- The Courses view reads WeBeep, RecMan and Webex as the signed-in user, through a hidden browser
  that runs a script in each page and returns a string. On macOS it is a `WKWebView` with the
  default persistent `WKWebsiteDataStore` (cookies survive restarts; "Sign out" clears it), shown
  in its own `NSWindow` (about 1100×860, wide enough for the pages' QR code; its frame is remembered
  with `setFrameAutosaveName`) only when it stops on a sign-in page (address contains `login`, `idp`,
  `saml`, `idbroker`, ...). Its user agent ends in `Version/18.0 Safari/605.1.15`.
- Linux and Windows: `web_none.c` reports it unsupported and the view says so. A port needs an
  embedded browser with persistent cookies and "run async JS in the page": WebKitGTK
  (`webkit_web_view_evaluate_javascript`) on Linux, WebView2 (`ExecuteScriptAsync`) on Windows.
  Everything else (`courses.c`, the view, the stream player) is portable C.
- Session cookies (WeBeep, the Polimi sign-in) are saved from the browser's cookie store after each
  task and put back at start (`web_keep_sessions`, `WKHTTPCookieStore`), so a restart does not
  sign out. A port does the same with its engine's cookie manager.
- Course files download through the same browser (`web_download`: `WKDownload`, macOS 11.3+), so
  they carry the session cookies. A port needs the equivalent (WebKitGTK `webkit_web_view_download_uri`,
  WebView2 `DownloadStarting`). The default folder is `$HOME/Documents/eLecTra` (POSIX `HOME`; Windows
  would want the Documents known folder).
- Transcribing a streamed recording reads its sound with FFmpeg (`src/audiox.c`, own thread, the
  same reconnect options) into a 16 kHz mono WAV: portable. Temporary files go to
  `$TMPDIR/eLecTra-<uid>` (`courses_temp_dir`, `getuid`) and are removed at quit with `nftw`;
  Windows needs `GetTempPath`, no uid, and a recursive delete without `nftw`.
- Streams are plain HTTPS MP4 opened by FFmpeg (`vdec_open_cancellable`: reconnect options, a
  15 s read timeout, an interrupt callback for closing and for the reader's stall watch), so they
  work wherever FFmpeg has TLS. The decoder's reader and decoder threads and its timed waits use
  pthreads (`pthread_cond_timedwait` with `CLOCK_REALTIME`). `tests/stream_tests.sh` needs bash,
  python3 and ffprobe.
- An open PDF is read again when its file changes: `pdf_outdated` (`src/pdfview.c`) compares `st_ino`,
  size and `st_mtime`. On Windows `st_ino` is 0, so size and time decide, and a file open in MuPDF
  cannot be replaced: it would have to be opened with `FILE_SHARE_DELETE`.
- Scripted runs (`--script`) use a hidden window and a muted device; `plat_background` (`platform.c`) also
  keeps the app out of the Dock and never active, through AppKit. Elsewhere it does nothing: check that a
  hidden GLFW window still renders there.
