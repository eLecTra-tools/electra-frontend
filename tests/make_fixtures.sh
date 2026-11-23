#!/bin/bash
# Builds the fixtures for the end-to-end GUI test in the given folder:
#   lecture.mp4  30 s test pattern with a tone, video stored ahead of its audio like real recordings
#   slides.pdf   3-page slide deck
#   notes.pdf    2-page lecture notes with electra-style slide/video badges and an internal link
set -euo pipefail

TESTS="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DIR="$1"
mkdir -p "$DIR"
cd "$DIR"

ffmpeg -v error -y -f lavfi -i testsrc2=size=640x360:rate=25 -f lavfi -i sine=frequency=330:sample_rate=48000 \
    -t 30 -c:v libx264 -g 25 -pix_fmt yuv420p -c:a aac -shortest -chunk_duration 1000000 lecture.mp4

cat > slides.tex <<'EOF'
\documentclass{article}
\usepackage[paperwidth=16cm,paperheight=9cm,margin=1cm]{geometry}
\pagestyle{empty}
\begin{document}
\Huge Slide one \newpage
\Huge Slide two \newpage
\Huge Slide three
\end{document}
EOF

cat > notes.tex <<EOF
\documentclass[11pt]{article}
\usepackage[colorlinks=true,linkcolor=blue,urlcolor=magenta]{hyperref}
\begin{document}
\section{Introduction}\label{sec:intro}
\noindent\href{file://$DIR/slides.pdf#page=2}{\textbf{[Slide 2: Slide two]}}\quad
\href{file://$DIR/player.html?v=file://$DIR/lecture.mp4&t=00:03}{\textbf{[Video 00:03]}}\par
The second section is \hyperref[sec:second]{over here}.
\newpage
\section{Second}\label{sec:second}
Back to the \hyperref[sec:intro]{introduction}.
\end{document}
EOF

for doc in slides notes; do
    pdflatex -interaction=nonstopmode -halt-on-error "$doc.tex" >/dev/null
    pdflatex -interaction=nonstopmode -halt-on-error "$doc.tex" >/dev/null
done
rm -f ./*.aux ./*.log ./*.out
# A fake electra with the real command line: prints the pipeline stages for each video
# and "compiles" its PDF by copying the notes into the output folder
cat > fake_electra.sh <<'EOF'
#!/bin/bash
out=. ; videos=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        -o|-c|-s) [[ "$1" == -o ]] && out="$2"; shift 2 ;;
        --) shift; videos=("$@"); break ;;
        *) shift ;;
    esac
done
here="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$out"
for v in "${videos[@]}"; do
    b="$(basename "${v%.*}")"
    for s in "1/5] Converting to WAV" "2/5] Transcribing" "3/5] Building prompt" "4/5] Generating LaTeX" "5/5] Compiling and validating PDF"; do
        echo "[$b] >>> [$s..."
        sleep 0.2
    done
    cp "$here/notes.pdf" "$out/$b.pdf"
    echo "[$b] Successfully compiled: $out/$b.pdf"
done
echo "Done: ${#videos[@]} lectures"
EOF
chmod +x fake_electra.sh
echo "fixtures ready in $DIR"
