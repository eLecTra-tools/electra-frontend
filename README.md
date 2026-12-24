> An AI-assisted project with no real purpose and no guarantee, made just for fun to test the abilities and skills of Claude Opus and Antigravity models

# eLecTra

A macOS app to watch lectures, read slides and turn recordings into PDF notes. It also browses and streams Politecnico di Milano courses (WeBeep, Webex).

## Install

Needs macOS 15 and Apple silicon.

```sh
curl -fsSL https://github.com/eLecTra-tools/electra-frontend/releases/latest/download/install.sh | bash
```

Or get the `.dmg` from [Releases](https://github.com/eLecTra-tools/electra-frontend/releases). It is not notarized: allow it in *System Settings › Privacy & Security*.

The app looks for new versions on GitHub when it starts, and updates itself when you say so.

On first use it downloads LaTeX and the speech model (360 MB). Writing notes needs an AI command-line tool, such as Claude Code or Gemini CLI.

## Build

```sh
brew install raylib mupdf ffmpeg
make run
make test test-gui
```

`make release` builds the `.dmg` (needs the [backend](https://github.com/eLecTra-tools/electra-backend), see `packaging/release.sh`). Pushing a `v*` tag publishes a release.

License: [AGPL-3.0](LICENSE). Bundled software: [THIRD-PARTY.txt](packaging/THIRD-PARTY.txt)
