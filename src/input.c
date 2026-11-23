// input.c - Mouse/keyboard access for widgets, with synthetic events for scripting
#include "input.h"
#include "platform.h"

#include <ctype.h>
#include <string.h>
#include <strings.h>

#define MAX_FRAMES 256
#define MAX_CHARS 64
#define LINE_PTS 40.0f   // one wheel notch where the toolkit only reports notches

typedef struct {
    bool has_pos;
    Vector2 pos;
    bool press, release, down;   // left button
    float wheel, magnify;
    int key;                     // pressed this frame
    bool cmd, shift, alt;
    int chars[MAX_CHARS];
    int nchars;
} SynFrame;

static SynFrame queue[MAX_FRAMES];
static int q_head, q_count;

static SynFrame cur;             // synthetic events active this frame
static bool cur_active;
static bool syn_down;            // synthetic left button held across frames (drags)
static bool override_pos;        // mouse position comes from the last synthetic move
static Vector2 syn_pos;
static int char_idx;
static bool exclusive;           // scripted runs: ignore the real mouse and keyboard
static bool native_gestures;     // the platform reports scroll/pinch itself (macOS)
static PlatGestures gest;        // real gestures of this frame

void inp_set_exclusive(bool on) {
    exclusive = on;
    if (on && !override_pos) syn_pos = (Vector2){ -1, -1 };   // nowhere, until a script moves it
}

void inp_begin_frame(void) {
    static bool installed;
    if (!installed) {
        installed = true;
        native_gestures = plat_gestures_install();
    }
    if (native_gestures) {
        plat_gestures_take(&gest);
    } else {
        Vector2 w = GetMouseWheelMoveV();
        gest = (PlatGestures){ w.x * LINE_PTS, w.y * LINE_PTS, 0, false, false };
    }
    if (exclusive) gest = (PlatGestures){ 0 };
    char_idx = 0;
    cur_active = false;
    memset(&cur, 0, sizeof(cur));
    Vector2 d = GetMouseDelta();
    if (!exclusive && (d.x != 0 || d.y != 0)) override_pos = false;   // the real mouse moved: give it back
    if (q_count > 0) {
        cur = queue[q_head];
        q_head = (q_head + 1) % MAX_FRAMES;
        q_count--;
        cur_active = true;
        if (cur.has_pos) {
            syn_pos = cur.pos;
            override_pos = true;
        }
        if (cur.press) syn_down = true;
        if (cur.release) syn_down = false;
    }
}

static SynFrame *push_frame(void) {
    if (q_count == MAX_FRAMES) return NULL;
    SynFrame *f = &queue[(q_head + q_count) % MAX_FRAMES];
    q_count++;
    memset(f, 0, sizeof(*f));
    return f;
}

bool inp_queue_empty(void) { return q_count == 0; }

Vector2 inp_mouse(void) { return (override_pos || exclusive) ? syn_pos : GetMousePosition(); }

bool inp_pressed(int b) {
    if (b == MOUSE_BUTTON_LEFT && cur_active && cur.press) return true;
    return !exclusive && IsMouseButtonPressed(b);
}

bool inp_released(int b) {
    if (b == MOUSE_BUTTON_LEFT && cur_active && cur.release) return true;
    return !exclusive && IsMouseButtonReleased(b);
}

bool inp_down(int b) {
    if (b == MOUSE_BUTTON_LEFT && syn_down) return true;
    return !exclusive && IsMouseButtonDown(b);
}

Vector2 inp_scroll(void) {
    if (cur_active && cur.wheel != 0) return (Vector2){ 0, cur.wheel * LINE_PTS };
    return (Vector2){ gest.dx, gest.dy };
}

bool inp_scroll_precise(void) { return !(cur_active && cur.wheel != 0) && gest.precise; }
bool inp_scroll_active(void) { return gest.active; }

float inp_magnify(void) { return (cur_active && cur.magnify != 0) ? cur.magnify : gest.magnify; }

bool inp_key_pressed(int key) {
    if (cur_active && cur.key == key) return true;
    return !exclusive && IsKeyPressed(key);
}

bool inp_key_repeat(int key) { return !exclusive && IsKeyPressedRepeat(key); }

bool inp_key_down(int key) {
    if (cur_active) {
        if (cur.key == key) return true;
        if (cur.cmd && (key == KEY_LEFT_SUPER || key == KEY_LEFT_CONTROL)) return true;
        if (cur.shift && key == KEY_LEFT_SHIFT) return true;
        if (cur.alt && key == KEY_LEFT_ALT) return true;
    }
    return !exclusive && IsKeyDown(key);
}

int inp_char(void) {
    if (cur_active && char_idx < cur.nchars) return cur.chars[char_idx++];
    return exclusive ? 0 : GetCharPressed();
}

bool inp_mod(void) {
    return inp_key_down(KEY_LEFT_SUPER) || inp_key_down(KEY_RIGHT_SUPER) ||
           inp_key_down(KEY_LEFT_CONTROL) || inp_key_down(KEY_RIGHT_CONTROL);
}

/* ---------------------------------------------------------------- injection */

void inp_inject_move(Vector2 p) {
    SynFrame *f = push_frame();
    if (f) { f->has_pos = true; f->pos = p; }
}

void inp_inject_click(Vector2 p, int button) {
    (void)button;
    inp_inject_move(p);   // hover first, like a real pointer
    SynFrame *f = push_frame();
    if (f) { f->has_pos = true; f->pos = p; f->press = true; }
    f = push_frame();
    if (f) { f->has_pos = true; f->pos = p; f->release = true; }
}

void inp_inject_press(Vector2 p) {
    inp_inject_move(p);
    SynFrame *f = push_frame();
    if (f) { f->has_pos = true; f->pos = p; f->press = true; }
}

void inp_inject_release(void) {
    SynFrame *f = push_frame();
    if (f) f->release = true;
}

void inp_inject_drag(Vector2 from, Vector2 to, int steps) {
    if (steps < 1) steps = 1;
    inp_inject_move(from);
    SynFrame *f = push_frame();
    if (f) { f->has_pos = true; f->pos = from; f->press = true; }
    for (int i = 1; i <= steps; i++) {
        float t = (float)i / steps;
        inp_inject_move((Vector2){ from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t });
    }
    f = push_frame();
    if (f) { f->has_pos = true; f->pos = to; f->release = true; }
}

void inp_inject_magnify(Vector2 p, float amount) {
    SynFrame *f = push_frame();
    if (f) { f->has_pos = true; f->pos = p; f->magnify = amount; }
}

void inp_inject_wheel(Vector2 p, float dy) {
    SynFrame *f = push_frame();
    if (f) { f->has_pos = true; f->pos = p; f->wheel = dy; }
}

void inp_inject_key(int key, bool cmd, bool shift, bool alt) {
    SynFrame *f = push_frame();
    if (f) { f->key = key; f->cmd = cmd; f->shift = shift; f->alt = alt; }
}

static int utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    int cp, n;
    if (p[0] < 0x80) { cp = p[0]; n = 1; }
    else if ((p[0] & 0xE0) == 0xC0 && p[1]) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); n = 2; }
    else if ((p[0] & 0xF0) == 0xE0 && p[1] && p[2]) { cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); n = 3; }
    else if (p[1] && p[2] && p[3]) { cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); n = 4; }
    else { cp = '?'; n = 1; }
    *s += n;
    return cp;
}

void inp_inject_text(const char *s) {
    while (*s) {
        SynFrame *f = push_frame();
        if (!f) return;
        while (*s && f->nchars < MAX_CHARS) f->chars[f->nchars++] = utf8_next(&s);
    }
}

int inp_key_from_name(const char *name) {
    static const struct { const char *n; int k; } keys[] = {
        { "enter", KEY_ENTER }, { "return", KEY_ENTER }, { "escape", KEY_ESCAPE }, { "esc", KEY_ESCAPE },
        { "space", KEY_SPACE }, { "tab", KEY_TAB }, { "backspace", KEY_BACKSPACE }, { "delete", KEY_DELETE },
        { "left", KEY_LEFT }, { "right", KEY_RIGHT }, { "up", KEY_UP }, { "down", KEY_DOWN },
        { "home", KEY_HOME }, { "end", KEY_END }, { "pageup", KEY_PAGE_UP }, { "pagedown", KEY_PAGE_DOWN }, { "page_up", KEY_PAGE_UP }, { "page_down", KEY_PAGE_DOWN },
        { "plus", KEY_EQUAL }, { "equal", KEY_EQUAL }, { "minus", KEY_MINUS }, { "[", KEY_LEFT_BRACKET },
        { "]", KEY_RIGHT_BRACKET }, { "\\", KEY_BACKSLASH }, { "backslash", KEY_BACKSLASH }, { ",", KEY_COMMA },
        { ".", KEY_PERIOD }, { "/", KEY_SLASH },
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!strcasecmp(name, keys[i].n)) return keys[i].k;
    }
    if (name[0] && !name[1]) {
        int c = toupper((unsigned char)name[0]);
        if (c >= 'A' && c <= 'Z') return KEY_A + (c - 'A');
        if (c >= '0' && c <= '9') return KEY_ZERO + (c - '0');
    }
    if ((name[0] == 'f' || name[0] == 'F') && name[1]) {
        int n = 0;
        for (const char *p = name + 1; *p; p++) {
            if (!isdigit((unsigned char)*p)) return 0;
            n = n * 10 + (*p - '0');
        }
        if (n >= 1 && n <= 12) return KEY_F1 + n - 1;
    }
    return 0;
}
