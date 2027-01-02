// courses.h - Politecnico di Milano courses and lecture recordings, streamed into the player
//
// The course list comes from WeBeep (Moodle), each course's recording archives from RecMan, and
// the video of a recording from Webex, which hands out a temporary MP4 link that the player
// streams. All of it is read through the hidden browser of web.h, with the user's own sign-in.
// Lists are cached in the config directory so they show at once; playing positions are kept
// there too, so a recording resumes where it was left.
//
// ELECTRA_FAKE_POLIMI=<dir> answers every request from files in <dir> instead (tests).
#ifndef ELECTRA_COURSES_H
#define ELECTRA_COURSES_H

#include "vdec.h"

#include <stdbool.h>

#define MAX_COURSES 128
#define MAX_SOURCES 16
#define MAX_RECS 512
#define MAX_MATERIALS 512
#define LINK_LEN 1024

typedef struct {
    int id;
    char name[256];          // "Artificial Neural Networks and Deep Learning"
    char detail[192];        // "054307 +056869 BORACCHI-MATTEUCCI"
    char year[16];           // "2026-27", "" when the title has none
} Course;

typedef struct {
    char title[256];         // "Archivio registrazioni - Matteucci"
    char url[LINK_LEN];      // RecMan entry point; "" for a group of direct Webex links
    double listed;           // when its recordings were last read online (monotonic s), 0 never
    bool loading, failed;
} Source;

typedef struct {
    char key[160];           // "recman:<transfer id>", or the Webex link itself
    char date[32];           // "19/11/2026 14:24"
    char kind[32];           // Lezione, Laboratorio, Esercitazione, ...
    char title[256];
    char duration[24];       // "105 min"
    char size[24];           // "185 MB"
    char link[LINK_LEN];     // where playback starts (RecMan links expire with RecMan's session)
    int source;
} Recording;

// A file or a link the teachers put on the course page
typedef struct {
    char section[128];       // the course page section ("Materiali")
    char folder[128];        // the WeBeep folder holding it, "" if it is on its own
    char name[256];          // as shown on WeBeep
    char file[256];          // file name; "" for a web link
    char url[LINK_LEN];
} CourseFile;

enum { MAT_REMOTE, MAT_QUEUED, MAT_DOWNLOADING, MAT_LOCAL };
enum { THEN_NOTHING, THEN_OPEN, THEN_TRANSCRIBE };   // what to do with a file once it is here
// A recording on its way to a transcription
enum { REC_REMOTE, REC_PREPARING, REC_QUEUED, REC_DOWNLOADING, REC_LOCAL, REC_NO_DOWNLOAD };

typedef struct {
    bool supported;          // the platform has the embedded browser
    bool signed_in;          // a course list was read (now or in an earlier run)
    bool need_sign_in;       // the last request stopped at a sign-in page
    bool signing_in;         // the sign-in window is open
    bool loading;            // the course list is being read
    char error[256];         // why the last request failed, "" if it did not

    Course courses[MAX_COURSES];
    int ncourses;

    int open;                // index of the course shown, -1 for the course list
    bool course_loading;
    char course_error[256];
    Source sources[MAX_SOURCES];
    int nsources;
    Recording recs[MAX_RECS];
    int nrecs;
    CourseFile materials[MAX_MATERIALS];
    int nmaterials;
    bool materials_loading;
    long long updated;       // when the open course's page was last read in full (Unix time), 0 never

    char opening[160];       // the recording being opened (its key, or its Webex page), "" if none
    char opening_title[256]; // its title
    char opening_path[2048]; // its Webex page when known (the path of its tab), else ""
    char opening_step[64];   // "Signing in", "Connecting", ...
} Courses;

extern Courses CO;

void courses_init(void);     // after the config directory is known
void courses_poll(void);     // every frame
void courses_shutdown(void);

void courses_sign_in(void);
void courses_sign_out(void);
void courses_refresh(bool may_sign_in);   // the course list (a quiet refresh only when it is old)
void courses_open(int i, bool may_sign_in);                 // shows course i, reading it again unless it was just read
void courses_close(void);                 // back to the course list
void courses_reload(void);                // the open course's recordings again
void courses_play(const Recording *r);
void courses_cancel_play(void);

// Streams: `path` is the Webex playback address, which names the recording for good
bool courses_is_stream(const char *path);
void courses_reopen(const char *path, double seconds);      // a closed stream, from history
void courses_resume(const char *path, double seconds);      // the same, for one the app opens by itself
// A broken stream: a new link for its tab. may_sign_in: when Webex asks for it, the sign-in window
// opens; closed by the user, or without may_sign_in, CO.need_sign_in is set. False: not now, something
// else is being opened or signed in to.
bool courses_reconnect(const char *path, bool may_sign_in);
void courses_cancel_reconnect(const char *path);   // its tab closes
bool courses_reconnecting(const char *path);

typedef struct {
    VDec *dec;
    char path[2048];
    char title[256];
    double seconds;          // where to start
    bool replace;            // the decoder of the open tab with this path
    char key[160];           // otherwise: the opening it answers (CO.opening when it started)
} StreamReady;
bool courses_take_stream(StreamReady *out);          // a stream opened and ready for a tab
bool courses_take_message(char *out, int outlen);    // an error to show, one at a time

// Course materials: files are downloaded with the user's WeBeep session into
// <materials folder>/<course>/[<WeBeep folder>/]<file> (~/Documents/eLecTra, or $ELECTRA_MATERIALS_DIR)
void courses_course_dir(char *out, int outlen);   // the open course's folder
void courses_notes_dir(const char *course, char *out, int outlen);   // where its notes go: <its folder>/Notes
void courses_material_path(const CourseFile *m, char *out, int outlen);
int courses_material_state(const CourseFile *m, double *progress);   // MAT_*
void courses_material_get(const CourseFile *m, int then);            // a link opens in the browser
// Stopping what was asked for, whether it is waiting, being prepared or downloading; what is complete stays
void courses_stop_material(const CourseFile *m);
void courses_stop_transcribe(const Recording *r);
int courses_busy(const char *course);      // how many downloads of a course are under way or waiting
int courses_stop_all(const char *course);  // returns how many of them were recordings to transcribe
void courses_download_all(void);                                    // every file not here yet
bool courses_has_pdfs(const char *dir);                             // in it or its subfolders

// Where transcriptions read a course's slides: its folder, or (documents on demand, config.h) a
// temporary folder whose .links.tsv makes the notes link to WeBeep. Fetching puts every PDF of
// the open course there.
void courses_slides_dir(const char *course, char *out, int outlen);
void courses_fetch_slides(void);
// Which PDFs of the open course are slides: all but what looks like past exams, calendars and the like,
// until the user says otherwise (kept per course). The others are neither fetched for a transcription
// nor used by it (.slides_ignore in the slides folder).
bool courses_is_slides(const CourseFile *m);
void courses_use_as_slides(const CourseFile *m, bool use);
bool courses_looks_like_slides(const char *section, const char *folder, const char *name);

// Documents made from several lectures (electra --document): <folder>/<name>.pdf, with its lectures
// and chapters in <folder>/generated/books/<name>/outline.txt
#define MAX_DOCS 64
#define MAX_DOC_LECTURES 64
typedef struct {
    char name[256];
    char pdf[2048];
    char outline[2400];
    int nlectures, nchapters;
    char lectures[MAX_DOC_LECTURES][300];   // file names, no extension
    long long made;                         // Unix time
} CourseDocument;
void courses_document_made(const char *course, const char *pdf);
int courses_documents(const char *course, CourseDocument *out, int max);   // latest first; reads the disk
// A WeBeep file a note links to: fetched with the session into the temporary folder, then
// handed over (THEN_OPEN, at `page`)
void courses_open_document(const char *url, int page, double seconds);   // seconds: where a video starts, -1 none

// A file of a course that is not on this Mac (deleted, or the notes come from another one), looked up by
// its path, or its name, in the saved lists of the user's courses. near: the course that wins when several
// have a file of that name (may be "").
enum { REMOTE_NONE, REMOTE_STREAM, REMOTE_RECORDING, REMOTE_FILE };
typedef struct {
    int kind;                // REMOTE_STREAM: url is its page on Webex; _RECORDING: one never played yet; _FILE: on WeBeep
    char url[LINK_LEN];
    char key[160];           // REMOTE_RECORDING: for courses_play_at
    int course;              // index in CO.courses
} RemoteFile;
bool courses_find_remote(const char *file, const char *near, RemoteFile *out);
void courses_play_at(const RemoteFile *r, double seconds);

// The temporary folder (streamed sound, on-demand files), emptied when the app quits
void courses_temp_dir(char *out, int outlen);
bool courses_is_temp(const char *path);
void courses_forget_temp(const char *path);   // a temporary file (and its .url) once used
int courses_downloads_active(void);

// Transcribing a recording: Webex is asked whether the recording may be downloaded (the teacher can
// turn that off). If so, with recordings streamed (config.h) only its sound is read, into a
// temporary WAV with a .url file naming the Webex page the notes link to; otherwise the video is
// saved as <course folder>/Recordings/<date> <title>.mp4. The course's PDFs are fetched too (they
// are the slides), and then the file is handed over with THEN_TRANSCRIBE.
void courses_recording_path(const Recording *r, char *out, int outlen);
int courses_recording_state(const Recording *r, double *progress);   // REC_*
void courses_transcribe(const Recording *r);
int courses_transcribe_pending(void);   // recordings asked for and not handed over yet
// Moves a downloaded recording (courses_recording_path) to the Trash; false, with the reason in
// err, when it is not there or still downloading. Links to the file then open it on Webex, when
// it was ever played or transcribed from there (courses_stream_for_file).
bool courses_delete_recording(const Recording *r, char *err, int errlen);
bool courses_stream_for_file(const char *file, char *out, int outlen);

// A file arrived for THEN_OPEN / THEN_TRANSCRIBE, or a link to open (then == THEN_OPEN, path a URL)
typedef struct {
    char path[2048];
    int then;
    char course[256];        // the course it belongs to
    int page;                // a PDF's page to show, -1 none
    double seconds;          // where a video starts, -1 none
} CourseFileReady;
bool courses_take_file(CourseFileReady *out);

// Notes written from recordings: each transcription's PDF is remembered (kept on sign-out)
void courses_note_made(const char *video, const char *pdf);   // a transcription of video wrote pdf
void courses_recording_base(const Recording *r, char *out, int outlen);   // its file name, no extension
int courses_notes_of(const Recording *r, char (*out)[2048], int max);    // existing PDFs, latest first

// Playing positions of streams
const char *courses_stream_of(const Recording *r);   // its playback path, if it was played before
double courses_position(const char *path, double *duration);   // 0 when never played
void courses_save_position(const char *path, double t, double duration);

#endif
