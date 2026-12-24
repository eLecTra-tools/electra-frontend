// settings_view.c - The Settings view: how course recordings and documents reach a transcription,
// and which LLM tool writes the notes. Every change is saved at once to the file shared with
// electra (config.h).
#include "app.h"
#include "config.h"
#include "input.h"
#include "platform.h"
#include "ui.h"
#include "update.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static float scroll, measured = 1200;   // content height, as drawn in the last frame
static Rectangle area;             // the view: what is outside it cannot be clicked
static char saved_command[512];    // the custom command as last saved
static double command_edited;      // when it last changed (saved shortly after typing stops)

static void save(void) {
    char path[2048], err[256] = "";
    app_config_path(path, sizeof(path));
    if (!config_save(&CFG, path, err, sizeof(err))) toast(true, "%s", err);
    snprintf(saved_command, sizeof(saved_command), "%s", CFG.llm_command);
    app_config_changed();
}

// Whether a command's program can be found (the user's login PATH is wider than the app's, so a
// few usual install folders are searched too). Checked at most every few seconds.
static bool found(const char *command) {
    char prog[256];
    const char *p = command;
    while (*p == ' ') p++;
    int n = (int)strcspn(p, " \t");
    snprintf(prog, sizeof(prog), "%.*s", n, p);
    if (!prog[0]) return false;
    if (strchr(prog, '/')) return access(prog, X_OK) == 0;
    const char *home = getenv("HOME"), *env = getenv("PATH");
    char dirs[4096];
    snprintf(dirs, sizeof(dirs), "%s:/opt/homebrew/bin:/usr/local/bin:%s/.local/bin:%s/.npm-global/bin:%s/.bun/bin:%s/.claude/local",
             env ? env : "/usr/bin:/bin", home ? home : "", home ? home : "", home ? home : "", home ? home : "");
    for (char *save = NULL, *d = strtok_r(dirs, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        char full[600];
        snprintf(full, sizeof(full), "%s/%s", d, prog);
        if (access(full, X_OK) == 0) return true;
    }
    return false;
}

static bool preset_found(int i) {
    static bool cache[8];
    static double checked = -100;
    if (GetTime() - checked > 5) {
        for (int k = 0; k < LLM_NPRESETS && k < 8; k++) cache[k] = found(LLM_PRESETS[k].command);
        checked = GetTime();
    }
    return i < 8 && cache[i];
}

static float section(const char *title, const char *note, float x, float y, float w) {
    ui_text(F.small, title, x, y, T.faint);
    y += 22;
    if (note) {
        ui_text_in(F.small, note, (Rectangle){ x, y, w, 18 }, 0, T.muted);
        y += 26;
    }
    return y;
}

// A choice of a group: a card with a radio mark, a title, a line or two of description, and a
// tag on the right ("Default", "Not found"). Returns true when clicked.
static bool option(Rectangle r, const char *name, const char *title, const char *desc, const char *tag, Color tag_color, bool on) {
    bool hover = ui_hover(r);
    ui_rounded(r, 0.12f, on ? T.surface_hi : hover ? T.surface : T.panel);
    ui_rounded_lines(r, 0.12f, 1, on ? T.accent : T.border);
    Vector2 c = { r.x + 22, r.y + 22 };
    ui_ring(c, 8, 1.5f, on ? T.accent : T.muted);
    if (on) ui_circle(c, 4.5f, T.accent);
    float tx = r.x + 42, tw = r.width - 54;
    ui_text(F.bold, title, tx, r.y + 12, T.text);
    if (tag) {
        float w = ui_measure(F.tiny, tag).x + 14;
        Rectangle chip = { r.x + r.width - 14 - w, r.y + 13, w, 18 };
        ui_rounded(chip, 0.5f, T.panel);
        ui_text_in(F.tiny, tag, chip, 1, tag_color);
    }
    // the description: lines split at '\n'
    const char *p = desc;
    float y = r.y + 36;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        char line[256];
        snprintf(line, sizeof(line), "%.*s", nl ? (int)(nl - p) : (int)strlen(p), p);
        char shown[256];
        ui_ellipsize(F.small, line, tw, shown, sizeof(shown));
        ui_text(F.small, shown, tx, y, T.muted);
        y += 18;
        p = nl ? nl + 1 : NULL;
    }
    if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    bool visible = r.y >= area.y && r.y + r.height <= area.y + area.height;
    return ui_clicked(r, visible ? name : NULL) && visible && !on;
}

static float option_height(const char *desc) {
    int lines = 1;
    for (const char *p = desc; *p; p++) lines += *p == '\n';
    return 46 + lines * 18;
}

// A small two-way switch: "stdin | last argument"
static void pill(Rectangle r, const char *name, const char *label, bool on, void (*pick)(void)) {
    bool hover = ui_hover(r);
    ui_rounded(r, 0.5f, on ? T.accent_soft : hover ? T.surface_hi : T.surface);
    ui_text_in(F.small, label, r, 1, on ? T.accent_hi : T.muted);
    if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    bool visible = r.y >= area.y && r.y + r.height <= area.y + area.height;
    if (ui_clicked(r, visible ? name : NULL) && visible && !on) pick();
}

static void pick_stdin(void) {
    snprintf(CFG.llm_mode, sizeof(CFG.llm_mode), "stdin");
    save();
}

static void pick_arg(void) {
    snprintf(CFG.llm_mode, sizeof(CFG.llm_mode), "arg");
    save();
}

void draw_settings_view(Rectangle r) {
    DrawRectangleRec(r, T.bg);
    area = r;
    float w = fminf(760, r.width - 64), x = r.x + (r.width - w) / 2;

    // the content scrolls when the window is short
    float content = measured;
    if (ui_hover(r)) scroll -= inp_scroll().y;
    scroll = fmaxf(0, fminf(scroll, content - r.height));
    if (content <= r.height) scroll = 0;
    float y = r.y + 28 - scroll;
    BeginScissorMode((int)r.x, (int)r.y, (int)r.width, (int)r.height);

    ui_text(F.title, "Settings", x, y, T.text);
    y += 34;
    char path[2048];
    app_config_path(path, sizeof(path));
    char note[2300];
    const char *home = getenv("HOME");
    size_t hl = home ? strlen(home) : 0;
    if (hl && !strncmp(path, home, hl)) snprintf(note, sizeof(note), "Saved in ~%s, which the electra command reads too", path + hl);
    else snprintf(note, sizeof(note), "Saved in %s, which the electra command reads too", path);
    ui_text_in(F.small, note, (Rectangle){ x, y, w - 40, 18 }, 0, T.muted);
    struct stat st;
    char tip[64];
    snprintf(tip, sizeof(tip), "Show the settings file in %s", PLAT_FILE_MANAGER);
    if (ui_icon_button((Rectangle){ x + w - 30, y - 6, 30, 30 }, ICON_FOLDER, tip, stat(path, &st) == 0))
        plat_reveal(path);
    y += 44;

    // ---- recordings
    y = section("COURSE RECORDINGS", "How a recording from the Courses view reaches a transcription", x, y, w);
    // the same two choices, in the same order, as for the documents below
    static const char *rec_download = "Saved in the course folder (Documents/eLecTra/<course>/Recordings).\n"
                                      "Notes link to the video file, which also plays offline.";
    static const char *rec_stream = "Only the sound is read from Webex while transcribing, into a temporary file deleted afterwards.\n"
                                    "Notes link to the recording on Webex; eLecTra plays it at the right moment.";
    float h = option_height(rec_download);
    if (option((Rectangle){ x, y, w, h }, "Recordings: Download", "Download", rec_download, NULL, T.muted, !CFG.stream_recordings)) {
        CFG.stream_recordings = false;
        save();
    }
    y += h + 8;
    h = option_height(rec_stream);
    if (option((Rectangle){ x, y, w, h }, "Recordings: On demand", "On demand", rec_stream, "Default", T.muted, CFG.stream_recordings)) {
        CFG.stream_recordings = true;
        save();
    }
    y += h + 8;
    ui_text_in(F.small, "Either way, only recordings whose teacher allows downloading them can be transcribed.",
               (Rectangle){ x + 4, y, w, 18 }, 0, T.faint);
    y += 44;

    // ---- documents
    y = section("COURSE DOCUMENTS", "How the teachers' PDFs reach a transcription, where they are the slides", x, y, w);
    static const char *doc_download = "Saved in the course folder (Documents/eLecTra/<course>).\n"
                                      "Notes link to the files, which open in any PDF viewer.";
    static const char *doc_stream = "Fetched for each transcription into a temporary folder, emptied when eLecTra quits.\n"
                                    "Notes link to WeBeep; eLecTra opens them with your sign-in.";
    h = option_height(doc_download);
    if (option((Rectangle){ x, y, w, h }, "Documents: Download", "Download", doc_download, "Default", T.muted, !CFG.stream_documents)) {
        CFG.stream_documents = false;
        save();
    }
    y += h + 8;
    h = option_height(doc_stream);
    if (option((Rectangle){ x, y, w, h }, "Documents: On demand", "On demand", doc_stream, NULL, T.muted, CFG.stream_documents)) {
        CFG.stream_documents = true;
        save();
    }
    y += h + 44;

    // ---- LLM
    y = section("NOTES WRITER (LLM)", "electra sends the transcript and the matched slides to this command-line tool, which writes the LaTeX",
                x, y, w);
    for (int i = 0; i <= LLM_NPRESETS; i++) {
        bool custom = i == LLM_NPRESETS;
        const char *name = custom ? "custom" : LLM_PRESETS[i].name;
        char label[64], desc[600];
        snprintf(label, sizeof(label), "LLM: %s", custom ? "Custom command" : LLM_PRESETS[i].title);
        snprintf(desc, sizeof(desc), "%s", custom ? "Any other tool that reads a prompt and prints the reply" : LLM_PRESETS[i].desc);
        const char *tag = NULL;
        Color tc = T.muted;
        if (!custom && !preset_found(i)) {
            tag = "Not found";
            tc = T.warn;
        }
        bool on = !strcmp(CFG.llm_cli, name);
        h = option_height(desc);
        if (option((Rectangle){ x, y, w, h }, label, custom ? "Custom command" : LLM_PRESETS[i].title, desc, tag, tc, on)) {
            config_use_preset(&CFG, name);
            save();
        }
        y += h + 8;
        if (custom && on) {   // its command and how it takes the prompt
            float fx = x + 42, fw = w - 54;
            ui_text(F.small, "Command", fx, y + 4, T.muted);
            y += 22;
            if (ui_textfield((Rectangle){ fx, y, fw, 32 }, CFG.llm_command, sizeof(CFG.llm_command), "e.g. ollama run llama3"))
                command_edited = GetTime();
            y += 42;
            ui_text(F.small, "The prompt goes", fx, y + 6, T.muted);
            float px = fx + ui_measure(F.small, "The prompt goes").x + 12;
            pill((Rectangle){ px, y, 150, 28 }, "Prompt: stdin", "to its input (stdin)", !strcmp(CFG.llm_mode, "stdin"), pick_stdin);
            pill((Rectangle){ px + 158, y, 150, 28 }, "Prompt: argument", "as the last argument", !strcmp(CFG.llm_mode, "arg"), pick_arg);
            y += 40;
        }
    }
    if (strcmp(saved_command, CFG.llm_command) != 0 && command_edited > 0 && GetTime() - command_edited > 0.6) {
        command_edited = 0;
        save();
    }
    if (!CFG.llm_cli[0]) {
        ui_text_in(F.small, "No tool chosen yet: electra asks in the terminal on its first run, or choose one here.",
                   (Rectangle){ x + 4, y, w, 18 }, 0, T.warn);
    }
    if (update_state() != UPDATE_NONE) {   // a release: a build from source has no updates
        y += 36;
        y = section("UPDATES", NULL, x, y, w);
        int st = update_state();
        char line[160];
        const char *what = st == UPDATE_CHECKING ? "Looking for a new version..." : st == UPDATE_CURRENT ? "This is the latest version"
                         : st == UPDATE_UNKNOWN ? "Could not look for a new version" : "A new version is in the sidebar";
        snprintf(line, sizeof(line), "eLecTra %s", update_current());
        ui_text(F.bold, line, x + 4, y + 2, T.text);
        ui_text(F.small, what, x + 4, y + 24, T.muted);
        if ((st == UPDATE_CURRENT || st == UPDATE_UNKNOWN) &&
            ui_button((Rectangle){ x + w - 170, y + 4, 170, 32 }, "Check for updates", BTN_SECONDARY, ICON_REFRESH)) update_check();
        y += 48;
    }
    measured = y + scroll - r.y + 40;
    EndScissorMode();
}
