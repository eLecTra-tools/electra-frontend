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
if [[ "$1" == --llm-info ]]; then   # what `electra --llm-info` prints for the chosen tool
    cli="$(sed -n 's/^LLM_CLI=//p' "$XDG_CONFIG_HOME/eLecTra/config")"
    echo "a line of the user's profile"
    if [[ $cli == claude ]]; then
        printf 'model\topus\tOpus\t\tlow,medium,high,xhigh,max\nmodel\tsonnet\tSonnet\t\tlow,medium,high,xhigh,max\n'
        printf 'default\topus\t\nusage\t\t5 hours\t79\tat 15:10\nusage\t\tWeek\t8\ttomorrow at 19:00\n'
    else
        printf 'model\tgemini-4-neon\tGemini Neon\tGemini Models\tlow,medium,high,xhigh\n'
        printf 'model\tgemini-pro-orchestrator\tOrchestrator\tGemini Models\t\n'
        printf 'model\tclaude-opus-5-5\tClaude Opus 5.5\tClaude and GPT models\tlow,medium,high\n'
        printf 'default\tgemini-4-neon\thigh\n'
        printf 'usage\tGemini Models\tWeek\t30\ttomorrow at 13:45\nusage\tClaude and GPT models\tWeek\t100\t\n'
    fi
    exit 0
fi
out=. ; videos=() ; doc="" ; tex=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        -o|-c|-s) [[ "$1" == -o ]] && out="$2"; shift 2 ;;
        --document) doc="$2"; shift 2 ;;
        --notes) [[ -f "$2" ]] || exit 3; tex+=("$2"); shift 2 ;;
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
    mkdir -p "$out/generated/$b"
    echo "$b" > "$out/generated/$b/$b.tex"
    cp "$here/notes.pdf" "$out/$b.pdf"
    echo "[$b] Successfully compiled: $out/$b.pdf"
done
if [[ -n "$doc" ]]; then   # one document of them all
    for s in "1/5] Reading the notes" "2/5] Deciding the chapters" "5/5] Compiling"; do
        echo "[$doc] >>> [$s..."
        sleep 0.2
    done
    mkdir -p "$out/generated/books/$doc"
    outline="$out/generated/books/$doc/outline.txt"
    [[ -f "$outline" ]] || printf 'chapter One\nchapter Two\n' > "$outline"
    n=0
    for t in ${tex[@]+"${tex[@]}"}; do
        n=$((n + 1))
        grep -qF "$t" "$outline" || echo "lecture L0$n $t" >> "$outline"
    done
    cp "$here/notes.pdf" "$out/$doc.pdf"
    echo "[$doc] Successfully compiled: $out/$doc.pdf"
fi
echo "Done: ${#videos[@]} lectures"
exit ${failed:-0}
EOF
chmod +x fake_electra.sh
cp lecture.mp4 silent.mp4
mkdir -p dated
for n in "2026-03-01 a" "2026-03-02 b" "2026-03-03 c"; do cp lecture.mp4 "dated/$n.mp4"; done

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
# a course with many recordings: its list scrolls
echo $'S\tRecordings - Pradella\tfake://recman/ppl' > sources-103.tsv
for i in $(seq 30 -1 1); do printf '%02d/11/2025 10:15\tLezione\tPPL lecture %d\t90 min\t150 MB\tfake://preview/ppl%d\n' "$i" "$i" "$i"; done > recman-ppl.tsv
# whose downloads never end, to be stopped
for i in $(seq 1 30); do printf 'fake://webex/ppl%d\tslow%d.mp4\t0\t1\t1\t30000\tPPL lecture %d\n' "$i" "$i" "$i" > stream-ppl$i.tsv; done
printf '%s\n' $'F\tMaterials\tSlides\tA - Types.pdf\tA - Types.pdf\tfake://file/slow-a.pdf' \
    $'F\tMaterials\tSlides\tB - Closures.pdf\tB - Closures.pdf\tfake://file/slow-b.pdf' \
    $'F\tMaterials\tSlides\tC - Monads.pdf\tC - Monads.pdf\tfake://file/slides.pdf' > materials-103.tsv
cp ../slides.pdf slides.pdf
printf 'Lezioni: lunedi e giovedi\n' > schedule.txt
# another course with a file of the same name, and no recordings
printf '' > sources-105.tsv
printf '%s\n' $'F\tMateriali\tSlide\t00 - Intro.pdf\t00 - Intro.pdf\tfake://file/notes-of-105.pdf' > materials-105.tsv
# notes whose files are not on this Mac
cat > gone.tex <<'TEX'
\documentclass[11pt]{article}
\usepackage[colorlinks=true]{hyperref}
\hypersetup{extension=}
\begin{document}
\section{Gone}
\noindent\href{file:///gone/Artificial Neural Networks and Deep Learning/Lecture Slides/00 - Intro.pdf#page=2}{\textbf{[Slide two]}}\par
\noindent\href{file:///gone/player.html?v=file:///gone/Artificial Neural Networks and Deep Learning/Recordings/2026-11-19 Lecture 9 - Transfer Learning.mp4&t=00:12}{\textbf{[Video twelve]}}\par
\noindent\href{file:///gone/Teo Matteucci's Personal Room-20261119 1407-1.mp4#t=00:20}{\textbf{[Video twenty]}}\par
\noindent\href{file:///gone/Nowhere.pdf#page=1}{\textbf{[Unknown]}}\par
\end{document}
TEX
pdflatex -interaction=nonstopmode -halt-on-error gone.tex >/dev/null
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
    $'F\tMateriali\tTemi d\'esame\t2025-06-12.pdf\t2025-06-12.pdf\tfake://file/slides.pdf' \
    $'F\tMateriali\t\tCourse schedule\tschedule.txt\tfake://file/schedule.txt' > materials-101.tsv
cd ..
echo "fixtures ready in $DIR"
