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
float inp_wheel(void);
Vector2 inp_wheel_v(void);
bool inp_key_pressed(int key);
bool inp_key_repeat(int key);
bool inp_key_down(int key);
int inp_char(void);
bool inp_mod(void);           // Cmd (macOS) or Ctrl held

// Synthetic input: each call appends one or more frames to the replay queue
void inp_inject_move(Vector2 p);
void inp_inject_click(Vector2 p, int button);
void inp_inject_drag(Vector2 from, Vector2 to, int steps);
void inp_inject_wheel(Vector2 p, float dy);
void inp_inject_key(int key, bool cmd, bool shift, bool alt);
void inp_inject_text(const char *utf8);
bool inp_queue_empty(void);
int inp_key_from_name(const char *name);   // "enter", "space", "a", "f5", ... or 0

#endif
