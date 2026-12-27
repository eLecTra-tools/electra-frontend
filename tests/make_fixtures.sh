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
    if [[ "$b" == silent* ]]; then
        echo "[$b] >>> [2/5] Transcribing..."
        echo "[$b] >>> [2/5] No speech found, trying again (temperature 0.6)..."
        echo "[$b] Error: no speech found in the audio" >&2
        echo "Error: Transcription failed for '$v' (exit code: 1)" >&2
        failed=1
        continue
    fi
    for s in "1/5] Converting to WAV" "2/5] Transcribing" "3/5] Building prompt" "4/5] Generating LaTeX" "5/5] Compiling and validating PDF"; do
        echo "[$b] >>> [$s..."
        sleep 0.2
    done
    cp "$here/notes.pdf" "$out/$b.pdf"
    echo "[$b] Successfully compiled: $out/$b.pdf"
done
echo "Done: ${#videos[@]} lectures"
exit ${failed:-0}
EOF
chmod +x fake_electra.sh
cp lecture.mp4 silent.mp4

# Answers for the Courses view (ELECTRA_FAKE_POLIMI=<this folder>/polimi): what the scripts run in
# WeBeep, RecMan and Webex return. The "MP4 link" of a stream is a file in the folder.
mkdir -p polimi
cd polimi
cp ../lecture.mp4 rec1.mp4
printf '%s\n' \
    $'101\tARTIFICIAL NEURAL NETWORKS AND DEEP LEARNING (054307 +056869 BORACCHI-MATTEUCCI) [2026-27]\t0' \
    $'102\tFONDAMENTI DI AUTOMATICA (089123 ROSSI) [2026-27]\t0' \
    $'103\tPRINCIPLES OF PROGRAMMING LANGUAGES (054321 PRADELLA) [2025-26]\t0' \
    $'105\t051289 - ECONOMIA E ORGANIZZAZIONE AZIENDALE II (BONI LEONARDO) {051287 - ECONOMIA [sezione A]} [2023-24]\t0' \
    $'104\tHIDDEN COURSE (000000) [2026-27]\t1' > courses.tsv
printf '%s\n' \
    $'S\tArchivio registrazioni - Matteucci\tfake://recman/anndl' \
    $'W\tOld Lecture Recordings\tLecture 0: warm-up\tfake://preview/rec2' > sources-101.tsv
printf '%s\n' \
    $'19/11/2026 14:24\tLezione\tLecture 9: Transfer Learning\t105 min\t185 MB\tfake://preview/rec1' \
    $'12/11/2026 14:22\tLaboratorio\tExe 6: Convolutional Neural Networks\t85 min\t155 MB\tfake://preview/rec1b' > recman-anndl.tsv
printf '%s\n' $'fake://webex/rec1\trec1.mp4\t0\t1\t1\t30000\tLecture 9' > stream-rec1.tsv
printf '%s\n' $'fake://webex/rec2\trec2-missing.mp4\t0\t1\t1\t30000\tWarm-up' > stream-rec2.tsv
# the teacher turned off downloads of this one: it plays, but it cannot be transcribed
printf '%s\n' $'fake://webex/rec1b\trec1.mp4\t1\t0\t1\t30000\tExe 6' > stream-rec1b.tsv
echo SIGN-IN > sources-102.tsv
cp ../slides.pdf slides.pdf
printf 'Lezioni: lunedi e giovedi\n' > schedule.txt
# notes of a recording transcribed from its stream, with documents on demand: the badges link to
# Webex (the playing page, at a time) and to WeBeep (at a page); both open in eLecTra
W=https://politecnicomilano.webex.com/recordingservice/sites/politecnicomilano/recording/0123abcd/playback
printf '%s\n' "$W"$'\trec1.mp4\t0\t1\t1\t30000\tLecture 9 online' > stream-playback.tsv
cat > online.tex <<EOF
\documentclass[11pt]{article}
\usepackage[colorlinks=true]{hyperref}
\begin{document}
\section{Transfer learning}
\noindent\href{https://webeep.polimi.it/pluginfile.php/9/content/0/slides.pdf#page=2}{\textbf{[Slide 2: Slide two]}}\quad
\href{$W#t=00:12}{\textbf{[Video 00:12]}}\par
\end{document}
EOF
pdflatex -interaction=nonstopmode -halt-on-error online.tex >/dev/null
rm -f online.aux online.log online.out online.tex
printf '%s\n' \
    $'L\tCourse Aim & Organization\t\tLectures calendar\t\thttps://calendar.example.com/anndl' \
    $'F\tMateriali\tLecture Slides\t00 - Intro.pdf\t00 - Intro.pdf\tfake://file/slides.pdf' \
    $'F\tMateriali\tLecture Slides\t01 - Missing.pdf\t01 - Missing.pdf\tfake://file/missing.pdf' \
    $'F\tMateriali\t\tCourse schedule\tschedule.txt\tfake://file/schedule.txt' > materials-101.tsv
cd ..
echo "fixtures ready in $DIR"
