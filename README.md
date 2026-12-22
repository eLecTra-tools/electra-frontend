# eLecTra GUI

Native viewer and front-end for the `electra` lecture-transcription pipeline (C, raylib, MuPDF, FFmpeg).
The pipeline is the eLecTra backend repository; this one is cloned into its `gui/` folder, and the
backend's `./install.sh` puts `electra` where the app finds it (see the backend's README).

## Install (macOS 15 or later, Apple silicon)

Paste this into Terminal (with the repository's `owner/name`):

```sh
curl -fsSL https://github.com/OWNER/NAME/releases/latest/download/install.sh | bash
```

or download the `.dmg` from the Releases page and drag eLecTra into Applications. Releases are not
notarized by Apple, so macOS blocks the first start of an app downloaded with a browser: open it once,
then *System Settings › Privacy & Security › Open Anyway*. The Terminal way does not have this step.

The app has everything inside except LaTeX and the speech model (about 360 MB): it offers to download
them, into `~/Library/eLecTra`, when you first use it. Writing notes also needs an AI command-line tool
of yours (Claude Code, Gemini CLI, ...), chosen in Settings. Reading, playing and Courses need neither.

To uninstall, delete `eLecTra.app`, `~/Library/eLecTra` and `~/.config/eLecTra`.

## What it does

- **Library**: lecture PDFs in tabs; slide badges open the deck at the right page, video badges play the
  recording in a built-in player tab at the right moment.
- **Video player**: click the picture to play/pause, double-click its left or right side to skip 10 s
  back or forward (more clicks, more seconds), hold it to play at 3× until you let go. `←` `→` skip
  10 s (`Shift`: 30 s), `<` `>` change the speed, `Space` plays/pauses.
  Over the seek bar (or dragging it) a small picture shows the video at that time: the keyframe
  before it, read straight from where the video's index, or for Webex's fragmented files their list of
  fragments (about 30 s each), puts it (one small request for a stream). A
  storyboard of pictures across the video fills in the background (for a stream once it has played
  a while with plenty buffered), so a nearby picture shows at once while the exact one comes.
  While a video plays the computer does not go to sleep or turn the screen off by itself (during a
  transcription or downloads it stays awake too, but the screen may turn off).
  *Zoom a region* (experimental, magnifier in the toolbar): drag a rectangle over the picture, such
  as Webex's camera tile, and it plays enlarged beside the video (bicubic filtering), outlined on the
  original; drag the grip between them to share the width differently (remembered; a double click
  puts it back). The magnifier always picks a new region; while picking, the previous one (also from the
  last video: Webex keeps the camera in the same corner) is outlined and **Use the previous region**
  (`Enter`) takes it back. The toolbar hides the region or picks another one; `Esc` cancels picking.
  **Enhance** (under the region, remembered) stretches its contrast, boosts local contrast and
  sharpens, so faint chalk stands out from the board; it cannot add detail the recording lacks.
- **New transcription**: runs `electra` in the background with live per-video progress and the log.
- **Courses** (Politecnico di Milano, macOS): sign in once with your Polimi account (SPID, CIE or Polimi
  credentials, on the university's own page in a window wide enough to show its QR code; resize
  or move it and it opens like that next time), then browse your WeBeep courses by
  academic year; a course opens in a tab of its own, beside your documents and videos (its arrow goes back
  to the list, the tab stays), with its recordings (from RecMan and Webex links on the course page). A
  recording streams into a player tab without being downloaded and resumes where you left it; the
  tab opens at once with a loader while Webex is asked for the link (closing it stops the opening;
  if the recording cannot be played, the tab says why and offers to try again), and an expired
  Webex link is renewed on its own. The player reads up to a minute and a half ahead (the lighter
  part of the seek bar), so slow patches of network go unnoticed; when it does run dry it pauses
  once ("Buffering N%") until a few seconds are in, instead of stuttering, and a connection that
  stops sending is reopened by itself after 6 s, without seeking by hand (`ELECTRA_DEBUG_VIDEO=1`
  traces the network on stderr). The **Materials** tab lists the files and links the
  teachers put on the course page (by section and folder): a file downloads with your WeBeep session
  into `~/Documents/eLecTra/<course>/` (`ELECTRA_MATERIALS_DIR` to change it) and opens (PDFs in a
  tab); "Download all" fetches the rest, and "Use as slides" makes the course folder the slides
  folder of a new transcription. The **transcribe** button of a recording asks Webex whether the
  teacher allows downloading it (if not, it says so and stays greyed out), gets the recording as
  **Settings** says, fetches the course's PDFs the same way, and adds it to the New transcription
  form with the course name and the slides folder. When a transcription finishes, a message says
  which folder its notes are in, and the recording gets a **notes** button next to it: it opens
  the notes, or lists them when the recording was transcribed more than once (eLecTra remembers
  each PDF it writes in `polimi/notes.tsv`, kept on sign-out; older notes are found by file name
  in the course's `Notes` folder, the output folder and the Library). A recording downloaded into the course
  folder (with *Course recordings: Download*) gets a **play** button that plays that file, offline and
  without Webex, from where you left it streaming; clicking the row still streams it. Its **trash** button moves the
  file to the Trash after asking (a tab playing it closes); the notes' links to it then play the recording
  on Webex (remembered in `polimi/removed.tsv`, kept on sign-out). The sign-in stays in eLecTra's own browser data until you sign out,
  including the Polimi and WeBeep sessions that a browser would end when it quits (kept in
  `polimi/sessions`, readable only by you); lists and positions are cached in the config folder
  (`polimi/`). A course page read in the last 30 minutes opens as saved, without asking WeBeep and
  RecMan again (its subtitle says when it was read; the refresh button reads it anew), and the
  course list is checked quietly at most every 12 hours. `ELECTRA_DEBUG_WEB=1` traces the hidden
  browser on stderr.
- **Settings** (`Cmd+,`): saved at once to `~/.config/eLecTra/config`, the file `electra` reads too.
  - *Course recordings*: **download** saves the video as
    `<course folder>/Recordings/<date> <title>.mp4` and the notes link to the file; **on demand**
    (default) reads only the sound from Webex into a temporary WAV (deleted once its notes are
    written, or when eLecTra quits), and the notes' video badges open the recording on Webex at
    that moment. (In the config file: `RECORDINGS=download|stream`, `DOCUMENTS=download|stream`.)
  - *Course documents*: **download** (default) saves the PDFs in the course folder, which is the
    slides folder; **on demand** fetches them into a temporary folder for each transcription and
    the notes' slide badges link to WeBeep (eLecTra opens them with your sign-in, at the page).
  - *Notes writer*: the LLM command-line tool `electra` uses (Claude Code, Gemini CLI, agy, or any
    command, with the prompt on its input or as the last argument), as `electra --configure` sets.
- **Selecting text** in a PDF: drag over the pages (also across pages; the view scrolls at the
  edges), double-click for a word, triple-click for a line; `Cmd+C` copies, `Cmd+A` selects the
  whole document, `Esc` clears. Dragging from a link selects its text instead of following it.
- **Finding text** in a PDF: `Cmd+F` (or the magnifier in the toolbar) opens a find bar; matches (any case)
  are highlighted as the pages are searched, and the first one from the page you are on is shown.
  `Enter` / `Cmd+G` go to the next one, with `Shift` to the previous one; `Esc` closes the bar.
- **Back** (the arrow in the toolbars, `Cmd+[` or `Backspace`) returns to where you were before: the tab you
  switched from, the document a link or the sidebar left, the course page a recording was played from,
  the course list a course was opened from; at the same page or time. A recording that was closed
  reopens there, and a document that is gone is skipped.
- **Minimal mode**: hide the sidebar (`Cmd+\` or `Cmd+Alt+S`) for a Preview-like reading view.

## Build from source

```sh
brew install raylib mupdf ffmpeg
make && ./electra-gui [file.pdf | video | folder]
make install            # symlink into ~/.local/bin
make app                # build/eLecTra.app (macOS); make install-app copies it into ~/Applications
./electra-gui --export-icon icon.png   # the app icon at 1024 px, for packaging
```

The app bundle (`make app`, `BUNDLE_ID=...` to change `org.electra.gui`) is ad-hoc signed and uses the
Homebrew libraries where they are installed, so it runs on a Mac that has them. It opens PDFs, videos and
folders from Finder (*Open With*, or dropped on its Dock icon), and runs `electra` through your login shell
like the bare binary. WebKit keeps the bundle's browser data apart from the bare binary's, so the first
start of the app may ask you to sign in to Polimi again.

## Releases

```sh
git tag v1.0.0 && git push origin v1.0.0
```

GitHub then builds the app, tries it on a fresh Mac (installs it with `install.sh`, transcribes a spoken
test lecture) and publishes the release (`.github/workflows/release.yml`). The backend comes from
`<owner>/electra-backend`, at the same tag if it has one; the repository variable `BACKEND_REPO` names
another. It must be public for the workflow to read it.

`make release` builds the same on this Mac, into `build/dist` (needs `brew install ghostscript cmake`
too; the backend is the folder this repository is in, or `BACKEND=...`), and `packaging/try_release.sh
build/dist` tries it. With an Apple Developer ID, `SIGN_IDENTITY` and `NOTARY_PROFILE` sign and notarize
it, and *Open Anyway* is no longer needed. The release contains programs under the GPL and AGPL
(`packaging/THIRD-PARTY.txt`), which the license of this repository has to allow for.

## Scripting

Every operation can be driven by a line-based command language; each command gets a one-line JSON reply.

```sh
./electra-gui --script test.ectl            # run a script, then quit (exit 1 if an `expect` failed)
./electra-gui --listen                      # accept commands on /tmp/electra-gui-<uid>.sock
./electra-gui --send state                  # ...and talk to it from another terminal (or an LLM agent)
printf 'open notes.pdf\nidle\nscreenshot /tmp/a.png\n' | ./electra-gui --send
```

`help` lists all commands. The useful ones for inspecting the app:

| command | |
|---|---|
| `state`, `get <key>` | full state as JSON / one value (`active.page`, `active.time`, `active.tex_mb`, `job.state`, `tooltip`, `awake`, ...) |
| `widgets [filter]` | every interactive widget of the last frame, with label, value and rectangle |
| `click <label>`, `dblclick`, `press`/`release`, `move`, `drag`, `scroll`, `pinch`, `key`, `type` | synthetic input through the real UI code (the video picture's halves are `picture left` / `picture right`) |
| `open <file\|URL> [page\|time]` | a PDF or video in a tab; an `http(s)://` video streams (`active.buffering`, `active.buffered` seconds read ahead, `active.stops`, `active.stalls`, `active.reopens`) |
| `speed <x>` | playback rate of the active video (0.5–4, pitch kept); also the speed button and `<` `>` |
| `links`, `link <text>` | links visible in the active PDF, with the same descriptions as the tooltips |
| `find <text>`, `find-next [-1]` | search the active PDF with the find bar (`find.open`, `find.count`, `find.current`, `find.done`) |
| `drag-link <text>` | drag across a visible link, selecting its text; `active.selection` is the selected text, `clipboard` what was copied (a `--script` run keeps copies inside the app) |
| `get widget.<label>` | the value of a widget drawn in the last frame (`widget.seek preview`: the time shown, and of its frame) |
| `idle`, `wait-for <label>`, `wait-job` | wait for rendering/seeks/animations (the reply says how long, `ms`), a widget, or the electra run |
| `wait-until <key> <op> <value> [s]` | like `expect`, waiting until it holds (`courses.loading == false`, `active.title == ...`) |
| `view library\|new\|courses\|settings` | switch views (`Cmd+1` `Cmd+2` `Cmd+3` `Cmd+,`); `courses.*` keys describe the Courses view, `config.*` (`recordings`, `documents`, `llm`, `llm_command`, `llm_mode`) the settings, `form.video` the last video added |
| `screenshot <png>` | what is on screen |
| `expect <key> <op> <value>` | assertion (`== != < <= > >= ~ !~`; `~` contains, `!~` does not) |

Labels may be prefixed with a widget kind to disambiguate: `click button:Open`, `click "field:Course"`.

With `--script` the app ignores the real mouse and keyboard, so runs are deterministic; with `--listen`
you can keep using the app while an agent drives it.

## Tests

```sh
make test               # unit tests: links, runner, script language, video decoder
make test-asan          # ...under AddressSanitizer + UBSan
make test-tsan          # ...under ThreadSanitizer
make test-setup         # the first-use download offer of a release
make test-gui           # end-to-end (test-setup too): tests/gui_smoke.ectl against generated fixtures (needs a display)
make test-gui-asan      # end-to-end with a sanitized build of the whole app
make test-gui-tsan
make test-stream        # streaming in real time through network faults (tests/slow_http.py), ~1 min
make test-stream-tsan   # ...under ThreadSanitizer
```

The GUI tests run in `build/fixtures` with their own config dir, and leave screenshots there.

## Platforms

Developed and tested on macOS. Everything that is not yet cross-platform is tracked in [PORTING.md](PORTING.md).
