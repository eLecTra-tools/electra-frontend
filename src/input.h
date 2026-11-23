// input.h - Mouse/keyboard access for widgets, with synthetic events for scripting
//
// Widgets read input only through these functions. Scripts queue synthetic
// frames (mouse moves, clicks, wheel, keys, text) that are replayed one per
// rendered frame, so an injected click behaves exactly like a real one.
#ifndef ELECTRA_INPUT_H
#define ELECTRA_INPUT_H

#include "raylib.h"
#include <stdbool.h>

void inp_begin_frame(void);   // call once per frame before any widget code
void inp_set_exclusive(bool on);   // ignore real input (scripted runs), only injected events count

Vector2 inp_mouse(void);
bool inp_pressed(int button);
bool inp_released(int button);
bool inp_down(int button);
// Scrolling in points for this frame; positive y moves the content down (towards the top).
// On macOS these are AppKit's own deltas, so speed and momentum match native apps.
Vector2 inp_scroll(void);
bool inp_scroll_precise(void);   // trackpad-like device: scroll 1:1, rubber-band at the edges
bool inp_scroll_active(void);    // fingers on the trackpad or momentum still running
float inp_magnify(void);         // pinch this frame: zoom by (1 + value)
bool inp_key_pressed(int key);
bool inp_key_repeat(int key);
bool inp_key_down(int key);
int inp_char(void);
bool inp_mod(void);           // Cmd (macOS) or Ctrl held

// Synthetic input: each call appends one or more frames to the replay queue
void inp_inject_move(Vector2 p);
void inp_inject_click(Vector2 p, int button);
void inp_inject_drag(Vector2 from, Vector2 to, int steps);
void inp_inject_press(Vector2 p);     // left button down, held until inp_inject_release
void inp_inject_release(void);
void inp_inject_wheel(Vector2 p, float dy);   // dy in wheel notches (positive scrolls up)
void inp_inject_magnify(Vector2 p, float amount);
void inp_inject_key(int key, bool cmd, bool shift, bool alt);
void inp_inject_text(const char *utf8);
bool inp_queue_empty(void);
int inp_key_from_name(const char *name);   // "enter", "space", "a", "f5", ... or 0

#endif
